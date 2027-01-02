#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WySpirvPosEval.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyDrcSkip.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WySubpassPp.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyR17DiagProbes.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyDeadStoreCensus.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyS1bProbe.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyS1cProbe.h"
#include "Cafe/HW/Latte/Core/WyCpuShadowBits.h"

#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteCachedFBO.h" // OE349o58: LatteMRT::GetCurrentFragCoordScale
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Core/LatteIndices.h"
#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/OS/libs/gx2/GX2.h"
#include "imgui/imgui_impl_vulkan.h"
#include "Cafe/GameProfile/GameProfile.h"
#include "config/ActiveSettings.h"
#include "util/helpers/helpers.h"

#include <atomic>
#include <chrono>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/WyRenderScaleDiag.h"

extern bool hasValidFramebufferAttached;

static bool WyNoSyncSnapReuseEnabled(bool multi)
{
#ifdef __ANDROID__
	static const bool live = [] {
		char p[PROP_VALUE_MAX] = {};
		return __system_property_get("debug.andwellu.livesnap", p) > 0 && p[0] == '1';
	}();
	static const int startup = [] {
		char p[PROP_VALUE_MAX] = {};
		if (__system_property_get("debug.andwellu.nosyncsnap", p) > 0 && p[0] >= '0' && p[0] <= '3')
			return p[0] - '0';
		return 1;
	}();
	if (!live)
		return startup == 1 || (startup == 2 && !multi) || (startup == 3 && multi);
	static uint32 lastFrame = ~0u;
	static int mode = startup;
	if (lastFrame != LatteGPUState.frameCounter)
	{
		lastFrame = LatteGPUState.frameCounter;
		char p[PROP_VALUE_MAX] = {};
		const int current = (__system_property_get("debug.andwellu.nosyncsnap", p) > 0 && p[0] >= '0' && p[0] <= '3') ? p[0] - '0' : 1;
		if (current != mode)
			cemuLog_log(LogType::Force, "[LIVESNAP] fr={} mode={}", lastFrame, current);
		mode = current;
	}
	return mode == 1 || (mode == 2 && !multi) || (mode == 3 && multi);
#else
	(void)multi;
	return true;
#endif
}

// S1d: per-recording-thread self-snap break TS slot (visible to S1c probe helpers above the main namespace block)
namespace AndWellUSelfFeedback
{
	static thread_local sint32 s_r17BreakTsSlot = -1;
	static thread_local uint64 s_r17BreakTsCbId = 0;
	static thread_local uint32 s_lastEndedMrtCount = 0;
}

// S1e diagnostic: per-renderpass attached-vs-written color attachment census (observation only).
struct WyS1ePassDiagState
{
	bool open{ false };
	uint32 clearMask{ 0 };
	uint32 attachedMask{ 0 };
	uint64 openGen[8]{};
	uint64 snapSrcPhys{ 0 };
	uint64 passes{ 0 };
	uint64 mrtPasses{ 0 };
	uint64 attSum{ 0 };
	uint64 writtenSum{ 0 };
	uint64 mrtAttSum{ 0 };
	uint64 mrtWrittenSum{ 0 };
	uint64 lastLogFrame{ ~0ull };
	uint64 unwrittenPasses{ 0 };
	uint64 unwrittenAtt{ 0 };
	uint64 unwrittenLoad{ 0 };
	uint64 unwrittenLoadSnapSrc{ 0 };
	uint64 unwrittenDc{ 0 };
};
static WyS1ePassDiagState g_wys1eDiag;
static std::atomic<uint32> g_wys1eSnapImgLogs{ 0 };

static inline uint32 WyS1ePop8(uint32 v)
{
	uint32 c = 0;
	while (v)
	{
		c += v & 1u;
		v >>= 1;
	}
	return c;
}

// S1f diagnostic: per-PS-hash self-snapshot census + same-target snapshot draw gap (observation only).
struct WyS1fHashAgg
{
	uint64 psHash{ 0 };
	uint64 count{ 0 };
	uint64 lin{ 0 };
	uint64 mip{ 0 };
	uint64 aniso{ 0 };
	uint64 lod{ 0 };
	uint64 directOk{ 0 };
	uint64 identNearest{ 0 };
	uint64 hasSpv{ 0 };
	uint64 spvSample{ 0 };
	uint32 lastSite{ 0 };
	uint32 lastFmt{ 0 };
};
static WyS1fHashAgg g_wys1fTop[16];
static uint64 g_wys1fLastLogFrame = ~0ull;
static uint64 g_wys1fSnaps = 0;
static uint64 g_wys1fPsEmpty = 0;
static std::unordered_map<const void*, uint32> g_wys1fLastSnapDraw;
static uint64 g_wys1fGapN = 0;
static uint64 g_wys1fGapSum = 0;
static uint32 g_wys1fGapMin = 0xFFFFFFFFu;
static uint32 g_wys1fGapMax = 0;
static uint64 g_wys1fGapHist[5] = {};

static bool WyS1fSpirvHasSample(const std::vector<uint32>& spv)
{
	size_t i = 5;
	while (i < spv.size())
	{
		const uint32 wc = spv[i] >> 16;
		const uint32 op = spv[i] & 0xFFFFu;
		if (wc == 0)
			break;
		if (op >= 87 && op <= 96)
			return true;
		i += wc;
	}
	return false;
}

static void WyS1fNoteSnapshot(const VkDescriptorSetInfo* pixelDS, const LatteTextureVk* targetTex, uint32 site, uint32 anyLin, uint32 anyMip, uint32 anyAniso, uint32 anyLod, int sampleCls, uint32 vkFmt)
{
	if (!WyS1cProbe::Enabled() || !pixelDS || !targetTex)
		return;
	const PipelineInfo* pi = pixelDS->pipeline_info;
	const uint64 psHash = (pi && pi->pixelShader) ? (uint64)pi->pixelShader->baseHash : 0ULL;
	g_wys1fSnaps++;
	if (psHash == 0)
		g_wys1fPsEmpty++;
	bool spvEmpty = true;
	bool spvSample = false;
	if (pi && pi->pixelShaderVk)
	{
		const auto& spv = pi->pixelShaderVk->GetWySubpassSpv();
		spvEmpty = spv.empty();
		spvSample = WyS1fSpirvHasSample(spv);
	}
	WyS1fHashAgg* slot = nullptr;
	for (auto& e : g_wys1fTop)
	{
		if (e.psHash == psHash) { slot = &e; break; }
		if (e.psHash == 0) { slot = &e; break; }
	}
	if (!slot)
	{
		slot = &g_wys1fTop[0];
		for (auto& e : g_wys1fTop)
			if (e.count < slot->count)
				slot = &e;
		*slot = WyS1fHashAgg{};
	}
	if (slot->psHash == 0)
		slot->psHash = psHash ? psHash : 0x1ULL;
	slot->count++;
	slot->lin += anyLin ? 1 : 0;
	slot->mip += anyMip ? 1 : 0;
	slot->aniso += anyAniso ? 1 : 0;
	slot->lod += anyLod ? 1 : 0;
	slot->directOk += (sampleCls == 0) ? 1 : 0;
	slot->identNearest += (sampleCls == 0 && !anyLin && !anyMip && !anyAniso && !anyLod) ? 1 : 0;
	slot->hasSpv += spvEmpty ? 0 : 1;
	slot->spvSample += spvSample ? 1 : 0;
	slot->lastSite = site;
	slot->lastFmt = vkFmt;

	const uint32 curDraw = (uint32)LatteGPUState.drawCallCounter;
	auto it = g_wys1fLastSnapDraw.find(targetTex);
	if (it != g_wys1fLastSnapDraw.end())
	{
		const uint32 gap = curDraw - it->second;
		g_wys1fGapN++;
		g_wys1fGapSum += gap;
		if (gap < g_wys1fGapMin) g_wys1fGapMin = gap;
		if (gap > g_wys1fGapMax) g_wys1fGapMax = gap;
		if (gap <= 1) g_wys1fGapHist[0]++;
		else if (gap <= 4) g_wys1fGapHist[1]++;
		else if (gap <= 16) g_wys1fGapHist[2]++;
		else if (gap <= 64) g_wys1fGapHist[3]++;
		else g_wys1fGapHist[4]++;
		it->second = curDraw;
	}
	else
	{
		if (g_wys1fLastSnapDraw.size() > 256)
			g_wys1fLastSnapDraw.clear();
		g_wys1fLastSnapDraw[targetTex] = curDraw;
	}

	const uint64 fr = LatteGPUState.frameCounter;
	if (fr != g_wys1fLastLogFrame && (fr % 300) == 0)
	{
		g_wys1fLastLogFrame = fr;
		uint32 order[16];
		for (uint32 i = 0; i < 16; ++i) order[i] = i;
		for (uint32 i = 0; i < 5 && i < 16; ++i)
		{
			uint32 best = i;
			for (uint32 j = i + 1; j < 16; ++j)
				if (g_wys1fTop[order[j]].count > g_wys1fTop[order[best]].count)
					best = j;
			const uint32 tmp = order[i]; order[i] = order[best]; order[best] = tmp;
		}
		char topBuf[640];
		size_t off = 0;
		topBuf[0] = 0;
		for (uint32 i = 0; i < 5 && i < 16; ++i)
		{
			const WyS1fHashAgg& e = g_wys1fTop[order[i]];
			if (e.count == 0)
				break;
			const int n = snprintf(topBuf + off, sizeof(topBuf) - off, "%s%llx:c%llu/s%u/f%u/l%llu/m%llu/a%llu/b%llu/d%llu/id%llu/spv%llu/smp%llu",
				i ? " " : "", (unsigned long long)e.psHash, (unsigned long long)e.count, e.lastSite, e.lastFmt,
				(unsigned long long)e.lin, (unsigned long long)e.mip, (unsigned long long)e.aniso, (unsigned long long)e.lod,
				(unsigned long long)e.directOk, (unsigned long long)e.identNearest, (unsigned long long)e.hasSpv, (unsigned long long)e.spvSample);
			if (n <= 0 || (size_t)n >= sizeof(topBuf) - off)
				break;
			off += (size_t)n;
		}
		cemuLog_log(LogType::Force, "[S1F] fr={} snaps={} psEmpty={} gapN={} gapAvg={:.2f} gapMin={} gapMax={} gapH(le1,2_4,5_16,17_64,gt64)={}/{}/{}/{}/{} top5={}",
			fr, g_wys1fSnaps, g_wys1fPsEmpty, g_wys1fGapN,
			g_wys1fGapN ? (double)g_wys1fGapSum / (double)g_wys1fGapN : 0.0,
			g_wys1fGapMin == 0xFFFFFFFFu ? 0 : g_wys1fGapMin, g_wys1fGapMax,
			g_wys1fGapHist[0], g_wys1fGapHist[1], g_wys1fGapHist[2], g_wys1fGapHist[3], g_wys1fGapHist[4], topBuf);
	}
}

static std::unordered_map<uint64, uint32> g_wys1gNext;
static uint64 g_wys1gAllocBytes = 0;
static uint64 g_wys1gExtraSlots = 0;
static uint64 g_wys1gUseCount = 0;
static uint64 g_wys1gFallbackCount = 0;
static uint64 g_wys1gLastLogFrame = ~0ull;
static const uint64 kWyS1gMemCapDefault = 64ull * 1024 * 1024;

// S1h diagnostic (opt-in debug.andwellu.s1h=1, requires r17ts=1 for output):
// pure dry-run/timing probe; never changes barrier stage masks or layouts.
uint64 g_wys1hSnaps = 0;
uint64 g_wys1hCandLayout = 0;

static uint32 WyS1hMode()
{
#ifdef __ANDROID__
	static uint32 s_mode = []() -> uint32 {
		char p[PROP_VALUE_MAX] = { 0 };
		uint32 v = 0;
		if (__system_property_get("debug.andwellu.s1h", p) > 0)
			v = (uint32)atoi(p);
		return (v == 1 || v == 2) ? v : 0;
	}();
	return s_mode;
#else
	return 0;
#endif
}

static bool WyS1hEnabled()
{
	return WyS1hMode() >= 1;
}

static bool WyS1hSplitPost()
{
	return WyS1hMode() == 2;
}

static std::unordered_map<uint64, uint32> g_wys1iLayoutSeen;

static void WyS1iLogLayouts(VkImageLayout tgtPre, VkImageLayout snapPre, VkImageLayout tgtPost, VkImageLayout snapPost)
{
	const uint64 key = ((uint64)tgtPre << 56) ^ ((uint64)snapPre << 48) ^ ((uint64)tgtPost << 40) ^ ((uint64)snapPost << 32);
	uint32& n = g_wys1iLayoutSeen[key];
	n++;
	if (n <= 3)
		cemuLog_log(LogType::Force, "[S1I] layouts tgtPre={} snapPre={} tgtPost={} snapPost={} n={}",
			(uint32)tgtPre, (uint32)snapPre, (uint32)tgtPost, (uint32)snapPost, n);
}

static bool WyS1hIsAttachmentLayout(VkImageLayout l)
{
	return l == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
		l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
		l == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL ||
		l == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
}

static uint64 WyS1gMemCap()
{
#ifdef __ANDROID__
	static uint64 s_cap = []() -> uint64 {
		char buf[16] = {};
		uint32 v = 0;
		if (__system_property_get("debug.andwellu.snapringmb", buf) > 0)
			v = (uint32)atoi(buf);
		if (v < 16) v = 64;
		if (v > 512) v = 512;
		return (uint64)v * 1024ull * 1024ull;
	}();
	return s_cap;
#else
	return kWyS1gMemCapDefault;
#endif
}

static uint32 WyS1gDepth()
{
#ifdef __ANDROID__
	static uint32 s_depth = []() -> uint32 {
		char buf[16] = {};
		uint32 v = 0;
		if (__system_property_get("debug.andwellu.snapring", buf) > 0)
			v = (uint32)atoi(buf);
		return (v == 2 || v == 4) ? v : 0;
	}();
	return s_depth;
#else
	return 0;
#endif
}

static void WyS1gLog(uint32 depth, bool force)
{
	const uint64 fr = LatteGPUState.frameCounter;
	if (!force && fr == g_wys1gLastLogFrame)
		return;
	if (!force && (fr % 300) != 0)
		return;
	g_wys1gLastLogFrame = fr;
	cemuLog_log(LogType::Force, "[S1G] snapring={} extraSlots={} bytes={} cap={} uses={} fallback={}",
		depth, g_wys1gExtraSlots, g_wys1gAllocBytes, WyS1gMemCap(), g_wys1gUseCount, g_wys1gFallbackCount);
}

static void WyS1eLogSnapImg(const VkImageCreateInfo& ii, const char* tag)
{
	const uint32 n = g_wys1eSnapImgLogs.fetch_add(1, std::memory_order_relaxed);
	if (n >= 4)
		return;
	cemuLog_log(LogType::Force, "[S1E] snapimg#{} {} fmt={} {}x{} layers={} mips={} usage=0x{:x} flags=0x{:x} inputAtt={} mutable={}",
		n, tag ? tag : "?", (int)ii.format, ii.extent.width, ii.extent.height, ii.arrayLayers, ii.mipLevels,
		(uint32)ii.usage, (uint32)ii.flags,
		(ii.usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) ? 1 : 0, (ii.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) ? 1 : 0);
}

static void WyS1ePassOpen(CachedFBOVk* fboVk, uint32 clearMask)
{
	auto& d = g_wys1eDiag;
	d.open = true;
	d.clearMask = clearMask;
	d.attachedMask = 0;
	d.snapSrcPhys = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		auto* v = fboVk ? fboVk->colorBuffer[i].texture : nullptr;
		if (!v)
		{
			d.openGen[i] = 0;
			continue;
		}
		d.attachedMask |= (1u << i);
		auto* b = static_cast<LatteTextureVk*>(v->baseTexture);
		d.openGen[i] = b ? b->m_wyColorWriteGen : 0;
	}
}

static void WyS1ePassEnd(CachedFBOVk* fboVk)
{
	auto& d = g_wys1eDiag;
	if (!d.open)
		return;
	d.open = false;
	const uint32 att = d.attachedMask;
	uint32 written = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		if (!(att & (1u << i)))
			continue;
		auto* v = fboVk ? fboVk->colorBuffer[i].texture : nullptr;
		auto* b = v ? static_cast<LatteTextureVk*>(v->baseTexture) : nullptr;
		const uint64 cur = b ? b->m_wyColorWriteGen : 0;
		if (cur != d.openGen[i])
			written |= (1u << i);
	}
	const uint32 loadClear = d.clearMask & 0xFFu;
	const uint32 dontCare = (d.clearMask >> 16) & 0xFFu;
	const uint32 init = (written | loadClear) & att;
	const uint32 unwrittenLoad = att & ~init & ~dontCare;
	const uint32 unwrittenDc = att & ~init & dontCare;
	const uint32 unwrittenAll = att & ~init;
	d.passes++;
	const uint32 ac = WyS1ePop8(att);
	const uint32 wc = WyS1ePop8(written);
	if (ac > 1)
	{
		d.mrtPasses++;
		d.mrtAttSum += ac;
		d.mrtWrittenSum += wc;
	}
	d.attSum += ac;
	d.writtenSum += wc;
	if (unwrittenAll)
		d.unwrittenPasses++;
	d.unwrittenAtt += WyS1ePop8(unwrittenAll);
	d.unwrittenLoad += WyS1ePop8(unwrittenLoad);
	d.unwrittenDc += WyS1ePop8(unwrittenDc);
	if (d.snapSrcPhys && unwrittenLoad && fboVk)
	{
		for (uint32 i = 0; i < 8; ++i)
		{
			if (!(unwrittenLoad & (1u << i)))
				continue;
			auto* v = fboVk->colorBuffer[i].texture;
			if (v && v->baseTexture && (uint64)v->baseTexture->physAddress == d.snapSrcPhys)
				d.unwrittenLoadSnapSrc++;
		}
	}
	if (WyS1cProbe::Enabled())
	{
		const uint64 fr = LatteGPUState.frameCounter;
		if (fr != d.lastLogFrame && (fr % 300) == 0)
		{
			d.lastLogFrame = fr;
			const double inv = 1.0 / (double)d.passes;
			const double invM = 1.0 / (double)std::max<uint64>(1, d.mrtPasses);
			cemuLog_log(LogType::Force, "[S1E] fr={} passes={} mrtPasses={} attAvg={:.2f} writtenAvg={:.2f} mrtAttAvg={:.2f} mrtWrittenAvg={:.2f} unwrittenPasses={} unwrittenAttAvg={:.4f} unwrittenLoadAvg={:.4f} unwrittenDcAvg={:.4f} unwrittenLoadIsSnapSrc={}",
				fr, d.passes, d.mrtPasses, (double)d.attSum * inv, (double)d.writtenSum * inv,
				(double)d.mrtAttSum * invM, (double)d.mrtWrittenSum * invM, d.unwrittenPasses,
				(double)d.unwrittenAtt * inv, (double)d.unwrittenLoad * inv, (double)d.unwrittenDc * inv, d.unwrittenLoadSnapSrc);
		}
	}
}

// AndWellU fix15i-diag: observation-only actual draw reference stamp (never touches lastAccessTick or eviction predicates)
std::atomic<uint32> g_wySubpassPpMergeTotal{ 0 };

static void WyDiagMarkDrawDS(VkDescriptorSetInfo* ds)
{
	if (!ds)
		return;
	const bool l_texDiag = LatteTexture_WyDiagEnabled();
	const bool l_rsStat = WyRsDiag::StatEnabled();
	if (!l_texDiag && !l_rsStat) [[likely]]
		return;
	for (LatteTextureView* v : ds->list_referencedViews)
	{
		if (v && v->baseTexture)
		{
			if (l_texDiag)
				LatteTexture_WyDiagOnDrawTexture(v->baseTexture);
			if (l_rsStat)
				WyRsDiag::NoteUse(v->baseTexture, WyRsDiag::ROLE_SAMPLE);
		}
	}
	if (!l_rsStat)
		return;
	// Generic mixed-scale sampling diagnostic (opt-in rsstat=1): a single descriptor set that
	// samples both a scaled and an unscaled texture of the same guest dimensions can indicate
	// an unscaled fullscreen helper target (e.g. R8 mask) paired with a scaled colour target.
	std::vector<LatteTexture*> scaledTex, unscaledTex;
	for (LatteTextureView* v : ds->list_referencedViews)
	{
		if (!v || !v->baseTexture)
			continue;
		LatteTexture* t = v->baseTexture;
		if (t->width < 64 || t->height < 64)
			continue;
		(t->overwriteInfo.hasResolutionOverwrite ? scaledTex : unscaledTex).push_back(t);
	}
	if (scaledTex.empty() || unscaledTex.empty())
		return;
	static std::mutex s_wyMixSamplMutex;
	static std::unordered_set<uint64_t> s_wyMixSamplSeen;
	for (LatteTexture* s : scaledTex)
	{
		for (LatteTexture* u : unscaledTex)
		{
			if (s->width != u->width || s->height != u->height)
				continue;
			const uint64_t key = ((uint64_t)(uintptr_t)s * 11400714819323198485ull) ^ (uint64_t)(uintptr_t)u;
			std::lock_guard<std::mutex> lock(s_wyMixSamplMutex);
			if (s_wyMixSamplSeen.size() >= 64 || !s_wyMixSamplSeen.insert(key).second)
				continue;
			sint32 sew = 0, seh = 0;
			s->GetEffectiveSize(sew, seh, 0);
			cemuLog_log(LogType::Force, "[RSMIXSAMPL] fr={} S={:08x}:f{:04x}:{}x{}>{}x{} U={:08x}:f{:04x}:{}x{}",
				LatteGPUState.frameCounter, s->physAddress, (uint32)s->format, s->width, s->height, sew, seh,
				u->physAddress, (uint32)u->format, u->width, u->height);
		}
	}
}

static std::atomic<uint32> s_currentDrawIndex{0};
static std::atomic<uint32> s_padContentDrawIndex{0};
static std::atomic<uint32> s_lastTVDrawIndex{0};
static std::atomic<bool> s_padProbeRequested{false};
static std::atomic<bool> s_padProbeValid{false};
static std::atomic<bool> s_padContentVisible{false};
static std::atomic<uint64> s_padProbeTimeMs{0};
// OE381k: true when the current first-draw uses a pixel self-feedback override descriptor set
static bool s_wyPixelOverrideThisDraw = false;
static std::atomic<uint32> s_padSurfacePhys{0xF4FF1800};

// OE387: per-pass draw counts by (VS baseHash, PS baseHash) for target f7a7e passes
struct WyPassComboDraw
{
	uint64 vsHash = 0;
	uint64 psHash = 0;
	uint32 draws = 0;
};
// OE371: 轻量逐 pass 诊断（debug.andwellu.pdrawlog=1 时抓取后续 ~160 个 pass 的 draw 数/顶点/着色器等）
struct WyPassDrawStat
{
	uint32 draws = 0;
	uint64 verts = 0;
	uint64 vsHash = 0;
	uint64 psHash = 0;
	uint64 pipeHash = 0; // OE386: first draw's pipeline stateHash
	bool multiVS = false;
	bool multiPS = false;
	bool multiPipe = false;
	uint32 prim = 0;
	uint32 firstCount = 0;
	uint32 lastCount = 0;
	uint64 scissorArea = 0;
	uint64 fullArea = 0;
	uint32 fullDraws = 0;
	// OE387: shader-pair draw histogram, active only for target f7a7e passes while passdetail=1
	WyPassComboDraw combos[kWyPassDetailComboMax];
	uint32 comboN = 0;
	bool comboOverflow = false;
};
static WyPassDrawStat s_wyPDS;
static bool s_wyPDSRecordAll = false; // OE386: record every draw while passdetail metadata is active
static uint32 s_wyF4f6SampleHits = 0; // G-2B Round 46: 1-shot f=6402 check whether f4f61800 is sampled
static bool s_wyF4f6SumPrinted = false;
static bool s_wyPDSComboActive = false; // OE387: target-pass shader-pair tracking active
static void* s_wyPDSFbo = nullptr;
static uint32 s_wyPDSExt = 0;
static uint32 s_wyPDSCF = 0;
static uint32 s_wyPDSDF = 0;
static uint32 s_wyPDSLeft = 0;
static uint32 s_wyPDSCheckTick = 0;
static uint32 s_wyPDSLogged = 0;

// OE383e: source->target switch diagnostic support (opt-in, default off).
static CachedFBOVk* s_wySwTargetFbo = nullptr;

static void WyBuildFboSwDesc(CachedFBOVk* fbo, WyFboSwDesc& d)
{
	memset(&d, 0, sizeof(d));
	if (!fbo)
		return;
	d.fboFull = (uint64)(uintptr_t)fbo;
	d.fbo = (uint32)((uintptr_t)fbo & 0xFFFFFFFFu);
	const VkExtent2D l_ext = fbo->GetExtend();
	d.ext = ((uint32)l_ext.width << 16) | ((uint32)l_ext.height & 0xFFFFu);
	VKRObjectRenderPass* l_rp = fbo->GetRenderPassObj();
	if (l_rp)
	{
		d.cf = (uint32)l_rp->GetColorFormat(0);
		d.df = (uint32)l_rp->GetDepthFormat();
	}
	uint32 l_n = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		LatteTextureView* l_view = fbo->colorBuffer[i].texture;
		if (!l_view)
			continue;
		d.colorMask |= (1u << i);
		if (l_n < 9 && l_view->baseTexture)
		{
			WyFboSwAttach& a = d.att[l_n++];
			a.baseTex = (uint64)(uintptr_t)l_view->baseTexture;
			a.imageObj = (uint64)(uintptr_t)((LatteTextureVk*)l_view->baseTexture)->GetImageObj();
			a.firstMip = (uint32)l_view->firstMip;
			a.numMip = (uint32)l_view->numMip;
			a.firstSlice = (uint32)l_view->firstSlice;
			a.numSlice = (uint32)l_view->numSlice;
			a.format = (uint32)l_view->format;
			a.slot = i;
		}
	}
	if (fbo->depthBuffer.texture && fbo->depthBuffer.texture->baseTexture)
	{
		LatteTextureView* l_view = fbo->depthBuffer.texture;
		if (l_n < 9)
		{
			WyFboSwAttach& a = d.att[l_n++];
			a.baseTex = (uint64)(uintptr_t)l_view->baseTexture;
			a.imageObj = (uint64)(uintptr_t)((LatteTextureVk*)l_view->baseTexture)->GetImageObj();
			a.firstMip = (uint32)l_view->firstMip;
			a.numMip = (uint32)l_view->numMip;
			a.firstSlice = (uint32)l_view->firstSlice;
			a.numSlice = (uint32)l_view->numSlice;
			a.format = (uint32)l_view->format;
			a.slot = 8;
		}
	}
	d.attachCount = l_n;
}

// OE383g: copy-break resource relationship helper (diagnostic only, default off).
static bool WyCopyAttrGetSubresRange(LatteTexture* tex, sint32 mip, sint32 slice, uint32& lo, uint32& hi)
{
	lo = 0;
	hi = 0;
	if (!tex || !tex->sliceMipInfo)
		return false;
	if (mip < 0 || mip >= tex->mipLevels || slice < 0)
		return false;
	const sint32 l_sliceCount = tex->Is3DTexture() ? std::max(1, tex->depth >> (mip >= 30 ? 30 : mip)) : tex->depth;
	if (slice >= l_sliceCount)
		return false;
	LatteTextureSliceMipInfo* l_e = tex->GetSliceMipArrayEntry(slice, mip);
	if (!l_e || l_e->addrEnd <= l_e->addrStart)
		return false;
	lo = l_e->addrStart;
	hi = l_e->addrEnd;
	return true;
}

static bool WyCopyAttrSameImage(LatteTexture* a, LatteTexture* b)
{
	if (a == b)
		return true;
	if (!a || !b)
		return false;
	LatteTextureVk* l_a = static_cast<LatteTextureVk*>(a);
	LatteTextureVk* l_b = static_cast<LatteTextureVk*>(b);
	if (l_a->wyD720TextureId != 0 && l_a->wyD720TextureId == l_b->wyD720TextureId)
		return true;
	VKRObjectTexture* l_ao = l_a->GetImageObj();
	VKRObjectTexture* l_bo = l_b->GetImageObj();
	return l_ao && l_bo && l_ao == l_bo;
}

static uint8 WyCopyAttrRelToFboSlice(const CachedFBOVk* fbo, LatteTexture* tex, sint32 mip, sint32 slice)
{
	if (!fbo || !tex)
		return WYCOPY_REL_UNKNOWN;
	uint32 l_copyLo = 0, l_copyHi = 0;
	const bool l_copyRangeOk = WyCopyAttrGetSubresRange(tex, mip, slice, l_copyLo, l_copyHi);
	uint8 l_flags = 0;
	bool l_anyAtt = false;
	bool l_rangeUnknown = !l_copyRangeOk;
	auto l_checkView = [&](LatteTextureView* v)
	{
		if (!v || !v->baseTexture)
			return;
		l_anyAtt = true;
		LatteTexture* l_bt = v->baseTexture;
		if (WyCopyAttrSameImage(l_bt, tex))
		{
			l_flags |= WYCOPY_REL_SAME_IMAGE;
			if (v->numMip > 0 && v->numSlice > 0 &&
				mip >= v->firstMip && mip < v->firstMip + v->numMip &&
				slice >= v->firstSlice && slice < v->firstSlice + v->numSlice)
				l_flags |= WYCOPY_REL_SAME_SUBRES;
		}
		if (!l_copyRangeOk)
		{
			l_rangeUnknown = true;
			return;
		}
		if (!l_bt)
			return;
		if (v->numMip <= 0 || v->numSlice <= 0 || v->firstMip < 0 || v->firstSlice < 0)
		{
			l_rangeUnknown = true;
			return;
		}
		for (sint32 m = v->firstMip; m < v->firstMip + v->numMip; ++m)
		{
			if (m < 0 || m >= l_bt->mipLevels)
			{
				l_rangeUnknown = true;
				continue;
			}
			const sint32 l_sliceCount = l_bt->Is3DTexture() ? std::max(1, l_bt->depth >> (m >= 30 ? 30 : m)) : l_bt->depth;
			for (sint32 s = v->firstSlice; s < v->firstSlice + v->numSlice; ++s)
			{
				if (s < 0 || s >= l_sliceCount)
				{
					l_rangeUnknown = true;
					continue;
				}
				uint32 l_attLo = 0, l_attHi = 0;
				if (!WyCopyAttrGetSubresRange(l_bt, m, s, l_attLo, l_attHi))
				{
					l_rangeUnknown = true;
					continue;
				}
				if (l_copyLo < l_attHi && l_attLo < l_copyHi)
					l_flags |= WYCOPY_REL_PHYS_OVERLAP;
			}
		}
	};
	for (uint32 i = 0; i < 8; ++i)
		l_checkView(fbo->colorBuffer[i].texture);
	if (fbo->depthBuffer.texture)
		l_checkView(fbo->depthBuffer.texture);
	if (!l_anyAtt)
		return WYCOPY_REL_UNKNOWN;
	// OE383i: an unresolved range/slice is still unknown even when another aspect already
	// proved a conflict (same subresource or physical overlap); never mask unknown.
	if (l_rangeUnknown)
		l_flags |= WYCOPY_REL_UNKNOWN;
	return l_flags;
}

// OE383h: evaluate every copied slice (not just first); any slice whose range/identity cannot be
// fully resolved is counted in outUnknownSlices and sets WYCOPY_REL_UNKNOWN.
static uint8 WyCopyAttrRelToFboSlices(const void* fboPtr, LatteTexture* tex, sint32 mip, sint32 firstSlice, sint32 sliceCount, uint32& outUnknownSlices)
{
	outUnknownSlices = 0;
	if (!fboPtr || !tex)
	{
		if (sliceCount > 0) outUnknownSlices = (uint32)sliceCount;
		return WYCOPY_REL_UNKNOWN;
	}
	if (sliceCount <= 0)
	{
		outUnknownSlices = 1;
		return WYCOPY_REL_UNKNOWN;
	}
	if (sliceCount > 1024)
	{
		outUnknownSlices = (uint32)sliceCount;
		return WYCOPY_REL_UNKNOWN;
	}
	const CachedFBOVk* l_fbo = static_cast<const CachedFBOVk*>(fboPtr);
	uint8 l_flags = 0;
	uint32 l_unknown = 0;
	for (sint32 i = 0; i < sliceCount; ++i)
	{
		const long long l_slice64 = (long long)firstSlice + i;
		uint8 l_sliceFlags = WYCOPY_REL_UNKNOWN;
		if (l_slice64 >= 0 && l_slice64 <= 0x7FFFFFFFLL)
			l_sliceFlags = WyCopyAttrRelToFboSlice(l_fbo, tex, mip, (sint32)l_slice64);
		l_flags |= l_sliceFlags;
		if (l_sliceFlags & WYCOPY_REL_UNKNOWN)
			l_unknown++;
	}
	outUnknownSlices = l_unknown;
	if (l_unknown > 0)
		l_flags |= WYCOPY_REL_UNKNOWN;
	return l_flags;
}

void WyFillCopyBreakImageAttr(uint8 entry, WyCopyBreakAttr& attr, const void* fbo, const void* srcTex,
	sint32 srcMip, sint32 srcSlice, sint32 srcX, sint32 srcY, const void* dstTex,
	sint32 dstMip, sint32 dstSlice, sint32 dstX, sint32 dstY, sint32 copyW, sint32 copyH, sint32 copyDepth)
{
	memset(&attr, 0, sizeof(attr));
	attr.entry = entry;
	attr.isImage = 1;
	const sint32 l_copyDepth = copyDepth > 0 ? copyDepth : 0;
	LatteTextureVk* l_src = srcTex ? const_cast<LatteTextureVk*>(static_cast<const LatteTextureVk*>(srcTex)) : nullptr;
	LatteTextureVk* l_dst = dstTex ? const_cast<LatteTextureVk*>(static_cast<const LatteTextureVk*>(dstTex)) : nullptr;
	attr.srcTexPtr = l_src;
	attr.dstTexPtr = l_dst;
	if (l_src)
	{
		attr.srcFmt = (uint32)l_src->format;
		attr.srcW = (uint32)l_src->width;
		attr.srcH = (uint32)l_src->height;
		attr.srcTexLayers = (uint32)l_src->depth;
		attr.srcIs3D = l_src->Is3DTexture() ? 1 : 0;
		attr.srcTexId = l_src->wyD720TextureId;
		attr.srcCopyDepth = (uint32)l_copyDepth;
		attr.srcMip = srcMip;
		attr.srcSlice = srcSlice;
		attr.srcX = srcX;
		attr.srcY = srcY;
		attr.srcCopyW = copyW;
		attr.srcCopyH = copyH;
		attr.srcRel = WyCopyAttrRelToFboSlices(fbo, l_src, srcMip, srcSlice, l_copyDepth, attr.srcUnkSlices);
	}
	else
	{
		attr.srcCopyDepth = (uint32)l_copyDepth;
		attr.srcUnkSlices = l_copyDepth > 0 ? (uint32)l_copyDepth : 1;
		attr.srcRel = WYCOPY_REL_UNKNOWN;
	}
	if (l_dst)
	{
		attr.dstFmt = (uint32)l_dst->format;
		attr.dstW = (uint32)l_dst->width;
		attr.dstH = (uint32)l_dst->height;
		attr.dstTexLayers = (uint32)l_dst->depth;
		attr.dstIs3D = l_dst->Is3DTexture() ? 1 : 0;
		attr.dstTexId = l_dst->wyD720TextureId;
		attr.dstCopyDepth = (uint32)l_copyDepth;
		attr.dstMip = dstMip;
		attr.dstSlice = dstSlice;
		attr.dstX = dstX;
		attr.dstY = dstY;
		attr.dstCopyW = copyW;
		attr.dstCopyH = copyH;
		attr.dstRel = WyCopyAttrRelToFboSlices(fbo, l_dst, dstMip, dstSlice, l_copyDepth, attr.dstUnkSlices);
	}
	else
	{
		attr.dstCopyDepth = (uint32)l_copyDepth;
		attr.dstUnkSlices = l_copyDepth > 0 ? (uint32)l_copyDepth : 1;
		attr.dstRel = WYCOPY_REL_UNKNOWN;
	}
}

// OE383e phase-1: capture one draw's depth/stencil state and actual texture sampling dependencies
// for the narrow f7a7e->f7a00 pass-association diagnostic. Only called while a watched pass is open.
static inline void WyFboSwTopoNoteDraw(CachedFBOVk* fbo, const VkDescriptorSetInfo* vertexDS,
	const VkDescriptorSetInfo* pixelDS, const VkDescriptorSetInfo* geometryDS,
	const LatteTexture* shadowTarget, bool shadowActive, bool mirrorPS)
{
	if (!fbo)
		return;
	WyFboSwDrawObs l_o{};
	const auto& l_dc = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
	l_o.depthTest = l_dc.get_Z_ENABLE() != 0;
	l_o.depthWrite = l_dc.get_Z_WRITE_ENABLE() != 0;
	l_o.stencil = (l_dc.get_STENCIL_ENABLE() != 0) || (l_dc.get_BACK_STENCIL_ENABLE() != 0);
	l_o.mirrorPS = mirrorPS;
	const LatteTexture* l_c0 = fbo->colorBuffer[0].texture ? fbo->colorBuffer[0].texture->baseTexture : nullptr;
	const LatteTexture* l_dep = fbo->depthBuffer.texture ? fbo->depthBuffer.texture->baseTexture : nullptr;
	uint64_t l_sdBase = 0, l_sdImg = 0;
	uint32_t l_sdFM = 0, l_sdNM = 0, l_sdFS = 0, l_sdNS = 0, l_sdFmt = 0;
	const bool l_hasSrcDepth = WyPerf_FboSwTopoGetSrcDepth(l_sdBase, l_sdImg, l_sdFM, l_sdNM, l_sdFS, l_sdNS, l_sdFmt);
	auto rangeOverlap = [](uint32 a, uint32 an, uint32 b, uint32 bn) -> bool
	{
		return an != 0 && bn != 0 && a < b + bn && b < a + an;
	};
	// Stage order matches monitor: 0=VS, 1=GS, 2=PS.
	const VkDescriptorSetInfo* l_stages[3] = { vertexDS, geometryDS, pixelDS };
	for (int s = 0; s < 3; ++s)
	{
		const VkDescriptorSetInfo* l_ds = l_stages[s];
		if (!l_ds)
			continue;
		if ((uint32)l_ds->statsNumSamplerTextures > (uint32)l_ds->wyTexBindings.size())
			l_o.sampleUnknown = true;
		for (const auto& tb : l_ds->wyTexBindings)
		{
			if (!tb.baseTexture)
			{
				l_o.sampleUnknown = true;
				continue;
			}
			const LatteTexture* l_bt = (const LatteTexture*)tb.baseTexture;
			if (l_c0 && l_bt == l_c0)
				l_o.sampledColor0 = true;
			if (l_dep && l_bt == l_dep)
				l_o.sampledTargetDepth = true;
			if (!l_hasSrcDepth)
				continue;
			const uint64_t l_base = (uint64_t)(uintptr_t)l_bt;
			const uint64_t l_img = (uint64_t)(uintptr_t)((LatteTextureVk*)tb.baseTexture)->GetImageObj();
			if (l_base == l_sdBase)
			{
				bool l_overlap = false;
				if (tb.view && tb.view->numMip > 0 && tb.view->numSlice > 0)
				{
					const uint32 vfm = (uint32)tb.view->firstMip, vnm = (uint32)tb.view->numMip;
					const uint32 vfs = (uint32)tb.view->firstSlice, vns = (uint32)tb.view->numSlice;
					l_overlap = rangeOverlap(l_sdFM, l_sdNM, vfm, vnm) && rangeOverlap(l_sdFS, l_sdNS, vfs, vns);
				}
				if (l_overlap)
				{
					if (s == 0) l_o.sampledSrcDepthVS = true;
					else if (s == 1) l_o.sampledSrcDepthGS = true;
					else l_o.sampledSrcDepthPS = true;
				}
				else
				{
					// Same base texture but missing/disjoint view metadata: conservative unknown.
					l_o.sampledSrcDepthAlias = true;
				}
			}
			else if (l_sdImg != 0 && l_img != 0 && l_img == l_sdImg)
			{
				// Different wrapper/texture object sharing the source depth image object.
				l_o.sampledSrcDepthAlias = true;
			}
		}
	}
	if (shadowActive)
	{
		if (!shadowTarget)
			l_o.sampleUnknown = true;
		else
		{
			const uint64_t l_st = (uint64_t)(uintptr_t)shadowTarget;
			const uint64_t l_si = (uint64_t)(uintptr_t)((const LatteTextureVk*)shadowTarget)->GetImageObj();
			if (l_hasSrcDepth && (l_st == l_sdBase || (l_sdImg != 0 && l_si != 0 && l_si == l_sdImg)))
				l_o.shadowSrcDepth = true;
			else
				l_o.shadowOther = true;
		}
	}
	WyPerf_FboSwTopoNoteDraw((uint64)(uintptr_t)fbo, l_o);
}

static uint64 PadProbeNowMs()
{
	return (uint64)std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

// S1c probe helpers (no-op unless debug.andwellu.s1cprobe=1)
static void WyS1cNoteDraw(CachedFBOVk* fbo, const VkRect2D& sc)
{
	if (!WyS1cProbe::Enabled() || !fbo)
		return;
	const uint32 l_tm = LatteGPUState.contextNew.CB_TARGET_MASK.get_MASK() & LatteGPUState.contextRegister[mmCB_SHADER_MASK];
	if (l_tm == 0)
		return;
	for (int i = 0; i < 8; ++i)
	{
		if (((l_tm >> (i * 4)) & 0xFu) == 0 || !fbo->colorBuffer[i].texture || !fbo->colorBuffer[i].texture->baseTexture)
			continue;
		auto* l_tex = static_cast<LatteTextureVk*>(fbo->colorBuffer[i].texture->baseTexture);
		if (!l_tex || l_tex->isDepth)
			continue;
		const int32_t l_w = std::max<int32_t>(1, l_tex->width);
		const int32_t l_h = std::max<int32_t>(1, l_tex->height);
		const int32_t x0 = std::max<int32_t>(0, sc.offset.x);
		const int32_t y0 = std::max<int32_t>(0, sc.offset.y);
		const int32_t x1 = std::min<int32_t>(l_w, sc.offset.x + (int32_t)sc.extent.width);
		const int32_t y1 = std::min<int32_t>(l_h, sc.offset.y + (int32_t)sc.extent.height);
		if (x1 > x0 && y1 > y0)
			WyS1cProbe::OnDrawWrite((const void*)l_tex, (uint32_t)l_w, (uint32_t)l_h, x0, y0, x1, y1);
	}
}

// S1d census heuristic: does this pixel shader sample with a coordinate that is
// directly FragCoord(+/-const) with no scaling (conservative upper bound for
// same-pixel tile-read candidates; explicit-LOD shaders are excluded).
static bool WyS1cFragCoordDirectSample(const std::vector<uint32_t>& spv)
{
	if (spv.size() < 5)
		return false;
	const uint32_t* w = spv.data();
	const size_t n = spv.size();
	if (w[0] != 0x07230203u)
		return false;
	std::vector<uint32_t> fcVars, consts, loaded;
	bool hasExplicitLod = false;
	size_t i = 5;
	while (i < n)
	{
		const uint32_t wc = w[i] >> 16;
		const uint32_t op = w[i] & 0xFFFFu;
		if (wc == 0 || i + wc > n) break;
		const uint32_t* o = w + i;
		if (op == 71 && wc >= 3 && o[2] == 11 && wc >= 4 && o[3] == 15) // OpDecorate BuiltIn FragCoord
			fcVars.push_back(o[1]);
		else if (op == 88 || op == 90 || op == 92 || op == 94) // explicit LOD sample variants
			hasExplicitLod = true;
		i += wc;
	}
	if (fcVars.empty() || hasExplicitLod)
		return false;
	i = 5;
	while (i < n)
	{
		const uint32_t wc = w[i] >> 16;
		const uint32_t op = w[i] & 0xFFFFu;
		if (wc == 0 || i + wc > n) break;
		const uint32_t* o = w + i;
		if (op == 61 && wc >= 4) // OpLoad type result ptr
		{
			for (uint32_t v : fcVars) if (v == o[3]) { loaded.push_back(o[2]); break; }
		}
		else if (op == 81 && wc >= 4) // OpCompositeExtract
		{
			for (uint32_t v : loaded) if (v == o[3]) { loaded.push_back(o[2]); break; }
		}
		else if (op == 79 && wc >= 5) // OpVectorShuffle
		{
			bool d = false;
			for (uint32_t v : loaded) if (v == o[3] || v == o[4]) { d = true; break; }
			if (d) loaded.push_back(o[2]);
		}
		else if (op == 80 && wc >= 5) // OpCompositeConstruct
		{
			bool d = false;
			for (uint32_t j = 3; j < wc && !d; ++j)
				for (uint32_t v : loaded) if (o[j] == v) { d = true; break; }
			if (d) loaded.push_back(o[2]);
		}
		else if (op == 83 && wc >= 4) // OpCopyObject
		{
			for (uint32_t v : loaded) if (v == o[3]) { loaded.push_back(o[2]); break; }
		}
		else if (op == 43 && wc >= 4) consts.push_back(o[2]); // OpConstant
		else if (op == 44 && wc >= 4) consts.push_back(o[2]); // OpConstantComposite
		else if ((op == 129 || op == 131) && wc >= 5) // OpFAdd / OpFSub with constant
		{
			bool d1 = false, d2 = false, c1 = false, c2 = false;
			for (uint32_t v : loaded) { if (v == o[3]) d1 = true; if (v == o[4]) d2 = true; }
			for (uint32_t v : consts) { if (v == o[3]) c1 = true; if (v == o[4]) c2 = true; }
			if ((d1 && c2) || (d2 && c1)) loaded.push_back(o[2]);
		}
		else if (op == 87 && wc >= 5) // OpImageSampleImplicitLod: [3]=image [4]=coord
		{
			for (uint32_t v : loaded) if (v == o[4]) return true;
		}
		else if (op == 89 && wc >= 6) // OpImageSampleDrefImplicitLod: [3]=image [4]=dref [5]=coord
		{
			for (uint32_t v : loaded) if (v == o[5]) return true;
		}
		i += wc;
	}
	return false;
}

static int WyS1cClassifySample(const VkDescriptorSetInfo* pixelDS, const PipelineInfo* pi, const LatteTextureVk* targetTex, std::string& reasonOut, bool* fcUvOut = nullptr)
{
	// 0=ok(simple direct), 1=side_eff, 2=other uv, 3=empty spv, 4=no binding/pipeline
	reasonOut = "no_bind";
	if (fcUvOut) *fcUvOut = false;
	if (!pixelDS)
		return 4;
	uint32 l_bind = 0xFFFFFFFFu;
	for (const auto& tb : pixelDS->wyTexBindings)
		if (tb.baseTexture == targetTex) { l_bind = tb.binding; break; }
	if (l_bind == 0xFFFFFFFFu)
		return 4;
	if (!pi || !pi->pixelShaderVk)
	{
		reasonOut = "no_pipe";
		return 4;
	}
	const uint64 l_psHash = pi->pixelShader ? pi->pixelShader->baseHash : 0ULL;
	const uint64 l_key = l_psHash ^ ((uint64)l_bind * 0x9e3779b97f4a7c15ULL);
	struct CacheVal { int cls; std::string reason; bool fcUv; };
	static std::unordered_map<uint64, CacheVal> s_cache;
	auto it = s_cache.find(l_key);
	if (it != s_cache.end())
	{
		reasonOut = it->second.reason;
		if (fcUvOut) *fcUvOut = it->second.fcUv;
		return it->second.cls;
	}
	const auto& spv = pi->pixelShaderVk->GetWySubpassSpv();
	int cls = 3;
	std::string reason = "empty_spv";
	bool l_fcUv = false;
	if (spv.empty())
	{
		cls = 3; reason = "empty_spv";
	}
	else
	{
		l_fcUv = WyS1cFragCoordDirectSample(spv);
		uint32 l_uvLoc = 0;
		const char* rr = nullptr;
		if (WySubpassPp::AnalyzeFragSimpleSample(spv, l_bind, l_uvLoc, &rr))
		{
			cls = 0; reason = "ok";
		}
		else if (rr && strcmp(rr, "side_eff") == 0)
		{
			cls = 1; reason = "side_eff";
		}
		else
		{
			cls = 2; reason = rr ? rr : "other";
		}
	}
	s_cache[l_key] = { cls, reason, l_fcUv };
	reasonOut = reason;
	if (fcUvOut) *fcUvOut = l_fcUv;
	return cls;
}

static void WyS1cNoteSnapshot(const VkDescriptorSetInfo* pixelDS, const LatteTextureVk* targetTex, uint32 site, uint64 bytes, uint32 mrtCount)
{
	if (!WyS1cProbe::Enabled() || !targetTex)
		return;
	uint32 l_bindCount = 0, l_anyLin = 0, l_anyAniso = 0, l_anyLod = 0, l_anyMip = 0, l_otherPp = 0;
	for (const auto& tb : pixelDS->wyTexBindings)
	{
		if (!tb.baseTexture)
			continue;
		if (tb.baseTexture == targetTex)
		{
			l_bindCount++;
			l_anyLin |= tb.wyFilterLinear;
			l_anyAniso |= tb.wyAniso;
			l_anyLod |= tb.wyLodBiasNz;
			if (tb.wyViewMips > 1)
				l_anyMip = 1;
		}
		else if (tb.baseTexture->WyIsPpAltActive())
			l_otherPp++;
	}
	std::string l_reason;
	bool l_fcUv = false;
	const int l_cls = WyS1cClassifySample(pixelDS, pixelDS ? pixelDS->pipeline_info : nullptr, targetTex, l_reason, &l_fcUv);
	const uint32 l_w = (uint32)std::max<int32_t>(1, targetTex->width);
	const uint32 l_h = (uint32)std::max<int32_t>(1, targetTex->height);
	const uint32 l_mips = (uint32)std::max<int32_t>(1, targetTex->mipLevels);
	const uint32 l_layers = (uint32)std::max<int32_t>(1, targetTex->depth);
	const uint32 l_fmt = (uint32)targetTex->GetFormat();
	const uint32 l_isDepth = targetTex->isDepth ? 1u : 0u;
	const uint32 l_isArray = (targetTex->dim == Latte::E_DIM::DIM_2D_ARRAY && l_layers > 1) ? 1u : 0u;
	const uint32 l_inBreak = (AndWellUSelfFeedback::s_r17BreakTsSlot >= 0) ? 1u : 0u;
	const uint32 l_fcUvOk = (l_fcUv && l_anyMip == 0) ? 1u : 0u;
	WyS1cProbe::OnSnapshot(site, (const void*)targetTex, l_w, l_h, l_mips, l_layers, bytes,
		targetTex->WyIsPpAltActive() ? 1u : 0u, l_otherPp, l_bindCount, l_anyLin, l_anyAniso, l_anyLod, l_anyMip, l_cls, l_reason.c_str(),
		l_fmt, mrtCount, l_isDepth, l_isArray, l_inBreak, l_fcUvOk);
	WyS1fNoteSnapshot(pixelDS, targetTex, site, l_anyLin, l_anyMip, l_anyAniso, l_anyLod, l_cls, l_fmt);
}

// OE371: 记录一次成功提交的 draw 到当前 pass 统计
static inline void WyPD_RecordDraw(uint32 count, uint32 hostIndexCount, uint32 prim, uint64 vsHash, uint64 psHash, uint64 pipeHash, const VkRect2D& sc)
{
	if (s_wyPDSLeft == 0 && !s_wyPDSRecordAll) // OE372/OE386: 未开启 pdrawlog/passdetail 或采集结束时零开销
		return;
	WyPassDrawStat& s = s_wyPDS;
	if (s.draws == 0)
	{
		s.vsHash = vsHash;
		s.psHash = psHash;
		s.pipeHash = pipeHash;
		s.prim = prim;
		s.firstCount = (hostIndexCount != 0) ? hostIndexCount : count;
	}
	else
	{
		if (vsHash != s.vsHash) s.multiVS = true;
		if (psHash != s.psHash) s.multiPS = true;
		if (pipeHash != s.pipeHash) s.multiPipe = true;
	}
	s.lastCount = (hostIndexCount != 0) ? hostIndexCount : count;
	s.draws++;
	s.verts += (hostIndexCount != 0) ? hostIndexCount : count;
	const uint64 area = (uint64)sc.extent.width * (uint64)sc.extent.height;
	s.scissorArea += area;
	if (s.fullArea != 0 && area >= s.fullArea)
		s.fullDraws++;
	// OE387: count draws per (VS,PS) pair for target f7a7e passes; overflow is retained explicitly
	if (s_wyPDSComboActive && !s.comboOverflow)
	{
		bool l_found = false;
		for (uint32 i = 0; i < s.comboN; ++i)
		{
			if (s.combos[i].vsHash == vsHash && s.combos[i].psHash == psHash)
			{
				s.combos[i].draws++;
				l_found = true;
				break;
			}
		}
		if (!l_found)
		{
			if (s.comboN < kWyPassDetailComboMax)
			{
				auto& l_c = s.combos[s.comboN++];
				l_c.vsHash = vsHash;
				l_c.psHash = psHash;
				l_c.draws = 1;
			}
			else
			{
				s.comboOverflow = true;
			}
		}
	}
}

// The DRC draw-count heuristic is not enough: many games clear or cover the
// GamePad with a fullscreen black quad every frame. Only a pixel-level probe of
// the real DRC surface can tell a black Pad from actual UI content.
bool LatteRenderTarget_isPadContentActive()
{
	if (!s_padProbeValid.load())
		return false;
	if (!s_padContentVisible.load())
		return false;
	uint64 now = PadProbeNowMs();
	uint64 last = s_padProbeTimeMs.load();
	return last != 0 && now >= last && (now - last) < 3000;
}

bool WyDrcSkip_ReadPropEnabled()
{
#if defined(__ANDROID__)
	// DRC skip drops writes whose contents cannot be reconstructed if a later read/present
	// observes the surface. It is therefore opt-in only; the default is correctness-first.
	char p[PROP_VALUE_MAX] = { 0 };
	return __system_property_get("debug.andwellu.drcskip", p) > 0 && p[0] == '1';
#else
	return false;
#endif
}

void LatteRenderTarget_requestPadContentProbe()
{
	static std::atomic<uint32> s_requestLogCount{0};
	if (s_requestLogCount.fetch_add(1) < 5)
		cemuLog_log(LogType::Force, "PadProbe: request");
	WyDrcSkip_SetPadProbePending(true);
	s_padProbeRequested.store(true);
}

void LatteRenderTarget_setPadSurfacePhys(uint32 physAddress)
{
	s_padSurfacePhys.store(physAddress);
}

uint32 LatteRenderTarget_getPadSurfacePhys()
{
	return s_padSurfacePhys.load();
}

void LatteRenderTarget_probePadContentFromDRCSurface()
{
	static std::atomic<uint32> s_probeEntryLogCount{0};
	if (s_probeEntryLogCount.fetch_add(1) < 5)
		cemuLog_log(LogType::Force, "PadProbe: swap entry requested={}", s_padProbeRequested.load() ? "yes" : "no");
	if (!s_padProbeRequested.exchange(false))
	{
		WyDrcSkip_SetPadProbePending(false);
		return;
	}
	WyDrcSkip_SetPadProbePending(true);
	struct WyProbeClearGuard { ~WyProbeClearGuard() { WyDrcSkip_SetPadProbePending(false); } } l_wyProbeGuard;
	uint32 padPhys = s_padSurfacePhys.load();
	if (padPhys == 0)
	{
		s_padContentVisible.store(false);
		s_padProbeValid.store(true);
		s_padProbeTimeMs.store(PadProbeNowMs());
		return;
	}
	std::vector<LatteTexture*> textures;
	LatteTC_LookupTexturesByPhysAddr(padPhys, textures);
	LatteTextureView* drcView = nullptr;
	for (auto* tex : textures)
	{
		if (tex->baseView && (uint32)tex->format == 0x1A && tex->width >= 640 && tex->height >= 360)
		{
			drcView = tex->baseView;
			break;
		}
	}
	static std::atomic<uint32> s_probeLogCount{0};
	if (s_probeLogCount.fetch_add(1) < 5)
		cemuLog_log(LogType::Force, "PadProbe: enter phys={:08x} textures={} view={}", padPhys, textures.size(), drcView ? "yes" : "no");
	if (!drcView)
	{
		s_padContentVisible.store(false);
		s_padProbeValid.store(true);
		s_padProbeTimeMs.store(PadProbeNowMs());
		return;
	}
	s_padContentDrawIndex.store(s_currentDrawIndex.load());
	uint32 width = drcView->baseTexture->width;
	uint32 height = drcView->baseTexture->height;
	static std::atomic<uint32> s_probeResultLogCount{0};
	bool logThisResult = s_probeResultLogCount.fetch_add(1) < 5;
	if (logThisResult)
		cemuLog_log(LogType::Force, "PadProbe: view phys={:08x} {}x{} fmt={:04x} bits={} overwrite={}", padPhys, width, height, (uint32)drcView->baseTexture->format, Latte::GetFormatBits(drcView->baseTexture->format), drcView->baseTexture->overwriteInfo.hasResolutionOverwrite ? "yes" : "no");
	if (Latte::GetFormatBits(drcView->baseTexture->format) != 32)
	{
		s_padContentVisible.store(false);
		s_padProbeValid.store(true);
		s_padProbeTimeMs.store(PadProbeNowMs());
		return;
	}
	static std::vector<uint8> pixels;
	pixels.resize((size_t)width * height * 4);
	bool readbackOk = LatteTextureReadback_ReadbackToLinearBlocking(drcView, pixels.data(), width, height, width);
	bool hasVisiblePixel = false;
	if (readbackOk)
	{
		uint32 nonBlackCount = 0;
		for (size_t i = 0; i + 3 < pixels.size(); i += 4)
		{
			// DRC surfaces are commonly cleared to opaque black. Ignore alpha and
			// require a few non-black pixels so isolated compression noise does not
			// make an otherwise black Pad window appear.
			if (pixels[i] > 12 || pixels[i + 1] > 12 || pixels[i + 2] > 12)
			{
				if (++nonBlackCount >= 8)
				{
					hasVisiblePixel = true;
					break;
				}
			}
		}
	}
	if (logThisResult || s_padContentVisible.load() != hasVisiblePixel || !s_padProbeValid.load())
		cemuLog_log(LogType::Force, "PadProbe: phys={:08x} {}x{} readback={} visible={}", padPhys, width, height, readbackOk ? "ok" : "failed", hasVisiblePixel ? "yes" : "no");
	s_padContentVisible.store(hasVisiblePixel);
	s_padProbeValid.store(true);
	s_padProbeTimeMs.store(PadProbeNowMs());
}

bool LatteRenderTarget_isLastTVContentActive()
{
	uint32 current = s_currentDrawIndex.load();
	uint32 last = s_lastTVDrawIndex.load();
	return last != 0 && current >= last && (current - last) < 180;
}

// includes only states that may change during minimal drawcalls
uint64 VulkanRenderer::draw_calculateMinimalGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteContextRegister& lcr)
{
	uint64 stateHash = 0;

	// fetch shader
	for (auto& group : fetchShader->bufferGroups)
	{
		uint32 bufferStride = group.getCurrentBufferStride(lcr.GetRawView());
		stateHash = std::rotl<uint64>(stateHash, 7);
		stateHash += bufferStride * 3;
	}

	stateHash += fetchShader->getVkPipelineHashFragment();
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += lcr.GetRawView()[mmVGT_PRIMITIVE_TYPE];
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += lcr.GetRawView()[mmVGT_STRMOUT_EN];
	stateHash = std::rotl<uint64>(stateHash, 7);

	if(lcr.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL())
		stateHash += 0x333333;

	return stateHash;
}

uint64 VulkanRenderer::draw_calculateGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteDecompilerShader* vertexShader, const LatteDecompilerShader* geometryShader, const LatteDecompilerShader* pixelShader, const VKRObjectRenderPass* renderPassObj, const LatteContextRegister& lcr)
{
	// note: vertexShader references a fetchShader (vertexShader->fetchShader) but it's not necessarily the one that is currently active
	// this is because we try to separate dynamic state (mainly attribute offsets) from the actual attribute data layout and mapping (types and slots)
	// on Vulkan this causes issues because we bake the attribute offsets, which may not match vertexShader->compatibleFetchShader, into the pipeline
	// To avoid issues always use the active fetch shader. Not the one associated with the vertexShader object
	// note 2:
	// there is a secondary issue where we dont store all fetch shaders into the pipeline cache (only a single fetch shader is tied to each stored vertex shader)
	// but we can probably trust drivers to not require pipeline recompilation if only the offsets differ
	// An alternative would be to use VK_EXT_vertex_input_dynamic_state but it comes with minor overhead
	// Regardless, the extension is not well supported as of writing this (July 2021, only 10% of GPUs support it on Windows. Nvidia only)

	cemu_assert_debug(vertexShader->compatibleFetchShader->key == fetchShader->key); // fetch shaders must be layout compatible, but may have different offsets

	uint64 stateHash;
	stateHash = draw_calculateMinimalGraphicsPipelineHash(fetchShader, lcr);
	stateHash = (stateHash >> 8) + (stateHash * 0x370531ull) % 0x7F980D3BF9B4639Dull;

	uint32* ctxRegister = lcr.GetRawView();

	if (vertexShader)
		stateHash += vertexShader->baseHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	if (geometryShader)
		stateHash += geometryShader->baseHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	if (pixelShader)
		stateHash += pixelShader->baseHash + pixelShader->auxHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	uint32 polygonCtrl = lcr.PA_SU_SC_MODE_CNTL.getRawValue();
	stateHash += polygonCtrl;
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += ctxRegister[Latte::REGADDR::PA_CL_CLIP_CNTL];
	stateHash = std::rotl<uint64>(stateHash, 7);

	const auto colorControlReg = ctxRegister[Latte::REGADDR::CB_COLOR_CONTROL];
	stateHash += colorControlReg;

	stateHash += ctxRegister[Latte::REGADDR::CB_TARGET_MASK];

	const uint32 blendEnableMask = (colorControlReg >> 8) & 0xFF;
	if (blendEnableMask)
	{
		for (auto i = 0; i < 8; ++i)
		{
			if (((blendEnableMask & (1 << i))) == 0)
				continue;
			stateHash = std::rotl<uint64>(stateHash, 7);
			stateHash += ctxRegister[Latte::REGADDR::CB_BLEND0_CONTROL + i];
		}
	}

	stateHash += renderPassObj->m_hashForPipeline;

	uint32 depthControl = ctxRegister[Latte::REGADDR::DB_DEPTH_CONTROL];
	bool stencilTestEnable = depthControl & 1;
	if (stencilTestEnable)
	{
		stateHash += ctxRegister[mmDB_STENCILREFMASK];
		stateHash = std::rotl<uint64>(stateHash, 17);
		if(depthControl & (1<<7)) // back stencil enable
		{
			stateHash += ctxRegister[mmDB_STENCILREFMASK_BF];
			stateHash = std::rotl<uint64>(stateHash, 13);
		}
	}
	else
	{
		// zero out stencil related bits (8-31)
		depthControl &= 0xFF;
	}

	stateHash = std::rotl<uint64>(stateHash, 17);
	stateHash += depthControl;

	// step rate divisor is part of the pipeline
	uint32 stepRate0 = lcr.GetRawView()[Latte::REGADDR::VGT_INSTANCE_STEP_RATE_0];
	uint32 stepRate1 = lcr.GetRawView()[Latte::REGADDR::VGT_INSTANCE_STEP_RATE_1];
	if ( (fetchShader->stepRateRegMask&1) && stepRate0 != 1)
		stateHash += (0xcac61ffb * stepRate0);
	if ( (fetchShader->stepRateRegMask&2) && stepRate1 != 1)
		stateHash += (0x9c181711 * stepRate1);

	// polygon offset
	if (polygonCtrl & (1 << 11))
	{
		// front offset enabled
		stateHash += 0x1111;
	}

	return stateHash;
}

void VulkanRenderer::draw_debugPipelineHashState()
{
	cemu_assert_debug(false);
}

PipelineInfo* VulkanRenderer::draw_getCachedPipeline()
{
	// todo - optimize m_pipeline_info_cache away and store directly in vk vertex shader
	const auto fetchShader = LatteSHRC_GetActiveFetchShader();
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();
	auto cachedFboVk = (CachedFBOVk*)m_state.activeFBO;

	const uint64 vsHash = vertexShader->baseHash;
	const uint64 stateHash = draw_calculateGraphicsPipelineHash(fetchShader, vertexShader, geometryShader, pixelShader, cachedFboVk->GetRenderPassObj(), LatteGPUState.contextNew);

	const bool l_cpuFast = WyG2BCpuFastEnabled();
	const uint32 l_slot = (uint32)((stateHash ^ (vsHash >> 16)) & (kWyPipelineL1Size - 1));
	if (l_cpuFast)
	{
		auto& l_e = m_wyPipelineL1[l_slot];
		if (l_e.info && l_e.vsHash == vsHash && l_e.stateHash == stateHash)
			return l_e.info;
	}

	const auto it = m_pipeline_info_cache.find(vsHash);
	if (it == m_pipeline_info_cache.cend())
		return nullptr;

	const auto innerit = it->second.find(stateHash);
	if (innerit == it->second.cend())
		return nullptr;

	if (l_cpuFast)
	{
		auto& l_e = m_wyPipelineL1[l_slot];
		l_e.vsHash = vsHash;
		l_e.stateHash = stateHash;
		l_e.info = innerit->second;
	}
	return innerit->second;
}

void VulkanRenderer::unregisterGraphicsPipeline(PipelineInfo* pipelineInfo)
{
	for (uint32 i = 0; i < kWyPipelineL1Size; ++i)
	{
		if (m_wyPipelineL1[i].info == pipelineInfo)
			m_wyPipelineL1[i].info = nullptr;
	}
	bool removedFromCache = false;
	for (auto& topMapItr : m_pipeline_info_cache)
	{
		auto& subMap = topMapItr.second;
		for (auto it = subMap.cbegin(); it != subMap.cend();)
		{
			if (it->second == pipelineInfo)
			{
				subMap.erase(it);
				removedFromCache = true;
				break;
			}
			++it;
		}
		if (removedFromCache)
			break;
	}
}

// make a guess if a pipeline is not essential
// non-essential means that skipping these drawcalls shouldn't lead to permanently corrupted graphics
bool VulkanRenderer::IsAsyncPipelineAllowed(uint32 numIndices)
{
	// frame debuggers dont handle async well (as of 2020)
	if (IsTracingToolEnabled())
		return false;
	CachedFBOVk* currentFBO = m_state.activeFBO;

	if (LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0)
	{
#ifdef __ANDROID__
		static const bool logStreamout = [] {
			char p[PROP_VALUE_MAX] = {};
			return __system_property_get("debug.andwellu.compprof", p) > 0 && p[0] == '1';
		}();
		static uint32 logCount = 0;
		if (logStreamout && logCount++ < 16)
			cemuLog_log(LogType::Force, "[COMPPROF] streamout pipeline requires synchronous compilation fr={} count={} depth={}",
				LatteGPUState.frameCounter, numIndices, currentFBO->hasDepthBuffer() ? 1 : 0);
#endif
		return false;
	}

	if (CafeSystem::GetForegroundTitleCompatibility() == CafeSystem::TitleCompatibility::TekkenTagTournament2)
	{
		// stricter rules for Tekken Tag Tournament 2 which uses on-GPU texture compression
		if (numIndices <= 6 && currentFBO->hasDepthBuffer() && !LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_Z_ENABLE())
			return false;
	}

	auto fboExtend = currentFBO->GetExtend();

	if (fboExtend.width == 1600 && fboExtend.height == 1600)
		return false; // Splatoon ink mechanics use 1600x1600 R8 and R8G8 framebuffers, this resolution is rare enough that we can just blacklist it globally

	if (currentFBO->hasDepthBuffer())
		return true; // aggressive filter but seems to work well so far

	// small index count (3,4,5,6) is often associated with full-viewport quads (which are considered essential due to often being used to generate persistent textures)
	if (numIndices <= 6)
	{

		return false;
	}

	return true;
}

// create graphics pipeline for current state
PipelineInfo* VulkanRenderer::draw_createGraphicsPipeline(uint32 indexCount)
{
	const auto fetchShader = LatteSHRC_GetActiveFetchShader();
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();
	auto cachedFboVk = (CachedFBOVk*)m_state.activeFBO;

	uint64 minimalStateHash = draw_calculateMinimalGraphicsPipelineHash(fetchShader, LatteGPUState.contextNew);
	uint64 pipelineHash = draw_calculateGraphicsPipelineHash(fetchShader, vertexShader, geometryShader, pixelShader, cachedFboVk->GetRenderPassObj(), LatteGPUState.contextNew);

	// create PipelineInfo
	auto vkFBO = (CachedFBOVk*)(VulkanRenderer::GetInstance()->m_state.activeFBO);
	PipelineInfo* pipelineInfo = new PipelineInfo(minimalStateHash, pipelineHash, fetchShader, vertexShader, pixelShader, geometryShader);

	// register pipeline
	uint64 vsBaseHash = vertexShader->baseHash;
	auto it = m_pipeline_info_cache.emplace(vsBaseHash, robin_hood::unordered_flat_map<uint64, PipelineInfo*>());
	auto& cache_map = it.first->second;
	cache_map.emplace(pipelineHash, pipelineInfo);

	// init pipeline compiler
	PipelineCompiler* pipelineCompiler = new PipelineCompiler();

	bool requiresRobustBufferAccess = PipelineCompiler::CalcRobustBufferAccessRequirement(vertexShader, pixelShader, geometryShader);
	pipelineCompiler->InitFromCurrentGPUState(pipelineInfo, LatteGPUState.contextNew, vkFBO->GetRenderPassObj(), requiresRobustBufferAccess);
	// OE340: TrackAsCached is no longer called unconditionally here. Writing the pipeline
	// state to the stable cache before Compile() poisons the cache with states the driver
	// rejects (VK_ERROR_UNKNOWN): every warm start replays the doomed precompile. Track
	// only after a successful render-thread compilation instead.

	// use heuristics based on parameter patterns to determine if the current drawcall is essential (non-skipable)
	bool allowAsyncCompile = false;
	if (GetConfig().async_compile)
		allowAsyncCompile = IsAsyncPipelineAllowed(indexCount);
#ifdef __ANDROID__
	static const bool disableAsyncForDiagnosis = [] {
		char p[PROP_VALUE_MAX] = {};
		return __system_property_get("debug.andwellu.diagsynccompile", p) > 0 && p[0] == '1';
	}();
	if (disableAsyncForDiagnosis)
		allowAsyncCompile = false;
#endif

	if (allowAsyncCompile)
	{
		// even when async is allowed, attempt synchronous creation first (which will immediately fail if the pipeline is not cached)
		if (pipelineCompiler->Compile(false, true, true) == false)
		{
			// shaders or pipeline not cached -> asynchronous compilation
			// (worker-thread compilations are not tracked into the stable cache because
			// TrackAsCached depends on live render-thread GPU state which the worker lacks.
			// Known trade-off (R5 review): once compiled via the async queue the pipeline
			// is cached in m_vkrObjPipeline, so the render thread never re-enters this
			// on-demand path for it and it stays absent from vkpipeline.bin - such
			// pipelines recompile on every cold start. Recovery plan: snapshot the GPU
			// state on the render thread, queue it with the compiler, and let the worker
			// TrackAsCached from the snapshot after a successful Compile.)
			PipelineCompiler::CompileThreadPool_QueueCompilation(pipelineCompiler);
		}
		else
		{
			if (pipelineCompiler->m_compileSucceeded)
				pipelineCompiler->TrackAsCached(vsBaseHash, pipelineHash); // OE340: only cache successful pipelines
			delete pipelineCompiler;
		}
	}
	else
	{
		// synchronous compilation
		pipelineCompiler->Compile(true, true, true);
		if (pipelineCompiler->m_compileSucceeded)
			pipelineCompiler->TrackAsCached(vsBaseHash, pipelineHash); // OE340: only cache successful pipelines
		delete pipelineCompiler;
	}

	return pipelineInfo;
}

PipelineInfo* VulkanRenderer::draw_getOrCreateGraphicsPipeline(uint32 indexCount)
{
	auto cache_object = draw_getCachedPipeline();
	if (cache_object != nullptr)
	{

#ifdef CEMU_DEBUG_ASSERT
		cemu_assert_debug(cache_object->vertexShader == LatteSHRC_GetActiveVertexShader());
		cemu_assert_debug(cache_object->geometryShader == LatteSHRC_GetActiveGeometryShader());
		cemu_assert_debug(cache_object->pixelShader == LatteSHRC_GetActivePixelShader());
		if (cache_object->fetchShader->key != LatteSHRC_GetActiveFetchShader()->key ||
			cache_object->fetchShader->vkPipelineHashFragment != LatteSHRC_GetActiveFetchShader()->vkPipelineHashFragment)
		{
			debug_printf("Incompatible fetch shader %p %p\n", cache_object->fetchShader, LatteSHRC_GetActiveFetchShader());
			assert_dbg();
		}
		uint64 calcMinimalHash = draw_calculateMinimalGraphicsPipelineHash(LatteSHRC_GetActiveFetchShader(), LatteGPUState.contextNew);
		auto currentPrimitiveMode = LatteGPUState.contextNew.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
		cemu_assert_debug(cache_object->primitiveMode == currentPrimitiveMode);
		cemu_assert_debug(cache_object->minimalStateHash == calcMinimalHash);
#endif
		return cache_object;
	}
	//draw_debugPipelineHashState();

	return draw_createGraphicsPipeline(indexCount);
}

Renderer::IndexAllocation VulkanRenderer::indexData_reserveIndexMemory(uint32 size)
{
	VKRSynchronizedHeapAllocator::AllocatorReservation* resv = memoryManager->GetIndexAllocator().AllocateBufferMemory(size, 32);
	return { resv->memPtr, resv };
}

void VulkanRenderer::indexData_releaseIndexMemory(IndexAllocation& allocation)
{
	memoryManager->GetIndexAllocator().FreeReservation((VKRSynchronizedHeapAllocator::AllocatorReservation*)allocation.rendererInternal);
}

void VulkanRenderer::indexData_uploadIndexMemory(IndexAllocation& allocation)
{
	memoryManager->GetIndexAllocator().FlushReservation((VKRSynchronizedHeapAllocator::AllocatorReservation*)allocation.rendererInternal);
}

float s_vkUniformDataVS[512 * 4];
float s_vkUniformDataPS[512 * 4];
float s_vkUniformDataGS[512 * 4];

// S1k: pure diagnostics bundle (debug.andwellu.s1k=1, default off).
// Collects: (1) per-break snapshot count / multi-target barrier accounting,
// (2) exact psHash SPIR-V + current PS uniform bytes dump for top snapshot shaders.
namespace AndWellUS1k
{
	struct Stats
	{
		uint32_t bucket = 0;
		uint32_t lastFr = 0;
		uint64_t singleReuse = 0;
		uint64_t singleBreaks = 0;
		uint64_t multiCalls = 0;
		uint64_t multiReuse = 0;
		uint64_t multiBreaks = 0;
		uint64_t multiTargets = 0;
		uint64_t multiDirty = 0;
		uint64_t multiClean = 0;
		uint32_t maxTargets = 0;
		uint64_t hist[9] = {}; // index = copied dirty targets per break (1..8)
		uint64_t preCmds = 0, postCmds = 0;
		uint64_t preBars = 0, postBars = 0;
		std::map<uint32_t, uint64_t> fmtDirty;
	};

	inline Stats& St()
	{
		static Stats s;
		return s;
	}

	inline void ResetStats(Stats& s)
	{
		s.singleReuse = s.singleBreaks = 0;
		s.multiCalls = s.multiReuse = s.multiBreaks = 0;
		s.multiTargets = s.multiDirty = s.multiClean = 0;
		s.maxTargets = 0;
		for (auto& h : s.hist) h = 0;
		s.preCmds = s.postCmds = s.preBars = s.postBars = 0;
		s.fmtDirty.clear();
	}

	inline void MaybeFlush(Stats& s, uint32_t curFr)
	{
		if (s.lastFr == 0)
		{
			s.lastFr = curFr;
			return;
		}
		if (curFr < s.lastFr + 300)
			return;
		const uint32_t dfr = std::max<uint32_t>(1, curFr - s.lastFr);
		const double inv = 1.0 / (double)dfr;
		const uint64_t anySnap = s.singleReuse + s.singleBreaks + s.multiCalls;
		if (anySnap != 0)
		{
			const uint64_t h4p = s.hist[4] + s.hist[5] + s.hist[6] + s.hist[7] + s.hist[8];
			cemuLog_log(LogType::Force,
				"[S1K] snap bucket={} frs={} singleReuse/f={:.1f} singleBreak/f={:.1f} multiCall/f={:.1f} multiReuse/f={:.1f} multiBreak/f={:.1f} targets/f={:.1f} dirty/f={:.1f} clean/f={:.1f} maxT={} preCmd/f={:.1f} postCmd/f={:.1f} preBars/f={:.1f} postBars/f={:.1f}",
				s.bucket, dfr,
				(double)s.singleReuse * inv, (double)s.singleBreaks * inv,
				(double)s.multiCalls * inv, (double)s.multiReuse * inv, (double)s.multiBreaks * inv,
				(double)s.multiTargets * inv, (double)s.multiDirty * inv, (double)s.multiClean * inv,
				s.maxTargets, (double)s.preCmds * inv, (double)s.postCmds * inv,
				(double)s.preBars * inv, (double)s.postBars * inv);
			cemuLog_log(LogType::Force,
				"[S1K] snapPerBreak bucket={} multiBrk/f={:.1f} n1/f={:.1f} n2/f={:.1f} n3/f={:.1f} n4/f={:.1f} n5p/f={:.1f} (breaks={} dirty={})",
				s.bucket, (double)s.multiBreaks * inv,
				(double)s.hist[1] * inv, (double)s.hist[2] * inv, (double)s.hist[3] * inv, (double)s.hist[4] * inv, (double)h4p * inv,
				s.multiBreaks, s.multiDirty);
			std::vector<std::pair<uint64_t, uint32_t>> fmts;
			for (const auto& kv : s.fmtDirty)
				fmts.push_back({ kv.second, kv.first });
			std::sort(fmts.begin(), fmts.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			for (size_t i = 0; i < fmts.size() && i < 8; ++i)
				cemuLog_log(LogType::Force, "[S1K] snapFmt bucket={} fmt={} copies/f={:.1f}", s.bucket, fmts[i].second, (double)fmts[i].first * inv);
		}
		s.bucket++;
		s.lastFr = curFr;
		ResetStats(s);
	}

	inline void OnSingleReuse(uint32_t curFr)
	{
		Stats& s = St();
		MaybeFlush(s, curFr);
		s.singleReuse++;
	}

	inline void OnSingleBreak(uint32_t curFr)
	{
		Stats& s = St();
		MaybeFlush(s, curFr);
		s.singleBreaks++;
	}

	inline void OnMulti(uint32_t curFr, uint32_t numTargets, uint32_t dirtyCount, const uint32_t* dirtyFmts)
	{
		Stats& s = St();
		MaybeFlush(s, curFr);
		s.multiCalls++;
		s.multiTargets += numTargets;
		s.multiDirty += dirtyCount;
		s.multiClean += (numTargets >= dirtyCount) ? (numTargets - dirtyCount) : 0;
		if (numTargets > s.maxTargets) s.maxTargets = numTargets;
		if (dirtyCount == 0)
		{
			s.multiReuse++;
			return;
		}
		s.multiBreaks++;
		s.hist[dirtyCount < 9 ? dirtyCount : 8]++;
		s.preCmds += dirtyCount;
		s.postCmds += dirtyCount;
		s.preBars += 2 * dirtyCount;
		s.postBars += 2 * dirtyCount;
		for (uint32_t k = 0; k < dirtyCount && dirtyFmts; ++k)
			s.fmtDirty[dirtyFmts[k]]++;
	}

	// Pending uniform dump metadata filled at snapshot copy time and flushed after the
	// draw's PS uniform values are updated (s_vkUniformDataPS holds the current draw values there).
	struct PendingDump
	{
		bool valid = false;
		uint32_t fmtCount = 0;
		uint32_t fmts[8] = {};
	};
	inline PendingDump& Pending()
	{
		static PendingDump p;
		return p;
	}
	inline void NotePendingFmt(uint32_t fmt)
	{
		PendingDump& p = Pending();
		for (uint32_t i = 0; i < p.fmtCount; ++i)
			if (p.fmts[i] == fmt) return;
		if (p.fmtCount < 8)
		{
			p.fmts[p.fmtCount++] = fmt;
			p.valid = true;
		}
	}

	struct SpvEntry
	{
		uint64_t hits = 0;
		uint32_t words = 0;
		uint32_t uniBytes = 0;
		std::string file;
	};
	inline std::map<std::pair<uint64_t, uint32_t>, SpvEntry>& SpvMap()
	{
		static std::map<std::pair<uint64_t, uint32_t>, SpvEntry> m;
		return m;
	}
	inline uint32_t& SpvDumpedCount()
	{
		static uint32_t c = 0;
		return c;
	}
	inline uint32_t& SpvLastLogFr()
	{
		static uint32_t f = 0;
		return f;
	}

	inline void MaybeDumpSpv(uint64_t psHash, uint32_t fmt, const std::vector<uint32>& spv, const uint8_t* uni, uint32_t uniBytes, uint32_t curFr)
	{
		auto& mp = SpvMap();
		auto key = std::make_pair(psHash, fmt);
		auto& e = mp[key];
		e.hits++;
		if (e.file.empty() && !spv.empty() && e.hits >= 1024 && SpvDumpedCount() < 24)
		{
			std::error_code ec;
			const char* dir = "/sdcard/Android/data/dev.andwellu.emulator.debug/files/s1k_spv";
			std::filesystem::create_directories(dir, ec);
			char stem[96]{};
			std::snprintf(stem, sizeof(stem), "s1k_ps_%016llx_f%u", (unsigned long long)psHash, fmt);
			const std::string spvPath = std::string(dir) + "/" + stem + ".spv";
			const std::string uniPath = std::string(dir) + "/" + stem + "_uniform.bin";
			std::ofstream ofs(spvPath, std::ios::binary | std::ios::trunc);
			if (ofs.is_open())
			{
				ofs.write(reinterpret_cast<const char*>(spv.data()), (std::streamsize)(spv.size() * sizeof(uint32_t)));
				ofs.close();
				if (uni && uniBytes > 0)
				{
					std::ofstream ufs(uniPath, std::ios::binary | std::ios::trunc);
					if (ufs.is_open())
					{
						ufs.write(reinterpret_cast<const char*>(uni), (std::streamsize)uniBytes);
						ufs.close();
					}
				}
				e.words = (uint32_t)spv.size();
				e.uniBytes = (uni ? uniBytes : 0);
				e.file = stem;
				SpvDumpedCount()++;
				cemuLog_log(LogType::Force, "[S1K] dump psHash={:016x} fmt={} hits={} words={} uniBytes={} file={}.spv",
					psHash, fmt, e.hits, e.words, e.uniBytes, e.file);
			}
		}
		uint32_t& last = SpvLastLogFr();
		if (last == 0)
		{
			last = curFr;
			return;
		}
		if (curFr < last + 300)
			return;
		last = curFr;
		std::vector<std::pair<std::pair<uint64_t, uint32_t>, SpvEntry>> list(mp.begin(), mp.end());
		std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.hits > b.second.hits; });
		for (size_t i = 0; i < list.size() && i < 5; ++i)
		{
			const auto& kv = list[i];
			cemuLog_log(LogType::Force, "[S1K] spvStat fr={} rank={} psHash={:016x} fmt={} hits={} words={} uniBytes={} file={}",
				curFr, (uint32_t)(i + 1), kv.first.first, kv.first.second, kv.second.hits, kv.second.words, kv.second.uniBytes, kv.second.file);
		}
	}

	struct UboReqEntry
	{
		uint64_t psHash = 0;
		uint32_t fmt = 0;
		uint8_t sample = 0;
	};
	struct UboReq
	{
		uint64_t psHash = 0;
		uint32_t count = 0;
		UboReqEntry e[16] = {};
	};
	inline UboReq& UboRequest()
	{
		static UboReq r;
		return r;
	}
	struct UboPairState
	{
		uint32_t hits = 0;
		uint32_t captures = 0;
		uint32_t bindN[16] = {};
		uint32_t len0[16] = {};
		uint8_t s0[16][512] = {};
	};
	inline std::map<std::pair<uint64_t, uint32_t>, UboPairState>& UboMap()
	{
		static std::map<std::pair<uint64_t, uint32_t>, UboPairState> m;
		return m;
	}
	inline uint32_t& UboStartedPairs()
	{
		static uint32_t c = 0;
		return c;
	}

	// S1n diagnostic: capture the first 512 bytes of every direct-access (BC-cache) uniform binding
	// for a (psHash,fmt) pair, twice (sample 0/1) to report whether the constants vary draw-to-draw.
	// Pure diagnostic; only called when s1k=1 and the pair's snapshot hit count reaches 1024.
	inline void TryCaptureDirectUbo(uint64_t psHash, uint32_t count, const uint32_t* binds, const uint32_t* sizes,
		const uint32_t* offs, const uint8_t* const* ptrs, const uint8_t* srcs, uint32_t curFr)
	{
		UboReq& r = UboRequest();
		if (r.count == 0 || r.psHash != psHash)
			return;
		std::error_code ec;
		const char* dir = "/sdcard/Android/data/dev.andwellu.emulator.debug/files/s1k_spv";
		std::filesystem::create_directories(dir, ec);
		for (uint32_t ei = 0; ei < r.count; ++ei)
		{
			const UboReqEntry e = r.e[ei];
			if (e.psHash != psHash)
				continue;
			UboPairState& st = UboMap()[std::make_pair(psHash, e.fmt)];
			uint32_t valid = 0;
			for (uint32_t k = 0; k < count && k < 16; ++k)
			{
				const uint32_t sz = sizes[k];
				const uint32_t len = sz ? std::min<uint32_t>(sz, 512u) : 0u;
				const uint8_t* p = ptrs[k];
				const uint32_t bind = binds[k];
				if (!p || len == 0)
					continue;
				char stem[128]{};
				std::snprintf(stem, sizeof(stem), "s1n_ps_%016llx_ub%u_f%u_s%u", (unsigned long long)psHash, bind, e.fmt, (uint32_t)e.sample);
				const std::string path = std::string(dir) + "/" + stem + ".bin";
				std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
				bool wrote = false;
				if (ofs.is_open())
				{
					ofs.write(reinterpret_cast<const char*>(p), (std::streamsize)len);
					ofs.close();
					wrote = true;
				}
				cemuLog_log(LogType::Force, "[S1N] capture fr={} ps={:016x} fmt={} sample={} bind={} size={} off={} len={} src={} wrote={} file={}.bin",
					curFr, psHash, e.fmt, (uint32_t)e.sample, bind, sz, offs[k], len, (uint32_t)srcs[k], wrote ? 1 : 0, stem);
				if (!wrote)
					continue;
				valid++;
				if (e.sample == 0)
				{
					st.bindN[k] = bind;
					st.len0[k] = len;
					std::memcpy(st.s0[k], p, len);
				}
				else
				{
					uint32_t diff = 0;
					bool sameMeta = (st.bindN[k] == bind && st.len0[k] == len);
					const uint32_t cmpLen = std::min(len, st.len0[k]);
					if (sameMeta)
					{
						for (uint32_t j = 0; j < cmpLen; ++j)
							if (p[j] != st.s0[k][j])
								diff++;
					}
					cemuLog_log(LogType::Force, "[S1N] diff ps={:016x} fmt={} bind={} same={} diffBytes={} cmpLen={} metaSame={}",
						psHash, e.fmt, bind, (sameMeta && diff == 0) ? 1 : 0, diff, cmpLen, sameMeta ? 1 : 0);
				}
			}
			if (st.captures < 2)
				st.captures++;
			cemuLog_log(LogType::Force, "[S1N] pair fr={} ps={:016x} fmt={} sample={} bindings={} valid={} captures={}",
				curFr, psHash, e.fmt, (uint32_t)e.sample, count, valid, st.captures);
		}
		r.count = 0;
		r.psHash = 0;
	}

	inline void FlushPending(PipelineInfo* pi, LatteDecompilerShader* ps, const float* uni, uint32_t uniCap, uint32_t curFr)
	{
		PendingDump& p = Pending();
		if (!p.valid)
			return;
		const uint64_t psHash = (ps && pi && pi->pixelShader) ? pi->pixelShader->baseHash : 0ULL;
		const uint32_t uniBytes = (ps) ? std::min<uint32_t>((uint32_t)ps->uniform.uniformRangeSize, uniCap) : 0u;
		if (pi && pi->pixelShaderVk)
		{
			const auto& spv = pi->pixelShaderVk->GetWySubpassSpv();
			for (uint32_t i = 0; i < p.fmtCount; ++i)
				MaybeDumpSpv(psHash, p.fmts[i], spv, reinterpret_cast<const uint8_t*>(uni), uniBytes, curFr);
			// S1n: direct-access UBO capture requests for high-hit direct-UBO shaders (uniBytes==0).
			if (pi->dynamicOffsetInfo.hasUniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT] && uniBytes == 0 && psHash != 0)
			{
				UboReq& r = UboRequest();
				if (r.count != 0 && r.psHash != psHash)
					r.count = 0;
				r.psHash = psHash;
				for (uint32_t i = 0; i < p.fmtCount; ++i)
				{
					UboPairState& st = UboMap()[std::make_pair(psHash, p.fmts[i])];
					st.hits++;
					if (st.hits >= 1024 && st.captures < 2 && r.count < 16)
					{
						if (st.captures == 0)
						{
							if (UboStartedPairs() >= 24)
								continue;
							UboStartedPairs()++;
						}
						r.e[r.count].psHash = psHash;
						r.e[r.count].fmt = p.fmts[i];
						r.e[r.count].sample = (uint8_t)st.captures;
						r.count++;
					}
				}
			}
		}
		p.valid = false;
		p.fmtCount = 0;
	}
}

uint32 VulkanRenderer::uniformData_uploadUniformDataBufferGetOffset(std::span<uint8> data)
{
	const uint32 bufferAlignmentM1 = m_featureControl.limits.calcUniformBufferAlignmentM1;
	const uint32 uniformSize = ((uint32)data.size() + bufferAlignmentM1) & ~bufferAlignmentM1;

	auto waitWhileCondition = [&]<class TCondition>(TCondition&& condition) {
		while (condition())
		{
			if (m_commandBufferSyncIndex == m_commandBufferIndex)
			{
				// we caught up to the current command buffer and there is still not enough space in the uniform ringbuffer
				// in this case we just accept the corruption. In practice this is very unlikely to happen with recent reductions to uniform size
				// If this does continue to be an issue then the likely easiest solution is to start a new command buffer at the end of a draw sequence if the ringbuffer is filled beyond a certain threshold
				// submitting the command buffere here is complicated because we'd have to restore all of the dynamic state
				cemuLog_log(LogType::Force, "Vulkan: Uniform ring buffer overflowed. Expect visual corruption");
				cemu_assert_suspicious();
				break;
			}
			WaitForNextFinishedCommandBuffer();
		}
	};

	// wrap around if it doesnt fit consecutively
	if (m_uniformVarBufferWriteIndex + uniformSize > UNIFORMVAR_RINGBUFFER_SIZE)
	{
		waitWhileCondition([&]() {
			return m_uniformVarBufferReadIndex > m_uniformVarBufferWriteIndex || m_uniformVarBufferReadIndex == 0;
		});
		m_uniformVarBufferWriteIndex = 0;
	}

	auto ringBufRemaining = [&]() {
		ssize_t ringBufferUsedBytes = (ssize_t)m_uniformVarBufferWriteIndex - m_uniformVarBufferReadIndex;
		if (ringBufferUsedBytes < 0)
			ringBufferUsedBytes += UNIFORMVAR_RINGBUFFER_SIZE;
		return UNIFORMVAR_RINGBUFFER_SIZE - 1 - ringBufferUsedBytes;
	};
	waitWhileCondition([&]() {
		return ringBufRemaining() < uniformSize;
	});

	const uint32 uniformOffset = m_uniformVarBufferWriteIndex;
	memcpy(m_uniformVarBufferPtr + uniformOffset, data.data(), data.size());
	m_uniformVarBufferWriteIndex += uniformSize;
	// flush if not coherent
	if (!m_uniformVarBufferMemoryIsCoherent)
	{
		VkMappedMemoryRange flushedRange{};
		flushedRange.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
		flushedRange.memory = m_uniformVarBufferMemory;
		flushedRange.offset = uniformOffset;
		flushedRange.size = uniformSize;
		vkFlushMappedMemoryRanges(m_logicalDevice, 1, &flushedRange);
	}
	return uniformOffset;
}

void VulkanRenderer::uniformData_updateUniformVars(uint32 shaderStageIndex, LatteDecompilerShader* shader, float* __restrict uniformBuf)
{
	auto GET_UNIFORM_DATA_PTR = [&uniformBuf](size_t index) { return uniformBuf + (index / 4); };
	if (shader->resourceMapping.uniformVarsBufferBindingPoint < 0)
		return;
	if (shader->uniform.list_ufTexRescale.empty() == false)
	{
		for (auto& entry : shader->uniform.list_ufTexRescale)
		{
			float* xyScale = LatteTexture_getEffectiveTextureScale(shader->shaderType, entry.texUnit);
			memcpy(entry.currentValue, xyScale, sizeof(float) * 2);
			memcpy(GET_UNIFORM_DATA_PTR(entry.uniformLocation), xyScale, sizeof(float) * 2);
		}
	}
	if (shader->uniform.loc_alphaTestRef >= 0)
	{
		*GET_UNIFORM_DATA_PTR(shader->uniform.loc_alphaTestRef) = LatteGPUState.contextNew.SX_ALPHA_REF.get_ALPHA_TEST_REF();
	}
	if (shader->uniform.loc_pointSize >= 0)
	{
		const auto& pointSizeReg = LatteGPUState.contextNew.PA_SU_POINT_SIZE;
		float pointWidth = (float)pointSizeReg.get_WIDTH() / 8.0f;
		if (pointWidth == 0.0f)
			pointWidth = 1.0f / 8.0f; // minimum size
		*GET_UNIFORM_DATA_PTR(shader->uniform.loc_pointSize) = pointWidth;
	}
	if (shader->uniform.loc_remapped >= 0)
	{
		LatteBufferCache_LoadRemappedUniforms(shader, GET_UNIFORM_DATA_PTR(shader->uniform.loc_remapped), true, (1<<LATTE_NUM_MAX_UNIFORM_BUFFERS)-1);
	}
	if (shader->uniform.loc_uniformRegister >= 0)
	{
		sint32 shaderAluConst;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			shaderAluConst = 0x400;
			break;
		case LatteConst::ShaderType::Pixel:
			shaderAluConst = 0;
			break;
		case LatteConst::ShaderType::Geometry:
			shaderAluConst = 0; // geometry shader has no ALU const
			break;
		default:
			UNREACHABLE;
		}
		uint32* uniformRegData = (uint32*)(LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + shaderAluConst);
		memcpy(GET_UNIFORM_DATA_PTR(shader->uniform.loc_uniformRegister), uniformRegData, shader->uniform.count_uniformRegister * 16);
	}
	if (shader->uniform.loc_windowSpaceToClipSpaceTransform >= 0)
	{
		sint32 viewportWidth;
		sint32 viewportHeight;
		LatteRenderTarget_GetCurrentVirtualViewportSize(&viewportWidth, &viewportHeight); // always call after _updateViewport()
		float* v = GET_UNIFORM_DATA_PTR(shader->uniform.loc_windowSpaceToClipSpaceTransform);
		v[0] = 2.0f / (float)viewportWidth;
		v[1] = 2.0f / (float)viewportHeight;
	}
	if (shader->uniform.loc_fragCoordScale >= 0)
	{
		LatteMRT::GetCurrentFragCoordScale(GET_UNIFORM_DATA_PTR(shader->uniform.loc_fragCoordScale));
	}
	if (shader->uniform.loc_verticesPerInstance >= 0)
	{
		*(int*)GET_UNIFORM_DATA_PTR(shader->uniform.loc_verticesPerInstance) = m_streamoutState.verticesPerInstance;
		for (sint32 b = 0; b < LATTE_NUM_STREAMOUT_BUFFER; b++)
		{
			if (shader->uniform.loc_streamoutBufferBase[b] >= 0)
			{
				*(uint32*)GET_UNIFORM_DATA_PTR(shader->uniform.loc_streamoutBufferBase[b]) = m_streamoutState.buffer[b].ringBufferOffset;
			}
		}
	}
	dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex] = uniformData_uploadUniformDataBufferGetOffset({(uint8*)uniformBuf, shader->uniform.uniformRangeSize});
}

void VulkanRenderer::uniformData_updateUniformVarsIncremental(uint32 shaderStageIndex, LatteDecompilerShader* shader, uint8& stageUniformModifiedMask, float* __restrict uniformBuf, bool aluConstDirty, uint32 uniformBufferDirtyMask)
{
	// similar to uniformData_updateUniformVars, but checks only the fields that can change during a fast draw sequence
	auto GET_UNIFORM_DATA_PTR = [&uniformBuf](size_t index) { return uniformBuf + (index / 4); };
	if (shader->resourceMapping.uniformVarsBufferBindingPoint < 0)
		return;
	// list_ufTexRescale -> Skipped because textures do not change
	// loc_alphaTestRef -> Skipped because modifying SX_ALPHA_REF ends sequence
	// loc_pointSize -> Skipped because modifying PA_SU_POINT_SIZE ends sequence
	// loc_windowSpaceToClipSpaceTransform/loc_fragCoordScale/ -> Skipped because viewport doesn't change
	// loc_verticesPerInstance -> Skipped because sequences with streamout enabled are not allowed

	bool hasChange = false; // todo - For loc_remapped and loc_uniformRegister we want to pass a mask of dirty uniform var / buffers. If nothing is dirty we can also skip it
	if (shader->uniform.loc_remapped >= 0)
	{
		cemu_assert_debug(shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_REMAPPED);
		hasChange = LatteBufferCache_LoadRemappedUniforms(shader, GET_UNIFORM_DATA_PTR(shader->uniform.loc_remapped), aluConstDirty, uniformBufferDirtyMask);
	}
	if (shader->uniform.loc_uniformRegister >= 0 && aluConstDirty)
	{
		cemu_assert_debug(shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE);
		sint32 shaderAluConst;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			shaderAluConst = 0x400;
			break;
		case LatteConst::ShaderType::Pixel:
			shaderAluConst = 0;
			break;
		case LatteConst::ShaderType::Geometry:
			cemu_assert_suspicious();
			shaderAluConst = 0;
			UNREACHABLE; // geometry shader has no ALU const
			break;
		default:
			UNREACHABLE;
		}
		hasChange = true;
		uint32* uniformRegData = (uint32*)(LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + shaderAluConst);
		memcpy(GET_UNIFORM_DATA_PTR(shader->uniform.loc_uniformRegister), uniformRegData, shader->uniform.count_uniformRegister * 16);
	}
	if (hasChange)
	{
		dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex] = uniformData_uploadUniformDataBufferGetOffset({(uint8*)uniformBuf, shader->uniform.uniformRangeSize});
		stageUniformModifiedMask |= (1 << shaderStageIndex);
	}
}

bool VulkanRenderer::draw_prepareDynamicOffsetsForDescriptorSet(uint32 shaderStageIndex, uint32* dynamicOffsets, sint32& numDynOffsets, const PipelineInfo* pipeline_info, VkDescriptorSetInfo* dsInfo)
{
	numDynOffsets = 0;
	bool useMirror = false;
	if (pipeline_info->dynamicOffsetInfo.hasUniformVar[shaderStageIndex])
	{
		dynamicOffsets[0] = dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex];
		numDynOffsets++;
	}
	if (pipeline_info->dynamicOffsetInfo.hasUniformBuffers[shaderStageIndex])
	{
		const uint32 l_baseOffsetIndex = (uint32)numDynOffsets;
		// OE381k: opt-in pure-uniform direct mirror descriptor path. If the whole stage has no live
		// ring upload records overlapping its uniform ranges, mirror bytes are authoritative and the
		// stage can bind the existing mirror descriptor directly, avoiding snapshot/fill and pass breaks.
		if (WyPerf_VtxSnapMirrorUniEnabled() && !m_wyRingAlias && m_wyRingActive &&
			m_wyRingPtr != nullptr && m_wyRingPages != nullptr && dsInfo != nullptr &&
			!(shaderStageIndex == VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT &&
				s_wyPixelOverrideThisDraw && dsInfo->wyShadowMirrorDS == VK_NULL_HANDLE))
		{
			const auto& l_ubList = pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex];
			if (!l_ubList.empty() && dsInfo->wyMirrorUniformBindings.size() == l_ubList.size())
			{
				bool l_alignOk = true;
				bool l_rangeOk = true;
				bool l_recHit = false;
				const uint64 l_maxRange = dsInfo->wyMirrorMaxRange;
				for (auto& l_ubIdx : l_ubList)
				{
					const uint32 l_raw = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[l_ubIdx];
					const uint32 l_sz = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferSize[l_ubIdx];
					if (((VkDeviceSize)l_raw & m_featureControl.limits.calcUniformBufferAlignmentM1) != 0)
					{
						l_alignOk = false;
						break;
					}
					if ((uint64)l_raw + (uint64)l_sz > (uint64)m_wyRingCacheSize ||
						(l_maxRange != 0 && (uint64)l_raw + l_maxRange > (uint64)m_wyRingCacheSize))
					{
						l_rangeOk = false;
						break;
					}
					if (wyRingRangeOverlapsLiveRecord(l_raw, l_sz))
						l_recHit = true;
					if (l_recHit)
						break;
				}
				if (!l_alignOk)
					performanceMonitor.wyUniMirrorFailAlign++;
				else if (!l_rangeOk)
					performanceMonitor.wyUniMirrorFailRange++;
				else if (l_recHit)
					performanceMonitor.wyUniMirrorFailRec++;
				else if (wyEnsureMirrorDescriptorSet(dsInfo) == VK_NULL_HANDLE)
					performanceMonitor.wyUniMirrorFailDs++;
				else
				{
					for (auto& l_ubIdx : l_ubList)
						dynamicOffsets[numDynOffsets++] = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[l_ubIdx];
					performanceMonitor.wyUniMirrorDirect++;
					if (m_state.activeRenderpassFBO != nullptr)
						performanceMonitor.wyUniMirrorDirectOpen++;
					return true;
				}
			}
			else if (dsInfo != nullptr)
			{
				performanceMonitor.wyUniMirrorFailDs++;
			}
		}
		for (auto& itr : pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex])
		{
			uint32 l_off = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[itr];
			// OE349o67b: resolve the binding live against the current ring page table; a bind that
			// persisted while its pages were re-uploaded would otherwise serve stale slot bytes
			if (m_wyRingActive && m_wyRingPages != nullptr)
			{
				const uint32 l_size = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferSize[itr];
				VkBuffer l_buf = m_wyRing;
				uint32 l_ro = 0;
				if (wyRingResolveUniform(l_off, l_size, l_buf, l_ro))
				{
					l_off = l_ro;
				}
				else
				{
					// OE375c8: uniform ranges spanning several partial upload records can be assembled
					// into a ring snapshot CPU-side, avoiding the mirror->ring fill copy (and its render
					// pass break) that wyRingFillUniform() would need.
					uint32 l_snapOff = 0;
					uint32 l_snapSlotU = 0xFFFFFFFFu;
					// OE375c9: a snapshot offset goes directly into a dynamic uniform offset; unlike
					// wyRingResolveUniform this path must also satisfy the device alignment requirement.
					const bool l_asmOkU = wyRingAssembleVertexRange(l_off, l_size, l_snapOff, false, 2, &l_snapSlotU);
					if (WyPerf_DrawProfEnabled() && performanceMonitor.wyVtxSnapLastMirrorOnly != 0)
					{
						// OE381j: pure-mirror uniform event reached the assembler. Estimate whether this whole
						// stage could bind the mirror descriptor instead of building a snapshot/breaking the pass.
						performanceMonitor.wyVtxSnapUniPureEvents++;
						bool l_alignedAll = true;
						bool l_rangeAll = true;
						bool l_noRecAll = true;
						for (auto& l_ubIdx : pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex])
						{
							const uint32 l_raw = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[l_ubIdx];
							const uint32 l_sz = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferSize[l_ubIdx];
							if (((VkDeviceSize)l_raw & m_featureControl.limits.calcUniformBufferAlignmentM1) != 0)
								l_alignedAll = false;
							if ((uint64)l_raw + 65536ull > (uint64)m_wyRingCacheSize)
								l_rangeAll = false;
							for (const auto& l_rec : m_wyRingRecs)
							{
								if (l_rec.len != 0 && l_rec.gen == m_wyRingGen &&
									(uint64)l_rec.cacheOff < (uint64)l_raw + l_sz &&
									(uint64)l_raw < (uint64)l_rec.cacheOff + l_rec.len)
								{
									l_noRecAll = false;
									break;
								}
							}
						}
						if (l_alignedAll) performanceMonitor.wyVtxSnapUniStageAligned++;
						if (l_rangeAll) performanceMonitor.wyVtxSnapUniStageRange++;
						if (l_noRecAll) performanceMonitor.wyVtxSnapUniStageNoRec++;
						if (l_alignedAll && l_rangeAll && l_noRecAll)
							performanceMonitor.wyVtxSnapUniStageCand++;
					}
					if (l_asmOkU &&
						(((VkDeviceSize)l_snapOff & m_featureControl.limits.calcUniformBufferAlignmentM1) == 0))
					{
						wyRingCacheUniformSnapL1(l_off, l_size, l_snapOff, l_snapSlotU);
						l_off = l_snapOff;
					}
					else
					{
					wyRingFillUniform(l_off, l_size);
					if (wyRingResolveUniform(l_off, l_size, l_buf, l_ro))
					{
						l_off = l_ro;
					}
					else
					{
						// OE373e/375: 正常 fill 失败（ring 满/回绕被拒）时，先把 mirror 的权威区间复制到本帧独占 scratch 槽。
						const uint32 l_scratchOff = wyRingFillUniformScratch(l_off, l_size);
						if (l_scratchOff != UINT32_MAX)
						{
							l_off = l_scratchOff;
						}
						else
						{
							// Scratching exhausted: this entire stage must use the mirror descriptor variant with raw cache offsets.
							useMirror = true;
						}
					}
					}
				}
			}
			dynamicOffsets[numDynOffsets] = l_off;
			numDynOffsets++;
		}
		if (useMirror)
		{
			// Make the mirror authoritative for every uniform range of this stage; replaying all overlapping
			// records in upload order guarantees the latest bytes. This may end the current pass, which is fine
			// because draw_prepareDynamicOffsetsForDescriptorSet() always runs before draw_setRenderPass().
			for (auto& itr : pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex])
			{
				const uint32 l_rawOff = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[itr];
				const uint32 l_size = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferSize[itr];
				wyRingSpillIfNeeded(l_rawOff, l_size, 6); // site6: uniform mirror descriptor fallback
			}
			// All uniform bindings in this descriptor set use the same VkBuffer (mirror), so rewrite every offset.
			numDynOffsets = (sint32)l_baseOffsetIndex;
			for (auto& itr : pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex])
			{
				dynamicOffsets[numDynOffsets] = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[itr];
				numDynOffsets++;
			}
			if (dsInfo != nullptr && wyEnsureMirrorDescriptorSet(dsInfo) != VK_NULL_HANDLE)
			{
				performanceMonitor.wyUniMirror++;
			}
			else
			{
				static bool s_loggedMirrorFail = false;
				if (!s_loggedMirrorFail)
				{
					s_loggedMirrorFail = true;
					cemuLog_log(LogType::Force, "OE375: uniform mirror descriptor unavailable (stage=%u ds=%p)", shaderStageIndex, (void*)dsInfo);
				}
			}
		}
		// S1n: capture direct-access UBO bytes after dynamic offsets are fully resolved for this draw.
		if (shaderStageIndex == VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT && WyR17Probes::S1kEnabled() &&
			pipeline_info && pipeline_info->pixelShader && m_state.activePipelineInfo == pipeline_info)
		{
			uint32_t l_b[16]{}, l_sz[16]{}, l_of[16]{};
			const uint8_t* l_p[16]{};
			uint8_t l_src[16]{};
			const auto& l_list = pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex];
			const uint32_t l_n = std::min<uint32_t>((uint32_t)l_list.size(), 16u);
			for (uint32_t k = 0; k < l_n; ++k)
			{
				const uint32_t ubIdx = (uint32_t)l_list[k];
				l_of[k] = dynamicOffsets[l_baseOffsetIndex + k];
				l_sz[k] = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferSize[ubIdx];
				const sint32 b = pipeline_info->pixelShader->resourceMapping.uniformBuffersBindingPoint[ubIdx];
				l_b[k] = b >= 0 ? (uint32_t)b : 0xFFFFFFFFu;
				const uint32_t len = l_sz[k] ? std::min<uint32_t>(l_sz[k], 512u) : 0u;
				if (len > 0 && !useMirror && m_wyRingActive && m_wyRingPtr != nullptr &&
					l_of[k] <= m_wyRingCacheSize && len <= m_wyRingCacheSize - l_of[k])
				{
					l_p[k] = m_wyRingPtr + l_of[k];
					l_src[k] = 1;
				}
				else if (len > 0 && (useMirror || !m_wyRingActive) && m_wyCpuShadow != nullptr &&
					wyCpuShadowRangeValid(l_of[k], len))
				{
					l_p[k] = m_wyCpuShadow + l_of[k];
					l_src[k] = 2;
				}
			}
			AndWellUS1k::TryCaptureDirectUbo((uint64_t)pipeline_info->pixelShader->baseHash, l_n, l_b, l_sz, l_of, l_p, l_src, (uint32_t)LatteGPUState.frameCounter);
		}
	}
	return useMirror;
}

uint64 VulkanRenderer::GetDescriptorSetStateHash(LatteDecompilerShader* shader)
{
	uint64 hash = 0;

	const sint32 textureCount = shader->resourceMapping.getTextureCount();

	LatteTextureViewVk** texViewBase = m_state.boundTexture;
	uint32* __restrict texRegBase = LatteGPUState.contextRegister;
	uint32 samplerBaseIndex = 0;
	switch (shader->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
		texViewBase += LATTE_CEMU_VS_TEX_UNIT_BASE;
		texRegBase += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS;
		samplerBaseIndex = Latte::SAMPLER_BASE_INDEX_VERTEX;
		break;
	case LatteConst::ShaderType::Pixel:
		texViewBase += LATTE_CEMU_PS_TEX_UNIT_BASE;
		texRegBase += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
		samplerBaseIndex = Latte::SAMPLER_BASE_INDEX_PIXEL;
		break;
	case LatteConst::ShaderType::Geometry:
		texViewBase += LATTE_CEMU_GS_TEX_UNIT_BASE;
		texRegBase += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_GS;
		samplerBaseIndex = Latte::SAMPLER_BASE_INDEX_GEOMETRY;
		break;
	default:
		UNREACHABLE;
	}


	for (int i = 0; i < textureCount; ++i)
	{
		const auto relative_textureUnit = shader->resourceMapping.getRelativeTextureUnitFromRelativeBindingPoint(i);
		uint32* __restrict texRegs = texRegBase + relative_textureUnit * 7;
		auto texture = texViewBase[relative_textureUnit];
		if (!texture)
			continue;
		const uint32 word4 = texRegs[4];
		uint32 samplerIndex = shader->textureUnitSamplerAssignment[relative_textureUnit];
		if (samplerIndex != LATTE_DECOMPILER_SAMPLER_NONE) [[likely]]
		{
			samplerIndex += samplerBaseIndex;
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 0];
			hash = std::rotl<uint64>(hash, 7);
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 1];
			hash = std::rotl<uint64>(hash, 7);
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 2];
			hash = std::rotl<uint64>(hash, 7);
		}
		hash = std::rotl<uint64>(hash, 7);
		// hash view id + swizzle mask
		hash += (uint64)texture->GetUniqueId();
		hash = std::rotr<uint64>(hash, 21);
		hash += (uint64)(word4 & 0x0FFF0000);
	}

	return hash;
}

VkDescriptorSetInfo* VulkanRenderer::draw_getOrCreateDescriptorSet(PipelineInfo* pipeline_info, LatteDecompilerShader* shader)
{
	const uint64 stateHash = GetDescriptorSetStateHash(shader);
	cemu_assert_debug(shader->shaderType == LatteConst::ShaderType::Vertex || shader->shaderType == LatteConst::ShaderType::Pixel || shader->shaderType == LatteConst::ShaderType::Geometry);
	const bool l_cpuFast = WyG2BCpuFastEnabled();
	const uint8 l_st = (uint8)shader->shaderType;
	const uint32 l_dsSlot = (uint32)((stateHash ^ ((uint64)(uintptr_t)pipeline_info >> 4) ^ ((uint64)l_st * 0x9E3779B97F4A7C15ULL)) & (kWyDescSetL1Size - 1));
	if (l_cpuFast)
	{
		auto& l_e = m_wyDescSetL1[l_dsSlot];
		if (l_e.ds && l_e.pipeline == pipeline_info && l_e.stateHash == stateHash && l_e.shaderType == l_st)
		{
			if (WyPerf_DrawProfEnabled())
				performanceMonitor.wyDpDescHit++;
			return l_e.ds;
		}
	}
	auto& ds_cache = pipeline_info->GetDescriptorSetCache(shader->shaderType);
	const auto it = ds_cache.find(stateHash);
	if (it != ds_cache.cend())
	{
		if (l_cpuFast)
		{
			auto& l_e = m_wyDescSetL1[l_dsSlot];
			l_e.pipeline = pipeline_info;
			l_e.stateHash = stateHash;
			l_e.shaderType = l_st;
			l_e.ds = it->second;
		}
		if (WyPerf_DrawProfEnabled())
			performanceMonitor.wyDpDescHit++;
		return it->second;
	}

	VkDescriptorSetLayout descriptor_set_layout;
	switch (shader->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
	{
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_vertexDSL;
		break;
	}
	case LatteConst::ShaderType::Pixel:
	{
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_pixelDSL;
		break;
	}
	case LatteConst::ShaderType::Geometry:
	{
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_geometryDSL;
		break;
	}
	default:
		UNREACHABLE;
	}

	// create new descriptor set
	VkDescriptorSetInfo* dsInfo = new VkDescriptorSetInfo();
	dsInfo->stateHash = stateHash;
	dsInfo->shaderType = shader->shaderType;
	dsInfo->pipeline_info = pipeline_info;

	dsInfo->m_vkObjDescriptorSet = new VKRObjectDescriptorSet();
	auto vkObjDS = dsInfo->m_vkObjDescriptorSet;

	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &descriptor_set_layout;

	VkDescriptorSet result;
	if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &result) != VK_SUCCESS)
	{
		UnrecoverableError(fmt::format("Failed to allocate descriptor sets. Currently allocated: Descriptors={} TextureSamplers={} DynUniformBuffers={} StorageBuffers={}",
			performanceMonitor.vk.numDescriptorSets.get(),
			performanceMonitor.vk.numDescriptorSamplerTextures.get(),
			performanceMonitor.vk.numDescriptorDynUniformBuffers.get(),
			performanceMonitor.vk.numDescriptorStorageBuffers.get()
		).c_str());
	}
	if (WyPerf_DrawProfEnabled())
		performanceMonitor.wyDpDescAlloc++;
	vkObjDS->descriptorSet = result;
	G2B::DsAlloc((uint64_t)(uintptr_t)result, (uint32_t)shader->shaderType);

	sint32 textureCount = shader->resourceMapping.getTextureCount();

	std::vector<VkWriteDescriptorSet> descriptorWrites;
	std::vector<VkDescriptorImageInfo> textureArray;
	std::vector<LatteTextureVk*> wyTexBases(textureCount, nullptr);
	std::vector<LatteTextureViewVk*> wyTexViews(textureCount, nullptr);
	std::vector<uint32> wyTexSwizzles(textureCount, 0);
	std::vector<VKRObjectTextureView*> wyTexViewObjs(textureCount, nullptr);
	std::vector<VKRObjectSampler*> wyTexSamplerObjs(textureCount, nullptr);
	std::vector<uint8> wyTexFlags(textureCount, 0); // S1c: bit0 linear, bit1 aniso, bit2 lodBias!=0
	std::vector<uint8> wyTexMips(textureCount, 0);  // S1c: view numMip clamped to 255
	for (int i = 0; i < textureCount; ++i)
	{
		VkDescriptorImageInfo info{};
		const auto relative_textureUnit = shader->resourceMapping.getRelativeTextureUnitFromRelativeBindingPoint(i);
		auto hostTextureUnit = relative_textureUnit;
		auto textureDim = shader->textureUnitDim[relative_textureUnit];
		auto texUnitRegIndex = hostTextureUnit * 7;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			hostTextureUnit += LATTE_CEMU_VS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS;
			break;
		case LatteConst::ShaderType::Pixel:
			hostTextureUnit += LATTE_CEMU_PS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
			break;
		case LatteConst::ShaderType::Geometry:
			hostTextureUnit += LATTE_CEMU_GS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_GS;
			break;
		default:
			UNREACHABLE;
		}

		const VkImageLayout l_nullLayout = UseG2BOptLayout() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
		auto textureView = m_state.boundTexture[hostTextureUnit];
		if (!textureView)
		{
			if (textureDim == Latte::E_DIM::DIM_1D)
			{
				info.imageLayout = l_nullLayout;
				info.imageView = nullTexture1D.view;
				info.sampler = nullTexture1D.sampler;
				textureArray.emplace_back(info);
			}
			else
			{
				info.imageLayout = l_nullLayout;
				info.imageView = nullTexture2D.view;
				info.sampler = nullTexture2D.sampler;
				textureArray.emplace_back(info);
			}
			continue;
		}
		// safeguard to avoid using mismatching texture dimensions
		// if we properly support aux hash for vs/gs this should never trigger
		if (textureDim == Latte::E_DIM::DIM_1D && (textureView->dim != Latte::E_DIM::DIM_1D))
		{
			// should be 1D
			info.imageLayout = l_nullLayout;
			info.imageView = nullTexture1D.view;
			info.sampler = nullTexture1D.sampler;
			textureArray.emplace_back(info);
			// cemuLog_log(LogType::Force, "Vulkan-Info: Shader 0x{:016x} uses 1D texture but bound texture has mismatching type (dim: 0x{:02x})", shader->baseHash, textureView->gx2Dim);
			continue;
		}
		else if (textureDim == Latte::E_DIM::DIM_2D && (textureView->dim != Latte::E_DIM::DIM_2D && textureView->dim != Latte::E_DIM::DIM_2D_MSAA))
		{
			// should be 2D
			// is GPU7 fine with 2D access to a 2D_ARRAY texture?
			info.imageLayout = l_nullLayout;
			info.imageView = nullTexture2D.view;
			info.sampler = nullTexture2D.sampler;
			textureArray.emplace_back(info);
			// cemuLog_log(LogType::Force, "Vulkan-Info: Shader 0x{:016x} uses 2D texture but bound texture has mismatching type (dim: 0x{:02x})", shader->baseHash, textureView->gx2Dim);
			continue;
		}

		VkSamplerCustomBorderColorCreateInfoEXT samplerCustomBorderColor{};

		VkSamplerCreateInfo samplerInfo{};
		samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;

		LatteTextureVk* baseTexture = static_cast<LatteTextureVk*>(textureView->baseTexture);
		wyTexBases[i] = baseTexture;
		wyTexViews[i] = static_cast<LatteTextureViewVk*>(textureView);
		info.imageLayout = baseTexture->GetSampledLayout();
		// get texture register word 0
		uint32 word4 = LatteGPUState.contextRegister[texUnitRegIndex + 4];
		wyTexSwizzles[i] = word4 & 0x0FFF0000;

		auto imageViewObj = textureView->GetSamplerView(word4);
		info.imageView = imageViewObj->m_textureImageView;
		wyTexViewObjs[i] = imageViewObj;
		vkObjDS->addRef(imageViewObj);

		// track relation between view and descriptor set
		vectorAppendUnique(dsInfo->list_referencedViews, textureView);
		dsInfo->wyContentEpoch++;
		textureView->AddDescriptorSetReference(dsInfo);

		if (!baseTexture->IsCompressedFormat())
			vectorAppendUnique(dsInfo->list_fboCandidates, baseTexture);

		uint32 stageSamplerIndex = shader->textureUnitSamplerAssignment[relative_textureUnit];
		if (stageSamplerIndex != LATTE_DECOMPILER_SAMPLER_NONE)
		{
			uint32 samplerIndex = stageSamplerIndex + LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
			const _LatteRegisterSetSampler* samplerWords = LatteGPUState.contextNew.SQ_TEX_SAMPLER + samplerIndex;

			// lod
			uint32 iMinLOD = samplerWords->WORD1.get_MIN_LOD();
			uint32 iMaxLOD = samplerWords->WORD1.get_MAX_LOD();
			sint32 iLodBias = samplerWords->WORD1.get_LOD_BIAS();

			// apply relative lod bias from graphic pack
			if (baseTexture->overwriteInfo.hasRelativeLodBias)
				iLodBias += baseTexture->overwriteInfo.relativeLodBias;
			// apply absolute lod bias from graphic pack
			if (baseTexture->overwriteInfo.hasLodBias)
				iLodBias = baseTexture->overwriteInfo.lodBias;

			auto filterMip = samplerWords->WORD0.get_MIP_FILTER();
			if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::NONE)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.minLod = 0;
				samplerInfo.maxLod = 0.25f;
			}
			else if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::POINT)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}
			else if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::LINEAR)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}
			else
			{
				// fallback for invalid constants
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}

			auto filterMin = samplerWords->WORD0.get_XY_MIN_FILTER();
			cemu_assert_debug(filterMin != Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::BICUBIC); // todo
			samplerInfo.minFilter = (filterMin == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::POINT || filterMin == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::ANISO_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

			auto filterMag = samplerWords->WORD0.get_XY_MAG_FILTER();
			samplerInfo.magFilter = (filterMag == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::POINT || filterMag == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::ANISO_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

			auto filterZ = samplerWords->WORD0.get_Z_FILTER();
			// todo: z-filter for texture array samplers is customizable for GPU7 but OpenGL/Vulkan doesn't expose this functionality?

			static const VkSamplerAddressMode s_vkClampTable[] = {
				VK_SAMPLER_ADDRESS_MODE_REPEAT, // WRAP
				VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, // MIRROR
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // CLAMP_LAST_TEXEL
				VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE, // MIRROR_ONCE_LAST_TEXEL
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // unsupported HALF_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, // unsupported MIRROR_ONCE_HALF_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, // CLAMP_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER // MIRROR_ONCE_BORDER
			};

			auto clampX = samplerWords->WORD0.get_CLAMP_X();
			auto clampY = samplerWords->WORD0.get_CLAMP_Y();
			auto clampZ = samplerWords->WORD0.get_CLAMP_Z();

			samplerInfo.addressModeU = s_vkClampTable[(size_t)clampX];
			samplerInfo.addressModeV = s_vkClampTable[(size_t)clampY];
			samplerInfo.addressModeW = s_vkClampTable[(size_t)clampZ];

			auto maxAniso = samplerWords->WORD0.get_MAX_ANISO_RATIO();

			if (baseTexture->overwriteInfo.anisotropicLevel >= 0)
				maxAniso = baseTexture->overwriteInfo.anisotropicLevel;

			if (maxAniso > 0)
			{
				samplerInfo.anisotropyEnable = VK_TRUE;
				samplerInfo.maxAnisotropy = (float)(1 << maxAniso);
			}
			else
			{
				samplerInfo.anisotropyEnable = VK_FALSE;
				samplerInfo.maxAnisotropy = 1.0f;
			}

			samplerInfo.mipLodBias = (float)iLodBias / 64.0f;

			// Adreno can hang/device-lost when implicit-LOD sampling selects a mip level beyond the view's mip range.
			// Clamp the sampler's maxLod to the number of mips actually present in the view, and keep minLod <= maxLod
			// (VUID-VkSamplerCreateInfo-maxLod-01973).
			if (textureView->numMip > 0)
			{
				samplerInfo.maxLod = std::min(samplerInfo.maxLod, (float)(textureView->numMip - 1));
				if (samplerInfo.minLod > samplerInfo.maxLod)
					samplerInfo.minLod = samplerInfo.maxLod;
			}

			// depth compare
			uint8 depthCompareMode = shader->textureUsesDepthCompare[relative_textureUnit] ? 1 : 0;
			static const VkCompareOp s_vkCompareOps[]
			{
				VK_COMPARE_OP_NEVER,
				VK_COMPARE_OP_LESS,
				VK_COMPARE_OP_EQUAL,
				VK_COMPARE_OP_LESS_OR_EQUAL,
				VK_COMPARE_OP_GREATER,
				VK_COMPARE_OP_NOT_EQUAL,
				VK_COMPARE_OP_GREATER_OR_EQUAL,
				VK_COMPARE_OP_ALWAYS,
			};
			if (depthCompareMode == 1)
			{
				samplerInfo.compareEnable = VK_TRUE;
				samplerInfo.compareOp = s_vkCompareOps[(size_t)samplerWords->WORD0.get_DEPTH_COMPARE_FUNCTION()];
			}
			else
			{
				samplerInfo.compareEnable = VK_FALSE;
			}

			// border
			auto borderType = samplerWords->WORD0.get_BORDER_COLOR_TYPE();

			if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::TRANSPARENT_BLACK)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
			else if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::OPAQUE_BLACK)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
			else if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::OPAQUE_WHITE)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
			else
			{
				if (this->m_featureControl.deviceExtensions.custom_border_color_without_format)
				{
					samplerCustomBorderColor.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
					samplerCustomBorderColor.format = VK_FORMAT_UNDEFINED;

					_LatteRegisterSetSamplerBorderColor* borderColorReg;
					if (shader->shaderType == LatteConst::ShaderType::Vertex)
						borderColorReg = LatteGPUState.contextNew.TD_VS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					else if (shader->shaderType == LatteConst::ShaderType::Pixel)
						borderColorReg = LatteGPUState.contextNew.TD_PS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					else // geometry
						borderColorReg = LatteGPUState.contextNew.TD_GS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					samplerCustomBorderColor.customBorderColor.float32[0] = borderColorReg->red.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[1] = borderColorReg->green.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[2] = borderColorReg->blue.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[3] = borderColorReg->alpha.get_channelValue();

					samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
					samplerInfo.pNext = &samplerCustomBorderColor;
				}
				else
				{
					// default to transparent black if custom border color is not supported
					samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
				}
			}
		}

		// Compatibility fallback for formats which cannot be sampled with linear filtering.
		// Some Adreno drivers additionally hang when RGBA32F is sampled with linear filtering even though
		// the format advertises support, so force nearest filtering for that format on Adreno.
		{
			const VkFormat sampleFormat = textureView->GetFormat();
			static std::array<int8_t, 256> s_formatLinearSupport{};
			int8_t& support = s_formatLinearSupport[(uint32)sampleFormat & 0xFF];
			if (support == 0)
			{
				VkFormatProperties formatProperties{};
				vkGetPhysicalDeviceFormatProperties(m_physicalDevice, sampleFormat, &formatProperties);
				support = (formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : -1;
			}
			if (support == -1 || (ActiveSettings::IsAdrenoVulkan() && sampleFormat == VK_FORMAT_R32G32B32A32_SFLOAT))
			{
				samplerInfo.minFilter = VK_FILTER_NEAREST;
				samplerInfo.magFilter = VK_FILTER_NEAREST;
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.anisotropyEnable = VK_FALSE;
			}
		}
		VKRObjectSampler* samplerObj = VKRObjectSampler::GetOrCreateSampler(&samplerInfo);
		vkObjDS->addRef(samplerObj);
		wyTexSamplerObjs[i] = samplerObj;
		info.sampler = samplerObj->GetSampler();
		textureArray.emplace_back(info);
		{
			uint8 l_flags = 0;
			if (samplerInfo.minFilter != VK_FILTER_NEAREST || samplerInfo.magFilter != VK_FILTER_NEAREST || samplerInfo.mipmapMode != VK_SAMPLER_MIPMAP_MODE_NEAREST)
				l_flags |= 1u;
			if (samplerInfo.anisotropyEnable == VK_TRUE && samplerInfo.maxAnisotropy > 1.0f)
				l_flags |= 2u;
			if (samplerInfo.mipLodBias != 0.0f)
				l_flags |= 4u;
			wyTexFlags[i] = l_flags;
			wyTexMips[i] = (uint8)std::min<uint32>(255u, textureView->numMip > 0 ? (uint32)textureView->numMip : 0u);
		}
	}

	if (textureCount > 0)
	{
		for (sint32 i = 0; i < textureCount; i++)
		{
			VkWriteDescriptorSet write_descriptor{};
			write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			write_descriptor.dstSet = result;
			write_descriptor.dstBinding = shader->resourceMapping.getTextureBaseBindingPoint() + i;
			write_descriptor.dstArrayElement = 0;
			write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			write_descriptor.descriptorCount = 1;
			write_descriptor.pImageInfo = textureArray.data() + i;
			descriptorWrites.emplace_back(write_descriptor);
			performanceMonitor.vk.numDescriptorSamplerTextures.increment();
			dsInfo->statsNumSamplerTextures++;
			if (wyTexBases[i])
			{
				const uint8 l_fl = wyTexFlags[i];
				dsInfo->wyTexBindings.push_back({ write_descriptor.dstBinding, textureArray[i], wyTexBases[i], wyTexViews[i], wyTexSwizzles[i], wyTexViewObjs[i], wyTexSamplerObjs[i],
					(uint8)(l_fl & 1u), (uint8)((l_fl >> 1) & 1u), (uint8)((l_fl >> 2) & 1u), wyTexMips[i] });
				dsInfo->wyContentEpoch++;
			}
		}
	}

	// descriptor for uniform vars (as buffer)

	VkDescriptorBufferInfo uniformVarsBufferInfo{};

	if (shader->resourceMapping.uniformVarsBufferBindingPoint >= 0)
	{
		uniformVarsBufferInfo.buffer = m_uniformVarBuffer;
		uniformVarsBufferInfo.offset = 0; // fixed offset is always zero since we only use dynamic offsets
		uniformVarsBufferInfo.range = shader->uniform.uniformRangeSize;

		VkWriteDescriptorSet write_descriptor{};
		write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write_descriptor.dstSet = result;
		write_descriptor.dstBinding = shader->resourceMapping.uniformVarsBufferBindingPoint;
		write_descriptor.dstArrayElement = 0;
		write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		write_descriptor.descriptorCount = 1;
		write_descriptor.pBufferInfo = &uniformVarsBufferInfo;
		descriptorWrites.emplace_back(write_descriptor);
		performanceMonitor.vk.numDescriptorDynUniformBuffers.increment();
		dsInfo->statsNumDynUniformBuffers++;
	}

	// descriptor for uniform buffers

	VkDescriptorBufferInfo uniformBufferInfo{};
	// OE349o67: when the upload ring is active the BC-cache uniform descriptor points at the ring;
	// buffer_bindUniformBuffer() then stores ring slot offsets as dynamic offsets
	uniformBufferInfo.buffer = m_wyRingActive ? m_wyRing : (m_useHostMemoryForCache ? m_importedMem : m_bufferCache);
	uniformBufferInfo.offset = 0; // fixed offset is always zero since we only use dynamic offsets

	if (m_vendor == GfxVendor::AMD)
	{
		// on AMD we enable robust buffer access and map the remaining range of the buffer
		uniformBufferInfo.range = VK_WHOLE_SIZE;
	}
	else
	{
		// on other vendors (which may not allow large range values) we disable robust buffer access and use a fixed size
		// update: starting with their Vulkan 1.2 drivers Nvidia now also prevents out-of-bounds access. Unlike on AMD, we can't use VK_WHOLE_SIZE due to 64KB size limit of uniforms
		// as a workaround we set the size to the allowed maximum. A proper solution would be to use SSBOs for large uniforms / uniforms with unknown size?
		uniformBufferInfo.range = 1024 * 16 * 4; // XCX
	}

	dsInfo->wyMirrorUniformBindings.clear();
	dsInfo->wyMirrorMaxRange = 0;
	for (sint32 i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
	{
		if (shader->resourceMapping.uniformBuffersBindingPoint[i] >= 0)
		{
			VkWriteDescriptorSet write_descriptor{};
			write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			write_descriptor.dstSet = result;
			write_descriptor.dstBinding = shader->resourceMapping.uniformBuffersBindingPoint[i];
			write_descriptor.dstArrayElement = 0;
			write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			write_descriptor.descriptorCount = 1;
			write_descriptor.pBufferInfo = &uniformBufferInfo;
			descriptorWrites.emplace_back(write_descriptor);
			dsInfo->wyMirrorUniformBindings.push_back({ (uint32)shader->resourceMapping.uniformBuffersBindingPoint[i], uniformBufferInfo.range });
			if (uniformBufferInfo.range != VK_WHOLE_SIZE && uniformBufferInfo.range > dsInfo->wyMirrorMaxRange)
				dsInfo->wyMirrorMaxRange = uniformBufferInfo.range;
			performanceMonitor.vk.numDescriptorDynUniformBuffers.increment();
			dsInfo->statsNumDynUniformBuffers++;
		}
	}


	VkDescriptorBufferInfo tfStorageBufferInfo{};

	if (shader->resourceMapping.tfStorageBindingPoint >= 0)
	{
		tfStorageBufferInfo.buffer = m_xfbRingBuffer;
		tfStorageBufferInfo.offset = 0; // offset is calculated in shader
		tfStorageBufferInfo.range = VK_WHOLE_SIZE;

		VkWriteDescriptorSet write_descriptor{};
		write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write_descriptor.dstSet = result;
		write_descriptor.dstBinding = shader->resourceMapping.tfStorageBindingPoint;
		write_descriptor.dstArrayElement = 0;
		write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		write_descriptor.descriptorCount = 1;
		write_descriptor.pBufferInfo = &tfStorageBufferInfo;
		descriptorWrites.emplace_back(write_descriptor);
		performanceMonitor.vk.numDescriptorStorageBuffers.increment();
		dsInfo->statsNumStorageBuffers++;
	}

	for (auto& w : descriptorWrites)
		dsInfo->wyBindings.push_back(w.dstBinding);
	if (!descriptorWrites.empty())
	{
		vkUpdateDescriptorSets(m_logicalDevice, (uint32)descriptorWrites.size(), descriptorWrites.data(), 0, nullptr);
		G2B::DsUpdate((uint64_t)(uintptr_t)result, (uint32_t)descriptorWrites.size(), 0);
	}

	ds_cache[stateHash] = dsInfo;

	if (WyPerf_DrawProfEnabled())
		performanceMonitor.wyDpDescMiss++;
	return dsInfo;
}

// AndWellU: snapshot-based fallback for draws whose pixel shader samples the render target it writes to,
// on drivers without VK_EXT_attachment_feedback_loop_layout (Adreno). There sampling the live attachment
// in-place is undefined (content reads back unstable / stale). Instead the current attachment content is
// copied to a scratch image via vkCmdCopyImage before the draw, and a shadow descriptor set binds that
// snapshot for the self-sampled units.
namespace AndWellUSelfFeedback
{
	struct SnapshotImage
	{
		VkImage image{ VK_NULL_HANDLE };
		VkDeviceMemory memory{ VK_NULL_HANDLE };
		VkImageView view{ VK_NULL_HANDLE };
		std::unordered_map<uint64, VkImageView> swizzleViews;
		uint32 width{};
		uint32 height{};
		uint32 mipLevels{ 1 };
		uint32 arrayLayers{ 1 };
		bool isArray{ false };
		VkFormat format{ VK_FORMAT_UNDEFINED };
		VkImageLayout layout{ VK_IMAGE_LAYOUT_UNDEFINED };
		LatteTextureVk* cleanTex{ nullptr };
		CachedFBOVk* cleanFbo{ nullptr };
		uint64 cleanSyncEpoch{ 0 };
		uint64 cleanWriteGen{ 0 };
		uint64 cleanUpdateEvent{ 0 };
		uint64 cleanFlushWrite{ 0 };
		uint64 cleanTransferSeq{ 0 };
		uint64 cleanOverlapSum{ 0 };
		uint64 cleanCmdBufId{ 0 };
		bool cleanValid{ false };
		std::vector<uint8> subClean; // per-(mip, slice) clean flags for DIM_2D_ARRAY incremental recapture
	};

	static VkImageView GetOrCreateSwizzleView(VkDevice device, SnapshotImage* snap, const LatteTextureViewVk* srcView, uint32 samplerSwizzle)
	{
		if (!snap || snap->image == VK_NULL_HANDLE)
			return VK_NULL_HANDLE;
		if (!srcView)
			return snap->view;
		const uint32 swzKey = samplerSwizzle & 0x0FFF0000u;
		const VkImageViewType viewType = (snap->isArray && srcView->dim == Latte::E_DIM::DIM_2D_ARRAY)
			? VK_IMAGE_VIEW_TYPE_2D_ARRAY
			: VK_IMAGE_VIEW_TYPE_2D;
		const uint32 baseMip = std::min<uint32>(snap->mipLevels - 1u, (uint32)std::max<sint32>(0, srcView->firstMip));
		const uint32 maxMips = snap->mipLevels - baseMip;
		const uint32 reqMips = (uint32)std::max<sint32>(1, srcView->numMip);
		const uint32 levelCount = std::min<uint32>(maxMips, reqMips);
		const uint32 baseLayer = std::min<uint32>(snap->arrayLayers - 1u, (uint32)std::max<sint32>(0, srcView->firstSlice));
		const uint32 maxLayers = snap->arrayLayers - baseLayer;
		const uint32 reqLayers = (viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY) ? (uint32)std::max<sint32>(1, srcView->numSlice) : 1u;
		const uint32 layerCount = std::min<uint32>(maxLayers, reqLayers);
		const uint64 cacheKey = (uint64)swzKey
			| ((uint64)(viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? 1u : 0u) << 32)
			| ((uint64)(baseMip & 0x3Fu) << 33)
			| ((uint64)(levelCount & 0x3Fu) << 39)
			| ((uint64)(baseLayer & 0x1FFu) << 45)
			| ((uint64)(layerCount & 0x1FFu) << 54);
		auto it = snap->swizzleViews.find(cacheKey);
		if (it != snap->swizzleViews.end())
			return it->second;
		VkImageViewCreateInfo viewInfo{};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = snap->image;
		viewInfo.viewType = viewType;
		viewInfo.format = snap->format;
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, baseMip, levelCount, baseLayer, layerCount };
		viewInfo.components = srcView->wyGetSamplerComponentMapping(swzKey);
		VkImageView v = VK_NULL_HANDLE;
		if (vkCreateImageView(device, &viewInfo, nullptr, &v) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		snap->swizzleViews[cacheKey] = v;
		return v;
	}

	static std::map<uint64, SnapshotImage*> s_snapshots;

	static void InvalidateTexture(LatteTextureVk* tex)
	{
		if (!tex)
			return;
		for (auto& kv : s_snapshots)
		{
			if (kv.second && kv.second->cleanTex == tex)
			{
				kv.second->cleanValid = false;
				kv.second->cleanTex = nullptr;
				std::fill(kv.second->subClean.begin(), kv.second->subClean.end(), (uint8)0);
			}
		}
	}

	static void RecordColorAttachmentWrite(LatteTextureView* view)
	{
		if (!view || !view->baseTexture)
			return;
		auto* tex = static_cast<LatteTextureVk*>(view->baseTexture);
		tex->m_wyColorWriteGen++;
		if (WyR17Probes::IntervalEnabled()) [[unlikely]]
			WyR17Probes::IntervalTracker::Inst().OnWrite(tex);
		if (tex->depth <= 1 || s_snapshots.empty()) [[likely]]
			return;
		const uint32 firstMip = (uint32)std::max<sint32>(0, view->firstMip);
		const uint32 numMip = (uint32)std::max<sint32>(1, view->numMip);
		const uint32 firstSlice = (uint32)std::max<sint32>(0, view->firstSlice);
		const uint32 numSlice = (uint32)std::max<sint32>(1, view->numSlice);
		for (auto& kv : s_snapshots)
		{
			SnapshotImage* snap = kv.second;
			if (!snap || !snap->isArray || snap->cleanTex != tex || snap->subClean.empty())
				continue;
			const uint32 mEnd = std::min<uint32>(snap->mipLevels, firstMip + numMip);
			const uint32 sEnd = std::min<uint32>(snap->arrayLayers, firstSlice + numSlice);
			for (uint32 m = firstMip; m < mEnd; ++m)
			{
				const size_t row = (size_t)m * (size_t)snap->arrayLayers;
				for (uint32 sl = firstSlice; sl < sEnd; ++sl)
				{
					const size_t idx = row + (size_t)sl;
					if (idx < snap->subClean.size())
						snap->subClean[idx] = 0;
				}
			}
		}
	}

	static bool IsColorReadOnlyShadowEnabled()
	{
#ifdef __ANDROID__
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.colorshadow", p) > 0 && p[0] == '0')
				return false;
			return true;
		}();
		return s_enabled;
#else
		return true;
#endif
	}

	// Default-ON snapshot break for DIM_2D_ARRAY color attachment self-feedback (opt-out: debug.andwellu.arrayselfcopy=0).
	// Eliminates Vulkan feedback-loop UB when a draw renders to one slice/mip of a 2D array while sampling the same array.
	static bool IsArraySelfCopyEnabled()
	{
#ifdef __ANDROID__
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			const bool en = !(__system_property_get("debug.andwellu.arrayselfcopy", p) > 0 && p[0] == '0');
			cemuLog_log(LogType::Force, "AndWellU: arrayselfcopy={} (default ON, opt-out debug.andwellu.arrayselfcopy=0)", en ? 1u : 0u);
			return en;
		}();
		return s_enabled;
#else
		return true;
#endif
	}

	// R17 Step B (zero-behavior-change diagnostic counters, gated by debug.andwellu.r17diag=1)
	static bool IsR17DiagEnabled()
	{
#ifdef __ANDROID__
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			const bool en = (__system_property_get("debug.andwellu.r17diag", p) > 0 && p[0] == '1');
			cemuLog_log(LogType::Force, "AndWellU: r17diag={} (opt-in debug.andwellu.r17diag=1)", en ? 1u : 0u);
			return en;
		}();
		return s_enabled;
#else
		return false;
#endif
	}

	using R17Key = std::tuple<uint32, uint32, uint32, uint32, uint32>; // (physAddr, w, h, layers, mips)
	struct R17DriftBucket
	{
		uint64 shortcutTotal{ 0 };
		uint64 driftCount{ 0 };
		uint64 lastFr{ 0 };
		uint64 lastCleanWg{ 0 };
		uint64 lastCurWg{ 0 };
		uint32 lastSite{ 0 };
	};
	static std::map<R17Key, R17DriftBucket> s_r17Buckets;
	static uint64 s_r17ShortcutTotal = 0;
	static uint64 s_r17DriftTotal = 0;
	static uint64 s_r17SampleAfterWriteTotal = 0;
	static uint64 s_r17DriftLogCount = 0;
	static uint64 s_r17TrimWithSnap = 0;
	static uint64 s_r17TrimGpuDirty = 0;
	static void R17M3L2PreCopyDiff(VulkanRenderer* vkr, VkCommandBuffer cmdBuf, VkDevice device,
		VkPhysicalDevice physDev, VkImage srcImg, VkImage snapImg, bool snapHasContent,
		uint32_t w, uint32_t h, uint32_t addr, uint32_t curFr)
	{
		if (WyR17Probes::M3Mode() != 2 || !WyR17Probes::M3Tracker::Inst().ShouldSampleL2(addr, curFr))
			return;
		static constexpr uint32_t kDw = 64u, kDh = 36u;
		static constexpr VkDeviceSize kImgBytes = (VkDeviceSize)kDw * (VkDeviceSize)kDh * 4u;
		struct Scratch {
			bool tried = false, ready = false, pending = false, pendingFirstSnap = false;
			uint32_t pendingAddr = 0, pendingFr = 0;
			VkImage imgA = VK_NULL_HANDLE, imgB = VK_NULL_HANDLE;
			VkDeviceMemory memA = VK_NULL_HANDLE, memB = VK_NULL_HANDLE;
			VkBuffer buf = VK_NULL_HANDLE;
			VkDeviceMemory bufMem = VK_NULL_HANDLE;
			uint8_t* mapped = nullptr;
		};
		static Scratch s;
		auto findMem = [&](uint32_t bits, VkMemoryPropertyFlags req) -> uint32_t {
			VkPhysicalDeviceMemoryProperties mp{};
			vkGetPhysicalDeviceMemoryProperties(physDev, &mp);
			for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
				if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
			return UINT32_MAX;
		};
		// First harvest previous sample (guaranteed >=100 frames old -> GPU already completed)
		if (s.pending && s.mapped)
		{
			uint32_t changed = 0;
			if (s.pendingFirstSnap)
			{
				changed = kDw * kDh;
			}
			else
			{
				const uint8_t* pA = s.mapped;
				const uint8_t* pB = s.mapped + kImgBytes;
				for (uint32_t i = 0; i < kDw * kDh; ++i)
				{
					const uint8_t* a = pA + i * 4;
					const uint8_t* b = pB + i * 4;
					if (std::abs((int)a[0] - (int)b[0]) > 2 || std::abs((int)a[1] - (int)b[1]) > 2 ||
						std::abs((int)a[2] - (int)b[2]) > 2 || std::abs((int)a[3] - (int)b[3]) > 2)
						changed++;
				}
			}
			cemuLog_log(LogType::Force, "R17M3_DIFF fr={} addr={:08x} sampleSize=64x36 changedPixels={}/2304 changedPct={:.1f}% isFirstSnap={}",
				s.pendingFr, s.pendingAddr, changed, 100.0 * (double)changed / (double)(kDw * kDh), s.pendingFirstSnap ? 1 : 0);
			s.pending = false;
		}
		if (!s.tried)
		{
			s.tried = true;
			auto mkImg = [&](VkImage& img, VkDeviceMemory& mem) -> bool {
				VkImageCreateInfo ci{};
				ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
				ci.imageType = VK_IMAGE_TYPE_2D;
				ci.format = VK_FORMAT_R8G8B8A8_UNORM;
				ci.extent = { kDw, kDh, 1 };
				ci.mipLevels = 1; ci.arrayLayers = 1;
				ci.samples = VK_SAMPLE_COUNT_1_BIT;
				ci.tiling = VK_IMAGE_TILING_OPTIMAL;
				ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
				ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				if (vkCreateImage(device, &ci, nullptr, &img) != VK_SUCCESS) return false;
				VkMemoryRequirements mr{};
				vkGetImageMemoryRequirements(device, img, &mr);
				uint32_t mt = findMem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
				if (mt == UINT32_MAX) return false;
				VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt };
				if (vkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS) return false;
				return vkBindImageMemory(device, img, mem, 0) == VK_SUCCESS;
			};
			if (!mkImg(s.imgA, s.memA) || !mkImg(s.imgB, s.memB)) return;
			VkBufferCreateInfo bi{};
			bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
			bi.size = kImgBytes * 2u;
			bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			if (vkCreateBuffer(device, &bi, nullptr, &s.buf) != VK_SUCCESS) return;
			VkMemoryRequirements bmr{};
			vkGetBufferMemoryRequirements(device, s.buf, &bmr);
			uint32_t bmt = findMem(bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
			if (bmt == UINT32_MAX) return;
			VkMemoryAllocateInfo bai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size, bmt };
			if (vkAllocateMemory(device, &bai, nullptr, &s.bufMem) != VK_SUCCESS) return;
			if (vkBindBufferMemory(device, s.buf, s.bufMem, 0) != VK_SUCCESS) return;
			void* ptr = nullptr;
			if (vkMapMemory(device, s.bufMem, 0, kImgBytes * 2u, 0, &ptr) != VK_SUCCESS) return;
			s.mapped = (uint8_t*)ptr;
			s.ready = true;
		}
		if (!s.ready) return;
		(void)vkr;
		// Record read-only blit from src (TRANSFER_SRC_OPTIMAL) and old snap (TRANSFER_DST_OPTIMAL -> SRC -> DST) into scratch A/B
		VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		if (!snapHasContent)
		{
			s.pending = true; s.pendingFirstSnap = true; s.pendingAddr = addr; s.pendingFr = curFr;
			return;
		}
		VkImageMemoryBarrier pre[3]{};
		pre[0] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, snapImg, rng };
		pre[1] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s.imgA, rng };
		pre[2] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s.imgB, rng };
		vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 3, pre);

		VkImageBlit bl{};
		bl.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		bl.srcOffsets[1] = { (int32_t)w, (int32_t)h, 1 };
		bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		bl.dstOffsets[1] = { (int32_t)kDw, (int32_t)kDh, 1 };
		vkCmdBlitImage(cmdBuf, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.imgA, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
		vkCmdBlitImage(cmdBuf, snapImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.imgB, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);

		VkImageMemoryBarrier mid[3]{};
		mid[0] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, snapImg, rng };
		mid[1] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s.imgA, rng };
		mid[2] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, s.imgB, rng };
		vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 3, mid);

		VkBufferImageCopy bicA{}; bicA.bufferOffset = 0; bicA.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; bicA.imageExtent = { kDw, kDh, 1 };
		VkBufferImageCopy bicB{}; bicB.bufferOffset = kImgBytes; bicB.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; bicB.imageExtent = { kDw, kDh, 1 };
		vkCmdCopyImageToBuffer(cmdBuf, s.imgA, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf, 1, &bicA);
		vkCmdCopyImageToBuffer(cmdBuf, s.imgB, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf, 1, &bicB);

		s.pending = true; s.pendingFirstSnap = false; s.pendingAddr = addr; s.pendingFr = curFr;
	}

	static uint64 s_r17TrimSnapLogCount = 0;
	static uint32 s_r17LastSummaryFrame = 0;
	// s_r17BreakTsSlot / s_r17BreakTsCbId are defined near the top of this file (S1d: visible to S1c probe helpers)

	// R17 Step 2 (Round 130): zero-behavior-change writeGen breakdown profiler (debug.andwellu.r17wgprof=1)
	static bool IsR17WgProfEnabled()
	{
#ifdef __ANDROID__
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			const bool en = (__system_property_get("debug.andwellu.r17wgprof", p) > 0 && p[0] == '1');
			cemuLog_log(LogType::Force, "AndWellU: r17wgprof={} (opt-in debug.andwellu.r17wgprof=1)", en ? 1u : 0u);
			return en;
		}();
		return s_enabled;
#else
		return false;
#endif
	}

	using R17WgKey = std::tuple<uint32, uint32, uint32, uint32>; // (physAddr, w, h, layers)
	struct R17WgBucket
	{
		uint64 s1{ 0 };
		uint64 s2{ 0 };
	};
	static std::map<R17WgKey, R17WgBucket> s_r17WgBuckets;
	static uint64 s_r17WgTrueWr = 0;
	static uint64 s_r17WgFpNoPsOut = 0;
	static uint64 s_r17WgFpScissorEmpty = 0;
	static uint64 s_r17WgFpDupDraw = 0;
	static uint64 s_r17WgS1Recap = 0;
	static uint64 s_r17WgS2Recap = 0;
	static uint32 s_r17WgLastFrame = 0;
	static uint32 s_r17WgLastDrawCounter[8]{};
	static LatteTexture* s_r17WgLastDrawTex[8]{};

	static void R17WgMaybeDump()
	{
		const uint32 curFr = LatteGPUState.frameCounter;
		if (s_r17WgLastFrame != 0 && (curFr - s_r17WgLastFrame) < 300)
			return;
		const uint32 dFr = std::max<uint32>(1, curFr - s_r17WgLastFrame);
		s_r17WgLastFrame = curFr;
		const uint64 totWr = s_r17WgTrueWr + s_r17WgFpNoPsOut + s_r17WgFpScissorEmpty + s_r17WgFpDupDraw;
		cemuLog_log(LogType::Force, "AndWellU_R17WgProf: fr={} dFr={} totWr={} trueWr={} fpNoPsOut={} fpScissorEmpty={} fpDupDraw={} s1Recap={} s2Recap={} s1PerF={:.2f} s2PerF={:.2f}",
			curFr, dFr, totWr, s_r17WgTrueWr, s_r17WgFpNoPsOut, s_r17WgFpScissorEmpty, s_r17WgFpDupDraw,
			s_r17WgS1Recap, s_r17WgS2Recap, (double)s_r17WgS1Recap / (double)dFr, (double)s_r17WgS2Recap / (double)dFr);
		// Top 5 recapture textures
		std::vector<std::pair<uint64, std::pair<R17WgKey, R17WgBucket>>> ranked;
		ranked.reserve(s_r17WgBuckets.size());
		for (const auto& kv : s_r17WgBuckets)
			ranked.push_back({ kv.second.s1 + kv.second.s2, kv });
		std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		const size_t n = std::min<size_t>(5, ranked.size());
		for (size_t i = 0; i < n; ++i)
		{
			const auto& k = ranked[i].second.first;
			const auto& b = ranked[i].second.second;
			cemuLog_log(LogType::Force, "AndWellU_R17WgTop[{}]: fr={} addr={:08x} {}x{}x{} s1={} s2={} total={}",
				(uint32)i, curFr, std::get<0>(k), std::get<1>(k), std::get<2>(k), std::get<3>(k), b.s1, b.s2, b.s1 + b.s2);
		}
		s_r17WgTrueWr = 0;
		s_r17WgFpNoPsOut = 0;
		s_r17WgFpScissorEmpty = 0;
		s_r17WgFpDupDraw = 0;
		s_r17WgS1Recap = 0;
		s_r17WgS2Recap = 0;
		s_r17WgBuckets.clear();
	}

	static void R17WgNoteWrite(LatteTextureView* view, uint32 slot, uint8 psOutMask, bool scissorEmpty)
	{
		if (!IsR17WgProfEnabled() || !view || !view->baseTexture || slot >= 8)
			return;
		LatteTexture* tex = view->baseTexture;
		const uint32 dc = LatteGPUState.drawCallCounter;
		if ((psOutMask & (1u << slot)) == 0)
			s_r17WgFpNoPsOut++;
		else if (scissorEmpty)
			s_r17WgFpScissorEmpty++;
		else if (s_r17WgLastDrawCounter[slot] == dc && s_r17WgLastDrawTex[slot] == tex)
			s_r17WgFpDupDraw++;
		else
			s_r17WgTrueWr++;
		s_r17WgLastDrawCounter[slot] = dc;
		s_r17WgLastDrawTex[slot] = tex;
		R17WgMaybeDump();
	}

	static void R17WgNoteRecap(const LatteTextureVk* tex, uint32 site)
	{
		if (!IsR17WgProfEnabled() || !tex)
			return;
		const R17WgKey key{ tex->physAddress, (uint32)tex->width, (uint32)tex->height, (uint32)std::max<sint32>(1, tex->depth) };
		auto& b = s_r17WgBuckets[key];
		if (site == 1) { s_r17WgS1Recap++; b.s1++; }
		else if (site == 2) { s_r17WgS2Recap++; b.s2++; }
		R17WgMaybeDump();
	}

	// R17 Round 132: zero-behavior-change FBO shape x sampling mode probe (debug.andwellu.r17probe=1)
	static bool IsR17ProbeEnabled()
	{
#ifdef __ANDROID__
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			const bool en = (__system_property_get("debug.andwellu.r17probe", p) > 0 && p[0] == '1');
			cemuLog_log(LogType::Force, "AndWellU: r17probe={} (opt-in debug.andwellu.r17probe=1)", en ? 1u : 0u);
			return en;
		}();
		return s_enabled;
#else
		return false;
#endif
	}

	enum class R17SampleCls : uint8 { SimpleDirect = 0, SideEff = 1, EmptySpv = 2, OtherUv = 3 };
	struct R17ProbeRT
	{
		uint64 total{ 0 };
		uint64 s1{ 0 };
		uint64 s2{ 0 };
		uint64 subpassElig{ 0 };
		uint64 pingPongElig{ 0 };
		uint64 bothNo{ 0 };
		// FBO attributes
		uint64 cntMrt{ 0 };
		uint64 cntDepth{ 0 };
		uint64 cntBlend{ 0 };
		uint64 cntRop{ 0 };
		uint64 cntNonFs{ 0 };
		// Sampling mode
		uint64 smpSimple{ 0 };
		uint64 smpSideEff{ 0 };
		uint64 smpEmpty{ 0 };
		uint64 smpOther{ 0 };
		uint32 w{ 0 }, h{ 0 }, layers{ 0 };
	};
	static std::map<uint32, R17ProbeRT> s_r17ProbeRTs;
	static std::unordered_map<uint64, std::pair<R17SampleCls, const char*>> s_r17SampleCache;
	static std::map<std::string, uint64> s_r17SpvRejHist;
	static std::map<std::string, uint64> s_r17EvalRejHist;
	static uint32 s_r17ProbeLastFr = 0;

	static void R17ProbeNoteEvalRej(const char* reason, uint32 detail)
	{
		if (!IsR17ProbeEnabled())
			return;
		char buf[96]{};
		snprintf(buf, sizeof(buf), "%s:%u", reason ? reason : "null", detail);
		s_r17EvalRejHist[buf]++;
	}

	static void R17ProbeMaybeDump()
	{
		const uint32 curFr = LatteGPUState.frameCounter;
		if (s_r17ProbeLastFr != 0 && (curFr - s_r17ProbeLastFr) < 300)
			return;
		const uint32 dFr = std::max<uint32>(1, curFr - s_r17ProbeLastFr);
		s_r17ProbeLastFr = curFr;
		uint64 gTot = 0, gSub = 0, gPp = 0, gNo = 0;
		for (const auto& kv : s_r17ProbeRTs)
		{
			gTot += kv.second.total; gSub += kv.second.subpassElig;
			gPp += kv.second.pingPongElig; gNo += kv.second.bothNo;
		}
		if (gTot == 0)
			return;
		cemuLog_log(LogType::Force, "AndWellU_R17Probe: fr={} dFr={} total={} ({:.1f}/f) subpassElig={} ({:.1f}%) pingPongElig={} ({:.1f}%) bothNo={} ({:.1f}%)",
			curFr, dFr, gTot, (double)gTot / dFr,
			gSub, 100.0 * (double)gSub / gTot,
			gPp, 100.0 * (double)gPp / gTot,
			gNo, 100.0 * (double)gNo / gTot);
		for (const auto& kv : s_r17ProbeRTs)
		{
			const auto& r = kv.second;
			cemuLog_log(LogType::Force,
				"AndWellU_R17ProbeRT: fr={} addr={:08x} {}x{}x{} tot={}({:.1f}/f) s1={} s2={} sub={} pp={} no={} | mrt={} dep={} bld={} rop={} nonFs={} | smp(dir={} side={} empty={} oth={})",
				curFr, kv.first, r.w, r.h, r.layers, r.total, (double)r.total / dFr, r.s1, r.s2, r.subpassElig, r.pingPongElig, r.bothNo,
				r.cntMrt, r.cntDepth, r.cntBlend, r.cntRop, r.cntNonFs,
				r.smpSimple, r.smpSideEff, r.smpEmpty, r.smpOther);
		}
		if (!s_r17SpvRejHist.empty())
		{
			std::string s;
			for (const auto& kv : s_r17SpvRejHist) { s += kv.first + "=" + std::to_string(kv.second) + " "; }
			cemuLog_log(LogType::Force, "AndWellU_R17SpvRej: fr={} {}", curFr, s);
			s_r17SpvRejHist.clear();
		}
		if (!s_r17EvalRejHist.empty())
		{
			std::string s;
			for (const auto& kv : s_r17EvalRejHist) { s += kv.first + "=" + std::to_string(kv.second) + " "; }
			cemuLog_log(LogType::Force, "AndWellU_R17EvalRej: fr={} {}", curFr, s);
			s_r17EvalRejHist.clear();
		}
		s_r17ProbeRTs.clear();
	}

	static void R17ProbeRecordRecap(const LatteTextureVk* tex, CachedFBOVk* fbo, const VkDescriptorSetInfo* pixelDS,
		const PipelineInfo* pi, const VkViewport& vp, uint32 site)
	{
		if (!IsR17ProbeEnabled() || !tex || !fbo)
			return;
		auto& r = s_r17ProbeRTs[tex->physAddress];
		r.w = (uint32)tex->width;
		r.h = (uint32)tex->height;
		r.layers = (uint32)std::max<sint32>(1, tex->depth);
		r.total++;
		if (site == 1) r.s1++; else if (site == 2) r.s2++;

		uint32 colorCount = 0;
		for (uint32 i = 0; i < 8; ++i)
			if (fbo->colorBuffer[i].texture) colorCount++;
		const bool isMrt = (colorCount > 1);
		const bool hasDepth = (fbo->depthBuffer.texture != nullptr);
		const auto& lcr = LatteGPUState.contextNew;
		const bool blendOn = ((lcr.CB_COLOR_CONTROL.get_BLEND_MASK() & 1u) != 0u);
		const bool ropCopy = (lcr.CB_COLOR_CONTROL.get_ROP() == Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::COPY);
		const VkExtent2D ext = fbo->GetExtend();
		const bool isFs = (ext.width > 0 && ext.height > 0 &&
			std::fabs(std::fabs(vp.width) - (float)ext.width) < 1.0f &&
			std::fabs(std::fabs(vp.height) - (float)ext.height) < 1.0f);

		if (isMrt) r.cntMrt++;
		if (hasDepth) r.cntDepth++;
		if (blendOn) r.cntBlend++;
		if (!ropCopy) r.cntRop++;
		if (!isFs) r.cntNonFs++;

		R17SampleCls scls = R17SampleCls::EmptySpv;
		const char* sReason = "empty_spv";
		if (pixelDS && pi && pi->pixelShaderVk)
		{
			uint32 tbBind = 0xFFFFFFFFu;
			for (const auto& tb : pixelDS->wyTexBindings)
				if (tb.baseTexture == tex) { tbBind = tb.binding; break; }
			const uint64 psHash = pi->pixelShader ? pi->pixelShader->baseHash : 0ULL;
			const uint64 cKey = (psHash ^ ((uint64)tbBind * 0x9e3779b97f4a7c15ULL));
			auto cit = s_r17SampleCache.find(cKey);
			if (cit != s_r17SampleCache.end())
			{
				scls = cit->second.first;
				sReason = cit->second.second;
			}
			else
			{
				const auto& spv = pi->pixelShaderVk->GetWySubpassSpv();
				if (spv.empty() || tbBind == 0xFFFFFFFFu)
				{
					scls = R17SampleCls::EmptySpv;
					sReason = spv.empty() ? "empty_spv" : "no_bind";
				}
				else
				{
					uint32 uvLoc = 0;
					const char* rr = nullptr;
					if (WySubpassPp::AnalyzeFragSimpleSample(spv, tbBind, uvLoc, &rr))
					{
						scls = R17SampleCls::SimpleDirect;
						sReason = "ok";
					}
					else if (rr && strcmp(rr, "side_eff") == 0)
					{
						scls = R17SampleCls::SideEff;
						sReason = "side_eff";
					}
					else
					{
						scls = R17SampleCls::OtherUv;
						sReason = rr ? rr : "other";
					}
				}
				s_r17SampleCache[cKey] = { scls, sReason };
			}
		}

		if (scls == R17SampleCls::SimpleDirect) r.smpSimple++;
		else if (scls == R17SampleCls::SideEff) r.smpSideEff++;
		else if (scls == R17SampleCls::EmptySpv) r.smpEmpty++;
		else { r.smpOther++; s_r17SpvRejHist[sReason]++; }

		const bool fboOk = (!isMrt && !hasDepth && !blendOn && ropCopy && isFs && tex->depth <= 1);
		if (fboOk && scls == R17SampleCls::SimpleDirect) r.subpassElig++;
		else if (fboOk) r.pingPongElig++;
		else r.bothNo++;

		R17ProbeMaybeDump();
	}

	// R17 Round 133: producer-vs-consumer reconciliation probe (debug.andwellu.r17reconcile=1, zero behavior change)
	static bool IsR17RecEnabled()
	{
#ifdef __ANDROID__
		static const bool s_en = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			const bool en = (__system_property_get("debug.andwellu.r17reconcile", p) > 0 && p[0] == '1');
			cemuLog_log(LogType::Force, "AndWellU: r17reconcile={} (opt-in debug.andwellu.r17reconcile=1)", en ? 1u : 0u);
			return en;
		}();
		return s_en;
#else
		return false;
#endif
	}

	struct R17ProdInfo
	{
		CachedFBOVk* fbo{ nullptr };
		uint64 cmdBufId{ 0 };
		uint64 writeGen{ 0 };
		uint64 psHash{ 0 };
		uint64 vsHash{ 0 };
		uint32 fr{ 0 };
		uint32 slot{ 0 };
		uint32 colorCount{ 0 };
		uint32 physAddr{ 0 };
		sint32 firstMip{ 0 }, numMip{ 1 }, firstSlice{ 0 }, numSlice{ 1 };
		bool hasDepth{ false };
		bool blendOn{ false };
		bool valid{ false };
	};

	struct R17RecRT
	{
		uint64 total{ 0 }, trueSame{ 0 }, aliasDisj{ 0 }, crossPass{ 0 }, noRec{ 0 };
		uint64 prodMrt{ 0 }, prodDep{ 0 }, prodBld{ 0 }, prodSingleNoDep{ 0 };
		uint64 smpDir{ 0 }, smpSide{ 0 }, smpEmpty{ 0 }, smpOth{ 0 };
		uint32 w{ 0 }, h{ 0 }, layers{ 0 };
	};

	static std::unordered_map<const LatteTexture*, R17ProdInfo> s_r17ProdMap;
	static std::map<uint32, R17RecRT> s_r17RecRTs;
	static std::map<std::string, uint64> s_r17RecSpvRej;
	static uint32 s_r17RecLastFr = 0;
	static uint32 s_r17ChainLoggedMask = 0; // bit 0=trueSame, 1=aliasDisj, 2=crossPass

	static void R17RecRecordWrite(LatteTextureView* view, CachedFBOVk* fbo, uint32 slot, uint64 cmdBufId, const PipelineInfo* pi)
	{
		if (!IsR17RecEnabled() || !view || !view->baseTexture || !fbo)
			return;
		auto* tex = static_cast<LatteTextureVk*>(view->baseTexture);
		uint32 cc = 0;
		for (uint32 i = 0; i < 8; ++i)
			if (fbo->colorBuffer[i].texture) cc++;
		R17ProdInfo info{};
		info.fbo = fbo;
		info.cmdBufId = cmdBufId;
		info.writeGen = tex->m_wyColorWriteGen;
		info.psHash = (pi && pi->pixelShader) ? pi->pixelShader->baseHash : 0ULL;
		info.vsHash = (pi && pi->vertexShader) ? pi->vertexShader->baseHash : 0ULL;
		info.fr = LatteGPUState.frameCounter;
		info.slot = slot;
		info.colorCount = cc;
		info.physAddr = tex->physAddress;
		info.firstMip = view->firstMip;
		info.numMip = std::max<sint32>(1, view->numMip);
		info.firstSlice = view->firstSlice;
		info.numSlice = std::max<sint32>(1, view->numSlice);
		info.hasDepth = (fbo->depthBuffer.texture != nullptr);
		info.blendOn = ((LatteGPUState.contextNew.CB_COLOR_CONTROL.get_BLEND_MASK() & 1u) != 0u);
		info.valid = true;
		s_r17ProdMap[tex] = info;
	}

	static void R17RecMaybeDump()
	{
		const uint32 curFr = LatteGPUState.frameCounter;
		if (s_r17RecLastFr != 0 && (curFr - s_r17RecLastFr) < 300)
			return;
		const uint32 dFr = std::max<uint32>(1, curFr - s_r17RecLastFr);
		s_r17RecLastFr = curFr;
		uint64 gTot = 0, gTrue = 0, gAlias = 0, gCross = 0, gNo = 0;
		for (const auto& kv : s_r17RecRTs)
		{
			gTot += kv.second.total; gTrue += kv.second.trueSame;
			gAlias += kv.second.aliasDisj; gCross += kv.second.crossPass; gNo += kv.second.noRec;
		}
		if (gTot == 0)
			return;
		cemuLog_log(LogType::Force,
			"AndWellU_R17Rec: fr={} dFr={} tot={}({:.1f}/f) trueSame={}({:.1f}%) aliasDisj={}({:.1f}%) crossPass={}({:.1f}%) noRec={}({:.1f}%)",
			curFr, dFr, gTot, (double)gTot / dFr,
			gTrue, 100.0 * gTrue / gTot, gAlias, 100.0 * gAlias / gTot,
			gCross, 100.0 * gCross / gTot, gNo, 100.0 * gNo / gTot);
		for (const auto& kv : s_r17RecRTs)
		{
			const auto& r = kv.second;
			cemuLog_log(LogType::Force,
				"AndWellU_R17RecRT: fr={} addr={:08x} {}x{}x{} tot={}({:.1f}/f) true={} alias={} cross={} noRec={} | prod(mrt={} dep={} bld={} singleNoDep={}) | smp(dir={} side={} empty={} oth={})",
				curFr, kv.first, r.w, r.h, r.layers, r.total, (double)r.total / dFr,
				r.trueSame, r.aliasDisj, r.crossPass, r.noRec,
				r.prodMrt, r.prodDep, r.prodBld, r.prodSingleNoDep,
				r.smpDir, r.smpSide, r.smpEmpty, r.smpOth);
		}
		if (!s_r17RecSpvRej.empty())
		{
			std::string s;
			for (const auto& kv : s_r17RecSpvRej) s += kv.first + "=" + std::to_string(kv.second) + " ";
			cemuLog_log(LogType::Force, "AndWellU_R17RecSpvRej: fr={} {}", curFr, s);
			s_r17RecSpvRej.clear();
		}
		s_r17RecRTs.clear();
	}

	static void R17RecRecordRecap(const LatteTextureVk* tex, CachedFBOVk* snapCleanFbo, CachedFBOVk* consFbo,
		uint64 curCbId, const VkDescriptorSetInfo* pixelDS, const PipelineInfo* pi, uint32 site)
	{
		if (!IsR17RecEnabled() || !tex)
			return;
		auto& r = s_r17RecRTs[tex->physAddress];
		r.w = (uint32)tex->width; r.h = (uint32)tex->height; r.layers = (uint32)std::max<sint32>(1, tex->depth);
		r.total++;

		const LatteTextureView* consView = nullptr;
		uint32 consBind = 0xFFFFFFFFu;
		if (pixelDS)
		{
			for (const auto& tb : pixelDS->wyTexBindings)
			{
				if (tb.baseTexture == tex) { consView = tb.view; consBind = tb.binding; break; }
			}
		}
		R17SampleCls scls = R17SampleCls::EmptySpv;
		const char* sReason = "empty_spv";
		if (pixelDS && pi && pi->pixelShaderVk && consBind != 0xFFFFFFFFu)
		{
			const uint64 psHash = pi->pixelShader ? pi->pixelShader->baseHash : 0ULL;
			const uint64 cKey = (psHash ^ ((uint64)consBind * 0x9e3779b97f4a7c15ULL));
			auto cit = s_r17SampleCache.find(cKey);
			if (cit != s_r17SampleCache.end())
			{
				scls = cit->second.first; sReason = cit->second.second;
			}
			else
			{
				const auto& spv = pi->pixelShaderVk->GetWySubpassSpv();
				if (spv.empty()) { scls = R17SampleCls::EmptySpv; sReason = "empty_spv"; }
				else
				{
					uint32 uvLoc = 0; const char* rr = nullptr;
					if (WySubpassPp::AnalyzeFragSimpleSample(spv, consBind, uvLoc, &rr)) { scls = R17SampleCls::SimpleDirect; sReason = "ok"; }
					else if (rr && strcmp(rr, "side_eff") == 0) { scls = R17SampleCls::SideEff; sReason = "side_eff"; }
					else { scls = R17SampleCls::OtherUv; sReason = rr ? rr : "other"; }
				}
				s_r17SampleCache[cKey] = { scls, sReason };
			}
		}
		if (scls == R17SampleCls::SimpleDirect) r.smpDir++;
		else if (scls == R17SampleCls::SideEff) r.smpSide++;
		else if (scls == R17SampleCls::EmptySpv) r.smpEmpty++;
		else { r.smpOth++; s_r17RecSpvRej[sReason]++; }

		auto it = s_r17ProdMap.find(tex);
		if (it == s_r17ProdMap.end() || !it->second.valid)
		{
			r.noRec++;
			R17RecMaybeDump();
			return;
		}
		const R17ProdInfo& p = it->second;
		if (p.colorCount > 1) r.prodMrt++;
		if (p.hasDepth) r.prodDep++;
		if (p.blendOn) r.prodBld++;
		if (p.colorCount == 1 && !p.hasDepth && !p.blendOn) r.prodSingleNoDep++;

		const sint32 cFm = consView ? consView->firstMip : 0;
		const sint32 cNm = consView ? std::max<sint32>(1, consView->numMip) : 1;
		const sint32 cFs = consView ? consView->firstSlice : 0;
		const sint32 cNs = consView ? std::max<sint32>(1, consView->numSlice) : 1;
		const uint32 cPhys = consView && consView->baseTexture ? consView->baseTexture->physAddress : tex->physAddress;
		const bool mipOv = !(cFm + cNm <= p.firstMip || p.firstMip + p.numMip <= cFm);
		const bool slOv = !(cFs + cNs <= p.firstSlice || p.firstSlice + p.numSlice <= cFs);

		int clsBit = 0; const char* clsName = "TRUE_SAME";
		if (p.fbo != snapCleanFbo || p.cmdBufId != curCbId)
		{
			r.crossPass++; clsBit = 2; clsName = "CROSS_PASS";
		}
		else if (p.physAddr != cPhys || !mipOv || !slOv)
		{
			r.aliasDisj++; clsBit = 1; clsName = "ALIAS_DISJ";
		}
		else
		{
			r.trueSame++; clsBit = 0; clsName = "TRUE_SAME";
		}

		if ((s_r17ChainLoggedMask & (1u << clsBit)) == 0 && r.total >= 10)
		{
			s_r17ChainLoggedMask |= (1u << clsBit);
			uint32 consCc = 0;
			if (consFbo) for (uint32 i = 0; i < 8; ++i) if (consFbo->colorBuffer[i].texture) consCc++;
			cemuLog_log(LogType::Force,
				"AndWellU_R17Chain[{}]: site={} prod(fr={} slot={} fbo={:x} c={} d={} b={} phys={:08x} m={}+{} sl={}+{} ps={:016x}) -> cons(fr={} bind={} fbo={:x} c={} d={} phys={:08x} m={}+{} sl={}+{} ps={:016x} smp={})",
				clsName, site,
				p.fr, p.slot, (uintptr_t)p.fbo & 0xFFFFFu, p.colorCount, p.hasDepth ? 1 : 0, p.blendOn ? 1 : 0,
				p.physAddr, p.firstMip, p.numMip, p.firstSlice, p.numSlice, p.psHash,
				LatteGPUState.frameCounter, consBind, (uintptr_t)consFbo & 0xFFFFFu, consCc, (consFbo && consFbo->depthBuffer.texture) ? 1 : 0,
				cPhys, cFm, cNm, cFs, cNs, (pi && pi->pixelShader) ? pi->pixelShader->baseHash : 0ULL, sReason);
		}
		R17RecMaybeDump();
	}

	static void R17MaybeLogSummary()
	{
		const uint32 curFr = LatteGPUState.frameCounter;
		if (s_r17LastSummaryFrame != 0 && (curFr - s_r17LastSummaryFrame) < 300)
			return;
		s_r17LastSummaryFrame = curFr;
		cemuLog_log(LogType::Force, "AndWellU_R17Diag: fr={} shortcut={} sameFboShortcutWithDrift={} sampleAfterWriteInPass={} trimWithSnap={} trimGpuDirty={} buckets={}",
			curFr, s_r17ShortcutTotal, s_r17DriftTotal, s_r17SampleAfterWriteTotal, s_r17TrimWithSnap, s_r17TrimGpuDirty, (uint32)s_r17Buckets.size());
		for (const auto& kv : s_r17Buckets)
		{
			if (kv.second.driftCount == 0)
				continue;
			const auto& k = kv.first;
			cemuLog_log(LogType::Force, "AndWellU_R17Bucket: fr={} addr={:08x} {}x{}x{} mips={} drift={} total={} lastFr={} cleanWg={} curWg={} site={}",
				curFr, std::get<0>(k), std::get<1>(k), std::get<2>(k), std::get<3>(k), std::get<4>(k),
				kv.second.driftCount, kv.second.shortcutTotal, kv.second.lastFr, kv.second.lastCleanWg, kv.second.lastCurWg, kv.second.lastSite);
		}
	}

	static void R17RecordShortcut(const LatteTextureVk* tex, uint64 cleanWriteGen, bool isDrift, uint32 site)
	{
		if (!tex || !IsR17DiagEnabled())
			return;
		s_r17ShortcutTotal++;
		const R17Key key{ tex->physAddress, (uint32)tex->width, (uint32)tex->height, (uint32)std::max<sint32>(1, tex->depth), (uint32)std::max<sint32>(1, tex->mipLevels) };
		auto& b = s_r17Buckets[key];
		b.shortcutTotal++;
		if (isDrift)
		{
			s_r17DriftTotal++;
			s_r17SampleAfterWriteTotal++;
			b.driftCount++;
			b.lastFr = LatteGPUState.frameCounter;
			b.lastCleanWg = cleanWriteGen;
			b.lastCurWg = tex->m_wyColorWriteGen;
			b.lastSite = site;
			const uint64 n = ++s_r17DriftLogCount;
			if (n <= 20 || (n % 200) == 0)
			{
				cemuLog_log(LogType::Force, "AndWellU_R17Drift[{}]: fr={} site={} addr={:08x} {}x{}x{} mips={} cleanWg={} curWg={}",
					n, LatteGPUState.frameCounter, site, tex->physAddress, tex->width, tex->height, std::max<sint32>(1, tex->depth), std::max<sint32>(1, tex->mipLevels), cleanWriteGen, tex->m_wyColorWriteGen);
			}
		}
		R17MaybeLogSummary();
	}

	static void R17NoteTrimTexture(const LatteTexture* tex, bool isGpuDirty)
	{
		if (!tex || !IsR17DiagEnabled())
			return;
		if (isGpuDirty)
			s_r17TrimGpuDirty++;
		bool hasLiveSnap = false;
		for (auto& kv : s_snapshots)
		{
			if (kv.second && kv.second->cleanValid && kv.second->cleanTex == tex)
			{
				hasLiveSnap = true;
				break;
			}
		}
		if (hasLiveSnap)
		{
			s_r17TrimWithSnap++;
			const uint64 n = ++s_r17TrimSnapLogCount;
			if (n <= 20)
			{
				cemuLog_log(LogType::Force, "AndWellU_R17TrimSnap[{}]: fr={} addr={:08x} {}x{}x{} mips={} gpuDirty={}",
					n, LatteGPUState.frameCounter, tex->physAddress, tex->width, tex->height, std::max<sint32>(1, tex->depth), std::max<sint32>(1, tex->mipLevels), isGpuDirty ? 1u : 0u);
			}
		}
		R17MaybeLogSummary();
	}

	static bool IsEnabled()
	{
#ifdef __ANDROID__
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.selfsnap", p) > 0 && p[0] == '0')
				return false;
			return true;
		}();
		return s_enabled;
#else
		return true;
#endif
	}
}

void AndWellU_R17NoteTrim(const LatteTexture* tex, bool isGpuDirty)
{
	AndWellUSelfFeedback::R17NoteTrimTexture(tex, isGpuDirty);
}

struct WyD720SnapshotResource
{
	uint64_t uid{};
	VkImage image{ VK_NULL_HANDLE };
	VkDeviceMemory memory{ VK_NULL_HANDLE };
	VkImageView view{ VK_NULL_HANDLE };
	VkImageLayout layout{ VK_IMAGE_LAYOUT_UNDEFINED };
};

void VulkanRenderer::wyD720DestroySnapshotResource(WyD720SnapshotResource* res)
{
	if (!res)
		return;
	if (res->view != VK_NULL_HANDLE)
		vkDestroyImageView(m_logicalDevice, res->view, nullptr);
	if (res->image != VK_NULL_HANDLE)
		vkDestroyImage(m_logicalDevice, res->image, nullptr);
	if (res->memory != VK_NULL_HANDLE)
		vkFreeMemory(m_logicalDevice, res->memory, nullptr);
	delete res;
}

void VulkanRenderer::wyD720Shutdown()
{
	if (m_wyD720Shutdown)
		return;
	m_wyD720Shutdown = true;
	m_wyDeferredSnapshotFree.Clear([&](WyD720SnapshotResource* res) {
		wyD720DestroySnapshotResource(res);
	});
	for (auto& it : m_wyD720SnapshotResources)
		wyD720DestroySnapshotResource(it.second);
	m_wyD720SnapshotResources.clear();
	m_wyD720SnapshotBook.Clear();
}

void VulkanRenderer::wyD720RetireSnapshot(uint64_t uid)
{
	if (uid == 0 || m_wyD720Shutdown)
		return;
	auto it = m_wyD720SnapshotResources.find(uid);
	if (it == m_wyD720SnapshotResources.end())
		return;
	m_wyDeferredSnapshotFree.Push(it->second, GetCurrentCommandBufferId());
	m_wyD720SnapshotResources.erase(it);
}

void VulkanRenderer::wyD720OnTextureDestroyed(LatteTextureVk* texture)
{
	if (m_wyD720Shutdown || !texture || texture->wyD720TextureId == 0)
		return;
	auto released = m_wyD720SnapshotBook.ReleaseTexture(texture->wyD720TextureId);
	for (const auto& entry : released)
		wyD720RetireSnapshot(entry.uid);
}

VkDescriptorSet VulkanRenderer::wy_getDepth720SnapshotDS(VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex)
{
	using namespace AndWellUSelfFeedback;
	if (!pixelDS || !targetTex || !AndWellUSelfFeedback::IsEnabled() || !WyPerf_Depth720CopyEnabled())
		return VK_NULL_HANDLE;
	// OE403 V3.2: this shadow path barriers/copies DEPTH_BIT only, which is valid only for a
	// depth-only target; combined depth/stencil targets stay on the conservative non-shadow path.
	if (targetTex->hasStencil || (targetTex->GetImageAspect() & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != VK_IMAGE_ASPECT_DEPTH_BIT)
		return VK_NULL_HANDLE;

	sint32 l_effW = 0, l_effH = 0;
	targetTex->GetEffectiveSize(l_effW, l_effH, 0);
	const uint32 targetW = (uint32)std::max(1, l_effW);
	const uint32 targetH = (uint32)std::max(1, l_effH);
	const VkFormat targetFormat = targetTex->GetFormat();
	if (targetW != 1280 || targetH != 720 || targetFormat == VK_FORMAT_UNDEFINED)
		return VK_NULL_HANDLE;
	VkFormatProperties l_fmtProps{};
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, targetFormat, &l_fmtProps);
	const VkFormatFeatureFlags l_req = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
	if ((l_fmtProps.optimalTilingFeatures & l_req) != l_req)
	{
		static uint32 l_wyFmtFailLogs = 0;
		if (l_wyFmtFailLogs < 4)
		{
			l_wyFmtFailLogs++;
			cemuLog_log(LogType::Force, "AndWellU: depth720 snapshot unsupported format {} features=0x{:x} req=0x{:x}", (int)targetFormat, (uint32)l_fmtProps.optimalTilingFeatures, (uint32)l_req);
		}
		return VK_NULL_HANDLE;
	}

	// All bindings to the depth target in this pixel DS must use the full single-mip/slice 2D view
	// and agree on the sampler component swizzle (the snapshot view preserves that swizzle).
	uint32 l_depthSwizzle = 0;
	LatteTextureViewVk* l_depthView = nullptr;
	bool l_hasDepthSwizzle = false;
	for (auto& tb : pixelDS->wyTexBindings)
	{
		if (tb.baseTexture != targetTex)
			continue;
		if (!tb.view)
			return VK_NULL_HANDLE;
		if (tb.view->firstMip != 0 || tb.view->numMip != 1 || tb.view->firstSlice != 0 || tb.view->numSlice != 1 ||
			tb.view->format != targetTex->format || tb.view->dim != Latte::E_DIM::DIM_2D)
			return VK_NULL_HANDLE;
		VKRObjectTextureView* l_dv = tb.view->GetSamplerView(tb.samplerSwizzle);
		if (!l_dv || l_dv->m_textureImageView != tb.imageInfo.imageView)
			return VK_NULL_HANDLE;
		const uint32 l_sw = tb.samplerSwizzle & 0x0FFF0000;
		if (!l_hasDepthSwizzle)
		{
			l_hasDepthSwizzle = true;
			l_depthSwizzle = l_sw;
			l_depthView = tb.view;
		}
		else if (l_sw != l_depthSwizzle)
			return VK_NULL_HANDLE;
	}
	if (!l_hasDepthSwizzle || !l_depthView)
		return VK_NULL_HANDLE;

	if (!targetTex->wyD720Tracked)
		targetTex->wyD720InitTracking();
	if (!targetTex->wyD720Tracked || targetTex->wyD720WriteGen.empty())
		return VK_NULL_HANDLE;

	// Flush deferred clears first (may bump the texture generation), then include any unknown engine
	// content write/update events in the shared write generation before reading it for this snapshot.
	wyFlushClearsIfSampled();
	targetTex->wyD720ShadowCheckEvents();
	targetTex->wyD720CheckAliases(targetTex->GetSliceMipArrayEntry(0, 0));
	if (targetTex->reloadFromDynamicTextures)
		return VK_NULL_HANDLE;
	const uint64_t l_currentGen = targetTex->wyD720WriteGen[0];

	const AndWellUD720::SnapshotKey l_snapKey{ targetTex->wyD720TextureId, (uint32)m_commandBufferIndex, l_depthSwizzle };
	auto l_acq = m_wyD720SnapshotBook.Acquire(l_snapKey, l_currentGen);
	for (const auto& l_ev : l_acq.evicted)
		wyD720RetireSnapshot(l_ev.uid);
	const uint64_t l_snapUid = l_acq.entry.uid;

	WyD720SnapshotResource* res = nullptr;
	auto l_resIt = m_wyD720SnapshotResources.find(l_snapUid);
	if (l_resIt != m_wyD720SnapshotResources.end())
		res = l_resIt->second;
	bool l_createdResource = false;
	if (!res)
	{
		res = new WyD720SnapshotResource();
		res->uid = l_snapUid;
		VkImageCreateInfo imageInfo{};
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
		imageInfo.format = targetFormat;
		imageInfo.extent = { targetW, targetH, 1 };
		imageInfo.mipLevels = 1;
		imageInfo.arrayLayers = 1;
		imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		WyS1eLogSnapImg(imageInfo, "depth720");
		if (vkCreateImage(m_logicalDevice, &imageInfo, nullptr, &res->image) != VK_SUCCESS)
		{
			cemuLog_log(LogType::Force, "AndWellU: depth720 shadow image creation failed ({}x{} fmt={})", targetW, targetH, (int)targetFormat);
			delete res;
			return VK_NULL_HANDLE;
		}
		G2B::ImageCreate((uint64_t)(uintptr_t)res->image, (uint32_t)Latte::E_DIM::DIM_2D, 0, (uint32_t)targetFormat,
			(uint32_t)targetW, (uint32_t)targetH, 1, 1, 1, 1, (uint32_t)VK_IMAGE_TILING_OPTIMAL,
			(uint32_t)(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT), 0, 1, 0, 0, 0);
		VkMemoryRequirements memRequirements{};
		vkGetImageMemoryRequirements(m_logicalDevice, res->image, &memRequirements);
		uint32 memIndex = 0;
		if (!memoryManager->FindMemoryType(memRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memIndex))
		{
			vkDestroyImage(m_logicalDevice, res->image, nullptr);
			delete res;
			return VK_NULL_HANDLE;
		}
		VkMemoryAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = memRequirements.size;
		allocInfo.memoryTypeIndex = memIndex;
		if (vkAllocateMemory(m_logicalDevice, &allocInfo, nullptr, &res->memory) != VK_SUCCESS)
		{
			vkDestroyImage(m_logicalDevice, res->image, nullptr);
			delete res;
			return VK_NULL_HANDLE;
		}
		vkBindImageMemory(m_logicalDevice, res->image, res->memory, 0);
		VkImageViewCreateInfo viewInfo{};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = res->image;
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.format = targetFormat;
		viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		viewInfo.subresourceRange.baseMipLevel = 0;
		viewInfo.subresourceRange.levelCount = 1;
		viewInfo.subresourceRange.baseArrayLayer = 0;
		viewInfo.subresourceRange.layerCount = 1;
		viewInfo.components = l_depthView->wyGetSamplerComponentMapping(l_depthSwizzle);
		if (vkCreateImageView(m_logicalDevice, &viewInfo, nullptr, &res->view) != VK_SUCCESS)
		{
			vkFreeMemory(m_logicalDevice, res->memory, nullptr);
			vkDestroyImage(m_logicalDevice, res->image, nullptr);
			delete res;
			return VK_NULL_HANDLE;
		}
		G2B::ViewCreate((uint64_t)(uintptr_t)res->view, (uint64_t)(uintptr_t)res->image,
			(uint32_t)VK_IMAGE_VIEW_TYPE_2D, (uint32_t)targetFormat, (uint32_t)VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1);
		res->layout = VK_IMAGE_LAYOUT_UNDEFINED;
		m_wyD720SnapshotResources.emplace(l_snapUid, res);
		l_createdResource = true;
	}
	const bool l_needsCopy = l_acq.needsCopy || l_createdResource;

	// Build (or rebuild) the shadow descriptor set that binds this snapshot for the self-sampled units.
	// wyShadowSnapKey stores the snapshot uid for depth, so a recreated/evicted snapshot can never
	// reuse a stale descriptor set that still points at the old VkImageView.
	// Capture pp-alt bindings other than the snapshot target so stale descriptor sets are rebuilt
	// whenever a secondary pp mirror view or generation changes.
	std::vector<uint64> l_shadowPpSig;
	for (const auto& tb : pixelDS->wyTexBindings)
	{
		if (!tb.baseTexture || tb.baseTexture == targetTex || !tb.baseTexture->WyIsPpAltActive())
			continue;
		auto* ppv = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
		l_shadowPpSig.push_back((uint64)tb.binding);
		l_shadowPpSig.push_back((uint64)(uintptr_t)tb.baseTexture);
		l_shadowPpSig.push_back(tb.baseTexture->WyGetPpFlipGen());
		l_shadowPpSig.push_back((uint64)tb.samplerSwizzle);
		l_shadowPpSig.push_back((uint64)(uintptr_t)(ppv ? ppv->m_textureImageView : VK_NULL_HANDLE));
		l_shadowPpSig.push_back((uint64)tb.baseTexture->GetSampledLayout());
	}
	if (pixelDS->wyShadowDS == VK_NULL_HANDLE || pixelDS->wyShadowTarget != targetTex || pixelDS->wyShadowSnapKey != l_snapUid ||
		pixelDS->wyShadowPpSig != l_shadowPpSig ||
		(pixelDS->wyMirrorDS != VK_NULL_HANDLE && pixelDS->wyShadowMirrorDS == VK_NULL_HANDLE))
	{
		pixelDS->wyShadowSnapKey = l_snapUid;
		pixelDS->wyShadowPpSig = l_shadowPpSig;
		if (pixelDS->wyShadowDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(pixelDS->wyShadowDS);
			pixelDS->wyShadowDS = VK_NULL_HANDLE;
		}
		if (pixelDS->wyShadowMirrorDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(pixelDS->wyShadowMirrorDS);
			pixelDS->wyShadowMirrorDS = VK_NULL_HANDLE;
			pixelDS->wyShadowMirrorTarget = nullptr;
			pixelDS->wyContentEpoch++;
		}
		VkDescriptorSetLayout dsl = pixelDS->pipeline_info->m_vkrObjPipeline->m_pixelDSL;
		auto buildShadowFrom = [&](VkDescriptorSet src) -> VkDescriptorSet
		{
			VkDescriptorSetAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			allocInfo.descriptorPool = m_descriptorPool;
			allocInfo.descriptorSetCount = 1;
			allocInfo.pSetLayouts = &dsl;
			VkDescriptorSet shadow = VK_NULL_HANDLE;
			if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &shadow) != VK_SUCCESS)
				return VK_NULL_HANDLE;
			G2B::DsAlloc((uint64_t)(uintptr_t)shadow, (uint32_t)LatteConst::ShaderType::Pixel);
			std::vector<VkCopyDescriptorSet> copies;
			copies.reserve(pixelDS->wyBindings.size());
			for (uint32 b : pixelDS->wyBindings)
			{
				VkCopyDescriptorSet c{};
				c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
				c.srcSet = src;
				c.srcBinding = b;
				c.srcArrayElement = 0;
				c.dstSet = shadow;
				c.dstBinding = b;
				c.dstArrayElement = 0;
				c.descriptorCount = 1;
				copies.push_back(c);
			}
			if (!copies.empty())
				vkUpdateDescriptorSets(m_logicalDevice, 0, nullptr, (uint32)copies.size(), copies.data());
				G2B::DsUpdate((uint64_t)(uintptr_t)shadow, 0, (uint32_t)copies.size());
			std::vector<VkDescriptorImageInfo> overriddenInfos;
			std::vector<uint32> overriddenBindings;
			for (auto& tb : pixelDS->wyTexBindings)
			{
				VkDescriptorImageInfo ii = tb.imageInfo;
				if (tb.baseTexture == targetTex)
				{
					ii.imageView = res->view;
					ii.imageLayout = targetTex->GetSampledLayout();
				}
				else if (tb.baseTexture && tb.baseTexture->WyIsPpAltActive())
				{
					auto* ppv = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
					if (!ppv)
					{
						wyReleaseDescriptorSetLater(shadow);
						return VK_NULL_HANDLE;
					}
					ppv->flagForCurrentCommandBuffer();
					if (auto* po = tb.baseTexture->WyGetPpTexObj())
						po->flagForCurrentCommandBuffer();
					ii.imageView = ppv->m_textureImageView;
					ii.imageLayout = tb.baseTexture->GetSampledLayout();
				}
				else
				{
					continue;
				}
				overriddenInfos.push_back(ii);
				overriddenBindings.push_back(tb.binding);
			}
			if (!overriddenBindings.empty())
			{
				std::vector<VkWriteDescriptorSet> writes(overriddenBindings.size());
				for (size_t i = 0; i < overriddenBindings.size(); i++)
				{
					writes[i] = {};
					writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[i].dstSet = shadow;
					writes[i].dstBinding = overriddenBindings[i];
					writes[i].dstArrayElement = 0;
					writes[i].descriptorCount = 1;
					writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					writes[i].pImageInfo = &overriddenInfos[i];
				}
				vkUpdateDescriptorSets(m_logicalDevice, (uint32)writes.size(), writes.data(), 0, nullptr);
				G2B::DsUpdate((uint64_t)(uintptr_t)shadow, (uint32_t)writes.size(), 0);
			}
			return shadow;
		};
		VkDescriptorSet shadow = buildShadowFrom(pixelDS->m_vkObjDescriptorSet->descriptorSet);
		if (shadow == VK_NULL_HANDLE)
			return VK_NULL_HANDLE;
		pixelDS->wyShadowDS = shadow;
		pixelDS->wyShadowTarget = targetTex;
		pixelDS->wyContentEpoch++;
		VkDescriptorSet mirrorSrc = wyEnsureMirrorDescriptorSet(pixelDS);
		if (mirrorSrc != VK_NULL_HANDLE)
		{
			VkDescriptorSet shadowMirror = buildShadowFrom(mirrorSrc);
			if (shadowMirror != VK_NULL_HANDLE)
			{
				pixelDS->wyShadowMirrorDS = shadowMirror;
				pixelDS->wyShadowMirrorTarget = targetTex;
				pixelDS->wyContentEpoch++;
			}
		}
	}

	if (!l_needsCopy)
	{
		performanceMonitor.wyD720ShadowReuse++;
		return pixelDS->wyShadowDS;
	}

	// GPU copy of the current attachment content into the snapshot image (must be outside a renderpass)
	WyPerf_AccountSelfSnap(targetW, targetH); // OE365
	draw_endRenderPass(WyFboBrkSelfSnap); // OE381v
	VKRObjectTexture* srcImageObj = targetTex->GetImageObj();
	srcImageObj->flagForCurrentCommandBuffer();
	VkCommandBuffer cmdBuf = m_state.currentCommandBuffer;
	VkImageSubresourceLayers layer{};
	layer.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	layer.mipLevel = 0;
	layer.baseArrayLayer = 0;
	layer.layerCount = 1;
	VkImageSubresourceRange snapRange{};
	snapRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	snapRange.baseMipLevel = 0;
	snapRange.levelCount = 1;
	snapRange.baseArrayLayer = 0;
	snapRange.layerCount = 1;
	barrier_image<SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ, SYNC_OP::ANY_TRANSFER>(targetTex, layer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	barrier_image<SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ, SYNC_OP::ANY_TRANSFER>(res->image, snapRange, res->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	VkImageCopy region{};
	region.srcSubresource = layer;
	region.dstSubresource = layer;
	region.extent = { targetW, targetH, 1 };
	G2B::Copy((uint64_t)(uintptr_t)srcImageObj->m_image, (uint64_t)(uintptr_t)res->image,
		(uint32_t)srcImageObj->m_format, (uint32_t)srcImageObj->m_format, targetW, targetH, targetW, targetH,
		0, 0, 0, 0, targetW, targetH, 0, 0, 0, 0, "SelfSnapD720");
		const sint32 l_r17CpyTsDepth = WyR17Probes::TsEnabled() ? wyGpuProbeBegin(0xFE000020u) : -1;
		if (l_r17CpyTsDepth >= 0 && AndWellUSelfFeedback::s_r17BreakTsSlot >= 0)
			wyGpuProbeMarkBreak(l_r17CpyTsDepth);
		vkCmdCopyImage(cmdBuf, srcImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, res->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		if (l_r17CpyTsDepth >= 0) wyGpuProbeEnd(l_r17CpyTsDepth);
		g_wys1eDiag.snapSrcPhys = (uint64)targetTex->physAddress;
		WyS1cNoteSnapshot(pixelDS, targetTex, 2, (uint64)targetW * (uint64)targetH * 4ull, AndWellUSelfFeedback::s_lastEndedMrtCount);
	const VkImageLayout l_d720RestLayout = targetTex->GetSampledLayout();
	barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_READ | SYNC_OP::TRANSFER_READ>(res->image, snapRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, l_d720RestLayout);
	res->layout = l_d720RestLayout;
	barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(targetTex, layer, targetTex->GetDefaultLayout());
	m_wyD720SnapshotBook.MarkClean(l_snapKey, l_snapUid, l_currentGen);
	performanceMonitor.wyD720ShadowCopy++;
	{
		VkMemoryBarrier mb{};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		if (WyG2BNarrowBarrierEnabled())
		{
			mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			if (WyPerf_CopyShadowEnabled())
				WyPerf_CopyShadowOnBarrier(0);
			vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
		}
		else
		{
			mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
			mb.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
			if (WyPerf_CopyShadowEnabled())
				WyPerf_CopyShadowOnBarrier(0);
			vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
		}
	}
	return pixelDS->wyShadowDS;
}

VkDescriptorSet VulkanRenderer::wy_resolveDepth720Shadow(VkDescriptorSetInfo* pixelDS)
{
	if (!pixelDS || !m_state.activeFBO || !WyPerf_Depth720CopyEnabled() || UseAttachmentFeedbackLoop())
		return VK_NULL_HANDLE;
	const auto l_dep = m_state.activeFBO->CheckForSelfDependency(m_state.activeVertexDS, m_state.activeGeometryDS, pixelDS);
	const VkImageAspectFlags l_aspects = l_dep.aspectMaskFlags;
	if ((l_aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) == 0)
		return VK_NULL_HANDLE;
	if (l_dep.HasVertexOrGeometrySelfDependency() ||
		(l_aspects & ~(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0 ||
		(l_aspects & VK_IMAGE_ASPECT_DEPTH_BIT) == 0)
		return VK_NULL_HANDLE;

	performanceMonitor.wyD720ShadowTry++;
	auto& l_dc = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
	const bool l_drawWritesDepth = l_dc.get_Z_WRITE_ENABLE() || l_dc.get_STENCIL_ENABLE() || l_dc.get_BACK_STENCIL_ENABLE();
	LatteTextureVk* depthTex = nullptr;
	if (!l_drawWritesDepth && m_state.activeFBO->depthBuffer.texture)
		depthTex = static_cast<LatteTextureVk*>(m_state.activeFBO->depthBuffer.texture->baseTexture);

	AndWellUD720::EligibilityParams l_elig{};
	const LatteTextureSliceMipInfo* l_sliceEntry = nullptr;
	if (depthTex)
	{
		l_elig.isDepth = depthTex->isDepth;
		l_elig.vkFormat = (uint32_t)depthTex->GetFormat();
		l_elig.hasStencil = depthTex->hasStencil;
		sint32 l_effW = 0, l_effH = 0;
		depthTex->GetEffectiveSize(l_effW, l_effH, 0);
		l_elig.width = (uint32_t)std::max(1, l_effW);
		l_elig.height = (uint32_t)std::max(1, l_effH);
		l_elig.mipLevels = depthTex->mipLevels;
		l_elig.depth = depthTex->depth;
		l_elig.is2D = depthTex->dim == Latte::E_DIM::DIM_2D;
		l_elig.compatibleRelations = depthTex->list_compatibleRelations.size();
		l_sliceEntry = depthTex->GetSliceMipArrayEntry(0, 0);
		l_elig.dataOverlaps = l_sliceEntry ? l_sliceEntry->list_dataOverlap.size() : 1;
		l_elig.aliasTrackingEnabled = true; // wy_getDepth720SnapshotDS watches every overlapping texture's write counters
		l_elig.reloadFromDynamic = depthTex->reloadFromDynamicTextures;
	}
	const bool l_eligible = depthTex && AndWellUD720::IsEligible(l_elig);
	if (!l_eligible)
	{
		performanceMonitor.wyD720ShadowFail++;
		static uint32 l_wyEligFailLogs = 0;
		if (l_wyEligFailLogs < 8)
		{
			l_wyEligFailLogs++;
			cemuLog_log(LogType::Force, "AndWellU: d720 fail dt={} fmt={} {}x{} dim2d={} stencil={} mips={} depth={} writes={} rel={} ov={} reload={}",
				depthTex ? 1 : 0, depthTex ? (int)l_elig.vkFormat : -1, depthTex ? (int)l_elig.width : 0, depthTex ? (int)l_elig.height : 0,
				depthTex ? (int)l_elig.is2D : -1, depthTex ? (int)depthTex->hasStencil : -1, depthTex ? (int)l_elig.mipLevels : -1, depthTex ? (int)l_elig.depth : -1,
				l_drawWritesDepth ? 1 : 0, (uint32)l_elig.compatibleRelations, (uint32)l_elig.dataOverlaps, (int)l_elig.reloadFromDynamic);
			if (depthTex && l_sliceEntry && l_sliceEntry->list_dataOverlap.size() != 0 && l_wyEligFailLogs <= 2)
			{
				uint32 l_n = 0;
				for (const auto& l_ov : l_sliceEntry->list_dataOverlap)
				{
					LatteTexture* l_ot = l_ov.destTexture;
					if (!l_ot)
						continue;
					cemuLog_log(LogType::Force, "AndWellU: d720 ov[{}] ptr={} phys={:08x} {}x{} fmt={:04x} depth={} lastWr={} lastUpd={}",
						l_n, (uint64_t)(uintptr_t)l_ot, l_ot->physAddress, l_ot->width, l_ot->height,
						(uint32)l_ot->format, l_ot->isDepth ? 1 : 0, (unsigned long long)l_ot->lastContentWriteEventCounter, (unsigned long long)l_ot->lastUpdateEventCounter);
					if (++l_n >= 16)
						break;
				}
			}
		}
		return VK_NULL_HANDLE;
	}
	VkDescriptorSet ds = wy_getSelfFeedbackSnapshotDS(pixelDS, depthTex);
	if (ds == VK_NULL_HANDLE)
	{
		performanceMonitor.wyD720ShadowFail++;
		return VK_NULL_HANDLE;
	}
	m_wyDepthShadowTarget = depthTex;
	return ds;
}

VkDescriptorSet VulkanRenderer::wy_getSelfFeedbackSnapshotDSMulti(VkDescriptorSetInfo* pixelDS, LatteTextureVk* const* targets, uint32 numTargets)
{
	using namespace AndWellUSelfFeedback;
	if (!pixelDS || !targets || numTargets == 0 || numTargets > 8 || !IsEnabled())
		return VK_NULL_HANDLE;
	if (numTargets == 1)
		return wy_getSelfFeedbackSnapshotDS(pixelDS, targets[0], true);
	if (pixelDS->wyBindings.empty() || pixelDS->wyTexBindings.empty())
		return VK_NULL_HANDLE;

	SnapshotImage* snaps[8]{};
	uint64 snapKeys[8]{};
	uint32 targetWs[8]{}, targetHs[8]{};
	VkFormat targetFmts[8]{};
	uint64 curOverlapSums[8]{};
	bool isClean[8]{};
	uint64 combinedSnapKey = 0x517cc1b727220a95ULL ^ ((uint64)numTargets << 56);
	const uint64 l_curCbId = GetCurrentCommandBufferId();

	for (uint32 k = 0; k < numTargets; ++k)
	{
		LatteTextureVk* t = targets[k];
		if (!t || t->isDepth)
			return VK_NULL_HANDLE;
		sint32 ew = 0, eh = 0;
		t->GetEffectiveSize(ew, eh, 0);
		targetWs[k] = (uint32)std::max(1, ew);
		targetHs[k] = (uint32)std::max(1, eh);
		targetFmts[k] = t->GetFormat();
		if (targetFmts[k] == VK_FORMAT_UNDEFINED)
			return VK_NULL_HANDLE;
		uint64 sk = ((uint64)VK_IMAGE_ASPECT_COLOR_BIT << 60) ^ ((uint64)targetFmts[k] << 48) ^
			((uint64)targetWs[k] << 24) ^ (uint64)targetHs[k] ^ ((uint64)(uintptr_t)t * 0x9e3779b97f4a7c15ULL);
		snapKeys[k] = sk;
		combinedSnapKey ^= (sk + 0x9e3779b97f4a7c15ULL + (combinedSnapKey << 6) + (combinedSnapKey >> 2));

		auto it = s_snapshots.find(sk);
		SnapshotImage* snap = nullptr;
		if (it != s_snapshots.end())
		{
			snap = it->second;
		}
		else
		{
			snap = new SnapshotImage();
			VkImageCreateInfo imageInfo{};
			imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
			imageInfo.imageType = VK_IMAGE_TYPE_2D;
			imageInfo.format = targetFmts[k];
			imageInfo.extent = { targetWs[k], targetHs[k], 1 };
			imageInfo.mipLevels = 1;
			imageInfo.arrayLayers = 1;
			imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
			imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
			imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
			imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			WyS1eLogSnapImg(imageInfo, "multi");
			if (WyDeadStoreCensus::Enabled())
			{
				static std::atomic<uint32> s_dscSnapLog{ 0 };
				const uint32 li = s_dscSnapLog.fetch_add(1, std::memory_order_relaxed);
				if (li < 24)
				{
					sint32 ew = 0, eh = 0;
					t->GetEffectiveSize(ew, eh, 0);
					cemuLog_log(LogType::Force, "[DSC] snap#{} tex={:08x} fmt={} snap={}x{} eff={}x{} host={}x{} gx2fmt={:04x} bppBits={}",
						li, t->physAddress, (uint32)targetFmts[k], targetWs[k], targetHs[k], (uint32)ew, (uint32)eh,
						(uint32)t->width, (uint32)t->height, (uint32)t->format, (uint32)t->GetBPP());
				}
			}
			if (vkCreateImage(m_logicalDevice, &imageInfo, nullptr, &snap->image) != VK_SUCCESS)
			{
				delete snap;
				return VK_NULL_HANDLE;
			}
			VkMemoryRequirements memReq{};
			vkGetImageMemoryRequirements(m_logicalDevice, snap->image, &memReq);
			uint32 memIndex = 0;
			if (!memoryManager->FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memIndex))
			{
				vkDestroyImage(m_logicalDevice, snap->image, nullptr);
				delete snap;
				return VK_NULL_HANDLE;
			}
			VkMemoryAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			allocInfo.allocationSize = memReq.size;
			allocInfo.memoryTypeIndex = memIndex;
			if (vkAllocateMemory(m_logicalDevice, &allocInfo, nullptr, &snap->memory) != VK_SUCCESS)
			{
				vkDestroyImage(m_logicalDevice, snap->image, nullptr);
				delete snap;
				return VK_NULL_HANDLE;
			}
			vkBindImageMemory(m_logicalDevice, snap->image, snap->memory, 0);
			VkImageViewCreateInfo viewInfo{};
			viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			viewInfo.image = snap->image;
			viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
			viewInfo.format = targetFmts[k];
			viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			if (vkCreateImageView(m_logicalDevice, &viewInfo, nullptr, &snap->view) != VK_SUCCESS)
			{
				vkFreeMemory(m_logicalDevice, snap->memory, nullptr);
				vkDestroyImage(m_logicalDevice, snap->image, nullptr);
				delete snap;
				return VK_NULL_HANDLE;
			}
			snap->width = targetWs[k];
			snap->height = targetHs[k];
			snap->format = targetFmts[k];
			snap->layout = VK_IMAGE_LAYOUT_UNDEFINED;
			s_snapshots[sk] = snap;
		}
		snaps[k] = snap;

		uint64 ovSum = 0;
		if (const LatteTextureSliceMipInfo* sm = t->GetSliceMipArrayEntry(0, 0))
		{
			for (const auto& ov : sm->list_dataOverlap)
				if (ov.destTexture)
					ovSum += ov.destTexture->lastUpdateEventCounter;
		}
		curOverlapSums[k] = ovSum;
		const bool l_sameOpenFboBase = (m_state.activeRenderpassFBO != nullptr &&
			m_state.activeRenderpassFBO == m_state.activeFBO &&
			!m_state.colorBufferSyncPending &&
			snap->cleanFbo == m_state.activeFBO &&
			snap->cleanSyncEpoch == m_wyColorSyncEpoch);
		const bool l_wyNoSyncSnapReuse = WyNoSyncSnapReuseEnabled(true);
		const bool l_sameOpenFboNoSync = (l_sameOpenFboBase &&
			(snap->cleanWriteGen == t->m_wyColorWriteGen ||
			l_wyNoSyncSnapReuse ||
			WyR17Probes::IsBisectAddr(t->physAddress)));
		WyR17Probes::SlotStatTracker::Inst().OnTextureRead(t);
		if (l_sameOpenFboBase && snap->cleanValid && snap->cleanTex == t &&
			snap->cleanCmdBufId == l_curCbId &&
			snap->cleanTransferSeq == t->m_wyTransferWriteSeq &&
			snap->cleanOverlapSum == ovSum &&
			snap->cleanWriteGen != t->m_wyColorWriteGen)
		{
			AndWellUSelfFeedback::R17WgNoteRecap(t, 1);
			AndWellUSelfFeedback::R17ProbeRecordRecap(t, m_state.activeFBO, pixelDS, m_state.activePipelineInfo, m_state.currentViewport, 1);
			AndWellUSelfFeedback::R17RecRecordRecap(t, snap->cleanFbo, m_state.activeFBO, l_curCbId, pixelDS, m_state.activePipelineInfo, 1);
			WyR17Probes::IntervalTracker::Inst().OnSample(t, LatteGPUState.frameCounter);
			if (WyR17Probes::SpvDumpEnabled() && pixelDS && m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShaderVk)
			{
				uint32 bIdx = 0;
				for (const auto& tb : pixelDS->wyTexBindings)
					if (tb.baseTexture == t) { bIdx = tb.binding; break; }
				WyR17Probes::MaybeDumpSpv(m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL,
					bIdx, m_state.activePipelineInfo->pixelShaderVk->GetWySubpassSpv(), LatteGPUState.frameCounter);
			}
		}
		const bool l_unmodified = (snap->cleanWriteGen == t->m_wyColorWriteGen &&
			snap->cleanUpdateEvent == t->lastUpdateEventCounter &&
			snap->cleanFlushWrite == t->m_vkFlushIndex_write);
		isClean[k] = (snap->cleanValid && snap->cleanTex == t &&
			snap->cleanCmdBufId == l_curCbId &&
			snap->cleanTransferSeq == t->m_wyTransferWriteSeq &&
			snap->cleanOverlapSum == ovSum &&
			(l_sameOpenFboNoSync || l_unmodified));
		if (l_sameOpenFboNoSync && snap->cleanValid && snap->cleanTex == t &&
			snap->cleanCmdBufId == l_curCbId &&
			snap->cleanTransferSeq == t->m_wyTransferWriteSeq &&
			snap->cleanOverlapSum == ovSum)
		{
			AndWellUSelfFeedback::R17RecordShortcut(t, snap->cleanWriteGen, snap->cleanWriteGen != t->m_wyColorWriteGen, 1);
		}
	}

	auto findTargetIdx = [&](LatteTextureVk* tex) -> sint32 {
		for (uint32 k = 0; k < numTargets; ++k)
			if (targets[k] == tex) return (sint32)k;
		return -1;
	};

	std::vector<uint64> l_shadowPpSig;
	for (const auto& tb : pixelDS->wyTexBindings)
	{
		if (!tb.baseTexture || findTargetIdx(tb.baseTexture) >= 0 || !tb.baseTexture->WyIsPpAltActive())
			continue;
		auto* ppv = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
		l_shadowPpSig.push_back((uint64)tb.binding);
		l_shadowPpSig.push_back((uint64)(uintptr_t)tb.baseTexture);
		l_shadowPpSig.push_back(tb.baseTexture->WyGetPpFlipGen());
		l_shadowPpSig.push_back((uint64)tb.samplerSwizzle);
		l_shadowPpSig.push_back((uint64)(uintptr_t)(ppv ? ppv->m_textureImageView : VK_NULL_HANDLE));
		l_shadowPpSig.push_back((uint64)tb.baseTexture->GetSampledLayout());
	}
	if (pixelDS->wyShadowDS == VK_NULL_HANDLE || pixelDS->wyShadowTarget != targets[0] ||
		pixelDS->wyShadowSnapKey != combinedSnapKey || pixelDS->wyShadowPpSig != l_shadowPpSig ||
		(pixelDS->wyMirrorDS != VK_NULL_HANDLE && pixelDS->wyShadowMirrorDS == VK_NULL_HANDLE))
	{
		pixelDS->wyShadowSnapKey = combinedSnapKey;
		pixelDS->wyShadowPpSig = l_shadowPpSig;
		if (pixelDS->wyShadowDS != VK_NULL_HANDLE) { wyReleaseDescriptorSetLater(pixelDS->wyShadowDS); pixelDS->wyShadowDS = VK_NULL_HANDLE; }
		if (pixelDS->wyShadowMirrorDS != VK_NULL_HANDLE) { wyReleaseDescriptorSetLater(pixelDS->wyShadowMirrorDS); pixelDS->wyShadowMirrorDS = VK_NULL_HANDLE; }
		pixelDS->wyShadowTarget = nullptr;
		pixelDS->wyShadowMirrorTarget = nullptr;
		pixelDS->wyContentEpoch++;

		VkDescriptorSetLayout dsl = pixelDS->pipeline_info->m_vkrObjPipeline->m_pixelDSL;
		auto buildShadowFrom = [&](VkDescriptorSet srcSet) -> VkDescriptorSet {
			VkDescriptorSetAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			allocInfo.descriptorPool = m_descriptorPool;
			allocInfo.descriptorSetCount = 1;
			allocInfo.pSetLayouts = &dsl;
			VkDescriptorSet shadow = VK_NULL_HANDLE;
			if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &shadow) != VK_SUCCESS)
				return VK_NULL_HANDLE;
			std::vector<VkCopyDescriptorSet> copies;
			copies.reserve(pixelDS->wyBindings.size());
			for (uint32 b : pixelDS->wyBindings)
			{
				VkCopyDescriptorSet c{};
				c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
				c.srcSet = srcSet;
				c.srcBinding = b;
				c.dstSet = shadow;
				c.dstBinding = b;
				c.descriptorCount = 1;
				copies.push_back(c);
			}
			if (!copies.empty())
				vkUpdateDescriptorSets(m_logicalDevice, 0, nullptr, (uint32)copies.size(), copies.data());
			std::vector<VkDescriptorImageInfo> overriddenInfos;
			std::vector<uint32> overriddenBindings;
			for (const auto& tb : pixelDS->wyTexBindings)
			{
				VkDescriptorImageInfo ii = tb.imageInfo;
				sint32 tidx = findTargetIdx(tb.baseTexture);
				if (tidx >= 0)
				{
					VkImageView sv = GetOrCreateSwizzleView(m_logicalDevice, snaps[tidx], tb.view, tb.samplerSwizzle);
					if (sv == VK_NULL_HANDLE) { wyReleaseDescriptorSetLater(shadow); return VK_NULL_HANDLE; }
					ii.imageView = sv;
					ii.imageLayout = targets[tidx]->GetSampledLayout();
				}
				else if (tb.baseTexture && tb.baseTexture->WyIsPpAltActive())
				{
					auto* ppv = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
					if (!ppv) { wyReleaseDescriptorSetLater(shadow); return VK_NULL_HANDLE; }
					ppv->flagForCurrentCommandBuffer();
					if (auto* po = tb.baseTexture->WyGetPpTexObj()) po->flagForCurrentCommandBuffer();
					ii.imageView = ppv->m_textureImageView;
					ii.imageLayout = tb.baseTexture->GetSampledLayout();
				}
				else
				{
					continue;
				}
				overriddenInfos.push_back(ii);
				overriddenBindings.push_back(tb.binding);
			}
			if (!overriddenBindings.empty())
			{
				std::vector<VkWriteDescriptorSet> writes(overriddenBindings.size());
				for (size_t i = 0; i < overriddenBindings.size(); ++i)
				{
					writes[i] = {};
					writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[i].dstSet = shadow;
					writes[i].dstBinding = overriddenBindings[i];
					writes[i].descriptorCount = 1;
					writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					writes[i].pImageInfo = &overriddenInfos[i];
				}
				vkUpdateDescriptorSets(m_logicalDevice, (uint32)writes.size(), writes.data(), 0, nullptr);
			}
			return shadow;
		};
		VkDescriptorSet shadow = buildShadowFrom(pixelDS->m_vkObjDescriptorSet->descriptorSet);
		if (shadow == VK_NULL_HANDLE)
			return VK_NULL_HANDLE;
		pixelDS->wyShadowDS = shadow;
		pixelDS->wyShadowTarget = targets[0];
		pixelDS->wyContentEpoch++;
		VkDescriptorSet mirrorSrc = wyEnsureMirrorDescriptorSet(pixelDS);
		if (mirrorSrc != VK_NULL_HANDLE)
		{
			VkDescriptorSet shadowMirror = buildShadowFrom(mirrorSrc);
			if (shadowMirror != VK_NULL_HANDLE)
			{
				pixelDS->wyShadowMirrorDS = shadowMirror;
				pixelDS->wyShadowMirrorTarget = targets[0];
				pixelDS->wyContentEpoch++;
			}
		}
	}

	bool anyDirty = false;
	for (uint32 k = 0; k < numTargets; ++k)
		if (!isClean[k]) { anyDirty = true; break; }
	if (WyR17Probes::S1kEnabled())
	{
		uint32 l_dirtyCount = 0;
		uint32 l_dirtyFmts[8]{};
		for (uint32 k = 0; k < numTargets && k < 8; ++k)
		{
			if (!isClean[k])
			{
				l_dirtyFmts[l_dirtyCount++] = (uint32)targetFmts[k];
				AndWellUS1k::NotePendingFmt((uint32)targetFmts[k]);
			}
		}
		AndWellUS1k::OnMulti(LatteGPUState.frameCounter, numTargets, l_dirtyCount, l_dirtyFmts);
	}
	if (!anyDirty)
		return pixelDS->wyShadowDS;

	if (WyR17Probes::S1lEnabled())
	{
		uint32 l_dirtyIdx[8]{};
		uint32 l_dirtyCnt = 0;
		for (uint32 k = 0; k < numTargets && k < 8; ++k)
			if (!isClean[k])
				l_dirtyIdx[l_dirtyCnt++] = k;
		if (l_dirtyCnt >= 2)
		{
			struct S1lDirty
			{
				VKRObjectTexture* srcImageObj = nullptr;
				SnapshotImage* snap = nullptr;
				VkImageSubresourceRange range{};
				VkImageLayout snapRest = VK_IMAGE_LAYOUT_UNDEFINED;
				VkImageLayout tgtDef = VK_IMAGE_LAYOUT_UNDEFINED;
				uint32 w = 0, h = 0;
			};
			S1lDirty l_d[8]{};
			VkImageMemoryBarrier l_pre[16]{};
			uint32 l_preCnt = 0;
			for (uint32 i = 0; i < l_dirtyCnt; ++i)
			{
				const uint32 k = l_dirtyIdx[i];
				LatteTextureVk* t = targets[k];
				SnapshotImage* snap = snaps[k];
				VKRObjectTexture* srcImageObj = t->GetImageObj();
				srcImageObj->flagForCurrentCommandBuffer();
				VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
				const VkImageLayout l_snapRest = t->GetSampledLayout();
				const VkImageLayout l_tgtCur = t->GetImageLayout(range);				const VkImageLayout l_tgtDef = t->GetDefaultLayout();
				if (WyS1hEnabled())
				{
					g_wys1hSnaps++;
					if (WyS1hIsAttachmentLayout(l_tgtCur))
						g_wys1hCandLayout++;
				}
				VkImageMemoryBarrier& preSrc = l_pre[l_preCnt++];
				preSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				preSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				preSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				preSrc.image = srcImageObj->m_image;
				preSrc.subresourceRange = range;
				preSrc.oldLayout = l_tgtCur;
				preSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				preSrc.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
				preSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				VkImageMemoryBarrier& preDst = l_pre[l_preCnt++];
				preDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				preDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				preDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				preDst.image = snap->image;
				preDst.subresourceRange = range;
				preDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				preDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				preDst.srcAccessMask = 0;
				preDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				l_d[i].srcImageObj = srcImageObj;
				l_d[i].snap = snap;
				l_d[i].range = range;
				l_d[i].snapRest = l_snapRest;
				l_d[i].tgtDef = l_tgtDef;
				l_d[i].w = targetWs[k];
				l_d[i].h = targetHs[k];
			}
			draw_endRenderPass(WyFboBrkSelfSnap);
			VkCommandBuffer cmdBuf = m_state.currentCommandBuffer;
			if (WyDeadStoreCensus::Enabled())
			{
				for (uint32 i = 0; i < l_dirtyCnt; ++i)
				{
					const uint32 k = l_dirtyIdx[i];
					LatteTextureVk* t = targets[k];
					if (t)
						WyDeadStoreCensus::OnRead(t, 0, 1, 0, 1, LatteGPUState.frameCounter);
				}
			}
			const sint32 l_s1hPre = WyS1hEnabled() ? wyGpuProbeBegin(0xFE000030u) : -1;
			vkCmdPipelineBarrier(cmdBuf,
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, l_preCnt, l_pre);
			if (l_s1hPre >= 0) wyGpuProbeEnd(l_s1hPre);
			uint64 l_groupBytes = 0;
			for (uint32 i = 0; i < l_dirtyCnt; ++i)
			{
				const uint32 k = l_dirtyIdx[i];
				LatteTextureVk* t = targets[k];
				S1lDirty& d = l_d[i];
				WyPerf_AccountSelfSnap(targetWs[k], targetHs[k]);
				t->SetImageLayout(d.range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
				VkImageCopy region{};
				region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
				region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
				region.extent = { targetWs[k], targetHs[k], 1 };
				if (WyR17Probes::M3Mode() == 2)
					AndWellUSelfFeedback::R17M3L2PreCopyDiff(this, cmdBuf, m_logicalDevice, m_physicalDevice, d.srcImageObj->m_image, d.snap->image, d.snap->cleanValid, targetWs[k], targetHs[k], t->physAddress, LatteGPUState.frameCounter);
				if (WyR17Probes::M3Mode() == 1)
					WyR17Probes::M3Tracker::Inst().OnCopy(t->physAddress, LatteGPUState.frameCounter);
				const sint32 l_r17CpyTs1 = WyR17Probes::TsEnabled() ? wyGpuProbeBegin(0xFE000020u) : -1;
				if (l_r17CpyTs1 >= 0 && AndWellUSelfFeedback::s_r17BreakTsSlot >= 0)
					wyGpuProbeMarkBreak(l_r17CpyTs1);
				vkCmdCopyImage(cmdBuf, d.srcImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d.snap->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
				if (l_r17CpyTs1 >= 0) wyGpuProbeEnd(l_r17CpyTs1);
				const uint64 l_copyBytes = (uint64)targetWs[k] * (uint64)targetHs[k] * (uint64)std::max<uint32_t>(t->GetBPP() / 8u, 1u);
				l_groupBytes += l_copyBytes;
				g_wys1eDiag.snapSrcPhys = (uint64)t->physAddress;
				WyS1cNoteSnapshot(pixelDS, t, 0, l_copyBytes, numTargets);
				WyS1bProbe::OnSnapshot(0, (uintptr_t)t->physAddress, targetWs[k], targetHs[k], (uint32_t)t->format, (uintptr_t)d.snap->image, LatteGPUState.frameCounter);
			}
			VkImageMemoryBarrier l_post[16]{};
			uint32 l_postCnt = 0;
			for (uint32 i = 0; i < l_dirtyCnt; ++i)
			{
				const S1lDirty& d = l_d[i];
				VkImageMemoryBarrier& postDst = l_post[l_postCnt++];
				postDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				postDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				postDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				postDst.image = d.snap->image;
				postDst.subresourceRange = d.range;
				postDst.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				postDst.newLayout = d.snapRest;
				postDst.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				postDst.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
				VkImageMemoryBarrier& postSrc = l_post[l_postCnt++];
				postSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				postSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				postSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				postSrc.image = d.srcImageObj->m_image;
				postSrc.subresourceRange = d.range;
				postSrc.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				postSrc.newLayout = d.tgtDef;
				postSrc.srcAccessMask = 0;
				postSrc.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			}
			const sint32 l_s1hPost = WyS1hEnabled() ? wyGpuProbeBegin(0xFE000031u) : -1;
			vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, nullptr, 0, nullptr, l_postCnt, l_post);
			if (l_s1hPost >= 0) wyGpuProbeEnd(l_s1hPost);
			for (uint32 i = 0; i < l_dirtyCnt; ++i)
			{
				const uint32 k = l_dirtyIdx[i];
				LatteTextureVk* t = targets[k];
				SnapshotImage* snap = snaps[k];
				S1lDirty& d = l_d[i];
				snap->layout = d.snapRest;
				t->SetImageLayout(d.range, d.tgtDef);
				snap->cleanTex = t;
				snap->cleanFbo = m_state.activeFBO;
				snap->cleanSyncEpoch = m_wyColorSyncEpoch;
				snap->cleanWriteGen = t->m_wyColorWriteGen;
				snap->cleanUpdateEvent = t->lastUpdateEventCounter;
				snap->cleanFlushWrite = t->m_vkFlushIndex_write;
				snap->cleanTransferSeq = t->m_wyTransferWriteSeq;
				snap->cleanOverlapSum = curOverlapSums[k];
				snap->cleanCmdBufId = l_curCbId;
				snap->cleanValid = true;
			}
			{
				static uint32 s_s1lBucket = 0, s_s1lLastFr = 0;
				static uint64 s_s1lGroups = 0, s_s1lCopies = 0, s_s1lBytes = 0;
				s_s1lGroups++;
				s_s1lCopies += l_dirtyCnt;
				s_s1lBytes += l_groupBytes;
				const uint32 l_fr = LatteGPUState.frameCounter;
				if (s_s1lLastFr == 0)
					s_s1lLastFr = l_fr;
				else if (l_fr >= s_s1lLastFr + 300)
				{
					const uint32 l_dFr = std::max<uint32>(1, l_fr - s_s1lLastFr);
					cemuLog_log(LogType::Force, "[S1L] bucket={} fr={} frames={} groups/f={:.1f} copies/f={:.1f} avgCopies/group={:.2f} bytesMB/f={:.2f}",
						s_s1lBucket++, l_fr, l_dFr, (double)s_s1lGroups / l_dFr, (double)s_s1lCopies / l_dFr,
						s_s1lCopies ? (double)s_s1lCopies / (double)s_s1lGroups : 0.0, (double)s_s1lBytes / (1048576.0 * l_dFr));
					s_s1lLastFr = l_fr;
					s_s1lGroups = s_s1lCopies = s_s1lBytes = 0;
				}
			}
			return pixelDS->wyShadowDS;
		}
	}

	draw_endRenderPass(WyFboBrkSelfSnap);
	VkCommandBuffer cmdBuf = m_state.currentCommandBuffer;
	if (WyDeadStoreCensus::Enabled())
	{
		for (uint32 k = 0; k < numTargets; ++k)
		{
			if (isClean[k] || !targets[k])
				continue;
			WyDeadStoreCensus::OnRead(targets[k], 0, 1, 0, 1, LatteGPUState.frameCounter);
		}
	}
	for (uint32 k = 0; k < numTargets; ++k)
	{
		if (isClean[k])
			continue;
		LatteTextureVk* t = targets[k];
		SnapshotImage* snap = snaps[k];
		WyPerf_AccountSelfSnap(targetWs[k], targetHs[k]);
		VKRObjectTexture* srcImageObj = t->GetImageObj();
		srcImageObj->flagForCurrentCommandBuffer();
		VkImageSubresourceLayers layer{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		const VkImageLayout l_snapRest = t->GetSampledLayout();
		const VkImageLayout l_tgtCur = t->GetImageLayout(range);
		const VkImageLayout l_tgtDef = t->GetDefaultLayout();
		if (WyS1hEnabled())
		{
			g_wys1hSnaps++;
			if (WyS1hIsAttachmentLayout(l_tgtCur))
				g_wys1hCandLayout++;
		}
		VkImageMemoryBarrier pre[2]{};
		pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[0].image = srcImageObj->m_image;
		pre[0].subresourceRange = range;
		pre[0].oldLayout = l_tgtCur;
		pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		pre[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[1].image = snap->image;
		pre[1].subresourceRange = range;
		pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		pre[1].srcAccessMask = 0;
		pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		const sint32 l_s1hPre = WyS1hEnabled() ? wyGpuProbeBegin(0xFE000030u) : -1;
		vkCmdPipelineBarrier(cmdBuf,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre);
		if (l_s1hPre >= 0) wyGpuProbeEnd(l_s1hPre);
		t->SetImageLayout(range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

		VkImageCopy region{};
		region.srcSubresource = layer;
		region.dstSubresource = layer;
		region.extent = { targetWs[k], targetHs[k], 1 };
		if (WyR17Probes::M3Mode() == 2)
			AndWellUSelfFeedback::R17M3L2PreCopyDiff(this, cmdBuf, m_logicalDevice, m_physicalDevice, srcImageObj->m_image, snap->image, snap->cleanValid, targetWs[k], targetHs[k], t->physAddress, LatteGPUState.frameCounter);
		if (WyR17Probes::M3Mode() == 1)
			WyR17Probes::M3Tracker::Inst().OnCopy(t->physAddress, LatteGPUState.frameCounter);
		const sint32 l_r17CpyTs1 = WyR17Probes::TsEnabled() ? wyGpuProbeBegin(0xFE000020u) : -1;
		if (l_r17CpyTs1 >= 0 && AndWellUSelfFeedback::s_r17BreakTsSlot >= 0)
			wyGpuProbeMarkBreak(l_r17CpyTs1);
		vkCmdCopyImage(cmdBuf, srcImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, snap->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		if (l_r17CpyTs1 >= 0) wyGpuProbeEnd(l_r17CpyTs1);
		g_wys1eDiag.snapSrcPhys = (uint64)t->physAddress;
		WyS1cNoteSnapshot(pixelDS, t, 0, (uint64)targetWs[k] * (uint64)targetHs[k] * (uint64)std::max<uint32_t>(t->GetBPP() / 8u, 1u), numTargets);
		WyS1bProbe::OnSnapshot(0, (uintptr_t)t->physAddress, targetWs[k], targetHs[k], (uint32_t)t->format, (uintptr_t)snap->image, LatteGPUState.frameCounter);

		VkImageMemoryBarrier post[2]{};
		post[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		post[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[0].image = snap->image;
		post[0].subresourceRange = range;
		post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		post[0].newLayout = l_snapRest;
		post[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		post[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[1].image = srcImageObj->m_image;
		post[1].subresourceRange = range;
		post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		post[1].newLayout = l_tgtDef;
		post[1].srcAccessMask = 0;
		post[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		const sint32 l_s1hPost = WyS1hEnabled() ? wyGpuProbeBegin(0xFE000031u) : -1;
		vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 2, post);
		if (l_s1hPost >= 0) wyGpuProbeEnd(l_s1hPost);
		snap->layout = l_snapRest;
		t->SetImageLayout(range, l_tgtDef);
		snap->cleanTex = t;
		snap->cleanFbo = m_state.activeFBO;
		snap->cleanSyncEpoch = m_wyColorSyncEpoch;
		snap->cleanWriteGen = t->m_wyColorWriteGen;
		snap->cleanUpdateEvent = t->lastUpdateEventCounter;
		snap->cleanFlushWrite = t->m_vkFlushIndex_write;
		snap->cleanTransferSeq = t->m_wyTransferWriteSeq;
		snap->cleanOverlapSum = curOverlapSums[k];
		snap->cleanCmdBufId = l_curCbId;
		snap->cleanValid = true;
	}
	return pixelDS->wyShadowDS;
}

VkDescriptorSet VulkanRenderer::wy_resolveColorReadOnlyShadow(VkDescriptorSetInfo* pixelDS)
{
	const bool l_color2DOn = AndWellUSelfFeedback::IsColorReadOnlyShadowEnabled();
	const bool l_arraySelfOn = AndWellUSelfFeedback::IsArraySelfCopyEnabled();
	if (!pixelDS || !m_state.activeFBO || !AndWellUSelfFeedback::IsEnabled() ||
		(!l_color2DOn && !l_arraySelfOn) || UseAttachmentFeedbackLoop())
		return VK_NULL_HANDLE;
	const auto l_dep = m_state.activeFBO->CheckForSelfDependency(m_state.activeVertexDS, m_state.activeGeometryDS, pixelDS);
	const VkImageAspectFlags l_aspects = l_dep.aspectMaskFlags;
	if ((l_aspects & VK_IMAGE_ASPECT_COLOR_BIT) == 0)
		return VK_NULL_HANDLE;

	LatteTextureVk* l_cols[8]{};
	uint32 l_numCols = 0;
	bool l_allValid = true;
	bool l_hasArrayTarget = false;
	for (const auto& tb : pixelDS->wyTexBindings)
	{
		if (!tb.baseTexture)
			continue;
		for (uint32 i = 0; i < 8; ++i)
		{
			auto& cb = m_state.activeFBO->colorBuffer[i];
			if (!cb.texture || static_cast<LatteTextureVk*>(cb.texture->baseTexture) != tb.baseTexture)
				continue;
			// P1-2: require valid view so exact sampler swizzle VkComponentMapping is preserved on snapshot views.
			if (!tb.view)
			{
				l_allValid = false;
				break;
			}
			bool exists = false;
			for (uint32 k = 0; k < l_numCols; ++k)
				if (l_cols[k] == tb.baseTexture) { exists = true; break; }
			if (!exists)
			{
				const bool l_is2DColor = (tb.baseTexture->dim == Latte::E_DIM::DIM_2D &&
					tb.baseTexture->mipLevels == 1 && tb.baseTexture->depth == 1);
				const bool l_is2DArrayColor = (tb.baseTexture->dim == Latte::E_DIM::DIM_2D_ARRAY &&
					tb.baseTexture->depth > 1 && tb.baseTexture->mipLevels >= 1 &&
					tb.view->dim == Latte::E_DIM::DIM_2D_ARRAY &&
					tb.view->firstMip == 0 && tb.view->numMip == tb.baseTexture->mipLevels &&
					tb.view->firstSlice == 0 && tb.view->numSlice == tb.baseTexture->depth);
				// P1-1: reject MSAA color attachments because snapshot images are VK_SAMPLE_COUNT_1_BIT.
				if (l_numCols >= 8 || tb.baseTexture->isDepth ||
					tb.baseTexture->m_wyImageSamples != (uint32)VK_SAMPLE_COUNT_1_BIT ||
					tb.baseTexture->WyIsPpAltActive())
				{
					l_allValid = false;
					break;
				}
				if (l_is2DColor && l_color2DOn)
				{
					if (l_hasArrayTarget) { l_allValid = false; break; }
					l_cols[l_numCols++] = tb.baseTexture;
				}
				else if (l_is2DArrayColor && l_arraySelfOn)
				{
					if (l_numCols > 0) { l_allValid = false; break; }
					l_hasArrayTarget = true;
					l_cols[l_numCols++] = tb.baseTexture;
				}
				else
				{
					l_allValid = false;
					break;
				}
			}
		}
		if (!l_allValid)
			break;
	}
	const bool l_onlyColorAspect = (l_aspects & ~VK_IMAGE_ASPECT_COLOR_BIT) == 0;
	const bool l_eligible = !l_dep.HasVertexOrGeometrySelfDependency() &&
		l_onlyColorAspect && l_allValid && l_numCols > 0;
	if (!l_eligible)
		return VK_NULL_HANDLE;

	// Diagnostic (debug.andwellu.snapaudit=1): check how many snapshotted color targets are
	// NOT written by the current draw's CB_TARGET_MASK & CB_SHADER_MASK (or are read-only),
	// and check FBO shape (color count, depth attached, blend enabled) for ping-pong/ELISION design.
	{
		static const bool s_snapAuditEn = []() -> bool {
#ifdef __ANDROID__
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.snapaudit", p) > 0 && p[0] == '1';
#else
			return false;
#endif
		}();
		if (s_snapAuditEn)
		{
			const uint32 l_tmask = LatteGPUState.contextNew.CB_TARGET_MASK.get_MASK() & LatteGPUState.contextRegister[mmCB_SHADER_MASK];
			const uint32 l_blendEn = LatteGPUState.contextNew.CB_COLOR_CONTROL.get_BLEND_MASK();
			uint32 l_fboCols = 0;
			for (uint32 i = 0; i < 8; ++i)
				if (m_state.activeFBO->colorBuffer[i].texture) l_fboCols++;
			const bool l_hasDepth = (m_state.activeFBO->depthBuffer.texture != nullptr);
			uint32 l_unwritten = 0;
			uint32 l_written = 0;
			for (uint32 k = 0; k < l_numCols; ++k)
			{
				bool isWritten = false;
				for (uint32 i = 0; i < 8; ++i)
				{
					auto& cb = m_state.activeFBO->colorBuffer[i];
					if (cb.texture && static_cast<LatteTextureVk*>(cb.texture->baseTexture) == l_cols[k])
					{
						if ((l_tmask & (0xFu << (i * 4))) != 0)
							isWritten = true;
					}
				}
				if (isWritten) l_written++; else l_unwritten++;
			}
			static uint64 s_calls = 0, s_totCols = 0, s_unwCols = 0, s_wrCols = 0, s_roDraws = 0, s_hasDep = 0, s_bl = 0, s_c1 = 0, s_c2 = 0, s_c3p = 0;
			static uint64 s_depWr = 0, s_depTest = 0, s_fsInfo = 0, s_fsOvwOk = 0;
			static uint32 s_lastFr = 0;
			s_calls++;
			s_totCols += l_numCols;
			s_unwCols += l_unwritten;
			s_wrCols += l_written;
			if (l_written == 0) s_roDraws++;
			if (l_hasDepth) s_hasDep++;
			if (l_blendEn) s_bl++;
			if (l_fboCols == 1) s_c1++;
			else if (l_fboCols == 2) s_c2++;
			else if (l_fboCols >= 3) s_c3p++;
			const auto& l_db = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
			if (l_db.get_Z_WRITE_ENABLE()) s_depWr++;
			if (l_db.get_Z_ENABLE()) s_depTest++;
			if (m_wyFirstDrawInfo.valid)
			{
				s_fsInfo++;
				if (m_wyFirstDrawInfo.count <= 6)
					s_fsOvwOk++;
			}
			const uint32 curFr = LatteGPUState.frameCounter;
			if (curFr != s_lastFr && (curFr % 120) == 0)
			{
				s_lastFr = curFr;
				cemuLog_log(LogType::Force, "[SNAPAUDIT] fr={} calls={} cols={} unw={} dTest={} dWr={} fsInfo={} fsSmall={} blend={} fboCols(1/2/3+)={}/{}/{} tmask={:08x}",
					curFr, s_calls, s_totCols, s_unwCols, s_depTest, s_depWr, s_fsInfo, s_fsOvwOk, s_bl, s_c1, s_c2, s_c3p, l_tmask);
				s_calls = s_totCols = s_unwCols = s_wrCols = s_roDraws = s_hasDep = s_bl = s_c1 = s_c2 = s_c3p = 0;
				s_depWr = s_depTest = s_fsInfo = s_fsOvwOk = 0;
			}
		}
	}

	VkDescriptorSet ds = wy_getSelfFeedbackSnapshotDSMulti(pixelDS, l_cols, l_numCols);
	if (ds == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;
	for (uint32 k = 0; k < l_numCols; ++k)
		m_wyColorShadowTargets[k] = l_cols[k];
	m_wyColorShadowTargetCount = l_numCols;
	return ds;
}

VkDescriptorSet VulkanRenderer::wy_getSelfFeedbackSnapshotDS(VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex, bool reuseIfClean)
{
	using namespace AndWellUSelfFeedback;
	if (!pixelDS || !targetTex || !AndWellUSelfFeedback::IsEnabled())
		return VK_NULL_HANDLE;
	if (targetTex->isDepth)
		return wy_getDepth720SnapshotDS(pixelDS, targetTex); // OE382: separate per-snapshot depth-shadow path
	if (pixelDS->wyBindings.empty() || pixelDS->wyTexBindings.empty())
		return VK_NULL_HANDLE;
	sint32 l_effW = 0, l_effH = 0;
	targetTex->GetEffectiveSize(l_effW, l_effH, 0);
	const uint32 targetW = (uint32)std::max(1, l_effW);
	const uint32 targetH = (uint32)std::max(1, l_effH);
	const VkFormat targetFormat = targetTex->GetFormat();
	if (targetFormat == VK_FORMAT_UNDEFINED)
		return VK_NULL_HANDLE;
	const VkImageAspectFlags targetAspect = targetTex->isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
	if (targetTex->isDepth)
	{
		VkFormatProperties l_fmtProps{};
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, targetFormat, &l_fmtProps);
		const VkFormatFeatureFlags l_req = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		if ((l_fmtProps.optimalTilingFeatures & l_req) != l_req)
		{
			static uint32 l_wyFmtFailLogs = 0;
			if (l_wyFmtFailLogs < 4)
			{
				l_wyFmtFailLogs++;
				cemuLog_log(LogType::Force, "AndWellU: depth720 snapshot unsupported format {} features=0x{:x} req=0x{:x}", (int)targetFormat, (uint32)l_fmtProps.optimalTilingFeatures, (uint32)l_req);
			}
			return VK_NULL_HANDLE;
		}
	}

	// Preserve the exact component swizzle of the sampled depth view in the snapshot image view.
	// All depth bindings overriding for one target must agree on the swizzle (prototype limit).
	uint32 l_depthSwizzle = 0;
	LatteTextureViewVk* l_depthView = nullptr;
	bool l_hasDepthSwizzle = false;
	if (targetTex->isDepth)
	{
		for (auto& tb : pixelDS->wyTexBindings)
		{
			if (tb.baseTexture != targetTex || !tb.view)
				continue;
			if (!l_hasDepthSwizzle)
			{
				l_hasDepthSwizzle = true;
				l_depthSwizzle = tb.samplerSwizzle & 0x0FFF0000;
				l_depthView = tb.view;
			}
			else if ((tb.samplerSwizzle & 0x0FFF0000) != l_depthSwizzle)
				return VK_NULL_HANDLE;
		}
		if (!l_hasDepthSwizzle)
			return VK_NULL_HANDLE;
	}

	const bool isArrayTex = (!targetTex->isDepth && targetTex->dim == Latte::E_DIM::DIM_2D_ARRAY && targetTex->depth > 1);
	const uint32 targetMips = isArrayTex ? (uint32)std::max(1, targetTex->mipLevels) : 1u;
	const uint32 targetLayers = isArrayTex ? (uint32)std::max(1, targetTex->depth) : 1u;

	// find snapshot image. Depth copies are keyed by source texture identity as well as format/size,
	// swizzle and command-buffer slot so same-format textures can never alias one cached snapshot.
	uint64 snapKey = ((uint64)targetAspect << 60) ^ ((uint64)targetFormat << 48) ^ ((uint64)targetW << 24) ^ (uint64)targetH;
	if (isArrayTex)
	{
		snapKey ^= ((uint64)targetLayers << 36) ^ ((uint64)targetMips << 30) ^ 0xA5A5000000000000ULL;
	}
	if (reuseIfClean)
	{
		// Per-texture snapshot key so read-only color attachments never alias another color target.
		snapKey ^= ((uint64)(uintptr_t)targetTex * 0x9e3779b97f4a7c15ULL);
	}
	if (targetTex->isDepth)
	{
		// One snapshot per source texture AND per in-flight command buffer slot, so recording a
		// later frame can never overwrite a snapshot still read by an earlier submitted frame.
		snapKey ^= ((uint64)(uintptr_t)targetTex * 0x9e3779b97f4a7c15ULL);
		snapKey ^= ((uint64)(uint32)m_commandBufferIndex * 0xbf58476d1ce4e5b9ULL);
		snapKey ^= ((uint64)l_depthSwizzle << 31);
	}
	const uint32 l_ringDepth = WyS1gDepth();
	uint32 l_ringSlot = 0;
	if (l_ringDepth >= 2)
	{
		const uint64 l_baseKey = snapKey;
		uint32& l_next = g_wys1gNext[l_baseKey];
		l_ringSlot = l_next % l_ringDepth;
		l_next++;
		if (l_ringSlot > 0)
		{
			const uint64 l_estBytes = (uint64)targetW * (uint64)targetH * 4ull * (uint64)targetLayers;
			if (g_wys1gAllocBytes + l_estBytes > WyS1gMemCap())
			{
				l_ringSlot = 0;
				g_wys1gFallbackCount++;
			}
			else
			{
				snapKey ^= ((uint64)l_ringSlot * 0x9e3779b97f4a7c15ULL) ^ 0x5A5A5A5A5A5A5A5AULL;
			}
		}
		g_wys1gUseCount++;
		WyS1gLog(l_ringDepth, g_wys1gUseCount == 1);
	}
	SnapshotImage* snap = nullptr;
	auto snapIt = s_snapshots.find(snapKey);
	if (snapIt != s_snapshots.end())
	{
		snap = snapIt->second;
	}
	else
	{
		snap = new SnapshotImage();
		VkImageCreateInfo imageInfo{};
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
		imageInfo.format = targetFormat;
		imageInfo.extent = { targetW, targetH, 1 };
		imageInfo.mipLevels = targetMips;
		imageInfo.arrayLayers = targetLayers;
		imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		WyS1eLogSnapImg(imageInfo, "snap");
		if (vkCreateImage(m_logicalDevice, &imageInfo, nullptr, &snap->image) != VK_SUCCESS)
		{
			cemuLog_log(LogType::Force, "AndWellU: self-feedback snapshot image creation failed ({}x{}x{} mips={} fmt={})", targetW, targetH, targetLayers, targetMips, (int)targetFormat);
			delete snap;
			return VK_NULL_HANDLE;
		}
		G2B::ImageCreate((uint64_t)(uintptr_t)snap->image, (uint32_t)(isArrayTex ? Latte::E_DIM::DIM_2D_ARRAY : Latte::E_DIM::DIM_2D), 0, (uint32_t)targetFormat,
			(uint32_t)targetW, (uint32_t)targetH, 1, targetMips, targetLayers, 1, (uint32_t)VK_IMAGE_TILING_OPTIMAL,
			(uint32_t)(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT), 0, targetTex->isDepth ? 1u : 0u, 0, 0, 0);
		VkMemoryRequirements memRequirements{};
		vkGetImageMemoryRequirements(m_logicalDevice, snap->image, &memRequirements);
		uint32 memIndex = 0;
		if (!memoryManager->FindMemoryType(memRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memIndex))
		{
			vkDestroyImage(m_logicalDevice, snap->image, nullptr);
			delete snap;
			return VK_NULL_HANDLE;
		}
		VkMemoryAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = memRequirements.size;
		allocInfo.memoryTypeIndex = memIndex;
		if (vkAllocateMemory(m_logicalDevice, &allocInfo, nullptr, &snap->memory) != VK_SUCCESS)
		{
			vkDestroyImage(m_logicalDevice, snap->image, nullptr);
			delete snap;
			return VK_NULL_HANDLE;
		}
		vkBindImageMemory(m_logicalDevice, snap->image, snap->memory, 0);
		if (l_ringSlot > 0)
		{
			g_wys1gAllocBytes += memRequirements.size;
			g_wys1gExtraSlots++;
			cemuLog_log(LogType::Force, "[S1G] alloc slot={} size={} total={} extraSlots={}", l_ringSlot, (uint64)memRequirements.size, g_wys1gAllocBytes, g_wys1gExtraSlots);
		}
		VkImageViewCreateInfo viewInfo{};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = snap->image;
		viewInfo.viewType = isArrayTex ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.format = targetFormat;
		viewInfo.subresourceRange.aspectMask = targetAspect;
		viewInfo.subresourceRange.baseMipLevel = 0;
		viewInfo.subresourceRange.levelCount = targetMips;
		viewInfo.subresourceRange.baseArrayLayer = 0;
		viewInfo.subresourceRange.layerCount = targetLayers;
		if (targetTex->isDepth && l_depthView)
			viewInfo.components = l_depthView->wyGetSamplerComponentMapping(l_depthSwizzle);
		if (vkCreateImageView(m_logicalDevice, &viewInfo, nullptr, &snap->view) != VK_SUCCESS)
		{
			vkFreeMemory(m_logicalDevice, snap->memory, nullptr);
			vkDestroyImage(m_logicalDevice, snap->image, nullptr);
			delete snap;
			return VK_NULL_HANDLE;
		}
		G2B::ViewCreate((uint64_t)(uintptr_t)snap->view, (uint64_t)(uintptr_t)snap->image,
			(uint32_t)viewInfo.viewType, (uint32_t)targetFormat, (uint32_t)targetAspect, 0, targetMips, 0, targetLayers);
		snap->width = targetW;
		snap->height = targetH;
		snap->mipLevels = targetMips;
		snap->arrayLayers = targetLayers;
		snap->isArray = isArrayTex;
		snap->format = targetFormat;
		snap->layout = VK_IMAGE_LAYOUT_UNDEFINED;
		s_snapshots[snapKey] = snap;
	}

	// build (or rebuild) the shadow descriptor set that binds the snapshot for the self-sampled units
	std::vector<uint64> l_shadowPpSig;
	for (const auto& tb : pixelDS->wyTexBindings)
	{
		if (!tb.baseTexture || tb.baseTexture == targetTex || !tb.baseTexture->WyIsPpAltActive())
			continue;
		auto* ppv = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
		l_shadowPpSig.push_back((uint64)tb.binding);
		l_shadowPpSig.push_back((uint64)(uintptr_t)tb.baseTexture);
		l_shadowPpSig.push_back(tb.baseTexture->WyGetPpFlipGen());
		l_shadowPpSig.push_back((uint64)tb.samplerSwizzle);
		l_shadowPpSig.push_back((uint64)(uintptr_t)(ppv ? ppv->m_textureImageView : VK_NULL_HANDLE));
		l_shadowPpSig.push_back((uint64)tb.baseTexture->GetSampledLayout());
	}
	bool rebuiltShadow = false;
	if (pixelDS->wyShadowDS == VK_NULL_HANDLE || pixelDS->wyShadowTarget != targetTex ||
		pixelDS->wyShadowPpSig != l_shadowPpSig ||
		(pixelDS->wyMirrorDS != VK_NULL_HANDLE && pixelDS->wyShadowMirrorDS == VK_NULL_HANDLE) ||
		(pixelDS->wyShadowSnapKey != snapKey))
	{
		rebuiltShadow = true;
		pixelDS->wyShadowSnapKey = snapKey;
		pixelDS->wyShadowPpSig = l_shadowPpSig;
		if (pixelDS->wyShadowDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(pixelDS->wyShadowDS);
			pixelDS->wyShadowDS = VK_NULL_HANDLE;
		}
		if (pixelDS->wyShadowMirrorDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(pixelDS->wyShadowMirrorDS);
			pixelDS->wyShadowMirrorDS = VK_NULL_HANDLE;
			pixelDS->wyShadowMirrorTarget = nullptr;
			pixelDS->wyContentEpoch++;
		}
		VkDescriptorSetLayout dsl = pixelDS->pipeline_info->m_vkrObjPipeline->m_pixelDSL;
		auto buildShadowFrom = [&](VkDescriptorSet src) -> VkDescriptorSet
		{
			VkDescriptorSetAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			allocInfo.descriptorPool = m_descriptorPool;
			allocInfo.descriptorSetCount = 1;
			allocInfo.pSetLayouts = &dsl;
			VkDescriptorSet shadow = VK_NULL_HANDLE;
			if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &shadow) != VK_SUCCESS)
				return VK_NULL_HANDLE;
			G2B::DsAlloc((uint64_t)(uintptr_t)shadow, (uint32_t)LatteConst::ShaderType::Pixel);
			std::vector<VkCopyDescriptorSet> copies;
			copies.reserve(pixelDS->wyBindings.size());
			for (uint32 b : pixelDS->wyBindings)
			{
				VkCopyDescriptorSet c{};
				c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
				c.srcSet = src;
				c.srcBinding = b;
				c.srcArrayElement = 0;
				c.dstSet = shadow;
				c.dstBinding = b;
				c.dstArrayElement = 0;
				c.descriptorCount = 1;
				copies.push_back(c);
			}
			if (!copies.empty())
				vkUpdateDescriptorSets(m_logicalDevice, 0, nullptr, (uint32)copies.size(), copies.data());
				G2B::DsUpdate((uint64_t)(uintptr_t)shadow, 0, (uint32_t)copies.size());
			// override the sampled bindings that point at the self-sampled target
			std::vector<VkDescriptorImageInfo> overriddenInfos;
			std::vector<uint32> overriddenBindings;
			for (auto& tb : pixelDS->wyTexBindings)
			{
				VkDescriptorImageInfo ii = tb.imageInfo;
				if (tb.baseTexture == targetTex)
				{
					VkImageView sv = (!targetTex->isDepth && tb.view)
						? GetOrCreateSwizzleView(m_logicalDevice, snap, tb.view, tb.samplerSwizzle)
						: snap->view;
					if (sv == VK_NULL_HANDLE)
					{
						wyReleaseDescriptorSetLater(shadow);
						return VK_NULL_HANDLE;
					}
					ii.imageView = sv;
					ii.imageLayout = targetTex->GetSampledLayout();
				}
				else if (tb.baseTexture && tb.baseTexture->WyIsPpAltActive())
				{
					auto* ppv = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
					if (!ppv)
					{
						wyReleaseDescriptorSetLater(shadow);
						return VK_NULL_HANDLE;
					}
					ppv->flagForCurrentCommandBuffer();
					if (auto* po = tb.baseTexture->WyGetPpTexObj())
						po->flagForCurrentCommandBuffer();
					ii.imageView = ppv->m_textureImageView;
					ii.imageLayout = tb.baseTexture->GetSampledLayout();
				}
				else
				{
					continue;
				}
				overriddenInfos.push_back(ii);
				overriddenBindings.push_back(tb.binding);
			}
			if (!overriddenBindings.empty())
			{
				std::vector<VkWriteDescriptorSet> writes(overriddenBindings.size());
				for (size_t i = 0; i < overriddenBindings.size(); i++)
				{
					writes[i] = {};
					writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[i].dstSet = shadow;
					writes[i].dstBinding = overriddenBindings[i];
					writes[i].dstArrayElement = 0;
					writes[i].descriptorCount = 1;
					writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					writes[i].pImageInfo = &overriddenInfos[i];
				}
				vkUpdateDescriptorSets(m_logicalDevice, (uint32)writes.size(), writes.data(), 0, nullptr);
				G2B::DsUpdate((uint64_t)(uintptr_t)shadow, (uint32_t)writes.size(), 0);
			}
			return shadow;
		};
		VkDescriptorSet shadow = buildShadowFrom(pixelDS->m_vkObjDescriptorSet->descriptorSet);
		if (shadow == VK_NULL_HANDLE)
			return VK_NULL_HANDLE;
		pixelDS->wyShadowDS = shadow;
		pixelDS->wyShadowTarget = targetTex;
		pixelDS->wyShadowSnapKey = snapKey;
		pixelDS->wyContentEpoch++;
		// OE375: also prepare the mirror-uniform variant of the self-feedback shadow when needed
		VkDescriptorSet mirrorSrc = wyEnsureMirrorDescriptorSet(pixelDS);
		if (mirrorSrc != VK_NULL_HANDLE)
		{
			VkDescriptorSet shadowMirror = buildShadowFrom(mirrorSrc);
			if (shadowMirror != VK_NULL_HANDLE)
			{
				pixelDS->wyShadowMirrorDS = shadowMirror;
				pixelDS->wyShadowMirrorTarget = targetTex;
				pixelDS->wyContentEpoch++;
			}
		}
	}

	uint64 l_curOverlapSum = 0;
	bool l_incrementalArrayCopy = false;
	if (reuseIfClean)
	{
		const uint32 l_ovMips = isArrayTex ? targetMips : 1u;
		const uint32 l_ovLayers = isArrayTex ? targetLayers : 1u;
		for (uint32 om = 0; om < l_ovMips; ++om)
		{
			for (uint32 os = 0; os < l_ovLayers; ++os)
			{
				const LatteTextureSliceMipInfo* l_sm = targetTex->GetSliceMipArrayEntry((sint32)os, (sint32)om);
				if (l_sm)
				{
					for (const auto& ov : l_sm->list_dataOverlap)
						if (ov.destTexture)
							l_curOverlapSum += ov.destTexture->lastUpdateEventCounter;
				}
			}
		}
		const uint64 l_curCbId = GetCurrentCommandBufferId();
		const bool l_sameOpenFboBase = (m_state.activeRenderpassFBO != nullptr &&
			m_state.activeRenderpassFBO == m_state.activeFBO &&
			!m_state.colorBufferSyncPending &&
			snap->cleanFbo == m_state.activeFBO &&
			snap->cleanSyncEpoch == m_wyColorSyncEpoch);
		const bool l_wyNoSyncSnapReuse = WyNoSyncSnapReuseEnabled(false);
		const bool l_sameOpenFboNoSync = (l_sameOpenFboBase &&
			(snap->cleanWriteGen == targetTex->m_wyColorWriteGen ||
			l_wyNoSyncSnapReuse ||
			WyR17Probes::IsBisectAddr(targetTex->physAddress)));
		WyR17Probes::SlotStatTracker::Inst().OnTextureRead(targetTex);
		if (l_sameOpenFboBase && snap->cleanValid && snap->cleanTex == targetTex &&
			snap->cleanCmdBufId == l_curCbId &&
			snap->cleanTransferSeq == targetTex->m_wyTransferWriteSeq &&
			snap->cleanOverlapSum == l_curOverlapSum &&
			snap->cleanUpdateEvent == targetTex->lastUpdateEventCounter &&
			snap->cleanFlushWrite == targetTex->m_vkFlushIndex_write &&
			snap->cleanWriteGen != targetTex->m_wyColorWriteGen)
		{
			AndWellUSelfFeedback::R17WgNoteRecap(targetTex, 2);
			AndWellUSelfFeedback::R17ProbeRecordRecap(targetTex, m_state.activeFBO, pixelDS, m_state.activePipelineInfo, m_state.currentViewport, 2);
			AndWellUSelfFeedback::R17RecRecordRecap(targetTex, snap->cleanFbo, m_state.activeFBO, l_curCbId, pixelDS, m_state.activePipelineInfo, 2);
			WyR17Probes::IntervalTracker::Inst().OnSample(targetTex, LatteGPUState.frameCounter);
			if (WyR17Probes::SpvDumpEnabled() && pixelDS && m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShaderVk)
			{
				uint32 bIdx = 0;
				for (const auto& tb : pixelDS->wyTexBindings)
					if (tb.baseTexture == targetTex) { bIdx = tb.binding; break; }
				WyR17Probes::MaybeDumpSpv(m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL,
					bIdx, m_state.activePipelineInfo->pixelShaderVk->GetWySubpassSpv(), LatteGPUState.frameCounter);
			}
		}
		const bool l_nonFboClean = (snap->cleanValid && snap->cleanTex == targetTex &&
			snap->cleanCmdBufId == l_curCbId &&
			snap->cleanTransferSeq == targetTex->m_wyTransferWriteSeq &&
			snap->cleanOverlapSum == l_curOverlapSum &&
			snap->cleanUpdateEvent == targetTex->lastUpdateEventCounter &&
			snap->cleanFlushWrite == targetTex->m_vkFlushIndex_write);
		if (l_nonFboClean && (l_sameOpenFboNoSync || snap->cleanWriteGen == targetTex->m_wyColorWriteGen))
		{
			if (WyR17Probes::S1kEnabled())
				AndWellUS1k::OnSingleReuse(LatteGPUState.frameCounter);
			if (l_sameOpenFboNoSync)
				AndWellUSelfFeedback::R17RecordShortcut(targetTex, snap->cleanWriteGen, snap->cleanWriteGen != targetTex->m_wyColorWriteGen, 2);
			return pixelDS->wyShadowDS;
		}
		if (isArrayTex && l_nonFboClean && snap->layout != VK_IMAGE_LAYOUT_UNDEFINED &&
			snap->subClean.size() == (size_t)targetMips * (size_t)targetLayers)
		{
			bool anyDirty = false;
			for (uint8 c : snap->subClean)
			{
				if (c == 0) { anyDirty = true; break; }
			}
			// R16-b: fail-closed — if writeGen changed but subClean shows no dirty subresource, force full recapture.
			if (anyDirty)
			{
				l_incrementalArrayCopy = true;
			}
		}
	}
	if (isArrayTex && !l_incrementalArrayCopy)
	{
		snap->subClean.assign((size_t)targetMips * (size_t)targetLayers, (uint8)0);
	}
	if (WyS1bProbe::Enabled())
	{
		uint32_t l_missMask = 0;
		if (!reuseIfClean)
			l_missMask |= 1u;
		if (!snap->cleanValid)
			l_missMask |= 2u;
		else
		{
			if (snap->cleanTex != targetTex) l_missMask |= 4u;
			if (snap->cleanCmdBufId != GetCurrentCommandBufferId()) l_missMask |= 8u;
			if (snap->cleanTransferSeq != targetTex->m_wyTransferWriteSeq) l_missMask |= 16u;
			if (snap->cleanOverlapSum != l_curOverlapSum) l_missMask |= 32u;
			if (snap->cleanUpdateEvent != targetTex->lastUpdateEventCounter) l_missMask |= 64u;
			if (snap->cleanFlushWrite != targetTex->m_vkFlushIndex_write) l_missMask |= 128u;
			if (snap->cleanWriteGen != targetTex->m_wyColorWriteGen) l_missMask |= 256u;
		}
		if (!(m_state.activeRenderpassFBO != nullptr && m_state.activeRenderpassFBO == m_state.activeFBO &&
			!m_state.colorBufferSyncPending && snap->cleanFbo == m_state.activeFBO &&
			snap->cleanSyncEpoch == m_wyColorSyncEpoch))
			l_missMask |= 512u;
		WyS1bProbe::OnSelfSnapMiss(l_missMask);
	}

	// (depth targets are handled by wy_getDepth720SnapshotDS above)
	// GPU copy of the current attachment content into the snapshot image (must be outside a renderpass)
	if (WyR17Probes::S1kEnabled())
	{
		AndWellUS1k::OnSingleBreak(LatteGPUState.frameCounter);
		AndWellUS1k::NotePendingFmt((uint32)targetTex->GetFormat());
	}
	WyPerf_AccountSelfSnap(targetW, targetH); // OE365
	draw_endRenderPass(WyFboBrkSelfSnap); // OE381v
	VKRObjectTexture* srcImageObj = targetTex->GetImageObj();
	srcImageObj->flagForCurrentCommandBuffer();
	VkCommandBuffer cmdBuf = m_state.currentCommandBuffer;
	VkImageSubresourceRange snapRange{};
	snapRange.aspectMask = targetAspect;
	snapRange.baseMipLevel = 0;
	snapRange.levelCount = targetMips;
	snapRange.baseArrayLayer = 0;
	snapRange.layerCount = targetLayers;
	const VkImageLayout l_snapRestLayout = targetTex->GetSampledLayout();
	const VkImageLayout l_tgtDefLayout = targetTex->GetDefaultLayout();
	const bool l_tgtIsDepth = (targetAspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
	const VkPipelineStageFlags l_attStage = l_tgtIsDepth
		? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
		: VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	const VkAccessFlags l_attWrite = l_tgtIsDepth
		? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
		: VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	const VkAccessFlags l_attRead = l_tgtIsDepth
		? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
		: VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
	if (WyS1hEnabled())
	{
		const VkImageLayout l_s1iTgtPre = targetTex->GetImageLayout(snapRange);
		const VkImageLayout l_s1iSnapPre = snap->layout;
		WyS1iLogLayouts(l_s1iTgtPre, l_s1iSnapPre, l_tgtDefLayout, l_snapRestLayout);
		g_wys1hSnaps++;
		if (WyS1hIsAttachmentLayout(l_s1iTgtPre))
			g_wys1hCandLayout++;
	}
	{
		std::vector<VkImageMemoryBarrier> pre;
		pre.reserve((size_t)targetMips * (size_t)targetLayers * (l_incrementalArrayCopy ? 2u : 1u) + 1u);
		if (isArrayTex)
		{
			for (uint32 m = 0; m < targetMips; ++m)
			{
				for (uint32 sl = 0; sl < targetLayers; ++sl)
				{
					if (l_incrementalArrayCopy && snap->subClean[(size_t)m * (size_t)targetLayers + sl] != 0)
						continue;
					VkImageSubresourceRange sub{ targetAspect, m, 1, sl, 1 };
					VkImageMemoryBarrier b{};
					b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
					b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					b.image = srcImageObj->m_image;
					b.subresourceRange = sub;
					b.oldLayout = targetTex->GetImageLayout(sub);
					b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
					b.srcAccessMask = l_attWrite | VK_ACCESS_TRANSFER_WRITE_BIT;
					b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
					pre.push_back(b);
					targetTex->SetImageLayout(sub, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
					if (l_incrementalArrayCopy)
					{
						VkImageMemoryBarrier db{};
						db.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
						db.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
						db.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
						db.image = snap->image;
						db.subresourceRange = sub;
						db.oldLayout = snap->layout;
						db.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
						db.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
						db.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
						pre.push_back(db);
					}
				}
			}
		}
		else
		{
			VkImageMemoryBarrier b{};
			b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = srcImageObj->m_image;
			b.subresourceRange = snapRange;
			b.oldLayout = targetTex->GetImageLayout(snapRange);
			b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			b.srcAccessMask = l_attWrite | VK_ACCESS_TRANSFER_WRITE_BIT;
			b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			pre.push_back(b);
			targetTex->SetImageLayout(snapRange, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		}
		if (!l_incrementalArrayCopy)
		{
			VkImageMemoryBarrier dstB{};
			dstB.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			dstB.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			dstB.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			dstB.image = snap->image;
			dstB.subresourceRange = snapRange;
			dstB.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			dstB.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			dstB.srcAccessMask = 0;
			dstB.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			pre.push_back(dstB);
		}

		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		const sint32 l_s1hPre = WyS1hEnabled() ? wyGpuProbeBegin(0xFE000030u) : -1;
		vkCmdPipelineBarrier(cmdBuf,
			l_attStage | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, (uint32)pre.size(), pre.data());
		if (l_s1hPre >= 0) wyGpuProbeEnd(l_s1hPre);
	}
	std::vector<VkImageCopy> regions;
	regions.reserve(l_incrementalArrayCopy ? (size_t)targetMips * (size_t)targetLayers : (size_t)targetMips);
	uint64 l_arrayCopyBytes = 0;
	const uint32 l_bpp = std::max<uint32>(targetTex->GetBPP() / 8u, 1u);
	for (uint32 m = 0; m < targetMips; ++m)
	{
		const uint32 mw = std::max<uint32>(1u, targetW >> m);
		const uint32 mh = std::max<uint32>(1u, targetH >> m);
		if (l_incrementalArrayCopy)
		{
			for (uint32 sl = 0; sl < targetLayers; ++sl)
			{
				if (snap->subClean[(size_t)m * (size_t)targetLayers + sl] != 0)
					continue;
				VkImageCopy r{};
				r.srcSubresource = { targetAspect, m, sl, 1 };
				r.dstSubresource = { targetAspect, m, sl, 1 };
				r.extent = { mw, mh, 1 };
				regions.push_back(r);
				l_arrayCopyBytes += (uint64)mw * (uint64)mh * (uint64)l_bpp;
			}
		}
		else
		{
			VkImageCopy r{};
			r.srcSubresource = { targetAspect, m, 0, targetLayers };
			r.dstSubresource = { targetAspect, m, 0, targetLayers };
			r.extent = { mw, mh, 1 };
			regions.push_back(r);
			l_arrayCopyBytes += (uint64)mw * (uint64)mh * (uint64)targetLayers * (uint64)l_bpp;
		}
	}
	if (isArrayTex)
	{
		static std::atomic<uint64> s_arrCopyCnt{ 0 };
		static std::atomic<uint64> s_arrCopyBytes{ 0 };
		const uint64 c = s_arrCopyCnt.fetch_add(1, std::memory_order_relaxed) + 1;
		const uint64 tb = s_arrCopyBytes.fetch_add(l_arrayCopyBytes, std::memory_order_relaxed) + l_arrayCopyBytes;
		if (c <= 10 || (c % 50) == 0)
			cemuLog_log(LogType::Force, "AndWellU_ArraySelfCopy[{}]: fr={} addr={:08x} {}x{}x{} mips={} inc={} reg={} thisMB={:.2f} totalMB={:.2f}",
				c, LatteGPUState.frameCounter, targetTex->physAddress, targetW, targetH, targetLayers, targetMips,
				l_incrementalArrayCopy ? 1 : 0, (uint32)regions.size(),
				(double)l_arrayCopyBytes / (1024.0 * 1024.0), (double)tb / (1024.0 * 1024.0));
	}
	G2B::Copy((uint64_t)(uintptr_t)srcImageObj->m_image, (uint64_t)(uintptr_t)snap->image,
		(uint32_t)srcImageObj->m_format, (uint32_t)snap->format, targetW, targetH, targetW, targetH,
		0, 0, 0, 0, targetW, targetH, 0, 0, 0, 0, isArrayTex ? "ArraySelfSnap" : "SelfSnap");
	const sint32 l_wySnapProbe = wyGpuProbeBegin(0xFE000003u);
		if (WyR17Probes::M3Mode() == 2 && !isArrayTex)
			AndWellUSelfFeedback::R17M3L2PreCopyDiff(this, cmdBuf, m_logicalDevice, m_physicalDevice, srcImageObj->m_image, snap->image, snap->cleanValid, targetW, targetH, targetTex->physAddress, LatteGPUState.frameCounter);
		if (WyR17Probes::M3Mode() == 1)
			WyR17Probes::M3Tracker::Inst().OnCopy(targetTex->physAddress, LatteGPUState.frameCounter);
		const sint32 l_r17CpyTs2 = WyR17Probes::TsEnabled() ? wyGpuProbeBegin(0xFE000020u) : -1;
		if (l_r17CpyTs2 >= 0 && AndWellUSelfFeedback::s_r17BreakTsSlot >= 0)
			wyGpuProbeMarkBreak(l_r17CpyTs2);
		vkCmdCopyImage(cmdBuf, srcImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, snap->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32)regions.size(), regions.data());
		if (l_r17CpyTs2 >= 0) wyGpuProbeEnd(l_r17CpyTs2);
		g_wys1eDiag.snapSrcPhys = (uint64)targetTex->physAddress;
		WyS1cNoteSnapshot(pixelDS, targetTex, 1, l_arrayCopyBytes, AndWellUSelfFeedback::s_lastEndedMrtCount);
		WyS1bProbe::OnSnapshot(1, (uintptr_t)targetTex->physAddress, targetW, targetH, (uint32_t)targetTex->format, (uintptr_t)snap->image, LatteGPUState.frameCounter);
	wyGpuProbeEnd(l_wySnapProbe);
	{
		if (l_incrementalArrayCopy)
		{
			std::vector<VkImageMemoryBarrier> post;
			post.reserve(regions.size() * 2u);
			for (uint32 m = 0; m < targetMips; ++m)
			{
				for (uint32 sl = 0; sl < targetLayers; ++sl)
				{
					const size_t idx = (size_t)m * (size_t)targetLayers + sl;
					if (snap->subClean[idx] != 0)
						continue;
					snap->subClean[idx] = 1;
					VkImageSubresourceRange sub{ targetAspect, m, 1, sl, 1 };
					VkImageMemoryBarrier pb0{};
					pb0.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
					pb0.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					pb0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					pb0.image = snap->image;
					pb0.subresourceRange = sub;
					pb0.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
					pb0.newLayout = l_snapRestLayout;
					pb0.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					pb0.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
					post.push_back(pb0);

					VkImageMemoryBarrier pb1{};
					pb1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
					pb1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					pb1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					pb1.image = srcImageObj->m_image;
					pb1.subresourceRange = sub;
					pb1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
					pb1.newLayout = l_tgtDefLayout;
					pb1.srcAccessMask = 0;
					pb1.dstAccessMask = l_attRead | l_attWrite | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
					post.push_back(pb1);
					targetTex->SetImageLayout(sub, l_tgtDefLayout);
				}
			}
			if (WyPerf_CopyShadowEnabled())
				WyPerf_CopyShadowOnBarrier(0);
			const sint32 l_s1hPostA = WyS1hEnabled() ? wyGpuProbeBegin(0xFE000031u) : -1;
			vkCmdPipelineBarrier(cmdBuf,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				l_attStage | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, nullptr, 0, nullptr, (uint32)post.size(), post.data());
			if (l_s1hPostA >= 0) wyGpuProbeEnd(l_s1hPostA);
			snap->layout = l_snapRestLayout;
		}
		else
		{
			if (isArrayTex)
				std::fill(snap->subClean.begin(), snap->subClean.end(), (uint8)1);
			VkImageMemoryBarrier post[2]{};
			post[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			post[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			post[0].image = snap->image;
			post[0].subresourceRange = snapRange;
			post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			post[0].newLayout = l_snapRestLayout;
			post[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			post[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

			post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			post[1].image = srcImageObj->m_image;
			post[1].subresourceRange = snapRange;
			post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			post[1].newLayout = l_tgtDefLayout;
			post[1].srcAccessMask = 0; // src was only read by TRANSFER_READ
			post[1].dstAccessMask = l_attRead | l_attWrite | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

			if (WyS1hSplitPost())
			{
				const sint32 l_s1hPostSnap = wyGpuProbeBegin(0xFE000032u);
				vkCmdPipelineBarrier(cmdBuf,
					VK_PIPELINE_STAGE_TRANSFER_BIT,
					l_attStage | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
					0, 0, nullptr, 0, nullptr, 1, &post[0]);
				if (l_s1hPostSnap >= 0) wyGpuProbeEnd(l_s1hPostSnap);
				const sint32 l_s1hPostTgt = wyGpuProbeBegin(0xFE000033u);
				vkCmdPipelineBarrier(cmdBuf,
					VK_PIPELINE_STAGE_TRANSFER_BIT,
					l_attStage | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
					0, 0, nullptr, 0, nullptr, 1, &post[1]);
				if (l_s1hPostTgt >= 0) wyGpuProbeEnd(l_s1hPostTgt);
			}
			else
			{
				const sint32 l_s1hPostB = WyS1hEnabled() ? wyGpuProbeBegin(0xFE000031u) : -1;
				vkCmdPipelineBarrier(cmdBuf,
					VK_PIPELINE_STAGE_TRANSFER_BIT,
					l_attStage | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
					0, 0, nullptr, 0, nullptr, 2, post);
				if (l_s1hPostB >= 0) wyGpuProbeEnd(l_s1hPostB);
			}
			snap->layout = l_snapRestLayout;
			targetTex->SetImageLayout(snapRange, l_tgtDefLayout);
		}
	}
	if (!WyG2BNarrowBarrierEnabled())
	{
		VkMemoryBarrier mb{};
		mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
		mb.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
	}
	if (reuseIfClean)
	{
		snap->cleanTex = targetTex;
		snap->cleanFbo = m_state.activeFBO;
		snap->cleanSyncEpoch = m_wyColorSyncEpoch;
		snap->cleanWriteGen = targetTex->m_wyColorWriteGen;
		snap->cleanUpdateEvent = targetTex->lastUpdateEventCounter;
		snap->cleanFlushWrite = targetTex->m_vkFlushIndex_write;
		snap->cleanTransferSeq = targetTex->m_wyTransferWriteSeq;
		snap->cleanOverlapSum = l_curOverlapSum;
		snap->cleanCmdBufId = GetCurrentCommandBufferId();
		snap->cleanValid = true;
	}
	else
	{
		snap->cleanValid = false;
	}
	return pixelDS->wyShadowDS;
}

void VulkanRenderer::SurfaceSync(Latte::E_COHER_CNTL coher, MPTR address, uint32 size)
{
	if (static_cast<uint32>(coher & Latte::E_COHER_CNTL::CB_ALL_DEST_BASE_ENA) != 0)
	{
		m_state.colorBufferSyncPending = true;
		m_wyColorSyncEpoch++;
	}
}

void VulkanRenderer::sync_inputTexturesChanged(bool withinFeedbackLoopRenderPass)
{
	if (!withinFeedbackLoopRenderPass && WyDrcSkip_GetState().activeTrackedCount.load(std::memory_order_relaxed) > 0)
	{
		// Do not self-taint a DRC scanbuffer when a pass writes solely to that same DRC range.
		auto isSameOnlyFboTarget = [&](const LatteTexture* t) -> bool {
			CachedFBOVk* fbo = m_state.activeFBO;
			if (!fbo || !t) return false;
			uint32 pStart = 0, pSize = 0;
			LatteTexture_GetPhysicalRange(t, pStart, pSize);
			if (pSize == 0) return false;
			uint32 n = 0;
			for (uint32 i = 0; i < 8; ++i)
			{
				LatteTextureView* v = fbo->colorBuffer[i].texture;
				if (!v || !v->baseTexture) continue;
				uint32 vStart = 0, vSize = 0;
				LatteTexture_GetPhysicalRange(v->baseTexture, vStart, vSize);
				if (vStart != pStart || vSize != pSize) return false;
				++n;
			}
			if (fbo->depthBuffer.texture && fbo->depthBuffer.texture->baseTexture)
			{
				uint32 dStart = 0, dSize = 0;
				LatteTexture_GetPhysicalRange(fbo->depthBuffer.texture->baseTexture, dStart, dSize);
				if (dStart != pStart || dSize != pSize) return false;
			}
			return n > 0;
		};
		const VkDescriptorSetInfo* l_taintDs[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
		const uint32 l_taintFc = LatteGPUState.frameCounter;
		for (const VkDescriptorSetInfo* l_ds : l_taintDs)
		{
			if (!l_ds) continue;
			auto noteRead = [&](const LatteTexture* t) {
				if (!t) return;
				uint32 l_taintStart = 0, l_taintSize = 0;
				LatteTexture_GetPhysicalRange(t, l_taintStart, l_taintSize);
				if (!WyDrcSkip_MayOverlapAnyTracked(l_taintStart, l_taintSize)) return;
				if (isSameOnlyFboTarget(t)) return;
				if (WyDrcSkip_NoteNonDrcRead(l_taintStart, l_taintSize, l_taintFc))
				{
					static std::atomic<uint32> s_tLog{ 0 };
					if (s_tLog.fetch_add(1, std::memory_order_relaxed) < 8)
					{
						const VkExtent2D e = m_state.activeFBO ? m_state.activeFBO->GetExtend() : VkExtent2D{0,0};
						cemuLog_log(LogType::Force, "WYDRCSKIP taint(sample): f={} src={:08x} fbo={}x{}", l_taintFc, t->physAddress, e.width, e.height);
					}
				}
			};
			for (LatteTextureView* l_view : l_ds->list_referencedViews)
				if (l_view) noteRead(l_view->baseTexture);
			for (const auto& l_tb : l_ds->wyTexBindings)
				noteRead(l_tb.baseTexture);
		}
	}
	// G-2B optimal layout: batch-transition any newly created sampled subresources from UNDEFINED
	// to their resting optimal layout once (zero steady-state barriers; only outside a render pass).
	if (!withinFeedbackLoopRenderPass && m_state.activeRenderpassFBO == nullptr && UseG2BOptLayout())
	{
		std::vector<VkImageMemoryBarrier> l_initBarriers;
		const VkDescriptorSetInfo* l_dsList[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
		for (const VkDescriptorSetInfo* l_ds : l_dsList)
		{
			if (!l_ds)
				continue;
			for (LatteTextureView* l_view : l_ds->list_referencedViews)
			{
				if (!l_view || !l_view->baseTexture)
					continue;
				auto* l_texVk = static_cast<LatteTextureVk*>(l_view->baseTexture);
				if (!l_texVk->HasAnyUndefinedLayout())
					continue;
				const VkImageLayout l_dstLayout = l_texVk->GetDefaultLayout();
				const VkImageAspectFlags l_aspect = l_texVk->GetImageAspect();
				const sint32 l_mEnd = std::min<sint32>(l_view->firstMip + std::max<sint32>(l_view->numMip, 1), (sint32)std::max<sint32>(l_texVk->mipLevels, 1));
				const sint32 l_sBegin = l_texVk->Is3DTexture() ? 0 : l_view->firstSlice;
				const sint32 l_sEnd = l_texVk->Is3DTexture() ? 1 : std::min<sint32>(l_view->firstSlice + std::max<sint32>(l_view->numSlice, 1), (sint32)std::max<sint32>(l_texVk->depth, 1));
				for (sint32 m = std::max<sint32>(l_view->firstMip, 0); m < l_mEnd; ++m)
				{
					for (sint32 s = std::max<sint32>(l_sBegin, 0); s < l_sEnd; ++s)
					{
						VkImageSubresourceRange l_sr{};
						l_sr.aspectMask = l_aspect;
						l_sr.baseMipLevel = (uint32)m;
						l_sr.levelCount = 1;
						l_sr.baseArrayLayer = (uint32)s;
						l_sr.layerCount = 1;
						const VkImageLayout l_cur = l_texVk->GetImageLayout(l_sr);
						if (l_cur == VK_IMAGE_LAYOUT_UNDEFINED)
						{
							VkImageMemoryBarrier b{};
							b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
							b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
							b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
							b.image = l_texVk->GetImageObj()->m_image;
							b.subresourceRange = l_sr;
							b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
							b.newLayout = l_dstLayout;
							b.srcAccessMask = 0;
							b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
							l_initBarriers.push_back(b);
							l_texVk->SetImageLayout(l_sr, l_dstLayout);
						}
					}
				}
			}
		}
		if (!l_initBarriers.empty())
		{
			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				0, 0, nullptr, 0, nullptr, (uint32)l_initBarriers.size(), l_initBarriers.data());
		}
	}

	bool writeFlushRequired = withinFeedbackLoopRenderPass;
	bool l_vsRead = false;
	bool l_gsRead = false;
	bool l_psRead = false;
	bool l_srcColor = false;
	bool l_srcDepth = false;
	bool l_srcTransfer = false;

	auto wyDsHasPendingTransferWrite = [&](const VkDescriptorSetInfo* ds, bool isVertexStage) -> bool {
		const uint64 l_syncedSeq = isVertexStage ? m_state.wyVsTransferSyncSeq : m_state.wyGsTransferSyncSeq;
		if (!ds || l_syncedSeq >= m_state.wyTransferWriteSeq)
			return false;
		for (LatteTextureView* v : ds->list_referencedViews)
			if (v && v->baseTexture && static_cast<LatteTextureVk*>(v->baseTexture)->m_wyTransferWriteSeq > l_syncedSeq)
				return true;
		return false;
	};
	// A texture write is visible to a given reader stage only after a barrier whose destination
	// side covered that stage (or if it was never written after the last such barrier). Checking
	// write epoch equality against currentFlushIndex alone is stale when narrow barriers only
	// cover a subset of VS/GS/FS.
	auto wyTexReadNeedsSync = [&](LatteTextureVk* tex, int stageIdx) -> bool {
		const uint64 l_syncedEpoch = tex->isDepth ? m_state.wyDepthReadSyncEpoch[stageIdx] : m_state.wyColorReadSyncEpoch[stageIdx];
		return l_syncedEpoch == ~0ull || tex->m_vkFlushIndex_write > l_syncedEpoch;
	};
	if (m_state.activeVertexDS)
	{
		if (!withinFeedbackLoopRenderPass && m_state.activeRenderpassFBO == nullptr && wyDsHasPendingTransferWrite(m_state.activeVertexDS, true))
		{
			writeFlushRequired = true;
			l_vsRead = true;
			l_srcTransfer = true;
		}
		for (auto& tex : m_state.activeVertexDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (wyTexReadNeedsSync(tex, 0))
			{
				writeFlushRequired = true;
				l_vsRead = true;
				if (tex->isDepth) l_srcDepth = true; else l_srcColor = true;
				if (WyPerf_FboSwDiagEnabled())
					WyPerf_FboSwTopoInputBarrierTrigger((uint64)(uintptr_t)tex, (uint64)(uintptr_t)tex->GetImageObj(), 0);
			}
		}
	}
	if (m_state.activeGeometryDS)
	{
		if (!withinFeedbackLoopRenderPass && m_state.activeRenderpassFBO == nullptr && wyDsHasPendingTransferWrite(m_state.activeGeometryDS, false))
		{
			writeFlushRequired = true;
			l_gsRead = true;
			l_srcTransfer = true;
		}
		for (auto& tex : m_state.activeGeometryDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (wyTexReadNeedsSync(tex, 1))
			{
				writeFlushRequired = true;
				l_gsRead = true;
				if (tex->isDepth) l_srcDepth = true; else l_srcColor = true;
				if (WyPerf_FboSwDiagEnabled())
					WyPerf_FboSwTopoInputBarrierTrigger((uint64)(uintptr_t)tex, (uint64)(uintptr_t)tex->GetImageObj(), 1);
			}
		}
	}
	if (m_state.activePixelDS)
	{
		for (auto& tex : m_state.activePixelDS->list_fboCandidates)
		{
			if (m_wyDepthShadowTarget && tex == (LatteTexture*)m_wyDepthShadowTarget)
				continue; // OE382: sampled through independent shadow copy, not the live attachment
			if (m_wyColorShadowTargetCount > 0 && wyIsColorShadowTarget(tex))
				continue; // color attachment sampled through independent clean snapshot
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (wyTexReadNeedsSync(tex, 2))
			{
				writeFlushRequired = true;
				l_psRead = true;
				if (tex->isDepth) l_srcDepth = true; else l_srcColor = true;
				if (WyPerf_FboSwDiagEnabled())
					WyPerf_FboSwTopoInputBarrierTrigger((uint64)(uintptr_t)tex, (uint64)(uintptr_t)tex->GetImageObj(), 2);
			}
		}
	}
	// barrier here
	if (writeFlushRequired)
	{
		// Continued draws with unchanged descriptors in the same renderpass only introduce feedback hazards.
		// Relax color feedback without a guest sync, but keep the read indices above updated for later passes.
		if (withinFeedbackLoopRenderPass && !m_state.descriptorSetsChanged && !m_state.colorBufferSyncPending
			&& m_state.m_curRenderpassSelfDependencyInfo.GetAspectMask() == VK_IMAGE_ASPECT_COLOR_BIT)
			return;

		VkMemoryBarrier memoryBarrier{};
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.srcAccessMask = 0;
		memoryBarrier.dstAccessMask = 0;

		VkPipelineStageFlags srcStage = 0;
		VkPipelineStageFlags dstStage = 0;

		// src
		if (WyG2BNarrowBarrierEnabled() && !withinFeedbackLoopRenderPass && (l_srcColor || l_srcDepth || l_srcTransfer))
		{
			if (l_srcColor)
			{
				srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				memoryBarrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			}
			if (l_srcDepth)
			{
				srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
				memoryBarrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			}
			if (l_srcTransfer)
			{
				srcStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
				memoryBarrier.srcAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT;
				// Track VS and GS readiness independently: a narrow barrier only covers the stages actually reading.
				if (l_vsRead)
					m_state.wyVsTransferSyncSeq = m_state.wyTransferWriteSeq;
				if (l_gsRead)
					m_state.wyGsTransferSyncSeq = m_state.wyTransferWriteSeq;
			}
		}
		else
		{
			if (l_srcColor || !l_srcDepth)
			{
				srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				memoryBarrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			}
			if (l_srcDepth || !l_srcColor)
			{
				srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
				memoryBarrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			}
			if (l_srcTransfer)
			{
				srcStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
				memoryBarrier.srcAccessMask |= VK_ACCESS_TRANSFER_WRITE_BIT;
				// This path synchronizes both VERTEX_SHADER and GEOMETRY_SHADER below.
				m_state.wyVsTransferSyncSeq = m_state.wyTransferWriteSeq;
				m_state.wyGsTransferSyncSeq = m_state.wyTransferWriteSeq;
			}
		}

		if (withinFeedbackLoopRenderPass)
		{
			// this renderpass has a pixel self dependency. Feedback loop extension allows barriers during renderpass, but they must be BY_REGION
			dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

			dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
		}
		else if (WyG2BNarrowBarrierEnabled())
		{
			// G-2B narrow barrier: keep attachment stages (so currentFlushIndex++ stays sound for WAW)
			// and only block VERTEX_SHADER / GEOMETRY_SHADER when VS/GS actually sampled a written RT.
			// Allows Adreno/Mali/PowerVR TBDR binning & vertex shading of pass N+1 to overlap pass N fragment work.
			dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			if (l_psRead || (!l_vsRead && !l_gsRead))
				dstStage |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			if (l_vsRead)
				dstStage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
			if (l_gsRead)
				dstStage |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
				VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
				VK_ACCESS_SHADER_READ_BIT;
		}
		else
		{
			// dst
			dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

			dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
		}
		(void)l_srcColor;
		(void)l_srcDepth;

		VkDependencyFlags dependencyFlags = withinFeedbackLoopRenderPass ? VK_DEPENDENCY_BY_REGION_BIT : 0;
		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(GetCurrentCommandBufferId());
		const uint64 l_completedEpoch = m_state.currentFlushIndex;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, dependencyFlags, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
		// BY_REGION barriers only order accesses for the same framebuffer region; they cannot
		// advance the globally completed read-sync epoch (a later pass may read another region).
		if ((dependencyFlags & VK_DEPENDENCY_BY_REGION_BIT) == 0)
		{
			if (memoryBarrier.srcAccessMask & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT)
			{
				if (dstStage & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT)
					m_state.wyColorReadSyncEpoch[0] = l_completedEpoch;
				if (dstStage & VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT)
					m_state.wyColorReadSyncEpoch[1] = l_completedEpoch;
				if (dstStage & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
					m_state.wyColorReadSyncEpoch[2] = l_completedEpoch;
			}
			if (memoryBarrier.srcAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
			{
				if (dstStage & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT)
					m_state.wyDepthReadSyncEpoch[0] = l_completedEpoch;
				if (dstStage & VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT)
					m_state.wyDepthReadSyncEpoch[1] = l_completedEpoch;
				if (dstStage & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
					m_state.wyDepthReadSyncEpoch[2] = l_completedEpoch;
			}
		}
		if (WyPerf_FboSwDiagEnabled())
			WyPerf_FboSwTopoBarrierHit(false);

		performanceMonitor.vk.numDrawBarriersPerFrame.increment();

		m_state.currentFlushIndex++;
	}
}

void VulkanRenderer::sync_RenderPassLoadTextures(CachedFBOVk* fboVk, bool depthReadOnly)
{
	// G-2B optimal layout: ensure every attachment subresource has transitioned out of UNDEFINED
	// into its resting layout (SHADER_READ_ONLY_OPTIMAL / DEPTH_STENCIL_READ_ONLY_OPTIMAL) once
	// before vkCmdBeginRenderPass expects that initialLayout. Zero barriers/frame in steady state.
	if (UseG2BOptLayout() && fboVk)
	{
		std::vector<VkImageMemoryBarrier> l_initBarriers;
		auto l_checkView = [&](LatteTextureView* l_view) {
			if (!l_view || !l_view->baseTexture)
				return;
			auto* l_texVk = static_cast<LatteTextureVk*>(l_view->baseTexture);
			if (!l_texVk->HasAnyUndefinedLayout())
				return;
			const VkImageLayout l_dstLayout = l_texVk->GetDefaultLayout();
			const VkImageAspectFlags l_aspect = l_texVk->GetImageAspect();
			const sint32 l_mEnd = std::min<sint32>(l_view->firstMip + std::max<sint32>(l_view->numMip, 1), (sint32)std::max<sint32>(l_texVk->mipLevels, 1));
			const sint32 l_sBegin = l_texVk->Is3DTexture() ? 0 : l_view->firstSlice;
			const sint32 l_sEnd = l_texVk->Is3DTexture() ? 1 : std::min<sint32>(l_view->firstSlice + std::max<sint32>(l_view->numSlice, 1), (sint32)std::max<sint32>(l_texVk->depth, 1));
			for (sint32 m = std::max<sint32>(l_view->firstMip, 0); m < l_mEnd; ++m)
			{
				for (sint32 s = std::max<sint32>(l_sBegin, 0); s < l_sEnd; ++s)
				{
					VkImageSubresourceRange l_sr{};
					l_sr.aspectMask = l_aspect;
					l_sr.baseMipLevel = (uint32)m;
					l_sr.levelCount = 1;
					l_sr.baseArrayLayer = (uint32)s;
					l_sr.layerCount = 1;
					if (l_texVk->GetImageLayout(l_sr) == VK_IMAGE_LAYOUT_UNDEFINED)
					{
						VkImageMemoryBarrier b{};
						b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
						b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
						b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
						b.image = l_texVk->GetImageObj()->m_image;
						b.subresourceRange = l_sr;
						b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
						b.newLayout = l_dstLayout;
						b.srcAccessMask = 0;
						b.dstAccessMask = l_texVk->isDepth
							? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT)
							: (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
						l_initBarriers.push_back(b);
						l_texVk->SetImageLayout(l_sr, l_dstLayout);
					}
				}
			}
		};
		for (int i = 0; i < 8; ++i)
			l_checkView(fboVk->colorBuffer[i].texture);
		l_checkView(fboVk->depthBuffer.texture);
		if (!l_initBarriers.empty())
		{
			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				0, 0, nullptr, 0, nullptr, (uint32)l_initBarriers.size(), l_initBarriers.data());
		}
	}

	bool readFlushRequired = false;
	bool l_hadRead = false;
	// always called after draw_inputTexturesChanged()
	for (auto& tex : fboVk->GetTextures())
	{
		LatteTextureVk* texVk = (LatteTextureVk*)tex;
		if (depthReadOnly && texVk->isDepth)
		{
			// Read-only depth attachment: synchronize against prior writes (RAW),
			// do not mark write (so consecutive read-only/sampling draws stay in one pass),
			// and record read so future depth writes properly synchronize (WAR).
			if (texVk->m_vkFlushIndex_write == m_state.currentFlushIndex)
				readFlushRequired = true;
			texVk->m_vkFlushIndex_read = m_state.currentFlushIndex;
			continue;
		}
		// write-before-write
		if (texVk->m_vkFlushIndex_write == m_state.currentFlushIndex)
			readFlushRequired = true;


		texVk->m_vkFlushIndex_write = m_state.currentFlushIndex;
		// todo - also check for write-before-write ?
		if (texVk->m_vkFlushIndex_read == m_state.currentFlushIndex)
		{
			readFlushRequired = true;
			l_hadRead = true;
		}
	}
	// barrier here
	if (readFlushRequired)
	{
		VkMemoryBarrier memoryBarrier{};
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.srcAccessMask = 0;
		memoryBarrier.dstAccessMask = 0;

		VkPipelineStageFlags srcStage = 0;
		VkPipelineStageFlags dstStage = 0;

		// src
		srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		if (WyG2BNarrowBarrierEnabled())
		{
			// G-2B narrow barrier: FBO load only synchronizes attachment WAW/WAR; do not stall
			// VERTEX_SHADER / GEOMETRY_SHADER / FRAGMENT_SHADER of the incoming pass.
			if (l_hadRead)
				srcStage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
				VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		}
		else
		{
			// dst
			dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

			dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
		}

		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(GetCurrentCommandBufferId());
		const uint64 l_completedEpoch = m_state.currentFlushIndex;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
		if ((memoryBarrier.srcAccessMask & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) &&
			(dstStage & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT) && (dstStage & VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT) &&
			(dstStage & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT))
		{
			m_state.wyColorReadSyncEpoch[0] = l_completedEpoch;
			m_state.wyColorReadSyncEpoch[1] = l_completedEpoch;
			m_state.wyColorReadSyncEpoch[2] = l_completedEpoch;
		}
		if ((memoryBarrier.srcAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) &&
			(dstStage & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT) && (dstStage & VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT) &&
			(dstStage & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT))
		{
			m_state.wyDepthReadSyncEpoch[0] = l_completedEpoch;
			m_state.wyDepthReadSyncEpoch[1] = l_completedEpoch;
			m_state.wyDepthReadSyncEpoch[2] = l_completedEpoch;
		}
		if (WyPerf_FboSwDiagEnabled())
			WyPerf_FboSwTopoBarrierHit(true);

		performanceMonitor.vk.numDrawBarriersPerFrame.increment();

		m_state.currentFlushIndex++;
	}
}

void VulkanRenderer::sync_RenderPassStoreTextures(CachedFBOVk* fboVk)
{
	uint64 flushIndex = m_state.currentFlushIndex;
	for (auto& tex : fboVk->GetTextures())
	{
		LatteTextureVk* texVk = (LatteTextureVk*)tex;
		if (m_state.wyPassDepthReadOnly && texVk->isDepth)
		{
			texVk->m_vkFlushIndex_read = flushIndex;
			continue;
		}
		texVk->m_vkFlushIndex_write = flushIndex;
	}
}

void VulkanRenderer::draw_prepareDescriptorSets(PipelineInfo* pipeline_info, VkDescriptorSetInfo*& vertexDS, VkDescriptorSetInfo*& pixelDS, VkDescriptorSetInfo*& geometryDS)
{
	const bool l_wyDp = WyPerf_DrawProfEnabled();
	const uint64 l_wyDpT0 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();

	auto prepareShaderDescriptors = [this, &pipeline_info](LatteDecompilerShader* shader) -> VkDescriptorSetInfo* {
		if (!shader)
			return nullptr;
		auto descriptorSetInfo = draw_getOrCreateDescriptorSet(pipeline_info, shader);
		if (descriptorSetInfo)
		{
			if (descriptorSetInfo->wyLastMarkedFrame != LatteGPUState.frameCounter)
			{
				descriptorSetInfo->wyLastMarkedFrame = LatteGPUState.frameCounter;
				for (LatteTextureViewVk* v : descriptorSetInfo->list_referencedViews)
				{
					if (v && v->baseTexture)
						LatteTC_MarkTextureStillInUse(v->baseTexture);
				}
			}
			descriptorSetInfo->m_vkObjDescriptorSet->flagForCurrentCommandBuffer();
			if (WyDeadStoreCensus::Enabled())
			{
				for (LatteTextureViewVk* v : descriptorSetInfo->list_referencedViews)
				{
					if (v && v->baseTexture)
						WyDeadStoreCensus::OnRead(v->baseTexture, (uint32)v->firstMip, (uint32)v->numMip, (uint32)v->firstSlice, (uint32)v->numSlice, LatteGPUState.frameCounter);
				}
			}
		}
		return descriptorSetInfo;
	};

	vertexDS = prepareShaderDescriptors(vertexShader);
	pixelDS = prepareShaderDescriptors(pixelShader);
	geometryDS = prepareShaderDescriptors(geometryShader);
	if (l_wyDp)
	{
		performanceMonitor.wyDpDescPrepNs += PPCTimer_getRawTsc() - l_wyDpT0;
		performanceMonitor.wyDpDescPrepN++;
	}
}

void VulkanRenderer::draw_updateVkBlendConstants()
{
	uint32* blendColorConstant = LatteGPUState.contextRegister + Latte::REGADDR::CB_BLEND_RED;
	if (WyG2BCpuFastEnabled())
	{
		if (m_state.prevBlendConstantsValid &&
			m_state.prevBlendConstantsU32[0] == blendColorConstant[0] &&
			m_state.prevBlendConstantsU32[1] == blendColorConstant[1] &&
			m_state.prevBlendConstantsU32[2] == blendColorConstant[2] &&
			m_state.prevBlendConstantsU32[3] == blendColorConstant[3])
			return;
		m_state.prevBlendConstantsValid = true;
		m_state.prevBlendConstantsU32[0] = blendColorConstant[0];
		m_state.prevBlendConstantsU32[1] = blendColorConstant[1];
		m_state.prevBlendConstantsU32[2] = blendColorConstant[2];
		m_state.prevBlendConstantsU32[3] = blendColorConstant[3];
	}
	vkCmdSetBlendConstants(m_state.currentCommandBuffer, (const float*)blendColorConstant);
}

void VulkanRenderer::draw_bindDescriptorSetStage(VkPipelineLayout layout, uint32 setIdx, VkDescriptorSet set, uint32 dynCount, const uint32* dynOffsets)
{
	if (!WyG2BCpuFastEnabled() || setIdx >= 3 || dynCount > 17)
	{
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, setIdx, 1, &set, dynCount, dynOffsets);
		m_state.invalidateDescriptorSetCache();
		return;
	}
	if (m_state.boundDescPipelineLayout != layout)
	{
		m_state.invalidateDescriptorSetCache();
		m_state.boundDescPipelineLayout = layout;
	}
	auto& slot = m_state.boundDescSets[setIdx];
	if (slot.set == set && slot.dynCount == dynCount &&
		(dynCount == 0 || std::memcmp(slot.dynOffsets, dynOffsets, dynCount * sizeof(uint32)) == 0))
		return;
	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, setIdx, 1, &set, dynCount, dynOffsets);
	slot.set = set;
	slot.dynCount = dynCount;
	if (dynCount > 0)
		std::memcpy(slot.dynOffsets, dynOffsets, dynCount * sizeof(uint32));
}

void VulkanRenderer::draw_bindDescriptorSetsVSPS(VkPipelineLayout layout, VkDescriptorSet vsSet, uint32 vsDynCount, VkDescriptorSet psSet, uint32 psDynCount, const uint32* combinedDynOffsets)
{
	if (!WyG2BCpuFastEnabled() || vsDynCount > 17 || psDynCount > 17)
	{
		VkDescriptorSet dsArray[2] = { vsSet, psSet };
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 2, dsArray, vsDynCount + psDynCount, combinedDynOffsets);
		m_state.invalidateDescriptorSetCache();
		return;
	}
	if (m_state.boundDescPipelineLayout != layout)
	{
		m_state.invalidateDescriptorSetCache();
		m_state.boundDescPipelineLayout = layout;
	}
	auto& vsSlot = m_state.boundDescSets[0];
	auto& psSlot = m_state.boundDescSets[1];
	const bool vsSame = (vsSlot.set == vsSet && vsSlot.dynCount == vsDynCount &&
		(vsDynCount == 0 || std::memcmp(vsSlot.dynOffsets, combinedDynOffsets, vsDynCount * sizeof(uint32)) == 0));
	const bool psSame = (psSlot.set == psSet && psSlot.dynCount == psDynCount &&
		(psDynCount == 0 || std::memcmp(psSlot.dynOffsets, combinedDynOffsets + vsDynCount, psDynCount * sizeof(uint32)) == 0));
	if (vsSame && psSame)
		return;
	if (!vsSame && !psSame)
	{
		VkDescriptorSet dsArray[2] = { vsSet, psSet };
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 2, dsArray, vsDynCount + psDynCount, combinedDynOffsets);
		vsSlot.set = vsSet;
		vsSlot.dynCount = vsDynCount;
		if (vsDynCount > 0)
			std::memcpy(vsSlot.dynOffsets, combinedDynOffsets, vsDynCount * sizeof(uint32));
		psSlot.set = psSet;
		psSlot.dynCount = psDynCount;
		if (psDynCount > 0)
			std::memcpy(psSlot.dynOffsets, combinedDynOffsets + vsDynCount, psDynCount * sizeof(uint32));
	}
	else if (!vsSame)
	{
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &vsSet, vsDynCount, combinedDynOffsets);
		vsSlot.set = vsSet;
		vsSlot.dynCount = vsDynCount;
		if (vsDynCount > 0)
			std::memcpy(vsSlot.dynOffsets, combinedDynOffsets, vsDynCount * sizeof(uint32));
	}
	else
	{
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &psSet, psDynCount, combinedDynOffsets + vsDynCount);
		psSlot.set = psSet;
		psSlot.dynCount = psDynCount;
		if (psDynCount > 0)
			std::memcpy(psSlot.dynOffsets, combinedDynOffsets + vsDynCount, psDynCount * sizeof(uint32));
	}
}

void VulkanRenderer::draw_updateDepthBias(bool forceUpdate)
{
	uint32 frontScaleU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_SCALE.getRawValue();
	uint32 frontOffsetU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_OFFSET.getRawValue();
	uint32 offsetClampU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_CLAMP.getRawValue();

	if (forceUpdate == false &&
		m_state.prevPolygonFrontScaleU32 == frontScaleU32 &&
		m_state.prevPolygonFrontOffsetU32 == frontOffsetU32 &&
		m_state.prevPolygonFrontClampU32 == offsetClampU32)
		return;

	m_state.prevPolygonFrontScaleU32 = frontScaleU32;
	m_state.prevPolygonFrontOffsetU32 = frontOffsetU32;
	m_state.prevPolygonFrontClampU32 = offsetClampU32;

	float frontScale = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_SCALE.get_SCALE();
	float frontOffset = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_OFFSET.get_OFFSET();
	float offsetClamp = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_CLAMP.get_CLAMP();

	frontScale /= 16.0f;

	vkCmdSetDepthBias(m_state.currentCommandBuffer, frontOffset, offsetClamp, frontScale);
}

bool s_syncOnNextDraw = false;
// OE349o58: fullscreen pass fragmentation tracking (Latte thread only)
static bool s_o58FsOpen = false;
static uint32 s_o58FsBeginCmd = 0;
// OE349o59: the FBO that the most recent draw_endRenderPass() closed
static void* s_o59LastEnded = nullptr;

// OE349o56: bytes per pixel of a VkFormat, for attachment bandwidth accounting.
uint32 WyVkFormatBpp(VkFormat f)
{
	switch (f)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
	case VK_FORMAT_R8G8B8A8_UINT:
	case VK_FORMAT_R8G8B8A8_SINT:
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB:
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
	case VK_FORMAT_A2B10G10R10_UINT_PACK32:
	case VK_FORMAT_A2B10G10R10_SINT_PACK32:
	case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
	case VK_FORMAT_A2R10G10B10_UINT_PACK32:
	case VK_FORMAT_A2R10G10B10_SINT_PACK32:
	case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
	case VK_FORMAT_R32_SFLOAT:
	case VK_FORMAT_R32_UINT:
	case VK_FORMAT_R32_SINT:
	case VK_FORMAT_R16G16_SFLOAT:
	case VK_FORMAT_R16G16_UNORM:
	case VK_FORMAT_R16G16_SNORM:
	case VK_FORMAT_R16G16_UINT:
	case VK_FORMAT_R16G16_SINT:
	case VK_FORMAT_D32_SFLOAT:
	case VK_FORMAT_D24_UNORM_S8_UINT:
	case VK_FORMAT_X8_D24_UNORM_PACK32:
		return 4;
	case VK_FORMAT_R5G6B5_UNORM_PACK16:
	case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
	case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
	case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
	case VK_FORMAT_R8G8_UNORM:
	case VK_FORMAT_R8G8_SNORM:
	case VK_FORMAT_R8G8_UINT:
	case VK_FORMAT_R8G8_SINT:
	case VK_FORMAT_R16_SFLOAT:
	case VK_FORMAT_R16_UNORM:
	case VK_FORMAT_R16_SNORM:
	case VK_FORMAT_R16_UINT:
	case VK_FORMAT_R16_SINT:
	case VK_FORMAT_D16_UNORM:
	case VK_FORMAT_S8_UINT:
		return 2;
	case VK_FORMAT_R4G4_UNORM_PACK8:
	case VK_FORMAT_R8_UNORM:
	case VK_FORMAT_R8_SNORM:
	case VK_FORMAT_R8_SRGB:
	case VK_FORMAT_R8_UINT:
	case VK_FORMAT_R8_SINT:
		return 1;
	case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_R16G16B16A16_UNORM:
	case VK_FORMAT_R16G16B16A16_SNORM:
	case VK_FORMAT_R16G16B16A16_UINT:
	case VK_FORMAT_R16G16B16A16_SINT:
	case VK_FORMAT_R32G32_SFLOAT:
	case VK_FORMAT_R32G32_UINT:
	case VK_FORMAT_R32G32_SINT:
	case VK_FORMAT_D32_SFLOAT_S8_UINT:
		return 8;
	case VK_FORMAT_R32G32B32A32_SFLOAT:
	case VK_FORMAT_R32G32B32A32_UINT:
	case VK_FORMAT_R32G32B32A32_SINT:
		return 16;
	default:
		return 4; // unknown -> assume 32-bit, accounting only
	}
}


// OE365b: 追踪当前 pass 是否写过 depth/stencil 以及是否在 pass 内采样过 depth 纹理
static bool s_wyPassDepthTouched = false;
static bool s_wyPassDepthSampled = false;
static bool wyDepRelaxEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.depskip", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// Standard Vulkan read-only depth render-pass variant (DEPTH_STENCIL_READ_ONLY_OPTIMAL + optional STORE_OP_NONE).
// Eliminates read-only depth self-dependency pass splits generically across all resolutions/formats/GPUs
// with zero shadow copies and zero extra pipelines. Default ON (opt-out via debug.andwellu.depthro=0).
static bool wyDepthReadOnlyPassEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.depthro", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return true;
#endif
}

// Generic standard-Vulkan proven fullscreen color overwrite -> VK_ATTACHMENT_LOAD_OP_DONT_CARE.
// Default ON on Android; opt-out via debug.andwellu.fsovw=0.
static bool wyFsOvwEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.fsovw", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

// Step 2: independent load/store DONT_CARE reduction switch (default ON on Android; opt-out via debug.andwellu.lsopt=0).
// Allows proven fullscreen color LOAD_OP_DONT_CARE on color+depth FBOs when depth/stencil test is disabled,
// per-attachment DONT_CARE on MRT FBOs, and fullscreen depth LOAD_OP_DONT_CARE when Z_FUNC==ALWAYS.
static bool wyLsOptEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.lsopt", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool wyPartDcEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.partdc", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool wyFsOvwPpEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.fsovwpp", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

static inline uint64 WySubpassPpPlanKey(CachedFBOVk* fboVk, int srcParity, bool isReorder)
{
	const uint64 id = fboVk ? fboVk->WyGetInstanceId() : 0;
	return (id << 2) | ((uint64)(srcParity & 1) << 1) | (isReorder ? 1ULL : 0ULL);
}

static inline uint64 WySubpassPpLastOpenKey(CachedFBOVk* fboVk, int srcParity)
{
	const uint64 id = fboVk ? fboVk->WyGetInstanceId() : 0;
	return (id << 1) | (uint64)(srcParity & 1);
}

static inline uint64 WySubpassPpMix64(uint64 x)
{
	x += 0x9e3779b97f4a7c15ULL;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
	return x ^ (x >> 31);
}

static uint32 WySubpassPpHardwareTexRangeBytes(LatteTexture* tex)
{
	if (!tex)
		return 1u;
	uint64 bpp = 16; // fail-closed fallback for uncommon formats
	if (auto* vkTex = dynamic_cast<LatteTextureVk*>(tex))
	{
		const uint32 b = WyVkFormatBpp(vkTex->GetFormat());
		if (b != 0)
			bpp = b;
	}
	const uint64 w = std::max<uint64>(tex->width, 1);
	const uint64 h = std::max<uint64>(tex->height, 1);
	const uint64 d = std::max<uint64>(tex->depth, 1);
	uint64 bytes = w * h * d * bpp;
	if (tex->mipLevels > 1)
		bytes *= 2; // conservative mip-chain footprint
	if (bytes == 0)
		bytes = 1;
	if (bytes > 0xFFFFFFFFull)
		bytes = 0xFFFFFFFFull;
	return (uint32)bytes;
}

void VulkanRenderer::wyPpDiscard(LatteTextureVk* tex)
{
	wySubpassReorderCheckConflictTex(tex, true, "pp_discard");
	if (!tex || !tex->WyIsPpAltActive())
		return;
	tex->WySetPpAltActive(false);
}

void VulkanRenderer::wyPpMaterialize(LatteTextureVk* tex)
{
	wySubpassReorderCheckConflictTex(tex, true, "pp_mat");
	if (!tex || !tex->WyIsPpAltActive())
		return;
	auto* ppObj = tex->WyGetPpTexObj();
	auto* baseObj = tex->GetImageObj();
	if (!ppObj || !baseObj)
	{
		tex->WySetPpAltActive(false);
		return;
	}
	draw_endRenderPass(WyFboBrkSelfSnap);
	ppObj->flagForCurrentCommandBuffer();
	baseObj->flagForCurrentCommandBuffer();
	VkCommandBuffer cmdBuf = m_state.currentCommandBuffer;
	VkImageSubresourceRange range{};
	range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	range.baseMipLevel = 0;
	range.levelCount = 1;
	range.baseArrayLayer = 0;
	range.layerCount = 1;
	const VkImageLayout l_def = tex->GetDefaultLayout();
	VkImageMemoryBarrier pre[2]{};
	pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[0].image = ppObj->m_image;
	pre[0].subresourceRange = range;
	pre[0].oldLayout = tex->WyGetPpAltLayout();
	pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	pre[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

	pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre[1].image = baseObj->m_image;
	pre[1].subresourceRange = range;
	pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	pre[1].srcAccessMask = 0;
	pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

	vkCmdPipelineBarrier(cmdBuf,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre);

	VkImageCopy region{};
	region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	region.extent = { tex->m_wyImageExtentW, tex->m_wyImageExtentH, 1 };
	// fix15h: PP image -> guest texture writeback makes the guest texture contents non-own-RAM.
	LatteTexture_WyMarkContentNotFromOwnRam(tex, WY_FOREIGN_SRC_PP);
	vkCmdCopyImage(cmdBuf, ppObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, baseObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	// R16-c: PP writeback mutates base texture content; invalidate any self-feedback snapshot referencing it.
	tex->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq;
	AndWellUSelfFeedback::InvalidateTexture(tex);

	VkImageMemoryBarrier post[2]{};
	post[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	post[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post[0].image = baseObj->m_image;
	post[0].subresourceRange = range;
	post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	post[0].newLayout = l_def;
	post[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	post[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

	post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post[1].image = ppObj->m_image;
	post[1].subresourceRange = range;
	post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	post[1].newLayout = l_def;
	post[1].srcAccessMask = 0;
	post[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

	vkCmdPipelineBarrier(cmdBuf,
		VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 2, post);
	tex->SetImageLayout(range, l_def);
	tex->WySetPpAltLayout(l_def);
	tex->WySetPpAltActive(false);
	static std::atomic<uint32> s_matCnt{ 0 };
	const uint32 mc = s_matCnt.fetch_add(1, std::memory_order_relaxed);
	if (mc < 16 || (mc % 500) == 0)
		cemuLog_log(LogType::Force, "WYFSOVWPP materialize #{}: f={} phys={:08x} {}x{}", mc, LatteGPUState.frameCounter, tex->physAddress, tex->m_wyImageExtentW, tex->m_wyImageExtentH);
}

VkDescriptorSet VulkanRenderer::wyResolvePpAltDS(VkDescriptorSetInfo* ds, bool useMirror, bool allowMaterializeOnFail)
{
	if (!ds || LatteTextureVk::s_wyAnyPpAltActiveCount.load(std::memory_order_relaxed) == 0)
		return VK_NULL_HANDLE;
	std::vector<uint64> sig;
	sig.reserve(ds->wyTexBindings.size() * 8 + 4);
	auto pushSig = [&](uint64 v) { sig.push_back(v); };
	pushSig((uint64)(uintptr_t)(ds->m_vkObjDescriptorSet ? ds->m_vkObjDescriptorSet->descriptorSet : VK_NULL_HANDLE));
	pushSig((uint64)ds->shaderType);
	pushSig(ds->stateHash);
	bool anyAlt = false;
	for (const auto& tb : ds->wyTexBindings)
	{
		if (tb.baseTexture && tb.baseTexture->WyIsPpAltActive())
		{
			bool l_usable = tb.view && tb.view->firstMip == 0 && tb.view->numMip == 1 &&
				tb.view->firstSlice == 0 && tb.view->numSlice == 1 &&
				tb.view->format == tb.baseTexture->format;
			if (l_usable)
			{
				auto* ppView = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
				if (!ppView)
					l_usable = false;
			}
			if (!l_usable)
			{
				if (!allowMaterializeOnFail)
					return VK_NULL_HANDLE;
				wyPpMaterialize(tb.baseTexture);
			}
			else
			{
				anyAlt = true;
			}
		}
	}
	if (!anyAlt)
		return VK_NULL_HANDLE;
	// Exact binding signature: includes every binding (alt and non-alt), views, samplers, layouts and alt state.
	for (const auto& tb : ds->wyTexBindings)
	{
		pushSig((uint64)tb.binding);
		pushSig((uint64)(uintptr_t)tb.baseTexture);
		pushSig((uint64)tb.samplerSwizzle);
		pushSig((uint64)(uintptr_t)tb.imageInfo.imageView);
		pushSig((uint64)(uintptr_t)tb.imageInfo.sampler);
		pushSig((uint64)tb.imageInfo.imageLayout);
		pushSig((tb.baseTexture && tb.baseTexture->WyIsPpAltActive()) ? 1ULL : 0ULL);
	}
	if (ds->wyPpAltSig != sig)
	{
		if (ds->wyPpAltDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(ds->wyPpAltDS);
			ds->wyPpAltDS = VK_NULL_HANDLE;
		}
		if (ds->wyPpAltMirrorDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(ds->wyPpAltMirrorDS);
			ds->wyPpAltMirrorDS = VK_NULL_HANDLE;
		}
		ds->wyPpAltSig = std::move(sig);
	}
	auto buildAlt = [&](VkDescriptorSet src) -> VkDescriptorSet {
		VkDescriptorSetLayout dsl = (ds->shaderType == LatteConst::ShaderType::Vertex)
			? ds->pipeline_info->m_vkrObjPipeline->m_vertexDSL
			: (ds->shaderType == LatteConst::ShaderType::Geometry
				? ds->pipeline_info->m_vkrObjPipeline->m_geometryDSL
				: ds->pipeline_info->m_vkrObjPipeline->m_pixelDSL);
		VkDescriptorSetAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		allocInfo.descriptorPool = m_descriptorPool;
		allocInfo.descriptorSetCount = 1;
		allocInfo.pSetLayouts = &dsl;
		VkDescriptorSet out = VK_NULL_HANDLE;
		if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &out) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		std::vector<VkCopyDescriptorSet> copies;
		copies.reserve(ds->wyBindings.size());
		for (uint32 b : ds->wyBindings)
		{
			VkCopyDescriptorSet c{};
			c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
			c.srcSet = src;
			c.srcBinding = b;
			c.dstSet = out;
			c.dstBinding = b;
			c.descriptorCount = 1;
			copies.push_back(c);
		}
		if (!copies.empty())
			vkUpdateDescriptorSets(m_logicalDevice, 0, nullptr, (uint32)copies.size(), copies.data());
		std::vector<VkDescriptorImageInfo> infos;
		std::vector<uint32> bindings;
		bool l_allResolved = true;
		for (const auto& tb : ds->wyTexBindings)
		{
			if (!tb.baseTexture || !tb.baseTexture->WyIsPpAltActive())
				continue;
			if (!tb.view || tb.view->firstMip != 0 || tb.view->numMip != 1 || tb.view->firstSlice != 0 || tb.view->numSlice != 1 ||
				tb.view->format != tb.baseTexture->format)
			{
				l_allResolved = false;
				break;
			}
			auto* ppView = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle);
			if (!ppView)
			{
				l_allResolved = false;
				break;
			}
			ppView->flagForCurrentCommandBuffer();
			if (auto* po = tb.baseTexture->WyGetPpTexObj())
				po->flagForCurrentCommandBuffer();
			VkDescriptorImageInfo ii = tb.imageInfo;
			ii.imageView = ppView->m_textureImageView;
			ii.imageLayout = tb.baseTexture->GetSampledLayout();
			infos.push_back(ii);
			bindings.push_back(tb.binding);
		}
		if (!l_allResolved)
		{
			wyReleaseDescriptorSetLater(out);
			return VK_NULL_HANDLE;
		}
		if (!bindings.empty())
		{
			std::vector<VkWriteDescriptorSet> writes(bindings.size());
			for (size_t i = 0; i < bindings.size(); ++i)
			{
				writes[i] = {};
				writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				writes[i].dstSet = out;
				writes[i].dstBinding = bindings[i];
				writes[i].descriptorCount = 1;
				writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				writes[i].pImageInfo = &infos[i];
			}
			vkUpdateDescriptorSets(m_logicalDevice, (uint32)writes.size(), writes.data(), 0, nullptr);
		}
		return out;
	};
	if (ds->wyPpAltDS == VK_NULL_HANDLE)
		ds->wyPpAltDS = buildAlt(ds->m_vkObjDescriptorSet->descriptorSet);
	if (useMirror && ds->wyPpAltMirrorDS == VK_NULL_HANDLE)
	{
		VkDescriptorSet mSrc = wyEnsureMirrorDescriptorSet(ds);
		if (mSrc != VK_NULL_HANDLE)
			ds->wyPpAltMirrorDS = buildAlt(mSrc);
	}
	bool l_altOk = ds->wyPpAltDS != VK_NULL_HANDLE && (!useMirror || ds->wyMirrorDS == VK_NULL_HANDLE || ds->wyPpAltMirrorDS != VK_NULL_HANDLE);
	if (!l_altOk && allowMaterializeOnFail)
	{
		// Fail-safe: if an alt descriptor cannot be built, materialize every alt-active texture
		// referenced here so the normal (base) descriptor becomes semantically correct again.
		for (const auto& tb : ds->wyTexBindings)
			if (tb.baseTexture && tb.baseTexture->WyIsPpAltActive())
				wyPpMaterialize(tb.baseTexture);
		if (ds->wyPpAltDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(ds->wyPpAltDS);
			ds->wyPpAltDS = VK_NULL_HANDLE;
		}
		if (ds->wyPpAltMirrorDS != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(ds->wyPpAltMirrorDS);
			ds->wyPpAltMirrorDS = VK_NULL_HANDLE;
		}
		ds->wyPpAltSig.clear();
		return VK_NULL_HANDLE;
	}
	for (const auto& tb : ds->wyTexBindings)
	{
		if (tb.baseTexture && tb.baseTexture->WyIsPpAltActive())
		{
			if (auto* po = tb.baseTexture->WyGetPpTexObj()) po->flagForCurrentCommandBuffer();
			if (auto* pv = tb.baseTexture->WyGetPpSamplerView(tb.samplerSwizzle)) pv->flagForCurrentCommandBuffer();
		}
	}
	if (!l_altOk)
		return VK_NULL_HANDLE;
	if (useMirror)
		return ds->wyPpAltMirrorDS;
	return ds->wyPpAltDS;
}

VkDescriptorSet VulkanRenderer::wy_tryFsOvwPingPong(VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex, VkDescriptorSet& outMirrorDS)
{
	outMirrorDS = VK_NULL_HANDLE;
	if (!wyFsOvwPpEnabled() || !wyFsOvwEnabled() || !pixelDS || !targetTex)
		return VK_NULL_HANDLE;
	if (!m_wyFirstDrawInfo.valid || !m_state.activeFBO || m_state.activeGeometryDS)
		return VK_NULL_HANDLE;
	if (m_featureControl.deviceExtensions.dynamic_rendering || !UseG2BOptLayout() || UseAttachmentFeedbackLoop())
		return VK_NULL_HANDLE;
	CachedFBOVk* fbo = m_state.activeFBO;
	if (fbo->depthBuffer.texture != nullptr)
		return VK_NULL_HANDLE;
	if (!fbo->colorBuffer[0].texture || static_cast<LatteTextureVk*>(fbo->colorBuffer[0].texture->baseTexture) != targetTex)
		return VK_NULL_HANDLE;
	for (uint32 i = 1; i < 8; ++i)
		if (fbo->colorBuffer[i].texture != nullptr)
			return VK_NULL_HANDLE;
	if (targetTex->isDepth || targetTex->enableReadback || targetTex->IsCompressedFormat() ||
		targetTex->dim != Latte::E_DIM::DIM_2D || targetTex->mipLevels != 1 || targetTex->depth != 1)
		return VK_NULL_HANDLE;
	if (wyHasPendingAttachClear(targetTex) || wyHasPendingG2BForTexture(targetTex))
		return VK_NULL_HANDLE;
	if (m_state.activeVertexDS)
	{
		for (const auto& tb : m_state.activeVertexDS->wyTexBindings)
			if (tb.baseTexture == targetTex)
				return VK_NULL_HANDLE;
	}
	bool anyMatch = false;
	for (const auto& tb : pixelDS->wyTexBindings)
	{
		if (tb.baseTexture == targetTex)
		{
			if (!tb.view || tb.view->firstMip != 0 || tb.view->numMip != 1 || tb.view->firstSlice != 0 || tb.view->numSlice != 1 ||
				tb.view->format != targetTex->format)
				return VK_NULL_HANDLE;
			anyMatch = true;
		}
		else if (tb.baseTexture && tb.baseTexture->WyIsPpAltActive())
		{
			return VK_NULL_HANDLE; // keep single-redirected-texture scope simple & fail-closed
		}
	}
	if (!anyMatch)
		return VK_NULL_HANDLE;
	uint32 dcMask = 0;
	const char* reason = nullptr;
	uint32 detail = 0;
	const bool prevOv = m_wyFirstDrawInfo.hasPixelShadowOverride;
	m_wyFirstDrawInfo.hasPixelShadowOverride = true;
	const bool ok = wyCanDontCareFullscreenColorPass(fbo, fbo->GetRenderPassObj(), false, dcMask, &reason, detail);
	m_wyFirstDrawInfo.hasPixelShadowOverride = prevOv;
	if (!ok || (dcMask & (1u << 16)) == 0)
		return VK_NULL_HANDLE;
	if (!targetTex->WyEnsurePpImage())
		return VK_NULL_HANDLE;

	const int srcParity = targetTex->WyIsPpAltActive() ? 1 : 0;
	std::vector<uint64> l_readSig;
	if (srcParity == 1)
	{
		l_readSig.reserve(pixelDS->wyTexBindings.size() * 9 + 12);
		auto pushSig = [&](uint64 v) { l_readSig.push_back(v); };
		pushSig((uint64)(uintptr_t)(pixelDS->m_vkObjDescriptorSet ? pixelDS->m_vkObjDescriptorSet->descriptorSet : VK_NULL_HANDLE));
		pushSig((uint64)pixelDS->shaderType);
		pushSig(pixelDS->stateHash);
		pushSig((uint64)(uintptr_t)pixelDS->wyMirrorDS);
		pushSig((uint64)(uintptr_t)targetTex);
		pushSig(targetTex->WyGetPpFlipGen());
		pushSig((uint64)targetTex->WyGetPpAltLayout());
		pushSig((uint64)(uintptr_t)targetTex->WyGetPpTexObj());
		auto* l_ppMainView = targetTex->WyGetPpViewObj();
		pushSig((uint64)(uintptr_t)(l_ppMainView ? l_ppMainView->m_textureImageView : VK_NULL_HANDLE));
		for (const auto& tb : pixelDS->wyTexBindings)
		{
			pushSig((uint64)tb.binding);
			pushSig((uint64)(uintptr_t)tb.baseTexture);
			pushSig((uint64)tb.samplerSwizzle);
			pushSig((uint64)(uintptr_t)tb.imageInfo.imageView);
			pushSig((uint64)(uintptr_t)tb.imageInfo.sampler);
			pushSig((uint64)tb.imageInfo.imageLayout);
			pushSig((tb.baseTexture && tb.baseTexture->WyIsPpAltActive()) ? 1ULL : 0ULL);
			if (tb.baseTexture == targetTex)
			{
				auto* ppv = targetTex->WyGetPpSamplerView(tb.samplerSwizzle);
				pushSig((uint64)(uintptr_t)(ppv ? ppv->m_textureImageView : VK_NULL_HANDLE));
			}
		}
	}
	bool l_readRebuild = false;
	if (srcParity == 0)
	{
		pixelDS->wyPpReadTarget[0] = targetTex;
	}
	else
	{
		l_readRebuild = pixelDS->wyPpReadDS[1] == VK_NULL_HANDLE ||
			pixelDS->wyPpReadTarget[1] != targetTex ||
			pixelDS->wyPpReadSig[1] != l_readSig ||
			(pixelDS->wyMirrorDS != VK_NULL_HANDLE && pixelDS->wyPpReadMirrorDS[1] == VK_NULL_HANDLE);
	}
	if (l_readRebuild)
	{
		if (pixelDS->wyPpReadDS[1] != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(pixelDS->wyPpReadDS[1]);
			pixelDS->wyPpReadDS[1] = VK_NULL_HANDLE;
		}
		if (pixelDS->wyPpReadMirrorDS[1] != VK_NULL_HANDLE)
		{
			wyReleaseDescriptorSetLater(pixelDS->wyPpReadMirrorDS[1]);
			pixelDS->wyPpReadMirrorDS[1] = VK_NULL_HANDLE;
		}
		pixelDS->wyPpReadSig[1].clear();
		auto buildRead = [&](VkDescriptorSet src) -> VkDescriptorSet {
			VkDescriptorSetLayout dsl = pixelDS->pipeline_info->m_vkrObjPipeline->m_pixelDSL;
			VkDescriptorSetAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			allocInfo.descriptorPool = m_descriptorPool;
			allocInfo.descriptorSetCount = 1;
			allocInfo.pSetLayouts = &dsl;
			VkDescriptorSet out = VK_NULL_HANDLE;
			if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &out) != VK_SUCCESS)
				return VK_NULL_HANDLE;
			std::vector<VkCopyDescriptorSet> copies;
			copies.reserve(pixelDS->wyBindings.size());
			for (uint32 b : pixelDS->wyBindings)
			{
				VkCopyDescriptorSet c{};
				c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
				c.srcSet = src;
				c.srcBinding = b;
				c.dstSet = out;
				c.dstBinding = b;
				c.descriptorCount = 1;
				copies.push_back(c);
			}
			if (!copies.empty())
				vkUpdateDescriptorSets(m_logicalDevice, 0, nullptr, (uint32)copies.size(), copies.data());
			std::vector<VkDescriptorImageInfo> infos;
			std::vector<uint32> bindings;
			for (const auto& tb : pixelDS->wyTexBindings)
			{
				if (tb.baseTexture != targetTex)
					continue;
				auto* ppView = targetTex->WyGetPpSamplerView(tb.samplerSwizzle);
				if (!ppView)
				{
					wyReleaseDescriptorSetLater(out);
					return VK_NULL_HANDLE;
				}
				ppView->flagForCurrentCommandBuffer();
				if (auto* po = targetTex->WyGetPpTexObj()) po->flagForCurrentCommandBuffer();
				VkDescriptorImageInfo ii = tb.imageInfo;
				ii.imageView = ppView->m_textureImageView;
				ii.imageLayout = targetTex->GetSampledLayout();
				infos.push_back(ii);
				bindings.push_back(tb.binding);
			}
			if (!bindings.empty())
			{
				std::vector<VkWriteDescriptorSet> writes(bindings.size());
				for (size_t i = 0; i < bindings.size(); ++i)
				{
					writes[i] = {};
					writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[i].dstSet = out;
					writes[i].dstBinding = bindings[i];
					writes[i].descriptorCount = 1;
					writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					writes[i].pImageInfo = &infos[i];
				}
				vkUpdateDescriptorSets(m_logicalDevice, (uint32)writes.size(), writes.data(), 0, nullptr);
			}
			return out;
		};
		VkDescriptorSet rds = buildRead(pixelDS->m_vkObjDescriptorSet->descriptorSet);
		if (rds == VK_NULL_HANDLE)
			return VK_NULL_HANDLE;
		pixelDS->wyPpReadDS[1] = rds;
		pixelDS->wyPpReadTarget[1] = targetTex;
		pixelDS->wyPpReadSig[1] = l_readSig;
		VkDescriptorSet mSrc = wyEnsureMirrorDescriptorSet(pixelDS);
		if (mSrc != VK_NULL_HANDLE)
			pixelDS->wyPpReadMirrorDS[1] = buildRead(mSrc);
	}

	if (srcParity == 1 && pixelDS->wyMirrorDS != VK_NULL_HANDLE && pixelDS->wyPpReadMirrorDS[1] == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;
	VkDescriptorSet retDS = (srcParity == 0) ? pixelDS->m_vkObjDescriptorSet->descriptorSet : pixelDS->wyPpReadDS[1];
	VkDescriptorSet retMirrorDS = (srcParity == 0) ? wyEnsureMirrorDescriptorSet(pixelDS) : pixelDS->wyPpReadMirrorDS[1];
	if (retDS == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;

	wySubpassPpRecordCandidate(fbo, targetTex, srcParity, pixelDS);
	draw_endRenderPass(WyFboBrkSelfSnap);
	auto* baseObj = targetTex->GetImageObj();
	auto* ppObj = targetTex->WyGetPpTexObj();
	auto* ppView = targetTex->WyGetPpViewObj();
	baseObj->flagForCurrentCommandBuffer();
	ppObj->flagForCurrentCommandBuffer();
	ppView->flagForCurrentCommandBuffer();
	if (srcParity == 1)
	{
		for (const auto& tb : pixelDS->wyTexBindings)
			if (tb.baseTexture == targetTex)
				if (auto* sv = targetTex->WyGetPpSamplerView(tb.samplerSwizzle))
					sv->flagForCurrentCommandBuffer();
	}

	VkImageSubresourceRange range{};
	range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	range.baseMipLevel = 0;
	range.levelCount = 1;
	range.baseArrayLayer = 0;
	range.layerCount = 1;
	const VkImageLayout l_def = targetTex->GetDefaultLayout();
	const VkImageLayout l_srcCur = srcParity ? targetTex->WyGetPpAltLayout() : targetTex->GetImageLayout(range);
	VkImageMemoryBarrier srcBar{};
	srcBar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	srcBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	srcBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	srcBar.image = srcParity ? ppObj->m_image : baseObj->m_image;
	srcBar.subresourceRange = range;
	srcBar.oldLayout = l_srcCur;
	srcBar.newLayout = l_def;
	srcBar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	srcBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &srcBar);
	if (srcParity)
		targetTex->WySetPpAltLayout(l_def);
	else
		targetTex->SetImageLayout(range, l_def);

	// Execution dependency so prior reads of dst complete before LOAD_OP_DONT_CARE overwrites it.
	VkMemoryBarrier warBar{};
	warBar.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	warBar.srcAccessMask = 0;
	warBar.dstAccessMask = 0;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer,
		VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		0, 1, &warBar, 0, nullptr, 0, nullptr);

	targetTex->WySetPpAltActive(srcParity == 0);
	m_state.wyFirstDrawUsesPp = true;
	outMirrorDS = retMirrorDS;
	static std::atomic<uint32> s_ppCnt{ 0 };
	const uint32 pn = s_ppCnt.fetch_add(1, std::memory_order_relaxed);
	if (pn < 16 || (pn % 2000) == 0)
		cemuLog_log(LogType::Force, "WYFSOVWPP flip #{}: f={} phys={:08x} {}x{} {}->{} ps={:016x}",
			pn, LatteGPUState.frameCounter, targetTex->physAddress, targetTex->m_wyImageExtentW, targetTex->m_wyImageExtentH,
			srcParity, srcParity == 0 ? 1 : 0,
			m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL);
	return retDS;
}

static uint32 WyVkFormatColorChannelMask(VkFormat fmt);
static uint32 WyHwVertexFmtByteSize(Latte::E_HWFMT fmt);
static bool WyHwVertexFmtIsExact32BitWords(Latte::E_HWFMT fmt);
uint32 LatteTextureVk_AdjustTextureCompSel(Latte::E_GX2SURFFMT format, uint32 compSel);

static uint32 WyPackCompSel(Latte::E_GX2SURFFMT fmt, uint32 sw)
{
	const uint32 r = LatteTextureVk_AdjustTextureCompSel(fmt, (sw >> 16) & 7u);
	const uint32 g = LatteTextureVk_AdjustTextureCompSel(fmt, (sw >> 19) & 7u);
	const uint32 b = LatteTextureVk_AdjustTextureCompSel(fmt, (sw >> 22) & 7u);
	const uint32 a = LatteTextureVk_AdjustTextureCompSel(fmt, (sw >> 25) & 7u);
	return r | (g << 4) | (b << 8) | (a << 12);
}

void VulkanRenderer::wySubpassPpShutdown()
{
	for (auto& [k, pipe] : m_wySubpassPpFbPipeByFmt)
		if (pipe != VK_NULL_HANDLE) vkDestroyPipeline(m_logicalDevice, pipe, nullptr);
	m_wySubpassPpFbPipeByFmt.clear();
	if (m_wySubpassPpFbVs != VK_NULL_HANDLE) { vkDestroyShaderModule(m_logicalDevice, m_wySubpassPpFbVs, nullptr); m_wySubpassPpFbVs = VK_NULL_HANDLE; }
	if (m_wySubpassPpFbPs != VK_NULL_HANDLE) { vkDestroyShaderModule(m_logicalDevice, m_wySubpassPpFbPs, nullptr); m_wySubpassPpFbPs = VK_NULL_HANDLE; }
	if (m_wySubpassPpFbLayout != VK_NULL_HANDLE) { vkDestroyPipelineLayout(m_logicalDevice, m_wySubpassPpFbLayout, nullptr); m_wySubpassPpFbLayout = VK_NULL_HANDLE; }
	if (m_wySubpassPpFbDSL != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(m_logicalDevice, m_wySubpassPpFbDSL, nullptr); m_wySubpassPpFbDSL = VK_NULL_HANDLE; }
	for (auto& [k, e] : m_wySubpassPpPipes)
	{
		for (int i = 0; i < 2; ++i)
		{
			if (e.inputAttViewObjs[i])
			{
				e.inputAttViewObjs[i]->decRef();
				e.inputAttViewObjs[i] = nullptr;
			}
		}
		for (auto& arr : e.multiDS)
		{
			for (auto& rec : arr)
			{
				for (auto* v : rec.otherViewObjs)
					if (v) v->decRef();
				for (auto* s : rec.otherSamplerObjs)
					if (s) s->decRef();
			}
			arr.clear();
		}
		if (e.pipe != VK_NULL_HANDLE) vkDestroyPipeline(m_logicalDevice, e.pipe, nullptr);
		if (e.pipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(m_logicalDevice, e.pipeLayout, nullptr);
		if (e.pixelDSL != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(m_logicalDevice, e.pixelDSL, nullptr);
		if (e.fragMod != VK_NULL_HANDLE) vkDestroyShaderModule(m_logicalDevice, e.fragMod, nullptr);
	}
	m_wySubpassPpPipes.clear();
	m_wySubpassPpPlans.clear();
	for (auto pool : m_wySubpassPpPools)
		if (pool != VK_NULL_HANDLE)
			vkDestroyDescriptorPool(m_logicalDevice, pool, nullptr);
	m_wySubpassPpPools.clear();
	m_wySubpassPpPool = VK_NULL_HANDLE;
	m_wySubpassPpFbDS[0] = m_wySubpassPpFbDS[1] = VK_NULL_HANDLE;
	m_wySubpassPpFbDSPool = VK_NULL_HANDLE;
	m_wySubpassPpFbTex = nullptr;
	m_wySubpassPpFbTexUid = 0;
	m_wySubpassPpLastColorOpen.clear();
	if (m_wySubpassReorderPool != VK_NULL_HANDLE)
	{
		vkDestroyCommandPool(m_logicalDevice, m_wySubpassReorderPool, nullptr);
		m_wySubpassReorderPool = VK_NULL_HANDLE;
	}
	for (auto& slot : m_wySubpassReorderSecCbs)
		slot.fill(VK_NULL_HANDLE);
	std::memset(m_wySubpassReorderSecUsed, 0, sizeof(m_wySubpassReorderSecUsed));
	m_wySubpassReorderRecording = false;
	m_wySubpassReorderDeferred = false;
	m_wySubpassReorderSavedPrimary = VK_NULL_HANDLE;
	m_wySubpassReorderActiveSec = VK_NULL_HANDLE;
	m_wySubpassReorderFbo = nullptr;
	m_wySubpassReorderTarget = nullptr;
	m_wySubpassReorderReads.clear();
}

void VulkanRenderer::wySubpassPpOnTextureDestroyed(LatteTextureVk* tex)
{
	AndWellUSelfFeedback::InvalidateTexture(tex);
	if (!tex || m_logicalDevice == VK_NULL_HANDLE)
		return;
	if (m_wySubpassReorderTarget == tex && (m_wySubpassReorderDeferred || m_wySubpassReorderRecording) && !m_wySubpassReorderInFlush)
		wySubpassReorderFlush("tex_destroy");
	if (m_wySubpassPpFbTex == tex)
	{
		if (m_wySubpassPpFbDS[0] != VK_NULL_HANDLE)
			wyReleaseDescriptorSetLater(m_wySubpassPpFbDS[0], m_wySubpassPpFbDSPool);
		if (m_wySubpassPpFbDS[1] != VK_NULL_HANDLE)
			wyReleaseDescriptorSetLater(m_wySubpassPpFbDS[1], m_wySubpassPpFbDSPool);
		m_wySubpassPpFbDS[0] = m_wySubpassPpFbDS[1] = VK_NULL_HANDLE;
		m_wySubpassPpFbDSPool = VK_NULL_HANDLE;
		m_wySubpassPpFbTex = nullptr;
		m_wySubpassPpFbTexUid = 0;
	}
	for (auto& [k, e] : m_wySubpassPpPipes)
	{
		if (e.boundTex == tex)
		{
			if (e.inputAttDS[0] != VK_NULL_HANDLE)
				wyReleaseDescriptorSetLater(e.inputAttDS[0], e.inputAttPool);
			if (e.inputAttDS[1] != VK_NULL_HANDLE)
				wyReleaseDescriptorSetLater(e.inputAttDS[1], e.inputAttPool);
			for (int i = 0; i < 2; ++i)
			{
				if (e.inputAttViewObjs[i])
				{
					e.inputAttViewObjs[i]->decRef();
					e.inputAttViewObjs[i] = nullptr;
				}
			}
			e.inputAttDS[0] = e.inputAttDS[1] = VK_NULL_HANDLE;
			e.inputAttPool = VK_NULL_HANDLE;
			e.boundTex = nullptr;
			e.boundTexUid = 0;
		}
		for (auto& vec : e.multiDS)
		{
			for (size_t i = 0; i < vec.size();)
			{
				if (vec[i].boundTex == tex)
				{
					if (vec[i].ds != VK_NULL_HANDLE)
						wyReleaseDescriptorSetLater(vec[i].ds, vec[i].pool);
					for (auto* v : vec[i].otherViewObjs)
						if (v) v->decRef();
					for (auto* s : vec[i].otherSamplerObjs)
						if (s) s->decRef();
					vec.erase(vec.begin() + (ptrdiff_t)i);
				}
				else
					++i;
			}
		}
	}
}

bool VulkanRenderer::wySubpassPpCreatePool(uint32 maxSets)
{
	if (maxSets == 0)
		maxSets = 256;
	VkDescriptorPoolSize sizes[2]{};
	sizes[0] = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, maxSets };
	sizes[1] = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, maxSets * 8 };
	VkDescriptorPoolCreateInfo ci{};
	ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	ci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
	ci.maxSets = maxSets;
	ci.poolSizeCount = 2;
	ci.pPoolSizes = sizes;
	VkDescriptorPool pool = VK_NULL_HANDLE;
	if (vkCreateDescriptorPool(m_logicalDevice, &ci, nullptr, &pool) != VK_SUCCESS)
		return false;
	m_wySubpassPpPools.push_back(pool);
	m_wySubpassPpPool = pool;
	return true;
}

VkResult VulkanRenderer::wySubpassPpAllocateSets(const VkDescriptorSetLayout* layouts, uint32 count, VkDescriptorSet* outSets, VkDescriptorPool* outPool)
{
	for (uint32 attempt = 0; attempt < 3; ++attempt)
	{
		if (m_wySubpassPpPool == VK_NULL_HANDLE && !wySubpassPpCreatePool(0))
			return VK_ERROR_OUT_OF_HOST_MEMORY;
		VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		ai.descriptorPool = m_wySubpassPpPool;
		ai.descriptorSetCount = count;
		ai.pSetLayouts = layouts;
		VkResult res = vkAllocateDescriptorSets(m_logicalDevice, &ai, outSets);
		if (res == VK_SUCCESS)
		{
			if (outPool)
				*outPool = m_wySubpassPpPool;
			return res;
		}
		if (res != VK_ERROR_OUT_OF_POOL_MEMORY && res != VK_ERROR_FRAGMENTED_POOL)
			return res;
		if (!wySubpassPpCreatePool(0))
			return res;
	}
	return VK_ERROR_OUT_OF_POOL_MEMORY;
}

bool VulkanRenderer::wySubpassPpPrepareFallbackDS(CachedFBOVk* fboVk, LatteTextureVk* targetTex, int srcParity)
{
	if (!fboVk || !targetTex || !fboVk->colorBuffer[0].texture)
		return false;
	auto* view0 = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture);
	const VkFormat colorFmt = view0->GetFormat();
	if (!wySubpassPpEnsurePoolAndFallback(colorFmt))
		return false;
	const uint64 texUid = view0->GetUniqueId();
	VKRObjectTextureView* v0 = view0->GetIdentityView();
	VKRObjectTextureView* v1 = targetTex->WyGetPpViewObj();
	if (!v0 || !v1)
	{
		static std::atomic<uint32> s_fail{ 0 };
		const uint32 n = s_fail.fetch_add(1, std::memory_order_relaxed);
		if (n < 12 || (n % 500) == 0)
			cemuLog_log(LogType::Force, "WYSUBPASSPP fail #{}: reason=fb_view_null p={}", n, srcParity);
		return false;
	}
	v0->flagForCurrentCommandBuffer();
	v1->flagForCurrentCommandBuffer();
	if (m_wySubpassPpFbTex == targetTex && m_wySubpassPpFbTexUid == texUid &&
		m_wySubpassPpFbDS[0] != VK_NULL_HANDLE && m_wySubpassPpFbDS[1] != VK_NULL_HANDLE)
		return true;
	VkDescriptorSet newDS[2]{ VK_NULL_HANDLE, VK_NULL_HANDLE };
	VkDescriptorPool newPool = VK_NULL_HANDLE;
	VkDescriptorSetLayout dsls[2] = { m_wySubpassPpFbDSL, m_wySubpassPpFbDSL };
	if (wySubpassPpAllocateSets(dsls, 2, newDS, &newPool) != VK_SUCCESS)
	{
		static std::atomic<uint32> s_fail{ 0 };
		const uint32 n = s_fail.fetch_add(1, std::memory_order_relaxed);
		if (n < 12 || (n % 500) == 0)
			cemuLog_log(LogType::Force, "WYSUBPASSPP fail #{}: reason=fb_alloc p={} fmt={}", n, srcParity, (uint32)colorFmt);
		return false;
	}
	VkDescriptorImageInfo ii[2]{};
	ii[0] = { VK_NULL_HANDLE, v0->m_textureImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	ii[1] = { VK_NULL_HANDLE, v1->m_textureImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkWriteDescriptorSet w[2]{};
	for (int i = 0; i < 2; ++i)
	{
		w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		w[i].dstSet = newDS[i];
		w[i].dstBinding = 0;
		w[i].descriptorCount = 1;
		w[i].descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
		w[i].pImageInfo = &ii[i];
	}
	vkUpdateDescriptorSets(m_logicalDevice, 2, w, 0, nullptr);
	if (m_wySubpassPpFbDS[0] != VK_NULL_HANDLE)
		wyReleaseDescriptorSetLater(m_wySubpassPpFbDS[0], m_wySubpassPpFbDSPool);
	if (m_wySubpassPpFbDS[1] != VK_NULL_HANDLE)
		wyReleaseDescriptorSetLater(m_wySubpassPpFbDS[1], m_wySubpassPpFbDSPool);
	m_wySubpassPpFbDS[0] = newDS[0];
	m_wySubpassPpFbDS[1] = newDS[1];
	m_wySubpassPpFbDSPool = newPool;
	m_wySubpassPpFbTex = targetTex;
	m_wySubpassPpFbTexUid = texUid;
	return true;
}

bool VulkanRenderer::wySubpassPpPreparePairLayouts(CachedFBOVk* fboVk, int srcParity)
{
	if (!fboVk || !fboVk->colorBuffer[0].texture || !fboVk->colorBuffer[0].texture->baseTexture)
		return false;
	auto* c0t = static_cast<LatteTextureVk*>(fboVk->colorBuffer[0].texture->baseTexture);
	const VkImageLayout l_def = c0t->GetDefaultLayout();
	// The 2-subpass render pass uses SHADER_READ_ONLY_OPTIMAL for both att0 initialLayout and finalLayouts.
	if (l_def != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
		return false;
	VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	if ((srcParity & 1) == 0)
	{
		// att0 = base image (LOAD); att1 = pp mirror (DONT_CARE -> final read layout).
		if (c0t->GetImageLayout(range) != l_def)
			return false;
		c0t->WySetPpAltLayout(l_def);
	}
	else
	{
		// att0 = pp mirror (LOAD); att1 = base image (DONT_CARE -> final read layout).
		if (c0t->WyGetPpAltLayout() != l_def)
			return false;
		c0t->SetImageLayout(range, l_def);
	}
	return true;
}

bool VulkanRenderer::wySubpassPpEnsurePoolAndFallback(VkFormat colorFmt)
{
	if (!WySubpassPp::Enabled())
		return false;
	if (m_wySubpassPpPool == VK_NULL_HANDLE && !wySubpassPpCreatePool(0))
		return false;
	if (m_wySubpassPpFbDSL == VK_NULL_HANDLE)
	{
		VkDescriptorSetLayoutBinding b{};
		b.binding = 0;
		b.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
		b.descriptorCount = 1;
		b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		VkDescriptorSetLayoutCreateInfo dci{};
		dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		dci.bindingCount = 1;
		dci.pBindings = &b;
		if (vkCreateDescriptorSetLayout(m_logicalDevice, &dci, nullptr, &m_wySubpassPpFbDSL) != VK_SUCCESS)
			return false;
		VkPipelineLayoutCreateInfo lci{};
		lci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		lci.setLayoutCount = 1;
		lci.pSetLayouts = &m_wySubpassPpFbDSL;
		if (vkCreatePipelineLayout(m_logicalDevice, &lci, nullptr, &m_wySubpassPpFbLayout) != VK_SUCCESS)
			return false;
	}
	if (m_wySubpassPpFbVs == VK_NULL_HANDLE || m_wySubpassPpFbPs == VK_NULL_HANDLE)
	{
		static const char* kFbVs = R"(#version 450
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";
		static const char* kFbPs = R"(#version 450
layout(input_attachment_index = 0, set = 0, binding = 0) uniform subpassInput uIn;
layout(location = 0) out vec4 oCol;
void main() { oCol = subpassLoad(uIn); })";
		std::vector<uint32> vsSpv, psSpv;
		if (!WyCompileGlslToSpirv(false, kFbVs, vsSpv) || !WyCompileGlslToSpirv(true, kFbPs, psSpv))
			return false;
		VkShaderModuleCreateInfo sm{};
		sm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		sm.codeSize = vsSpv.size() * 4;
		sm.pCode = vsSpv.data();
		if (vkCreateShaderModule(m_logicalDevice, &sm, nullptr, &m_wySubpassPpFbVs) != VK_SUCCESS)
			return false;
		sm.codeSize = psSpv.size() * 4;
		sm.pCode = psSpv.data();
		if (vkCreateShaderModule(m_logicalDevice, &sm, nullptr, &m_wySubpassPpFbPs) != VK_SUCCESS)
			return false;
	}
	if (m_wySubpassPpFbPipeByFmt.find((uint32)colorFmt) == m_wySubpassPpFbPipeByFmt.end())
	{
		VKRObjectRenderPass tempRp(VKRObjectRenderPass::WySubpassPpTag{}, colorFmt);
		if (tempRp.m_renderPass == VK_NULL_HANDLE)
			return false;
		VkPipelineShaderStageCreateInfo stages[2]{};
		stages[0] = CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, m_wySubpassPpFbVs, "main");
		stages[1] = CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_FRAGMENT_BIT, m_wySubpassPpFbPs, "main");
		VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
		VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
		ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
		vp.viewportCount = 1; vp.scissorCount = 1;
		VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
		rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
		VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
		ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		VkPipelineColorBlendAttachmentState cba{};
		cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
		VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
		cb.attachmentCount = 1; cb.pAttachments = &cba;
		VkDynamicState dyns[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
		VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
		ds.dynamicStateCount = 2; ds.pDynamicStates = dyns;
		VkGraphicsPipelineCreateInfo pci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
		pci.stageCount = 2; pci.pStages = stages; pci.pVertexInputState = &vi; pci.pInputAssemblyState = &ia;
		pci.pViewportState = &vp; pci.pRasterizationState = &rs; pci.pMultisampleState = &ms;
		pci.pColorBlendState = &cb; pci.pDynamicState = &ds; pci.layout = m_wySubpassPpFbLayout;
		pci.renderPass = tempRp.m_renderPass; pci.subpass = 1;
		VkPipeline pipe = VK_NULL_HANDLE;
		if (vkCreateGraphicsPipelines(m_logicalDevice, m_pipeline_cache, 1, &pci, nullptr, &pipe) != VK_SUCCESS)
			return false;
		m_wySubpassPpFbPipeByFmt[(uint32)colorFmt] = pipe;
	}
	return true;
}

void VulkanRenderer::wySubpassPpFallbackCopy()
{
	if (!m_state.wySubpassPpActive || m_state.wySubpassPpStage != 0)
		return;
	CachedFBOVk* fboVk = m_state.wySubpassPpFbo;
	LatteTextureVk* tex = m_state.wySubpassPpTarget;
	const int srcParity = m_state.wySubpassPpSrcParity;
	auto fail = [&](const char* reason) {
		static std::atomic<uint32> s_fbFailCnt{ 0 };
		const uint32 n = s_fbFailCnt.fetch_add(1, std::memory_order_relaxed);
		if (n < 12 || (n % 500) == 0)
			cemuLog_log(LogType::Force, "WYSUBPASSPP fail #{}: reason={} f={} p={}", n, reason, LatteGPUState.frameCounter, srcParity);
		// Fail open: do not advance the subpass stage or flip the PP parity if the fallback copy
		// cannot be recorded. Keeping stage at 0 makes the render pass end with subpass 0 only
		// instead of pretending the PP copy subpass was submitted.
	};
	if (!fboVk || !tex || !fboVk->colorBuffer[0].texture)
	{
		fail("state");
		return;
	}
	auto* targetView = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture);
	const VkFormat colorFmt = targetView->GetFormat();
	if (!wySubpassPpPrepareFallbackDS(fboVk, tex, srcParity))
	{
		fail("prepare_ds");
		return;
	}
	auto pIt = m_wySubpassPpFbPipeByFmt.find((uint32)colorFmt);
	if (pIt == m_wySubpassPpFbPipeByFmt.end() || m_wySubpassPpFbDS[srcParity] == VK_NULL_HANDLE)
	{
		fail("resources");
		return;
	}
	m_state.wySubpassPpStage = 1;
	VkCommandBuffer cmd = m_state.currentCommandBuffer;
	vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
	tex->WySetPpAltActive(srcParity == 0);
	const VkExtent2D ext = fboVk->GetExtend();
	VkViewport vp{ 0.0f, 0.0f, (float)ext.width, (float)ext.height, 0.0f, 1.0f };
	VkRect2D sc{ { 0, 0 }, ext };
	vkCmdSetViewport(cmd, 0, 1, &vp);
	vkCmdSetScissor(cmd, 0, 1, &sc);
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pIt->second);
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_wySubpassPpFbLayout, 0, 1, &m_wySubpassPpFbDS[srcParity], 0, nullptr);
	vkCmdDraw(cmd, 3, 1, 0, 0);
	m_state.currentPipeline = VK_NULL_HANDLE;
	m_state.currentViewport = {};
	m_state.currentScissorRect = {};
	// Advance cooldown for both adjacent and reorder plan keys (fallback may belong to either).
	for (int re = 0; re < 2; ++re)
	{
		if (auto it = m_wySubpassPpPlans.find(WySubpassPpPlanKey(fboVk, srcParity, re != 0)); it != m_wySubpassPpPlans.end())
		{
			it->second.missStreak++;
			if (it->second.missStreak >= 3)
			{
				it->second.cooldownUntilFrame = LatteGPUState.frameCounter + 120u;
				it->second.missStreak = 0;
			}
		}
	}
	static std::atomic<uint32> s_fbCnt{ 0 };
	const uint32 n = s_fbCnt.fetch_add(1, std::memory_order_relaxed);
	if (n < 12 || (n % 500) == 0)
		cemuLog_log(LogType::Force, "WYSUBPASSPP fallback copy #{}: f={} phys={:08x} {}x{} p={}",
			n, LatteGPUState.frameCounter, tex->physAddress, ext.width, ext.height, srcParity);
}

static bool WyFindUniqueSubpassTargetBinding(VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex, uint32& outTargetBinding)
{
	if (!pixelDS || !targetTex || pixelDS->wyTexBindings.empty() || pixelDS->wyBindings.empty())
		return false;
	// Every binding in pixelDS must be a texture binding (no UBO/SSBO/storage image in the rewritten set).
	if (pixelDS->wyBindings.size() != pixelDS->wyTexBindings.size())
		return false;
	uint32 hits = 0;
	uint32 foundBinding = 0xFFFFFFFFu;
	for (const auto& tb : pixelDS->wyTexBindings)
	{
		if (tb.baseTexture == targetTex)
		{
			hits++;
			foundBinding = tb.binding;
		}
		else if (tb.baseTexture && tb.baseTexture->physAddress == targetTex->physAddress)
		{
			// Conservative: reject aliased physical address sampled at a different binding.
			return false;
		}
	}
	if (hits != 1u || foundBinding == 0xFFFFFFFFu)
		return false;
	outTargetBinding = foundBinding;
	return true;
}

void VulkanRenderer::wySubpassPpRecordCandidate(CachedFBOVk* fboVk, LatteTextureVk* targetTex, int srcParity, VkDescriptorSetInfo* pixelDS)
{
	if (!WySubpassPp::Enabled() || !fboVk || !targetTex || !pixelDS)
		return;
	if (m_state.wyPassDepthReadOnly || m_state.wyPassHasPartialRenderArea || m_state.wySubpassPpActive)
		return;
	const bool isAdjacent = (m_state.activeRenderpassFBO == fboVk);
	if (!isAdjacent && !WySubpassPp::ReorderEnabled())
		return;
	PipelineInfo* pi = m_state.activePipelineInfo;
	if (!pi || !pi->vertexShader || !pi->pixelShader || !pi->vertexShaderVk || !pi->pixelShaderVk)
		return;
	if (pi->vertexShaderVk->GetWySubpassSpv().empty() || pi->pixelShaderVk->GetWySubpassSpv().empty())
		return;
	uint32 targetBinding = 0;
	if (!WyFindUniqueSubpassTargetBinding(pixelDS, targetTex, targetBinding))
		return;
	const VkFormat colorFmt = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat();
	if (!wySubpassPpEnsurePoolAndFallback(colorFmt))
		return;
	uint32 uvLoc = 0, attrLoc = 0;
	bool byteSwapped = false;
	const char* r = nullptr;
	if (!WySubpassPp::AnalyzeFragSimpleSample(pi->pixelShaderVk->GetWySubpassSpv(), targetBinding, uvLoc, &r))
	{
		static std::atomic<uint32> s_rcnt{ 0 };
		if (s_rcnt.fetch_add(1) < 8)
			cemuLog_log(LogType::Force, "WYSUBPASSPP cand_rej frag ps={:016x} b={} reason={}", pi->pixelShader->baseHash, targetBinding, r ? r : "?");
		return;
	}
	if (!WySubpassPp::AnalyzeVsUvPassthrough(pi->vertexShaderVk->GetWySubpassSpv(), uvLoc, attrLoc, byteSwapped, &r))
	{
		static std::atomic<uint32> s_vcnt{ 0 };
		if (s_vcnt.fetch_add(1) < 8)
			cemuLog_log(LogType::Force, "WYSUBPASSPP cand_rej vs vs={:016x} uvLoc={} reason={}", pi->vertexShader->baseHash, uvLoc, r ? r : "?");
		return;
	}
	const uint64 lastKey = WySubpassPpLastOpenKey(fboVk, srcParity);
	uint64 openVs = m_state.wyPassOpenVsHash;
	uint64 openPs = m_state.wyPassOpenPsHash;
	bool isReorder = false;
	if (!isAdjacent || (openVs == pi->vertexShader->baseHash && openPs == pi->pixelShader->baseHash))
	{
		// This pass opened directly on the self-sampling flip draw (non-adjacent case like #37+#40).
		// Learn the preceding non-self-sampling color pass on the same (fboVk, srcParity) if seen this frame.
		if (!WySubpassPp::ReorderEnabled())
			return;
		auto lIt = m_wySubpassPpLastColorOpen.find(lastKey);
		if (lIt == m_wySubpassPpLastColorOpen.end() || !lIt->second.valid ||
			lIt->second.frame != LatteGPUState.frameCounter || !lIt->second.sawOtherPass)
		{
			static std::atomic<uint32> s_lrCnt{ 0 };
			if (s_lrCnt.fetch_add(1, std::memory_order_relaxed) < 8)
				cemuLog_log(LogType::Force, "WYSUBPASSREORDER cand_skip_last: f={} phys={:08x} p={} ps={:016x} hasLast={} sameF={} sawOth={}",
					LatteGPUState.frameCounter, targetTex->physAddress, srcParity, pi->pixelShader->baseHash,
					(lIt != m_wySubpassPpLastColorOpen.end() && lIt->second.valid) ? 1 : 0,
					(lIt != m_wySubpassPpLastColorOpen.end() && lIt->second.frame == LatteGPUState.frameCounter) ? 1 : 0,
					(lIt != m_wySubpassPpLastColorOpen.end() && lIt->second.sawOtherPass) ? 1 : 0);
			return;
		}
		openVs = lIt->second.openVs;
		openPs = lIt->second.openPs;
		isReorder = true;
	}
	const uint64 planKey = WySubpassPpPlanKey(fboVk, srcParity, isReorder);
	auto& plan = m_wySubpassPpPlans[planKey];
	if (plan.cooldownUntilFrame > LatteGPUState.frameCounter)
		return;
	uint32 packedSw = 0;
	for (const auto& tb : pixelDS->wyTexBindings)
		if (tb.binding == targetBinding) { packedSw = WyPackCompSel(targetTex->format, tb.samplerSwizzle); break; }
	if (!plan.valid || plan.isReorderPlan != isReorder || plan.psHash != pi->pixelShader->baseHash || plan.vsHash != pi->vertexShader->baseHash ||
		plan.targetBinding != targetBinding || plan.compSelPacked != packedSw)
	{
		plan.valid = true;
		plan.isReorderPlan = isReorder;
		plan.openPairs[0][0] = openVs;
		plan.openPairs[0][1] = openPs;
		plan.openCount = 1;
		plan.openNext = 1;
		plan.vsHash = pi->vertexShader->baseHash;
		plan.psHash = pi->pixelShader->baseHash;
		plan.targetBinding = targetBinding;
		plan.compSelPacked = packedSw;
		plan.missStreak = 0;
		cemuLog_log(LogType::Force, "WYSUBPASSPP plan armed: reorder={} f={} phys={:08x} {}x{} p={} nBind={} open=({:016x},{:016x}) vs={:016x} ps={:016x} b={} uvLoc={} attrLoc={} bswap={} sw={:04x}",
			isReorder ? 1 : 0, LatteGPUState.frameCounter, targetTex->physAddress, targetTex->m_wyImageExtentW, targetTex->m_wyImageExtentH,
			srcParity, (uint32)pixelDS->wyTexBindings.size(), openVs, openPs, plan.vsHash, plan.psHash, targetBinding, uvLoc, attrLoc, byteSwapped ? 1 : 0, packedSw);
	}
	else
	{
		bool found = false;
		for (uint32 i = 0; i < plan.openCount; ++i)
			if (plan.openPairs[i][0] == openVs && plan.openPairs[i][1] == openPs) { found = true; break; }
		if (!found)
		{
			plan.openPairs[plan.openNext & 3u][0] = openVs;
			plan.openPairs[plan.openNext & 3u][1] = openPs;
			plan.openNext++;
			if (plan.openCount < 4u) plan.openCount++;
		}
	}
}

VkPipeline VulkanRenderer::wySubpassPpGetOrBuildSubpass0Pipe(PipelineInfo* pi, CachedFBOVk* fboVk)
{
	if (!pi || !pi->m_vkrObjPipeline || !fboVk || !fboVk->colorBuffer[0].texture)
		return VK_NULL_HANDLE;
	auto* objPipe = pi->m_vkrObjPipeline;
	const VkFormat colorFmt = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat();
	for (uint32 i = 0; i < objPipe->m_wySubpass0PipeCount && i < VKRObjectPipeline::kWySubpassPipeCacheCap; ++i)
		if (objPipe->m_wySubpass0Fmts[i] == colorFmt)
			return objPipe->m_wySubpass0Pipes[i];
	if (objPipe->m_wySubpass0PipeCount >= VKRObjectPipeline::kWySubpassPipeCacheCap)
		return VK_NULL_HANDLE;
	auto* pair = fboVk->GetWySubpassPpPair(0);
	if (!pair || !pair->renderPass)
		return VK_NULL_HANDLE;
	PipelineCompiler pc;
	const bool robust = PipelineCompiler::CalcRobustBufferAccessRequirement(pi->vertexShader, pi->pixelShader, pi->geometryShader);
	VkPipeline pipe = pc.BuildWySubpassVariant(pi, LatteGPUState.contextNew, pair->renderPass, 0,
		objPipe->m_pipelineLayout, VK_NULL_HANDLE, robust);
	if (pipe == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;
	const uint32 slot = objPipe->m_wySubpass0PipeCount++;
	objPipe->m_wySubpass0Fmts[slot] = colorFmt;
	objPipe->m_wySubpass0Pipes[slot] = pipe;
	return pipe;
}

VkPipeline VulkanRenderer::wySubpassPpGetOrBuildSubpass1Pipe(PipelineInfo* pi, CachedFBOVk* fboVk)
{
	if (!pi || !pi->m_vkrObjPipeline || !fboVk || !fboVk->colorBuffer[0].texture)
		return VK_NULL_HANDLE;
	auto* objPipe = pi->m_vkrObjPipeline;
	const VkFormat colorFmt = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat();
	for (uint32 i = 0; i < objPipe->m_wySubpass1PipeCount && i < VKRObjectPipeline::kWySubpassPipeCacheCap; ++i)
		if (objPipe->m_wySubpass1Fmts[i] == colorFmt)
			return objPipe->m_wySubpass1Pipes[i];
	if (objPipe->m_wySubpass1PipeCount >= VKRObjectPipeline::kWySubpassPipeCacheCap)
		return VK_NULL_HANDLE;
	auto* pair = fboVk->GetWySubpassPpPair(0);
	if (!pair || !pair->renderPass)
		return VK_NULL_HANDLE;
	PipelineCompiler pc;
	const bool robust = PipelineCompiler::CalcRobustBufferAccessRequirement(pi->vertexShader, pi->pixelShader, pi->geometryShader);
	VkPipeline pipe = pc.BuildWySubpassVariant(pi, LatteGPUState.contextNew, pair->renderPass, 1,
		objPipe->m_pipelineLayout, VK_NULL_HANDLE, robust);
	if (pipe == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;
	const uint32 slot = objPipe->m_wySubpass1PipeCount++;
	objPipe->m_wySubpass1Fmts[slot] = colorFmt;
	objPipe->m_wySubpass1Pipes[slot] = pipe;
	return pipe;
}

static bool WyRangesOverlapU32(uint32 aBase, uint32 aSize, uint32 bBase, uint32 bSize)
{
	const uint64 a0 = aBase, a1 = (uint64)aBase + (aSize ? aSize : 1u);
	const uint64 b0 = bBase, b1 = (uint64)bBase + (bSize ? bSize : 1u);
	return a0 < b1 && b0 < a1;
}

bool VulkanRenderer::wySubpassReorderEnsurePool()
{
	if (m_wySubpassReorderPool != VK_NULL_HANDLE)
		return true;
	VkCommandPoolCreateInfo ci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	ci.queueFamilyIndex = m_indices.graphicsFamily;
	ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	if (vkCreateCommandPool(m_logicalDevice, &ci, nullptr, &m_wySubpassReorderPool) != VK_SUCCESS)
		return false;
	// Secondary command buffers are allocated lazily on first use to avoid a first-frame hitch.
	for (auto& slot : m_wySubpassReorderSecCbs)
		slot.fill(VK_NULL_HANDLE);
	return true;
}

void VulkanRenderer::wySubpassReorderNoteColorPassOpen(CachedFBOVk* fboVk, int srcParity, uint64 openVs, uint64 openPs)
{
	if (!WySubpassPp::Enabled() || !WySubpassPp::ReorderEnabled() || !fboVk)
		return;
	const uint64 curKey = WySubpassPpLastOpenKey(fboVk, srcParity);
	for (auto& [k, v] : m_wySubpassPpLastColorOpen)
	{
		if (k != curKey && v.valid && v.frame == LatteGPUState.frameCounter)
			v.sawOtherPass = true;
	}
	if (fboVk->depthBuffer.texture == nullptr && fboVk->colorBuffer[0].texture && !fboVk->colorBuffer[1].texture)
	{
		auto& e = m_wySubpassPpLastColorOpen[curKey];
		e.valid = true;
		e.frame = LatteGPUState.frameCounter;
		e.openVs = openVs;
		e.openPs = openPs;
		e.sawOtherPass = false;
	}
}

bool VulkanRenderer::wySubpassReorderHasConflictPhys(uint32 phys, uint32 size, bool isWrite) const
{
	if (!m_wySubpassReorderDeferred && !m_wySubpassReorderRecording)
		return false;
	// Any write conflicts with P_0's write (WAW) or reads (WAR).
	// Any read conflicts with P_0's write (RAW).
	if (WyRangesOverlapU32(phys, size, m_wySubpassReorderWritePhys, m_wySubpassReorderWriteSize))
		return true;
	if (isWrite)
	{
		for (const auto& r : m_wySubpassReorderReads)
			if (WyRangesOverlapU32(phys, size, r.phys, r.size))
				return true;
	}
	return false;
}

bool VulkanRenderer::wySubpassReorderHasConflictTex(LatteTexture* tex, bool isWrite) const
{
	if (!tex || (!m_wySubpassReorderDeferred && !m_wySubpassReorderRecording))
		return false;
	if (tex == m_wySubpassReorderTarget)
		return true;
	if (isWrite)
	{
		for (const auto& r : m_wySubpassReorderReads)
			if (r.tex == tex)
				return true;
	}
	const uint32 sz = WySubpassPpHardwareTexRangeBytes(tex);
	return wySubpassReorderHasConflictPhys(tex->physAddress, sz, isWrite);
}

void VulkanRenderer::wySubpassReorderCheckConflictTex(LatteTexture* tex, bool isWrite, const char* reason)
{
	if ((m_wySubpassReorderDeferred || m_wySubpassReorderRecording) && wySubpassReorderHasConflictTex(tex, isWrite))
	{
		static std::atomic<uint32> s_cfCnt{ 0 };
		if (s_cfCnt.fetch_add(1, std::memory_order_relaxed) < 12)
			cemuLog_log(LogType::Force, "WYSUBPASSREORDER conflict: f={} rsn={} wr={} tex={:08x} {}x{} tgt={:08x} sz={:x} ps={:016x}",
				LatteGPUState.frameCounter, reason ? reason : "?", isWrite ? 1 : 0,
				tex ? tex->physAddress : 0u, tex ? tex->width : 0, tex ? tex->height : 0,
				m_wySubpassReorderWritePhys, m_wySubpassReorderWriteSize,
				(m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader) ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL);
		wySubpassReorderFlush(reason);
	}
}

void VulkanRenderer::wySubpassReorderCheckConflictFbo(CachedFBOVk* fboVk, const char* reason)
{
	if (!fboVk || (!m_wySubpassReorderDeferred && !m_wySubpassReorderRecording))
		return;
	for (uint32 i = 0; i < 8; ++i)
		if (fboVk->colorBuffer[i].texture && wySubpassReorderHasConflictTex(fboVk->colorBuffer[i].texture->baseTexture, true))
		{
			wySubpassReorderFlush(reason);
			return;
		}
	if (fboVk->depthBuffer.texture && wySubpassReorderHasConflictTex(fboVk->depthBuffer.texture->baseTexture, true))
		wySubpassReorderFlush(reason);
}

void VulkanRenderer::wySubpassReorderRecordReads(VkDescriptorSetInfo* vertexDS, VkDescriptorSetInfo* pixelDS)
{
	if (!m_wySubpassReorderRecording)
		return;
	auto addSet = [&](VkDescriptorSetInfo* ds) {
		if (!ds) return;
		for (const auto& tb : ds->wyTexBindings)
		{
			if (!tb.baseTexture) continue;
			bool exists = false;
			for (const auto& r : m_wySubpassReorderReads)
				if (r.tex == tb.baseTexture) { exists = true; break; }
			if (!exists)
			{
				const uint32 sz = WySubpassPpHardwareTexRangeBytes(tb.baseTexture);
				m_wySubpassReorderReads.push_back({ tb.baseTexture, tb.baseTexture->physAddress, sz });
			}
		}
	};
	addSet(vertexDS);
	addSet(pixelDS);
}

bool VulkanRenderer::wySubpassReorderTryBegin(CachedFBOVk* fboVk)
{
	if (!WySubpassPp::Enabled() || !WySubpassPp::ReorderEnabled() || !fboVk || m_state.activeGeometryDS)
		return false;
	if (m_featureControl.deviceExtensions.dynamic_rendering || !UseG2BOptLayout() || UseAttachmentFeedbackLoop())
		return false;
	if (m_wySubpassReorderRecording || m_wySubpassReorderDeferred || m_wySubpassReorderInFlush)
		return false;
	if (fboVk->depthBuffer.texture != nullptr || !fboVk->colorBuffer[0].texture || !fboVk->colorBuffer[0].texture->baseTexture)
		return false;
	for (uint32 i = 1; i < 8; ++i)
		if (fboVk->colorBuffer[i].texture != nullptr)
			return false;
	auto* c0t = static_cast<LatteTextureVk*>(fboVk->colorBuffer[0].texture->baseTexture);
	if (c0t->isDepth || c0t->enableReadback || c0t->IsCompressedFormat() ||
		c0t->dim != Latte::E_DIM::DIM_2D || c0t->mipLevels != 1 || c0t->depth != 1)
		return false;
	const int srcParity = c0t->WyIsPpAltActive() ? 1 : 0;
	const uint64 planKey = WySubpassPpPlanKey(fboVk, srcParity, true);
	auto pIt = m_wySubpassPpPlans.find(planKey);
	if (pIt == m_wySubpassPpPlans.end() || !pIt->second.valid || !pIt->second.isReorderPlan ||
		pIt->second.cooldownUntilFrame > LatteGPUState.frameCounter)
		return false;
	const uint64 openVs = (m_state.activePipelineInfo && m_state.activePipelineInfo->vertexShader) ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL;
	const uint64 openPs = (m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader) ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL;
	bool openMatch = false;
	for (uint32 i = 0; i < pIt->second.openCount; ++i)
		if (pIt->second.openPairs[i][0] == openVs && pIt->second.openPairs[i][1] == openPs) { openMatch = true; break; }
	if (!openMatch)
		return false;
	if (m_wySubpassReorderSecUsed[m_commandBufferIndex] >= kWySubpassReorderSecPerSlot)
		return false;
	VkViewport capturedVp = m_state.currentViewport;
	VkRect2D capturedSc = m_state.currentScissorRect;
	if (capturedVp.width <= 0.0f || capturedVp.height >= 0.0f || capturedSc.extent.width == 0 || capturedSc.extent.height == 0)
		return false;
	const VkFormat colorFmt = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat();
	if (!wySubpassPpEnsurePoolAndFallback(colorFmt) || !wySubpassReorderEnsurePool())
		return false;
	auto* pair = fboVk->GetWySubpassPpPair(srcParity);
	if (!pair || !pair->renderPass || !pair->framebuffer)
		return false;
	if (wySubpassPpGetOrBuildSubpass0Pipe(m_state.activePipelineInfo, fboVk) == VK_NULL_HANDLE)
		return false;
	if (!wySubpassPpPrepareFallbackDS(fboVk, c0t, srcParity))
		return false;
	const uint32 slotIdx = m_wySubpassReorderSecUsed[m_commandBufferIndex];
	VkCommandBuffer secCb = m_wySubpassReorderSecCbs[m_commandBufferIndex][slotIdx];
	if (secCb == VK_NULL_HANDLE)
	{
		VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		ai.commandPool = m_wySubpassReorderPool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
		ai.commandBufferCount = 1;
		if (vkAllocateCommandBuffers(m_logicalDevice, &ai, &secCb) != VK_SUCCESS)
			return false;
		m_wySubpassReorderSecCbs[m_commandBufferIndex][slotIdx] = secCb;
	}
	if (vkResetCommandBuffer(secCb, 0) != VK_SUCCESS)
		return false;
	VkCommandBufferInheritanceInfo inh{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO };
	inh.renderPass = pair->renderPass->m_renderPass;
	inh.subpass = 0;
	inh.framebuffer = pair->framebuffer->m_frameBuffer;
	VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
	bi.pInheritanceInfo = &inh;
	if (vkBeginCommandBuffer(secCb, &bi) != VK_SUCCESS)
		return false;
	// Layout bookkeeping must succeed before we commit to recording this deferred pass.
	if (!wySubpassPpPreparePairLayouts(fboVk, srcParity))
	{
		vkEndCommandBuffer(secCb);
		return false;
	}
	pair->renderPass->flagForCurrentCommandBuffer();
	pair->framebuffer->flagForCurrentCommandBuffer();
	if (auto* baseObj = c0t->GetImageObj()) baseObj->flagForCurrentCommandBuffer();
	if (auto* ppObj = c0t->WyGetPpTexObj()) ppObj->flagForCurrentCommandBuffer();
	if (auto* ppView = c0t->WyGetPpViewObj()) ppView->flagForCurrentCommandBuffer();
	// Dynamic viewport/scissor state is not inherited across command buffers; record it explicitly.
	vkCmdSetViewport(secCb, 0, 1, &capturedVp);
	vkCmdSetScissor(secCb, 0, 1, &capturedSc);
	m_wySubpassReorderSecUsed[m_commandBufferIndex] = slotIdx + 1;
	m_wySubpassReorderRecording = true;
	m_wySubpassReorderDeferred = false;
	m_wySubpassReorderSavedPrimary = m_state.currentCommandBuffer;
	m_wySubpassReorderActiveSec = secCb;
	m_state.currentCommandBuffer = secCb;
	m_wySubpassReorderFbo = fboVk;
	m_wySubpassReorderTarget = c0t;
	m_wySubpassReorderSrcParity = srcParity;
	m_wySubpassReorderWritePhys = c0t->physAddress;
	m_wySubpassReorderWriteSize = WySubpassPpHardwareTexRangeBytes(c0t);
	m_wySubpassReorderReads.clear();
	m_state.wySubpassPpActive = true;
	m_state.wySubpassPpStage = 0;
	m_state.wySubpassPpSrcParity = srcParity;
	m_state.wySubpassPpFbo = fboVk;
	m_state.wySubpassPpTarget = c0t;
	m_state.resetCommandBufferState();
	m_state.currentViewport = {};
	m_state.currentScissorRect = {};
	return true;
}

void VulkanRenderer::wySubpassReorderEndRecording()
{
	if (!m_wySubpassReorderRecording)
		return;
	vkEndCommandBuffer(m_wySubpassReorderActiveSec);
	m_state.currentCommandBuffer = m_wySubpassReorderSavedPrimary;
	m_wySubpassReorderSavedPrimary = VK_NULL_HANDLE;
	m_wySubpassReorderRecording = false;
	m_wySubpassReorderDeferred = true;
	m_state.wySubpassPpActive = false;
	m_state.wySubpassPpStage = 0;
	m_state.wySubpassPpFbo = nullptr;
	m_state.wySubpassPpTarget = nullptr;
	if (m_wySubsetOrigFbo != nullptr)
	{
		m_state.activeFBO = m_wySubsetOrigFbo;
		m_wySubsetOrigFbo = nullptr;
	}
	m_state.resetCommandBufferState();
	m_state.currentViewport = {};
	m_state.currentScissorRect = {};
}

void VulkanRenderer::wySubpassReorderFlush(const char* reason)
{
	if (m_wySubpassReorderInFlush)
		return;
	if (!m_wySubpassReorderRecording && !m_wySubpassReorderDeferred)
		return;
	m_wySubpassReorderInFlush = true;
	if (m_wySubpassReorderRecording)
	{
		m_state.activeRenderpassFBO = nullptr;
		wySubpassReorderEndRecording();
	}
	else if (m_state.activeRenderpassFBO != nullptr)
	{
		// Must close any open primary render pass before beginning our 2-subpass RP for secCb.
		draw_endRenderPass(WyFboBrkSetSwitch);
	}
	if (m_wySubpassReorderDeferred && m_wySubpassReorderActiveSec != VK_NULL_HANDLE && m_wySubpassReorderFbo && m_wySubpassReorderTarget)
	{
		CachedFBOVk* fboVk = m_wySubpassReorderFbo;
		LatteTextureVk* c0t = m_wySubpassReorderTarget;
		const int srcParity = m_wySubpassReorderSrcParity;
		auto* pair = fboVk->GetWySubpassPpPair(srcParity);
		if (pair && pair->renderPass && pair->framebuffer)
		{
			VkRenderPassBeginInfo rpBi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
			rpBi.renderPass = pair->renderPass->m_renderPass;
			rpBi.framebuffer = pair->framebuffer->m_frameBuffer;
			rpBi.renderArea.offset = { 0, 0 };
			rpBi.renderArea.extent = fboVk->GetExtend();
			vkCmdBeginRenderPass(m_state.currentCommandBuffer, &rpBi, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
			vkCmdExecuteCommands(m_state.currentCommandBuffer, 1, &m_wySubpassReorderActiveSec);
			m_state.wySubpassPpActive = true;
			m_state.wySubpassPpStage = 0;
			m_state.wySubpassPpSrcParity = srcParity;
			m_state.wySubpassPpFbo = fboVk;
			m_state.wySubpassPpTarget = c0t;
			wySubpassPpFallbackCopy();
			vkCmdEndRenderPass(m_state.currentCommandBuffer);
			m_state.wySubpassPpActive = false;
			m_state.wySubpassPpStage = 0;
			m_state.wySubpassPpFbo = nullptr;
			m_state.wySubpassPpTarget = nullptr;
			m_state.resetCommandBufferState();
		}
		static std::atomic<uint32> s_flCnt{ 0 };
		const uint32 fn = s_flCnt.fetch_add(1, std::memory_order_relaxed);
		if (fn < 16 || (fn % 500) == 0)
			cemuLog_log(LogType::Force, "WYSUBPASSREORDER flush #{}: f={} phys={:08x} p={} reason={}",
				fn, LatteGPUState.frameCounter, c0t->physAddress, srcParity, reason ? reason : "?");
	}
	m_wySubpassReorderDeferred = false;
	m_wySubpassReorderActiveSec = VK_NULL_HANDLE;
	m_wySubpassReorderFbo = nullptr;
	m_wySubpassReorderTarget = nullptr;
	m_wySubpassReorderReads.clear();
	m_wySubpassReorderInFlush = false;
}

bool VulkanRenderer::wySubpassReorderTryMergeWithFlip(CachedFBOVk* fboVk, LatteTextureVk* targetTex, int srcParity)
{
	if (!m_wySubpassReorderDeferred || m_wySubpassReorderRecording || !m_wySubpassReorderActiveSec)
		return false;
	if (fboVk != m_wySubpassReorderFbo || targetTex != m_wySubpassReorderTarget || srcParity != m_wySubpassReorderSrcParity)
		return false;
	auto* pair = fboVk->GetWySubpassPpPair(srcParity);
	if (!pair || !pair->renderPass || !pair->framebuffer)
		return false;
	if (m_state.activeRenderpassFBO != nullptr)
		draw_endRenderPass(WyFboBrkSetSwitch);
	pair->renderPass->flagForCurrentCommandBuffer();
	pair->framebuffer->flagForCurrentCommandBuffer();
	VkRenderPassBeginInfo rpBi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	rpBi.renderPass = pair->renderPass->m_renderPass;
	rpBi.framebuffer = pair->framebuffer->m_frameBuffer;
	rpBi.renderArea.offset = { 0, 0 };
	rpBi.renderArea.extent = fboVk->GetExtend();
	vkCmdBeginRenderPass(m_state.currentCommandBuffer, &rpBi, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
	vkCmdExecuteCommands(m_state.currentCommandBuffer, 1, &m_wySubpassReorderActiveSec);
	m_state.activeRenderpassFBO = fboVk;
	m_state.wySubpassPpActive = true;
	m_state.wySubpassPpStage = 0;
	m_state.wySubpassPpSrcParity = srcParity;
	m_state.wySubpassPpFbo = fboVk;
	m_state.wySubpassPpTarget = targetTex;
	// Clear deferred state before calling wySubpassPpTryFlipDraw.
	m_wySubpassReorderDeferred = false;
	m_wySubpassReorderActiveSec = VK_NULL_HANDLE;
	m_wySubpassReorderFbo = nullptr;
	m_wySubpassReorderTarget = nullptr;
	m_wySubpassReorderReads.clear();
	const uint64 l_area = (uint64)rpBi.renderArea.extent.width * (uint64)rpBi.renderArea.extent.height;
	const uint64 l_bytes = l_area * WyVkFormatBpp(static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat());
	performanceMonitor.wyAttLoadEstBytes += l_bytes;
	performanceMonitor.wyAttStoreEstBytes += l_bytes;
	static std::atomic<uint32> s_mgCnt{ 0 };
	const uint32 mn = s_mgCnt.fetch_add(1, std::memory_order_relaxed);
	if (mn < 16 || (mn % 2000) == 0)
		cemuLog_log(LogType::Force, "WYSUBPASSREORDER begin_merge #{}: f={} phys={:08x} p={}", mn, LatteGPUState.frameCounter, targetTex->physAddress, srcParity);
	return true;
}

bool VulkanRenderer::wySubpassPpTryOpenPass(CachedFBOVk* fboVk, VkRenderPass& outRp, VkFramebuffer& outFb)
{
	if (!WySubpassPp::Enabled() || !fboVk || m_state.activeGeometryDS)
		return false;
	if (m_featureControl.deviceExtensions.dynamic_rendering || !UseG2BOptLayout() || UseAttachmentFeedbackLoop())
		return false;
	if (fboVk->depthBuffer.texture != nullptr || !fboVk->colorBuffer[0].texture || !fboVk->colorBuffer[0].texture->baseTexture)
		return false;
	for (uint32 i = 1; i < 8; ++i)
		if (fboVk->colorBuffer[i].texture != nullptr)
			return false;
	auto* c0t = static_cast<LatteTextureVk*>(fboVk->colorBuffer[0].texture->baseTexture);
	if (c0t->isDepth || c0t->enableReadback || c0t->IsCompressedFormat() ||
		c0t->dim != Latte::E_DIM::DIM_2D || c0t->mipLevels != 1 || c0t->depth != 1)
		return false;
	const int srcParity = c0t->WyIsPpAltActive() ? 1 : 0;
	const uint64 planKey = WySubpassPpPlanKey(fboVk, srcParity, false);
	auto pIt = m_wySubpassPpPlans.find(planKey);
	if (pIt == m_wySubpassPpPlans.end() || !pIt->second.valid || pIt->second.isReorderPlan || pIt->second.cooldownUntilFrame > LatteGPUState.frameCounter)
		return false;
	const uint64 openVs = (m_state.activePipelineInfo && m_state.activePipelineInfo->vertexShader) ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL;
	const uint64 openPs = (m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader) ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL;
	bool openMatch = false;
	for (uint32 i = 0; i < pIt->second.openCount; ++i)
		if (pIt->second.openPairs[i][0] == openVs && pIt->second.openPairs[i][1] == openPs) { openMatch = true; break; }
	if (!openMatch)
		return false;
	const VkFormat colorFmt = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat();
	if (!wySubpassPpEnsurePoolAndFallback(colorFmt))
		return false;
	auto* pair = fboVk->GetWySubpassPpPair(srcParity);
	if (!pair || !pair->renderPass || !pair->framebuffer)
		return false;
	if (wySubpassPpGetOrBuildSubpass0Pipe(m_state.activePipelineInfo, fboVk) == VK_NULL_HANDLE)
		return false;
	// Fail-closed: everything needed by the end-of-pass fallback copy and the render pass layouts
	// must be ready before we start the ping-pong pass.
	if (!wySubpassPpPrepareFallbackDS(fboVk, c0t, srcParity))
		return false;
	if (!wySubpassPpPreparePairLayouts(fboVk, srcParity))
		return false;
	pair->renderPass->flagForCurrentCommandBuffer();
	pair->framebuffer->flagForCurrentCommandBuffer();
	if (auto* baseObj = c0t->GetImageObj()) baseObj->flagForCurrentCommandBuffer();
	if (auto* ppObj = c0t->WyGetPpTexObj()) ppObj->flagForCurrentCommandBuffer();
	if (auto* ppView = c0t->WyGetPpViewObj()) ppView->flagForCurrentCommandBuffer();
	outRp = pair->renderPass->m_renderPass;
	outFb = pair->framebuffer->m_frameBuffer;
	m_state.wySubpassPpActive = true;
	m_state.wySubpassPpStage = 0;
	m_state.wySubpassPpSrcParity = srcParity;
	m_state.wySubpassPpFbo = fboVk;
	m_state.wySubpassPpTarget = c0t;
	static std::atomic<uint32> s_openCnt{ 0 };
	const uint32 on = s_openCnt.fetch_add(1, std::memory_order_relaxed);
	if (on < 16 || (on % 2000) == 0)
		cemuLog_log(LogType::Force, "WYSUBPASSPP open #{}: f={} phys={:08x} p={}", on, LatteGPUState.frameCounter, c0t->physAddress, srcParity);
	return true;
}

bool VulkanRenderer::wyProveIdentityUvFullscreenTri(PipelineInfo* pi, uint32 attrLoc, bool byteSwapped,
	const uint32_t* dynOffsetsVS, sint32 numDynVS, bool useMirrorVS,
	INDEX_TYPE hostIndexType, uint32 hostIndexCount, const void* hostIndexMem, uint32 count, uint32 instanceCount, uint32 baseVertex, uint32 baseInstance,
	Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode,
	float outDebugVerts[3][4])
{
	auto rej = [&](const char* r, uint32 a = 0, uint32 b = 0) -> bool {
		static std::atomic<uint32> s_idRej{ 0 };
		if (s_idRej.fetch_add(1, std::memory_order_relaxed) < 12)
			cemuLog_log(LogType::Force, "WYSUBPASSPP id_rej: {} a={} b={}", r, a, b);
		return false;
	};
	if (instanceCount != 1u)
		return rej("inst_cnt", instanceCount);
	if (baseInstance != 0u)
		return rej("base_inst", baseInstance);
	if (!pi || !pi->fetchShader || !pi->vertexShader || !pi->vertexShaderVk)
		return rej("no_pi");
	const WySpirvPosProgram* posProg = pi->vertexShaderVk->GetPosProgram();
	if (!posProg || !posProg->valid)
		return rej("no_posprog");
	if (primitiveMode != Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::TRIANGLES)
		return rej("prim", (uint32)primitiveMode);
	const bool isIndexed = (hostIndexType != INDEX_TYPE::NONE);
	const uint32 availCount = isIndexed ? hostIndexCount : count;
	if (availCount != 3u)
		return rej("cnt", availCount, (uint32)hostIndexType);
	if (isIndexed && !hostIndexMem)
		return rej("idx_null");
	uint32 vtxIds[3]{};
	for (uint32 k = 0; k < 3u; ++k)
	{
		if (!isIndexed)
			vtxIds[k] = baseVertex + k;
		else if (hostIndexType == INDEX_TYPE::U16)
		{
			uint16 v16 = 0;
			std::memcpy(&v16, (const uint8*)hostIndexMem + k * 2u, 2u);
			vtxIds[k] = (uint32)((sint32)baseVertex + (sint32)v16);
		}
		else if (hostIndexType == INDEX_TYPE::U32)
		{
			uint32 v32 = 0;
			std::memcpy(&v32, (const uint8*)hostIndexMem + k * 4u, 4u);
			vtxIds[k] = (uint32)((sint32)baseVertex + (sint32)v32);
		}
		else
			return rej("idx_type", (uint32)hostIndexType);
	}
	struct EvalCtx
	{
		VulkanRenderer* self;
		PipelineInfo* pi;
		const uint32_t* dynOffsetsVS;
		sint32 numDynVS;
		bool useMirrorVS;
		uint32 curVtxId;
		bool readBuf(VkBuffer buf, uint32 off, uint32 sz, uint8* out) const
		{
			if (buf == VK_NULL_HANDLE || sz == 0) return false;
			if (self->m_wyRing != VK_NULL_HANDLE && buf == self->m_wyRing)
			{
				if ((uint64)off + sz > kWyRingSize) return false;
				// A pending GPU write can invalidate the shadow range; without an active shadow
				// there is no proof that the mapped ring reflects completed GPU writes. Never
				// read mapped ring memory as a coverage fallback: fail the proof instead.
				if (!self->wyRingShadowActive() || !self->wyRingShadowRangeValid(off, sz))
					return false;
				std::memcpy(out, self->m_wyRingShadow + off, sz);
				return true;
			}
			if (self->m_bufferCache != VK_NULL_HANDLE && buf == self->m_bufferCache)
			{
				if (!WyCpuShadowBits::RangeValid(self->m_wyCpuShadow, self->m_wyCpuShadowBits, self->m_wyCpuShadowSize, off, sz))
					return false;
				std::memcpy(out, self->m_wyCpuShadow + off, sz);
				return true;
			}
			return false;
		}
		bool readAttrWords(uint32 location, uint32 outWords[4], uint32& outByteSz, bool& outIsInstance) const
		{
			outWords[0] = outWords[1] = outWords[2] = outWords[3] = 0u;
			outByteSz = 0; outIsInstance = false;
			const auto* fs = pi->fetchShader;
			const auto* vs = pi->vertexShader;
			for (const auto& bg : fs->bufferGroups)
			{
				for (sint32 j = 0; j < bg.attribCount; ++j)
				{
					const auto& attr = bg.attrib[j];
					const uint32 semLoc = vs->resourceMapping.attributeMapping[attr.semanticId];
					if (semLoc != location) continue;
					// Instance attributes depend on the instance index; the proof only evaluates one instance.
					if (attr.fetchType == LatteConst::INSTANCE_DATA)
						return false;
					const uint32 slot = attr.attributeBufferIndex;
					if (slot >= Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS || !self->m_state.wyVertexBoundValid[slot])
						return false;
					const uint32 byteSz = WyHwVertexFmtByteSize(attr.format);
					if (byteSz == 0 || byteSz > 16u) return false;
					// The evaluator packs raw bytes into 32-bit words; only formats whose Vulkan
					// fetch layout is exactly 32-bit components match that representation.
					if (!WyHwVertexFmtIsExact32BitWords(attr.format)) return false;
					const uint32 stride = self->m_state.wyVertexBoundStride[slot];
					const uint32 idx = curVtxId;
					const uint64 relOff = (uint64)idx * (uint64)stride + (uint64)attr.offset;
					const uint32 baseOff = self->m_state.wyVertexBoundOffset[slot];
					if (relOff + byteSz > (uint64)self->m_state.wyVertexBoundCacheSize[slot] &&
						self->m_state.wyVertexBoundCacheSize[slot] > 0)
						return false;
					uint8 raw[16]{};
					if (!readBuf(self->m_state.wyVertexBoundBuffer[slot], baseOff + (uint32)relOff, byteSz, raw))
						return false;
					std::memcpy(outWords, raw, byteSz);
					outByteSz = byteSz;
					return true;
				}
			}
			return false;
		}
	};
	EvalCtx ctx{ this, pi, dynOffsetsVS, numDynVS, useMirrorVS, 0 };
	WySpirvPosProgram::Env env{};
	env.user = &ctx;
	env.instanceIndex = (int32_t)baseInstance;
	env.readInput = [](void* user, uint32_t loc, uint32_t outWords[4]) -> bool {
		uint32 sz = 0; bool inst = false;
		return static_cast<EvalCtx*>(user)->readAttrWords(loc, outWords, sz, inst);
	};
	env.readUniformWord = [](void* user, uint32_t set, uint32_t binding, uint32_t byteOffset, uint32_t& outWord) -> bool {
		if (set != 0u) return false;
		auto* c = static_cast<EvalCtx*>(user);
		const auto* vs = c->pi->vertexShader;
		if (vs->resourceMapping.uniformVarsBufferBindingPoint >= 0 &&
			(uint32_t)vs->resourceMapping.uniformVarsBufferBindingPoint == binding)
		{
			if ((uint64)byteOffset + 4u > (uint64)vs->uniform.uniformRangeSize ||
				(uint64)byteOffset + 4u > sizeof(s_vkUniformDataVS))
				return false;
			std::memcpy(&outWord, reinterpret_cast<const uint8*>(s_vkUniformDataVS) + byteOffset, 4u);
			return true;
		}
		const auto& ubList = c->pi->dynamicOffsetInfo.list_uniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX];
		const uint32 dynBase = c->pi->dynamicOffsetInfo.hasUniformVar[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX] ? 1u : 0u;
		for (size_t k = 0; k < ubList.size(); ++k)
		{
			const uint8 ubIdx = ubList[k];
			if (vs->resourceMapping.uniformBuffersBindingPoint[ubIdx] == (sint8)binding)
			{
				if (!c->dynOffsetsVS || (sint32)(dynBase + k) >= c->numDynVS)
					return false;
				const uint32 baseOff = c->dynOffsetsVS[dynBase + k];
				VkBuffer buf = c->useMirrorVS ? c->self->m_bufferCache : c->self->m_wyRing;
				if (!c->useMirrorVS && (c->self->m_wyRingAlias || !c->self->m_wyRingActive))
					buf = c->self->m_bufferCache;
				return c->readBuf(buf, baseOff + byteOffset, 4u, reinterpret_cast<uint8*>(&outWord));
			}
		}
		return false;
	};
	float clipPos[3][4]{};
	for (uint32 k = 0; k < 3u; ++k)
	{
		ctx.curVtxId = vtxIds[k];
		env.vertexIndex = (int32_t)vtxIds[k];
		if (!posProg->Evaluate(env, clipPos[k]))
			return rej("eval_pos", k);
		if (std::fabs(clipPos[k][3] - 1.0f) > 1e-4f)
			return rej("w_ne_1", k);
		uint32 uvWords[4]{};
		uint32 uvSz = 0;
		bool uvInst = false;
		if (!ctx.readAttrWords(attrLoc, uvWords, uvSz, uvInst) || uvInst || uvSz < 8u)
			return rej("read_uv", attrLoc, uvSz);
		uint32 ux = uvWords[0], uy = uvWords[1];
		if (byteSwapped)
		{
			ux = (ux >> 24) | ((ux >> 8) & 0x0000FF00u) | ((ux << 8) & 0x00FF0000u) | (ux << 24);
			uy = (uy >> 24) | ((uy >> 8) & 0x0000FF00u) | ((uy << 8) & 0x00FF0000u) | (uy << 24);
		}
		float u = 0.0f, v = 0.0f;
		std::memcpy(&u, &ux, 4);
		std::memcpy(&v, &uy, 4);
		if (!std::isfinite(u) || !std::isfinite(v))
			return rej("uv_nan", k);
		// renderTarget_setViewport flips Y: vp.y=h, vp.height=-h -> ndc_y=+1 is top (v=0), ndc_y=-1 is bottom (v=1).
		const float expU = clipPos[k][0] * 0.5f + 0.5f;
		const float expV = 0.5f - clipPos[k][1] * 0.5f;
		if (std::fabs(u - expU) > 1e-4f || std::fabs(v - expV) > 1e-4f)
		{
			static std::atomic<uint32> s_uvLog{ 0 };
			if (s_uvLog.fetch_add(1, std::memory_order_relaxed) < 8)
				cemuLog_log(LogType::Force, "WYSUBPASSPP uv_mismatch k={} clip=({:.3f},{:.3f}) uv=({:.3f},{:.3f}) exp=({:.3f},{:.3f})",
					k, clipPos[k][0], clipPos[k][1], u, v, expU, expV);
			return false;
		}
		outDebugVerts[k][0] = clipPos[k][0];
		outDebugVerts[k][1] = clipPos[k][1];
		outDebugVerts[k][2] = u;
		outDebugVerts[k][3] = v;
	}
	const auto& poly = LatteGPUState.contextNew.PA_SU_SC_MODE_CNTL;
	const bool cov = WyNdcTrianglesCoverUnitQuad(clipPos, 1u,
		poly.get_CULL_FRONT() != 0, poly.get_CULL_BACK() != 0,
		poly.get_FRONT_FACE() == Latte::LATTE_PA_SU_SC_MODE_CNTL::E_FRONTFACE::CCW);
	if (!cov) return rej("no_cov");
	return true;
}

bool VulkanRenderer::wySubpassPpTryFlipDraw(PipelineInfo* pi, VkDescriptorSetInfo* vertexDS, VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex,
	const uint32_t* dynOffsetsVS, sint32 numDynVS, bool useMirrorVS,
	const uint32_t* dynOffsetsPS, sint32 numDynPS, bool useMirrorPS,
	INDEX_TYPE hostIndexType, uint32 hostIndexCount, const void* hostIndexMem, uint32 count, uint32 instanceCount, uint32 baseVertex, uint32 baseInstance,
	Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode)
{
	auto frej = [&](const char* r) -> bool {
		static std::atomic<uint32> s_fr{ 0 };
		if (s_fr.fetch_add(1, std::memory_order_relaxed) < 16)
			cemuLog_log(LogType::Force, "WYSUBPASSPP flip_rej: f={} p={} ps={:016x} reason={}",
				LatteGPUState.frameCounter, m_state.wySubpassPpSrcParity,
				pi && pi->pixelShader ? pi->pixelShader->baseHash : 0ULL, r);
		return false;
	};
	if (!m_state.wySubpassPpActive || m_state.wySubpassPpStage != 0 || !pi || !vertexDS || !pixelDS || !targetTex)
		return frej("state");
	if (m_featureControl.deviceExtensions.dynamic_rendering || !UseG2BOptLayout() || UseAttachmentFeedbackLoop())
		return frej("caps");
	CachedFBOVk* fboVk = m_state.wySubpassPpFbo;
	if (!fboVk || fboVk != m_state.activeFBO || targetTex != m_state.wySubpassPpTarget || m_state.activeGeometryDS)
		return frej("fbo_tgt");
	const int srcParity = m_state.wySubpassPpSrcParity;
	const uint64 planKeyAdj = WySubpassPpPlanKey(fboVk, srcParity, false);
	const uint64 planKeyRe = WySubpassPpPlanKey(fboVk, srcParity, true);
	auto planIt = m_wySubpassPpPlans.find(planKeyRe);
	if (planIt == m_wySubpassPpPlans.end() || !planIt->second.valid ||
		!pi->pixelShader || planIt->second.psHash != pi->pixelShader->baseHash)
		planIt = m_wySubpassPpPlans.find(planKeyAdj);
	if (planIt == m_wySubpassPpPlans.end() || !planIt->second.valid)
		return frej("no_plan");
	uint32 targetBinding = 0;
	if (!WyFindUniqueSubpassTargetBinding(pixelDS, targetTex, targetBinding) || numDynPS != 0 || useMirrorPS)
		return frej("ps_binds");
	const VkDescriptorSetInfo::WyTexBinding* targetTb = nullptr;
	for (const auto& tbi : pixelDS->wyTexBindings)
		if (tbi.binding == targetBinding) { targetTb = &tbi; break; }
	if (!targetTb || !targetTb->view ||
		targetTb->view->firstMip != 0 || targetTb->view->numMip != 1 || targetTb->view->firstSlice != 0 || targetTb->view->numSlice != 1 ||
		targetTb->view->format != targetTex->format)
		return frej("tb_view");
	const auto& tb = *targetTb;
	if (targetTex->WyIsPpAltActive() != (srcParity == 1))
		return frej("parity");
	for (const auto& vtb : vertexDS->wyTexBindings)
		if (vtb.baseTexture == targetTex)
			return frej("vs_sample");
	const auto& lcr = LatteGPUState.contextNew;
	const VkExtent2D ext = fboVk->GetExtend();
	if (ext.width == 0 || ext.height == 0)
		return frej("ext0");
	const VkViewport& vp = m_state.currentViewport;
	const VkRect2D& sc = m_state.currentScissorRect;
	// Identity UV proof assumes NDC maps exactly to the render target; a larger/shifted viewport
	// changes the interpolated UV values and breaks the subpassLoad equivalence.
	if (vp.x != 0.0f || vp.y != (float)ext.height ||
		vp.width != (float)ext.width || vp.height != -(float)ext.height ||
		sc.offset.x > 0 || sc.offset.y > 0 ||
		(int64_t)sc.offset.x + (int64_t)sc.extent.width < (int64_t)ext.width ||
		(int64_t)sc.offset.y + (int64_t)sc.extent.height < (int64_t)ext.height)
		return frej("vp_sc");
	if (lcr.CB_COLOR_CONTROL.get_ROP() != Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::COPY ||
		(lcr.CB_COLOR_CONTROL.get_BLEND_MASK() & 1u) != 0u)
		return frej("blend_rop");
	const VkFormat colorFmt = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat();
	const uint32 fmtMask = WyVkFormatColorChannelMask(colorFmt);
	if (fmtMask == 0u || ((lcr.CB_TARGET_MASK.get_MASK() & 0xFu) & fmtMask) != fmtMask)
		return frej("cwm");
	if (pi->vertexShaderVk->GetWySubpassSpv().empty() || pi->pixelShaderVk->GetWySubpassSpv().empty())
		return frej("empty_spv");
	uint32 uvLoc = 0, attrLoc = 0;
	bool byteSwapped = false;
	if (!WySubpassPp::AnalyzeFragSimpleSample(pi->pixelShaderVk->GetWySubpassSpv(), tb.binding, uvLoc) ||
		!WySubpassPp::AnalyzeVsUvPassthrough(pi->vertexShaderVk->GetWySubpassSpv(), uvLoc, attrLoc, byteSwapped))
		return frej("analyze");
	float dbgVerts[3][4]{};
	if (!wyProveIdentityUvFullscreenTri(pi, attrLoc, byteSwapped, dynOffsetsVS, numDynVS, useMirrorVS,
		hostIndexType, hostIndexCount, hostIndexMem, count, instanceCount, baseVertex, baseInstance, primitiveMode, dbgVerts))
		return frej("prove_uv");
	VkDescriptorSet vsSet = useMirrorVS ? vertexDS->wyMirrorDS : vertexDS->m_vkObjDescriptorSet->descriptorSet;
	if (LatteTextureVk::s_wyAnyPpAltActiveCount.load(std::memory_order_relaxed) > 0)
	{
		// Non-target pp-alt textures in the vertex stage must use their effective mirror descriptors.
		// Disallow materialization here because we are inside an active subpass render pass.
		VkDescriptorSet vsAlt = wyResolvePpAltDS(vertexDS, useMirrorVS, false);
		if (vsAlt != VK_NULL_HANDLE)
			vsSet = vsAlt;
		else
		{
			for (const auto& vtb : vertexDS->wyTexBindings)
				if (vtb.baseTexture && vtb.baseTexture->WyIsPpAltActive())
					return frej("vs_alt_ds");
		}
	}
	if (vsSet == VK_NULL_HANDLE)
		return frej("no_vs_set");

	const uint32 packedSw = WyPackCompSel(targetTex->format, tb.samplerSwizzle);
	std::vector<uint32> bindingSig;
	bindingSig.reserve(pixelDS->wyTexBindings.size());
	for (const auto& tbi : pixelDS->wyTexBindings)
		bindingSig.push_back(tbi.binding);
	std::sort(bindingSig.begin(), bindingSig.end());
	uint64 pipeKey = WySubpassPpMix64(0x5759535542505050ULL);
	auto mixKey = [&](uint64 v) { pipeKey = WySubpassPpMix64(pipeKey ^ WySubpassPpMix64(v)); };
	mixKey(pi->vertexShader->baseHash);
	mixKey(pi->pixelShader->baseHash);
	mixKey(pi->vertexShader->auxHash ^ pi->pixelShader->auxHash);
	mixKey(pi->stateHash);
	mixKey(pi->minimalStateHash);
	mixKey(pi->fetchShader ? pi->fetchShader->getVkPipelineHashFragment() : 0ULL);
	mixKey((uint64)primitiveMode);
	mixKey(pi->usesBlendConstants ? 1ULL : 0ULL);
	mixKey(pi->usesDepthBias ? 1ULL : 0ULL);
	mixKey((uint64)(uintptr_t)pi->m_vkrObjPipeline->m_vertexDSL);
	mixKey((uint64)(uintptr_t)pi->m_vkrObjPipeline->m_pixelDSL);
	mixKey((uint64)colorFmt);
	mixKey((uint64)tb.binding);
	mixKey((uint64)packedSw);
	mixKey(bindingSig.size());
	for (uint32 b : bindingSig)
		mixKey(b);
	auto entryIt = m_wySubpassPpPipes.find(pipeKey);
	if (entryIt == m_wySubpassPpPipes.end())
	{
		if (m_wySubpassPpPipes.size() >= 128)
			return frej("pipes_cap");
		entryIt = m_wySubpassPpPipes.emplace(pipeKey, WySubpassPpPipeEntry{}).first;
	}
	auto& entry = entryIt->second;
	if (!entry.allBindings.empty() && entry.allBindings != bindingSig)
		return frej("pipe_sig");
	if (entry.failed)
		return false;
	if (entry.pipe == VK_NULL_HANDLE)
	{
		entry.allBindings = bindingSig;
		if (!wySubpassPpEnsurePoolAndFallback(colorFmt))
		{
			entry.failed = true;
			return false;
		}
		const uint32 compSel[4] = { packedSw & 0xFu, (packedSw >> 4) & 0xFu, (packedSw >> 8) & 0xFu, (packedSw >> 12) & 0xFu };
		std::vector<uint32> patchedSpv;
		const char* reason = nullptr;
		if (!WySubpassPp::PatchFragToInputAtt(pi->pixelShaderVk->GetWySubpassSpv(), tb.binding, compSel, patchedSpv, &reason))
		{
			cemuLog_log(LogType::Force, "WYSUBPASSPP patch failed ps={:016x} reason={}", pi->pixelShader->baseHash, reason ? reason : "?");
			entry.failed = true;
			return false;
		}
		VkShaderModuleCreateInfo sm{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
		sm.codeSize = patchedSpv.size() * 4;
		sm.pCode = patchedSpv.data();
		if (vkCreateShaderModule(m_logicalDevice, &sm, nullptr, &entry.fragMod) != VK_SUCCESS)
		{
			entry.failed = true;
			return false;
		}
		std::vector<VkDescriptorSetLayoutBinding> layoutBinds;
		layoutBinds.reserve(pixelDS->wyTexBindings.size());
		for (const auto& tbi : pixelDS->wyTexBindings)
		{
			VkDescriptorSetLayoutBinding b{};
			b.binding = tbi.binding;
			b.descriptorType = (tbi.binding == tb.binding) ? VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			b.descriptorCount = 1;
			b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
			layoutBinds.push_back(b);
		}
		VkDescriptorSetLayoutCreateInfo dci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		dci.bindingCount = (uint32)layoutBinds.size();
		dci.pBindings = layoutBinds.data();
		if (vkCreateDescriptorSetLayout(m_logicalDevice, &dci, nullptr, &entry.pixelDSL) != VK_SUCCESS)
		{
			entry.failed = true;
			return false;
		}
		VkDescriptorSetLayout setLayouts[2] = { pi->m_vkrObjPipeline->m_vertexDSL, entry.pixelDSL };
		VkPipelineLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		lci.setLayoutCount = 2;
		lci.pSetLayouts = setLayouts;
		if (vkCreatePipelineLayout(m_logicalDevice, &lci, nullptr, &entry.pipeLayout) != VK_SUCCESS)
		{
			entry.failed = true;
			return false;
		}
		auto* pair = fboVk->GetWySubpassPpPair(0);
		if (!pair || !pair->renderPass)
		{
			entry.failed = true;
			return false;
		}
		PipelineCompiler pc;
		const bool robust = PipelineCompiler::CalcRobustBufferAccessRequirement(pi->vertexShader, pi->pixelShader, nullptr);
		entry.pipe = pc.BuildWySubpassVariant(pi, lcr, pair->renderPass, 1, entry.pipeLayout, entry.fragMod, robust);
		if (entry.pipe == VK_NULL_HANDLE)
		{
			entry.failed = true;
			return false;
		}
		entry.targetBinding = tb.binding;
		entry.compSelPacked = packedSw;
		cemuLog_log(LogType::Force, "WYSUBPASSPP pipe built: vs={:016x} ps={:016x} b={} sw={:04x} fmt={} words={}->{} v0=({:.2f},{:.2f}->uv {:.2f},{:.2f}) v1=({:.2f},{:.2f}->uv {:.2f},{:.2f}) v2=({:.2f},{:.2f}->uv {:.2f},{:.2f})",
			pi->vertexShader->baseHash, pi->pixelShader->baseHash, tb.binding, packedSw, (uint32)colorFmt,
			(uint32)pi->pixelShaderVk->GetWySubpassSpv().size(), (uint32)patchedSpv.size(),
			dbgVerts[0][0], dbgVerts[0][1], dbgVerts[0][2], dbgVerts[0][3],
			dbgVerts[1][0], dbgVerts[1][1], dbgVerts[1][2], dbgVerts[1][3],
			dbgVerts[2][0], dbgVerts[2][1], dbgVerts[2][2], dbgVerts[2][3]);
	}

	const uint64 texUid = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetUniqueId();
	VKRObjectTextureView* v0 = static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetIdentityView();
	VKRObjectTextureView* v1 = targetTex->WyGetPpViewObj();
	if (!v0 || !v1)
		return frej("view_null");
	v0->flagForCurrentCommandBuffer();
	v1->flagForCurrentCommandBuffer();
	VkDescriptorSet chosenPsSet = VK_NULL_HANDLE;
	if (entry.allBindings.size() <= 1)
	{
		if (entry.boundTex != targetTex || entry.boundTexUid != texUid || entry.inputAttDS[srcParity] == VK_NULL_HANDLE ||
			entry.inputAttViewObjs[0] != v0 || entry.inputAttViewObjs[1] != v1)
		{
			VkDescriptorSet newDS[2]{ VK_NULL_HANDLE, VK_NULL_HANDLE };
			VkDescriptorPool newPool = VK_NULL_HANDLE;
			VkDescriptorSetLayout dsls[2] = { entry.pixelDSL, entry.pixelDSL };
			if (wySubpassPpAllocateSets(dsls, 2, newDS, &newPool) != VK_SUCCESS)
				return frej("input_alloc");
			VkDescriptorImageInfo ii[2]{};
			ii[0] = { VK_NULL_HANDLE, v0->m_textureImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
			ii[1] = { VK_NULL_HANDLE, v1->m_textureImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
			VkWriteDescriptorSet w[2]{};
			for (int i = 0; i < 2; ++i)
			{
				w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
				w[i].dstSet = newDS[i];
				w[i].dstBinding = entry.targetBinding;
				w[i].descriptorCount = 1;
				w[i].descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
				w[i].pImageInfo = &ii[i];
			}
			vkUpdateDescriptorSets(m_logicalDevice, 2, w, 0, nullptr);
			if (entry.inputAttDS[0] != VK_NULL_HANDLE)
				wyReleaseDescriptorSetLater(entry.inputAttDS[0], entry.inputAttPool);
			if (entry.inputAttDS[1] != VK_NULL_HANDLE)
				wyReleaseDescriptorSetLater(entry.inputAttDS[1], entry.inputAttPool);
			for (int i = 0; i < 2; ++i)
			{
				if (entry.inputAttViewObjs[i])
				{
					entry.inputAttViewObjs[i]->decRef();
					entry.inputAttViewObjs[i] = nullptr;
				}
			}
			v0->incRef();
			v1->incRef();
			entry.inputAttViewObjs[0] = v0;
			entry.inputAttViewObjs[1] = v1;
			entry.inputAttDS[0] = newDS[0];
			entry.inputAttDS[1] = newDS[1];
			entry.inputAttPool = newPool;
			entry.boundTex = targetTex;
			entry.boundTexUid = texUid;
		}
		chosenPsSet = entry.inputAttDS[srcParity];
	}
	else
	{
		// Multi-binding path: cache immutable descriptor sets per (srcParity, targetUid, otherBindings, otherViews, otherSamplers)
		// so we never mutate a descriptor set referenced by an in-flight CB. Hold refs on the actual view/sampler
		// objects so their Vulkan handles cannot be destroyed while this cache entry is alive.
		std::vector<uint32> oBinds;
		std::vector<VkImageView> oViews;
		std::vector<VkSampler> oSamps;
		std::vector<VkDescriptorImageInfo> oInfos;
		std::vector<VKRObjectTextureView*> oViewObjs;
		std::vector<VKRObjectSampler*> oSamplerObjs;
		oBinds.reserve(pixelDS->wyTexBindings.size());
		oViews.reserve(pixelDS->wyTexBindings.size());
		oSamps.reserve(pixelDS->wyTexBindings.size());
		oInfos.reserve(pixelDS->wyTexBindings.size());
		oViewObjs.reserve(pixelDS->wyTexBindings.size());
		oSamplerObjs.reserve(pixelDS->wyTexBindings.size());
		for (const auto& tbi : pixelDS->wyTexBindings)
		{
			if (tbi.binding == entry.targetBinding) continue;
			if (!tbi.imageViewObj || !tbi.samplerObj)
				return frej("multi_obj");
			VkDescriptorImageInfo eff = tbi.imageInfo;
			VKRObjectTextureView* effViewObj = tbi.imageViewObj;
			if (tbi.baseTexture && tbi.baseTexture->WyIsPpAltActive())
			{
				auto* ppv = tbi.baseTexture->WyGetPpSamplerView(tbi.samplerSwizzle);
				if (!ppv)
					return frej("multi_alt_view");
				ppv->flagForCurrentCommandBuffer();
				if (auto* po = tbi.baseTexture->WyGetPpTexObj())
					po->flagForCurrentCommandBuffer();
				eff.imageView = ppv->m_textureImageView;
				eff.imageLayout = tbi.baseTexture->GetSampledLayout();
				effViewObj = ppv;
			}
			oBinds.push_back(tbi.binding);
			oViews.push_back(eff.imageView);
			oSamps.push_back(eff.sampler);
			oInfos.push_back(eff);
			oViewObjs.push_back(effViewObj);
			oSamplerObjs.push_back(tbi.samplerObj);
		}
		static std::atomic<uint64> s_multiClock{ 1 };
		const uint64 useFrame = s_multiClock.fetch_add(1, std::memory_order_relaxed);
		auto& vec = entry.multiDS[srcParity];
		for (auto& c : vec)
		{
			if (c.boundTex == targetTex && c.boundTexUid == texUid && c.otherBindings == oBinds && c.otherViews == oViews && c.otherSamplers == oSamps)
			{
				chosenPsSet = c.ds;
				c.lastUseFrame = useFrame;
				for (auto* vo : c.otherViewObjs)
					if (vo) vo->flagForCurrentCommandBuffer();
				break;
			}
		}
		if (chosenPsSet == VK_NULL_HANDLE)
		{
			if (vec.size() >= 16)
			{
				auto ev = std::min_element(vec.begin(), vec.end(), [](const WySubpassPpMultiDS& a, const WySubpassPpMultiDS& b) { return a.lastUseFrame < b.lastUseFrame; });
				if (ev != vec.end())
				{
					if (ev->ds != VK_NULL_HANDLE)
						wyReleaseDescriptorSetLater(ev->ds, ev->pool);
					for (auto* vo : ev->otherViewObjs)
						if (vo) vo->decRef();
					for (auto* so : ev->otherSamplerObjs)
						if (so) so->decRef();
					vec.erase(ev);
				}
			}
			VkDescriptorSet ds = VK_NULL_HANDLE;
			VkDescriptorPool dsPool = VK_NULL_HANDLE;
			if (wySubpassPpAllocateSets(&entry.pixelDSL, 1, &ds, &dsPool) != VK_SUCCESS)
				return frej("multi_alloc");
			VkDescriptorImageInfo targetIi{ VK_NULL_HANDLE, (srcParity == 0) ? v0->m_textureImageView : v1->m_textureImageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
			std::vector<VkWriteDescriptorSet> writes;
			writes.reserve(1 + oBinds.size());
			VkWriteDescriptorSet wt{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
			wt.dstSet = ds;
			wt.dstBinding = entry.targetBinding;
			wt.descriptorCount = 1;
			wt.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
			wt.pImageInfo = &targetIi;
			writes.push_back(wt);
			for (size_t k = 0; k < oBinds.size(); ++k)
			{
				VkWriteDescriptorSet wo{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
				wo.dstSet = ds;
				wo.dstBinding = oBinds[k];
				wo.descriptorCount = 1;
				wo.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				wo.pImageInfo = &oInfos[k];
				writes.push_back(wo);
			}
			vkUpdateDescriptorSets(m_logicalDevice, (uint32)writes.size(), writes.data(), 0, nullptr);
			for (auto* vo : oViewObjs)
				vo->incRef();
			for (auto* so : oSamplerObjs)
				so->incRef();
			WySubpassPpMultiDS rec{};
			rec.ds = ds;
			rec.pool = dsPool;
			rec.boundTex = targetTex;
			rec.boundTexUid = texUid;
			rec.otherBindings = std::move(oBinds);
			rec.otherViews = std::move(oViews);
			rec.otherSamplers = std::move(oSamps);
			rec.otherViewObjs = std::move(oViewObjs);
			rec.otherSamplerObjs = std::move(oSamplerObjs);
			rec.lastUseFrame = useFrame;
			vec.push_back(std::move(rec));
			chosenPsSet = ds;
		}
		for (const auto& tbi : pixelDS->wyTexBindings)
		{
			if (tbi.binding != entry.targetBinding)
			{
				if (tbi.imageViewObj) tbi.imageViewObj->flagForCurrentCommandBuffer();
				if (tbi.baseTexture && tbi.baseTexture->GetImageObj())
					tbi.baseTexture->GetImageObj()->flagForCurrentCommandBuffer();
			}
		}
	}

	planIt->second.missStreak = 0;
	VkCommandBuffer cmd = m_state.currentCommandBuffer;
	vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
	m_state.wySubpassPpStage = 1;
	targetTex->WySetPpAltActive(srcParity == 0);
	fboVk->GetWySubpassPpPair(srcParity)->renderPass->flagForCurrentCommandBuffer();
	fboVk->GetWySubpassPpPair(srcParity)->framebuffer->flagForCurrentCommandBuffer();
	targetTex->GetImageObj()->flagForCurrentCommandBuffer();
	if (auto* pt = targetTex->WyGetPpTexObj()) pt->flagForCurrentCommandBuffer();
	if (auto* pv = targetTex->WyGetPpViewObj()) pv->flagForCurrentCommandBuffer();
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, entry.pipe);
	m_state.currentPipeline = entry.pipe;
	VkDescriptorSet sets[2] = { vsSet, chosenPsSet };
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, entry.pipeLayout, 0, 2, sets, (uint32)numDynVS, dynOffsetsVS);
	buffer_wyRebindIfOrphaned();
	if (hostIndexType != INDEX_TYPE::NONE)
		vkCmdDrawIndexed(cmd, hostIndexCount, instanceCount, 0, baseVertex, baseInstance);
	else
		vkCmdDraw(cmd, count, instanceCount, baseVertex, baseInstance);
	LatteStreamout_FinishDrawcall(m_useHostMemoryForCache);
	static std::atomic<uint32> s_hitCnt{ 0 };
	const uint32 hn = s_hitCnt.fetch_add(1, std::memory_order_relaxed);
	g_wySubpassPpMergeTotal.fetch_add(1, std::memory_order_relaxed);
	if (hn < 16 || (hn % 2000) == 0)
		cemuLog_log(LogType::Force, "WYSUBPASSPP merge #{}: f={} phys={:08x} {}x{} p={} ps={:016x}",
			hn, LatteGPUState.frameCounter, targetTex->physAddress, ext.width, ext.height, srcParity, pi->pixelShader->baseHash);
	return true;
}

static uint32 WyVkFormatColorChannelMask(VkFormat fmt)
{
	switch (fmt)
	{
	case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT:
	case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
	case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:
		return 0x1u;
	case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
	case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:
	case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:
		return 0x3u;
	case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
	case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R8G8B8_SRGB:
	case VK_FORMAT_R16G16B16_SFLOAT:
	case VK_FORMAT_R32G32B32_SFLOAT:
		return 0x7u;
	case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
	case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
	case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
		return 0xFu;
	default:
		return 0u;
	}
}

static uint32 WyHwVertexFmtByteSize(Latte::E_HWFMT fmt)
{
	switch (fmt)
	{
	case Latte::E_HWFMT::HWFMT_32_32_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32_32_32:
		return 16u;
	case Latte::E_HWFMT::HWFMT_32_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32_32:
		return 12u;
	case Latte::E_HWFMT::HWFMT_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32:
	case Latte::E_HWFMT::HWFMT_16_16_16_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16_16_16_16:
		return 8u;
	case Latte::E_HWFMT::HWFMT_16_16_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16_16_16:
		return 6u;
	case Latte::E_HWFMT::HWFMT_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32:
	case Latte::E_HWFMT::HWFMT_16_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16_16:
	case Latte::E_HWFMT::HWFMT_8_8_8_8:
	case Latte::E_HWFMT::HWFMT_2_10_10_10:
	case Latte::E_HWFMT::HWFMT_10_11_11_FLOAT:
	case Latte::E_HWFMT::HWFMT_11_11_10_FLOAT:
		return 4u;
	case Latte::E_HWFMT::HWFMT_8_8_8:
		return 3u;
	case Latte::E_HWFMT::HWFMT_16_FLOAT:
	case Latte::E_HWFMT::HWFMT_16:
	case Latte::E_HWFMT::HWFMT_8_8:
		return 2u;
	case Latte::E_HWFMT::HWFMT_8:
		return 1u;
	default:
		return 0u;
	}
}

static bool WyHwVertexFmtIsExact32BitWords(Latte::E_HWFMT fmt)
{
	switch (fmt)
	{
	case Latte::E_HWFMT::HWFMT_32_32_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32_32_32:
	case Latte::E_HWFMT::HWFMT_32_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32_32:
	case Latte::E_HWFMT::HWFMT_32_FLOAT:
	case Latte::E_HWFMT::HWFMT_32:
		return true;
	default:
		return false;
	}
}

bool VulkanRenderer::wyCanDontCareFullscreenColorPass(CachedFBOVk* fboVk, VKRObjectRenderPass* rp, bool hasUnhandledSelfDep, uint32& outMask, const char** outReason, uint32& outDetail)
{
	sint32 cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
	return wyProveFirstDrawCoveredRect(fboVk, rp, hasUnhandledSelfDep, false, cx0, cy0, cx1, cy1, outMask, outReason, outDetail);
}

bool VulkanRenderer::wyProveFirstDrawCoveredRect(CachedFBOVk* fboVk, VKRObjectRenderPass* rp, bool hasUnhandledSelfDep, bool allowPartialVp, sint32& outCovX0, sint32& outCovY0, sint32& outCovX1, sint32& outCovY1, uint32& outMask, const char** outReason, uint32& outDetail)
{
	outCovX0 = outCovY0 = outCovX1 = outCovY1 = 0;
	outMask = 0;
	auto rej = [&](const char* r, uint32 d = 0) -> bool {
		if (outReason) *outReason = r;
		outDetail = d;
		return false;
	};
	if (!m_wyFirstDrawInfo.valid || !fboVk || !rp)
		return rej("no_info");
	const auto& di = m_wyFirstDrawInfo;
	if (di.instanceCount != 1u)
		return rej("inst_cnt", di.instanceCount);
	if (di.baseInstance != 0u)
		return rej("base_inst", di.baseInstance);
	const bool l_lsOpt = wyLsOptEnabled();
	const auto& l_dcCheck = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
	const bool l_hasDepthAtt = (fboVk->depthBuffer.texture != nullptr);
	const bool l_depthTestOff = !l_dcCheck.get_Z_ENABLE() && !l_dcCheck.get_STENCIL_ENABLE() && !l_dcCheck.get_BACK_STENCIL_ENABLE();
	const bool l_depthAlwaysOvw = l_hasDepthAtt && l_dcCheck.get_Z_ENABLE() && l_dcCheck.get_Z_WRITE_ENABLE() &&
		l_dcCheck.get_Z_FUNC() == Latte::LATTE_DB_DEPTH_CONTROL::E_ZFUNC::ALWAYS &&
		!l_dcCheck.get_STENCIL_ENABLE() && !l_dcCheck.get_BACK_STENCIL_ENABLE();
	if (l_hasDepthAtt && (!l_lsOpt || (!l_depthTestOff && !l_depthAlwaysOvw)))
		return rej("has_depth");
	if (hasUnhandledSelfDep)
		return rej("self_dep");
	PipelineInfo* pi = m_state.activePipelineInfo;
	if (!pi || !pi->vertexShader || !pi->pixelShader || !pi->vertexShaderVk || !pi->pixelShaderVk || !pi->fetchShader)
		return rej("no_pipe");
	if (m_state.activeGeometryDS || pi->geometryShader || pi->rectEmulationGS)
		return rej("has_gs");
	if (m_useHostMemoryForCache)
		return rej("host_mem");
	if (!pi->pixelShaderVk->IsPureColorOutputOnly())
		return rej("ps_not_pure", pi->pixelShaderVk->GetDepthOnlyRejectDetail());
	const uint32 psWriteMask = pi->pixelShaderVk->GetFragFullWriteMask();
	if (psWriteMask == 0u)
		return rej("ps_wmask0");
	const WySpirvPosProgram* posProg = pi->vertexShaderVk->GetPosProgram();
	if (!posProg || !posProg->valid)
		return rej(posProg ? posProg->rejectReason : "no_vs_prog", posProg ? posProg->rejectDetail : 0u);

	const auto& lcr = LatteGPUState.contextNew;
	if (lcr.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL() && lcr.PA_CL_VTE_CNTL.get_VPORT_X_OFFSET_ENA())
		return rej("rast_kill");
	if (lcr.CB_COLOR_CONTROL.get_ROP() != Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::COPY)
		return rej("logic_op");
	const uint32 blendMask = lcr.CB_COLOR_CONTROL.get_BLEND_MASK();
	const uint32 targetMask = lcr.CB_TARGET_MASK.get_MASK();

	uint32 dcMask = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		if (!fboVk->colorBuffer[i].texture)
			continue;
		const VkFormat fmt = rp->GetColorFormat(i);
		const uint32 fmtMask = WyVkFormatColorChannelMask(fmt);
		if (fmtMask == 0u)
		{
			if (l_lsOpt) continue;
			return rej("fmt", (uint32)fmt);
		}
		if ((blendMask & (1u << i)) != 0u)
		{
			if (l_lsOpt) continue;
			return rej("blend", i);
		}
		const uint32 cwm = (targetMask >> (i * 4u)) & 0xFu;
		if ((cwm & fmtMask) != fmtMask)
		{
			if (l_lsOpt) continue;
			return rej("cwm", cwm);
		}
		const uint32 fwm = (psWriteMask >> (i * 4u)) & 0xFu;
		if ((fwm & fmtMask) != fmtMask)
		{
			if (l_lsOpt) continue;
			return rej("ps_ch_miss", fwm);
		}
		dcMask |= (1u << (16u + i));
	}
	if (l_lsOpt && l_depthAlwaysOvw)
		dcMask |= CachedFBOVk::kWyRpMaskDepthDontCare;
	if (dcMask == 0u)
		return rej("no_color");

	// Check viewport and scissor (remember renderTarget_setViewport flips Y: y=y0+h, height=-h).
	const VkExtent2D ext = fboVk->GetExtend();
	if (ext.width == 0 || ext.height == 0)
		return rej("ext0");
	const VkViewport& vp = m_state.currentViewport;
	const float fw = (float)ext.width;
	const float fh = (float)ext.height;
	if (vp.width <= 0.0f || vp.height >= 0.0f)
		return rej("vp_sign");
	const VkRect2D& sc = m_state.currentScissorRect;
	if (!allowPartialVp)
	{
		if (vp.x > 0.0f || vp.x + vp.width < fw || vp.y < fh || vp.y + vp.height > 0.0f)
			return rej("vp_partial", (ext.width << 16) | (ext.height & 0xFFFFu));
		if (sc.offset.x > 0 || sc.offset.y > 0 ||
			(int64_t)sc.offset.x + (int64_t)sc.extent.width < (int64_t)ext.width ||
			(int64_t)sc.offset.y + (int64_t)sc.extent.height < (int64_t)ext.height)
			return rej("scissor_partial");
		outCovX0 = 0;
		outCovY0 = 0;
		outCovX1 = (sint32)ext.width;
		outCovY1 = (sint32)ext.height;
	}
	else
	{
		const float vx0 = vp.x;
		const float vx1 = vp.x + vp.width;
		const float vy0 = vp.y + vp.height;
		const float vy1 = vp.y;
		const float sx0 = (float)sc.offset.x;
		const float sy0 = (float)sc.offset.y;
		const float sx1 = (float)((int64_t)sc.offset.x + (int64_t)sc.extent.width);
		const float sy1 = (float)((int64_t)sc.offset.y + (int64_t)sc.extent.height);
		const sint32 cx0 = (sint32)std::ceil(std::max({ 0.0f, vx0, sx0 }));
		const sint32 cy0 = (sint32)std::ceil(std::max({ 0.0f, vy0, sy0 }));
		const sint32 cx1 = (sint32)std::floor(std::min({ fw, vx1, sx1 }));
		const sint32 cy1 = (sint32)std::floor(std::min({ fh, vy1, sy1 }));
		if (cx1 <= cx0 || cy1 <= cy0)
			return rej("cov_empty");
		outCovX0 = cx0;
		outCovY0 = cy0;
		outCovX1 = cx1;
		outCovY1 = cy1;
	}

	// Resolve 1 or 2 triangles' vertex indices.
	uint32 vtxIds[6]{};
	uint32 triCount = 0;
	const bool isIndexed = (di.indexType != Renderer::INDEX_TYPE::NONE);
	const auto prim = di.primitiveMode;
	const bool isStrip = (prim == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::TRIANGLE_STRIP);
	if (isIndexed && !di.hostIndexMem)
		return rej("idx_null");
	auto readIdx = [&](uint32 pos, uint32& outId) -> bool {
		if (!isIndexed)
		{
			outId = di.baseVertex + pos;
			return true;
		}
		if (pos >= di.hostIndexCount) return false;
		if (di.indexType == Renderer::INDEX_TYPE::U16)
		{
			uint16 v16 = 0;
			std::memcpy(&v16, (const uint8*)di.hostIndexMem + pos * 2u, 2u);
			if (isStrip && v16 == 0xFFFFu) return false; // primitive restart splits strip
			outId = (uint32)((sint32)di.baseVertex + (sint32)v16);
			return true;
		}
		if (di.indexType == Renderer::INDEX_TYPE::U32)
		{
			uint32 v32 = 0;
			std::memcpy(&v32, (const uint8*)di.hostIndexMem + pos * 4u, 4u);
			if (isStrip && v32 == 0xFFFFFFFFu) return false; // primitive restart splits strip
			outId = (uint32)((sint32)di.baseVertex + (sint32)v32);
			return true;
		}
		return false;
	};
	const uint32 availCount = isIndexed ? di.hostIndexCount : di.count;
	if (prim == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::TRIANGLES ||
		prim == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::QUADS ||
		prim == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::RECTS)
	{
		if (availCount != 3u && availCount != 6u)
			return rej("vtx_cnt", availCount);
		triCount = availCount / 3u;
		for (uint32 k = 0; k < availCount; ++k)
			if (!readIdx(k, vtxIds[k])) return rej("idx_oob");
	}
	else if (prim == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::TRIANGLE_STRIP)
	{
		if (availCount == 3u)
		{
			triCount = 1u;
			for (uint32 k = 0; k < 3u; ++k)
				if (!readIdx(k, vtxIds[k])) return rej("idx_oob");
		}
		else if (availCount == 4u)
		{
			triCount = 2u;
			uint32 i0 = 0, i1 = 0, i2 = 0, i3 = 0;
			if (!readIdx(0, i0) || !readIdx(1, i1) || !readIdx(2, i2) || !readIdx(3, i3))
				return rej("idx_oob");
			// Preserve strip winding: tri0=(0,1,2), tri1=(2,1,3).
			vtxIds[0] = i0; vtxIds[1] = i1; vtxIds[2] = i2;
			vtxIds[3] = i2; vtxIds[4] = i1; vtxIds[5] = i3;
		}
		else
			return rej("strip_cnt", availCount);
	}
	else
		return rej("prim", (uint32)prim);

	struct EvalCtx
	{
		VulkanRenderer* self;
		const WyFirstDrawInfo* di;
		PipelineInfo* pi;
		uint32 curVtxId;
		bool readBuf(VkBuffer buf, uint32 off, uint32 sz, uint8* out) const
		{
			if (buf == VK_NULL_HANDLE || sz == 0) return false;
			if (self->m_wyRing != VK_NULL_HANDLE && buf == self->m_wyRing)
			{
				if ((uint64)off + sz > kWyRingSize) return false;
				// A pending GPU write can invalidate the shadow range; without an active shadow
				// there is no proof that the mapped ring reflects completed GPU writes. Never
				// read mapped ring memory as a coverage fallback: fail the proof instead.
				if (!self->wyRingShadowActive() || !self->wyRingShadowRangeValid(off, sz))
					return false;
				std::memcpy(out, self->m_wyRingShadow + off, sz);
				return true;
			}
			if (self->m_bufferCache != VK_NULL_HANDLE && buf == self->m_bufferCache)
			{
				if (!WyCpuShadowBits::RangeValid(self->m_wyCpuShadow, self->m_wyCpuShadowBits, self->m_wyCpuShadowSize, off, sz))
					return false;
				std::memcpy(out, self->m_wyCpuShadow + off, sz);
				return true;
			}
			return false;
		}
	};
	EvalCtx ctx{ this, &di, pi, 0 };

	WySpirvPosProgram::Env env{};
	env.user = &ctx;
	env.instanceIndex = (int32_t)di.baseInstance;
	env.readInput = [](void* user, uint32_t location, uint32_t outWords[4]) -> bool {
		auto* c = static_cast<EvalCtx*>(user);
		outWords[0] = outWords[1] = outWords[2] = outWords[3] = 0u;
		const auto* fs = c->pi->fetchShader;
		const auto* vs = c->pi->vertexShader;
		for (const auto& bg : fs->bufferGroups)
		{
			for (sint32 j = 0; j < bg.attribCount; ++j)
			{
				const auto& attr = bg.attrib[j];
				const uint32 semLoc = vs->resourceMapping.attributeMapping[attr.semanticId];
				if (semLoc != location)
					continue;
				if (attr.fetchType == LatteConst::INSTANCE_DATA)
				{
					const uint32 div = attr.stepRateRegIndex < 0 ? 1u : LatteGPUState.contextRegister[Latte::REGADDR::VGT_INSTANCE_STEP_RATE_0 + attr.stepRateRegIndex];
					if (div == 0 && c->di->baseInstance != 0) return false;
				}
				const uint32 slot = attr.attributeBufferIndex;
				if (slot >= Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS || !c->self->m_state.wyVertexBoundValid[slot])
					return false;
				const uint32 byteSz = WyHwVertexFmtByteSize(attr.format);
				if (byteSz == 0 || byteSz > 16u)
					return false;
				if (!WyHwVertexFmtIsExact32BitWords(attr.format))
					return false;
				const uint32 stride = c->self->m_state.wyVertexBoundStride[slot];
				const uint32 idx = (attr.fetchType == LatteConst::INSTANCE_DATA) ? 0u : c->curVtxId;
				const uint64 relOff = (uint64)idx * (uint64)stride + (uint64)attr.offset;
				const uint32 baseOff = c->self->m_state.wyVertexBoundOffset[slot];
				if (relOff + byteSz > (uint64)c->self->m_state.wyVertexBoundCacheSize[slot] &&
					c->self->m_state.wyVertexBoundCacheSize[slot] > 0)
					return false;
				uint8 raw[16]{};
				if (!c->readBuf(c->self->m_state.wyVertexBoundBuffer[slot], baseOff + (uint32)relOff, byteSz, raw))
					return false;
				std::memcpy(outWords, raw, byteSz);
				return true;
			}
		}
		return false;
	};
	env.readUniformWord = [](void* user, uint32_t set, uint32_t binding, uint32_t byteOffset, uint32_t& outWord) -> bool {
		if (set != 0u) return false;
		auto* c = static_cast<EvalCtx*>(user);
		const auto* vs = c->pi->vertexShader;
		if (vs->resourceMapping.uniformVarsBufferBindingPoint >= 0 &&
			(uint32_t)vs->resourceMapping.uniformVarsBufferBindingPoint == binding)
		{
			if ((uint64)byteOffset + 4u > (uint64)vs->uniform.uniformRangeSize ||
				(uint64)byteOffset + 4u > sizeof(s_vkUniformDataVS))
				return false;
			std::memcpy(&outWord, reinterpret_cast<const uint8*>(s_vkUniformDataVS) + byteOffset, 4u);
			return true;
		}
		const auto& ubList = c->pi->dynamicOffsetInfo.list_uniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX];
		const uint32 dynBase = c->pi->dynamicOffsetInfo.hasUniformVar[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX] ? 1u : 0u;
		for (size_t k = 0; k < ubList.size(); ++k)
		{
			const uint8 ubIdx = ubList[k];
			if (vs->resourceMapping.uniformBuffersBindingPoint[ubIdx] == (sint8)binding)
			{
				if (!c->di->dynamicOffsetsVS || (sint32)(dynBase + k) >= c->di->numDynOffsetsVS)
					return false;
				const uint32 baseOff = c->di->dynamicOffsetsVS[dynBase + k];
				VkBuffer buf = c->di->useMirrorVS ? c->self->m_bufferCache : c->self->m_wyRing;
				if (!c->di->useMirrorVS && (c->self->m_wyRingAlias || !c->self->m_wyRingActive))
					buf = c->self->m_bufferCache;
				return c->readBuf(buf, baseOff + byteOffset, 4u, reinterpret_cast<uint8*>(&outWord));
			}
		}
		return false;
	};

	const uint32 totalVerts = triCount * 3u;
	float clipPos[6][4]{};
	for (uint32 k = 0; k < totalVerts; ++k)
	{
		ctx.curVtxId = vtxIds[k];
		env.vertexIndex = (int32_t)vtxIds[k];
		if (!posProg->Evaluate(env, clipPos[k]))
			return rej("eval_fail", k);
	}

	const auto& poly = lcr.PA_SU_SC_MODE_CNTL;
	bool cullFront = poly.get_CULL_FRONT() != 0;
	bool cullBack = poly.get_CULL_BACK() != 0;
	const bool frontCCW = (poly.get_FRONT_FACE() == Latte::LATTE_PA_SU_SC_MODE_CNTL::E_FRONTFACE::CCW);
	if (prim == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::RECTS)
	{
		// Match PipelineCompiler::InitRasterizerState's RECTS winding/cull swap.
		if (!frontCCW) cullFront = cullBack;
		else cullBack = cullFront;
	}
	if (!WyNdcTrianglesCoverUnitQuad(clipPos, triCount, cullFront, cullBack, frontCCW))
		return rej("ndc_no_cover", triCount);

	outMask = dcMask;
	if (outReason) *outReason = "ok";
	outDetail = totalVerts;
	return true;
}

bool WyFastSetRpEnabled()
{
	static const bool s_enabled = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.fastsetrp", p) > 0 && p[0] == '0')
			return false;
		return true;
#else
		return true;
#endif
	}();
	return s_enabled;
}

bool VulkanRenderer::WyFboSubsetStayInPassEnabled()
{
	static const bool s_on = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.fbosubset", p) > 0 && p[0] == '0')
			return false;
#endif
		return true;
	}();
	return s_on;
}

void VulkanRenderer::wyTrySubsetFboStayInPass()
{
	if (!WyFboSubsetStayInPassEnabled())
		return;
	CachedFBOVk* openFBO = m_state.activeRenderpassFBO;
	CachedFBOVk* reqFBO = m_state.activeFBO;
	if (!openFBO || !reqFBO || openFBO == reqFBO || m_state.wySubpassPpActive || m_state.wyPassHasPartialRenderArea)
		return;
	const VkExtent2D openExt = openFBO->GetExtend();
	const VkExtent2D reqExt = reqFBO->GetExtend();
	if (openExt.width != reqExt.width || openExt.height != reqExt.height)
		return;
	if (openFBO->depthBuffer.texture != reqFBO->depthBuffer.texture)
		return;
	auto* pixelShader = LatteSHRC_GetActivePixelShader();
	const uint32 cbTargetMask = LatteGPUState.contextNew.CB_TARGET_MASK.get_MASK();
	const uint8 psOutMask = pixelShader ? pixelShader->pixelColorOutputMask : 0;
	LatteTexture* extraTex[8];
	uint32 extraCount = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		LatteTextureView* reqV = reqFBO->colorBuffer[i].texture;
		LatteTextureView* openV = openFBO->colorBuffer[i].texture;
		if (reqV != nullptr)
		{
			if (reqV != openV)
				return;
		}
		else if (openV != nullptr)
		{
			if ((((cbTargetMask >> (i * 4)) & 0xFu) != 0) && ((psOutMask & (1u << i)) != 0))
				return;
			auto* extVk = static_cast<LatteTextureVk*>(openV->baseTexture);
			if (!extVk || extVk->WyIsPpAltActive())
				return;
			extraTex[extraCount++] = extVk;
		}
	}
	if (extraCount == 0)
		return;
	// Verify no active shader stage samples any extra attachment of openFBO (zero feedback hazard).
	LatteDecompilerShader* shaders[3] = {
		LatteSHRC_GetActiveVertexShader(),
		pixelShader,
		LatteSHRC_GetActiveGeometryShader()
	};
	const uint32 unitBases[3] = {
		LATTE_CEMU_VS_TEX_UNIT_BASE,
		LATTE_CEMU_PS_TEX_UNIT_BASE,
		LATTE_CEMU_GS_TEX_UNIT_BASE
	};
	for (int s = 0; s < 3; ++s)
	{
		LatteDecompilerShader* sh = shaders[s];
		if (!sh)
			continue;
		const sint32 texCount = sh->resourceMapping.getTextureCount();
		LatteTextureViewVk** texViewBase = m_state.boundTexture + unitBases[s];
		for (sint32 t = 0; t < texCount; ++t)
		{
			const auto relUnit = sh->resourceMapping.getRelativeTextureUnitFromRelativeBindingPoint(t);
			LatteTextureViewVk* tv = texViewBase[relUnit];
			if (!tv || !tv->baseTexture)
				continue;
			for (uint32 k = 0; k < extraCount; ++k)
			{
				if (tv->baseTexture == extraTex[k])
					return;
			}
		}
	}
	m_wySubsetOrigFbo = reqFBO;
	m_state.activeFBO = openFBO;
}

static thread_local bool s_wyHasCachedPixelSelfDep = false;
static thread_local CachedFBOVk* s_wyCachedPixelSelfDepFbo = nullptr;
static thread_local VkDescriptorSetInfo* s_wyCachedPixelSelfDepDs = nullptr;
static thread_local CachedFBOVk::RendertargetSelfDependencyMask s_wyCachedPixelSelfDepMask{};

void VulkanRenderer::draw_setRenderPass()
{
	CachedFBOVk* fboVk = m_state.activeFBO;
	// Fast path for same-FBO continued draws when descriptor sets, self-dependencies,
	// pending clears/syncs, and diagnostic shadow models are all inactive.
	if (WyFastSetRpEnabled() &&
		fboVk != nullptr &&
		m_state.activeRenderpassFBO == fboVk &&
		!m_state.descriptorSetsChanged &&
		!m_wyForceRecomputeSelfDep &&
		!m_state.wyPassHasPartialRenderArea &&
		!m_state.m_curRenderpassSelfDependencyInfo.HasSelfDependency() &&
		m_wyColorShadowTargetCount == 0 &&
		m_wyDepthShadowTarget == nullptr &&
		!LatteTexture_HasAnyDeferredRtSync() &&
		!wyHasAnyPendingAttachClear() &&
		m_state.wyVsTransferSyncSeq >= m_state.wyTransferWriteSeq &&
		m_state.wyGsTransferSyncSeq >= m_state.wyTransferWriteSeq &&
		!WyPerf_ClrBreakProfEnabled() &&
		!WyPerf_CopyShadowEnabled() &&
		!WyPerf_Depth720DiagEnabled() &&
		!WyPerf_B1ShadowEnabled())
	{
		auto& l_dcFast = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
		const bool l_drawWritesDepthFast = l_dcFast.get_Z_WRITE_ENABLE() || l_dcFast.get_STENCIL_ENABLE() || l_dcFast.get_BACK_STENCIL_ENABLE();
		if ((!l_drawWritesDepthFast || (!s_wyPassDepthSampled && !m_state.wyPassDepthReadOnly))
#ifdef __ANDROID__
			&& !wyFlushClearsIfSampled()
#endif
			&& !(UseAttachmentFeedbackLoop() && m_state.feedbackLoopImageAspect != 0))
		{
			if (l_drawWritesDepthFast)
			{
				if (WyPerf_Depth720TrackEnabled())
				{
					LatteTextureView* l_view = LatteMRT::GetDepthAttachment();
					if (l_view)
					{
						auto* l_tex = (LatteTextureVk*)l_view->baseTexture;
						if (l_tex && l_tex->isDepth && l_tex->width == 1280 && l_tex->height == 720)
						{
							if (!l_tex->wyD720Tracked)
								l_tex->wyD720InitTracking();
							l_tex->wyD720MarkWrite(l_view->firstMip, l_view->numMip, l_view->firstSlice, l_view->numSlice);
							performanceMonitor.wyD720WrAttach++;
						}
					}
				}
				s_wyPassDepthTouched = true;
			}
			const uint32 l_wyTmask = LatteGPUState.contextNew.CB_TARGET_MASK.get_MASK() & LatteGPUState.contextRegister[mmCB_SHADER_MASK];
			if (l_wyTmask != 0)
			{
				const bool l_wyWg = AndWellUSelfFeedback::IsR17WgProfEnabled();
				const bool l_wyRec = AndWellUSelfFeedback::IsR17RecEnabled();
				const bool l_wyM3 = (WyR17Probes::M3Mode() == 1);
				if (!l_wyWg && !l_wyRec && !l_wyM3) [[likely]]
				{
					uint32 l_rem = l_wyTmask;
					while (l_rem)
					{
						const int i = (int)(__builtin_ctz(l_rem) >> 2);
						l_rem &= ~(0xFu << (i * 4));
						if (fboVk->colorBuffer[i].texture)
							AndWellUSelfFeedback::RecordColorAttachmentWrite(fboVk->colorBuffer[i].texture);
					}
				}
				else
				{
				auto* l_wyPs = LatteSHRC_GetActivePixelShader();
				const uint8 l_wyPsOut = l_wyPs ? l_wyPs->pixelColorOutputMask : 0;
				const bool l_wyScEmpty = (m_state.currentScissorRect.extent.width == 0 || m_state.currentScissorRect.extent.height == 0);
				for (int i = 0; i < 8; ++i)
					if (((l_wyTmask >> (i * 4)) & 0xFu) != 0 && fboVk->colorBuffer[i].texture)
					{
						if (l_wyWg)
							AndWellUSelfFeedback::R17WgNoteWrite(fboVk->colorBuffer[i].texture, (uint32)i, l_wyPsOut, l_wyScEmpty);
						AndWellUSelfFeedback::RecordColorAttachmentWrite(fboVk->colorBuffer[i].texture);
						if (l_wyRec)
							AndWellUSelfFeedback::R17RecRecordWrite(fboVk->colorBuffer[i].texture, fboVk, (uint32)i, GetCurrentCommandBufferId(), m_state.activePipelineInfo);
						if (l_wyM3 && fboVk->colorBuffer[i].texture->baseTexture)
						{
							const uint32_t a3 = fboVk->colorBuffer[i].texture->baseTexture->physAddress;
							if (WyR17Probes::TargetRtIndex(a3) >= 0)
							{
								const VkExtent2D ex = fboVk->GetExtend();
								const VkRect2D& sc = m_state.currentScissorRect;
								const VkViewport& vp = m_state.currentViewport;
								const int32_t vx0 = (int32_t)std::floor(vp.x);
								const int32_t vx1 = (int32_t)std::ceil(vp.x + std::fabs(vp.width));
								const int32_t vy0 = (int32_t)std::floor(vp.height < 0.0f ? (vp.y + vp.height) : vp.y);
								const int32_t vy1 = (int32_t)std::ceil(vp.height < 0.0f ? vp.y : (vp.y + vp.height));
								const int32_t x0 = std::max<int32_t>(0, std::max(sc.offset.x, vx0));
								const int32_t y0 = std::max<int32_t>(0, std::max(sc.offset.y, vy0));
								const int32_t x1 = std::min<int32_t>((int32_t)ex.width, std::min(sc.offset.x + (int32_t)sc.extent.width, vx1));
								const int32_t y1 = std::min<int32_t>((int32_t)ex.height, std::min(sc.offset.y + (int32_t)sc.extent.height, vy1));
								const bool scFull = (ex.width > 0 && ex.height > 0 && x1 > x0 && y1 > y0 &&
									(double)(x1 - x0) * (double)(y1 - y0) >= 0.99 * (double)ex.width * (double)ex.height);
								bool provFull = false; const char* rejR = "not_sc_full"; uint32_t rejD = 0;
								if (scFull && m_state.activePipelineInfo)
								{
									const auto& lcr = LatteGPUState.contextNew;
									const uint64_t vpH = ((uint64_t)(uint32_t)vx0 << 32) ^ ((uint64_t)(uint32_t)vx1 << 16) ^ (uint64_t)(uint32_t)vy0 ^ (uint64_t)(uint32_t)vy1;
									const uint64_t scH = ((uint64_t)(uint32_t)sc.offset.x << 32) ^ ((uint64_t)(uint32_t)sc.extent.width << 16) ^ (uint64_t)(uint32_t)sc.offset.y ^ (uint64_t)(uint32_t)sc.extent.height;
									WyR17Probes::M3Tracker::ProofKey pk{
										m_state.activePipelineInfo->vertexShader ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL,
										m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL,
										((uint64_t)ex.width << 32) | ex.height, vpH, scH,
										(uint32_t)lcr.CB_COLOR_CONTROL.get_BLEND_MASK(),
										(uint32_t)lcr.CB_TARGET_MASK.get_MASK(),
										(uint32_t)lcr.DB_DEPTH_CONTROL.get_Z_WRITE_ENABLE()
									};
									WyR17Probes::M3Tracker::ProofVal pv{};
									if (!WyR17Probes::M3Tracker::Inst().LookupProof(pk, pv))
									{
										sint32 cx0=0, cy0=0, cx1=0, cy1=0; uint32 pMask=0, pDet=0; const char* pR=nullptr;
										const bool ok = wyProveFirstDrawCoveredRect(fboVk, fboVk->GetRenderPassObj(), false, true, cx0, cy0, cx1, cy1, pMask, &pR, pDet);
										pv.ok = (ok && (pMask & (1u << (16u + (uint32)i))) != 0u && cx1 > cx0 && cy1 > cy0 &&
											(double)(cx1 - cx0) * (double)(cy1 - cy0) >= 0.99 * (double)ex.width * (double)ex.height);
										pv.reason = pv.ok ? "ok" : (pR ? pR : "partial_cov");
										pv.detail = pDet;
										WyR17Probes::M3Tracker::Inst().StoreProof(pk, pv);
									}
									provFull = pv.ok; rejR = pv.reason; rejD = pv.detail;
								}
								WyR17Probes::M3Tracker::Inst().OnDraw(a3, ex.width, ex.height, x0, y0, x1, y1, scFull, provFull, rejR, rejD);
							}
						}
					}
				}
			}
			return;
		}
	}
	if (LatteTexture_HasAnyDeferredRtSync())
	{
		LatteTexture* cb0 = (fboVk && fboVk->colorBuffer[0].texture) ? fboVk->colorBuffer[0].texture->baseTexture : nullptr;
		LatteTexture_FlushAllDeferredRtSyncs(cb0);
		if (cb0 && cb0->wySyncDeferred)
		{
			bool hasOtherCb = false;
			for (uint32 i = 1; i < 8; ++i)
				if (fboVk->colorBuffer[i].texture) { hasOtherCb = true; break; }
			const auto selfDep = fboVk->CheckForSelfDependency(m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS);
			const char* rejReason = "guard";
			uint32 rejDetail = 0;
			bool consumed = false;
			if (m_wyFirstDrawInfo.valid && fboVk->depthBuffer.texture == nullptr && !hasOtherCb &&
				!m_state.activeGeometryDS && !selfDep.HasSelfDependency() && !wyHasPendingAttachClear(cb0))
			{
				sint32 cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
				uint32 dcMask = 0;
				const VkExtent2D ext = fboVk->GetExtend();
				sint32 effW = 0, effH = 0;
				if (cb0) cb0->GetEffectiveSize(effW, effH, 0);
				const bool effMatches = effW == (sint32)ext.width && effH == (sint32)ext.height;
				if (!effMatches)
					rejReason = "eff_size";
				if (effMatches &&
					wyProveFirstDrawCoveredRect(fboVk, fboVk->GetRenderPassObj(), false, true, cx0, cy0, cx1, cy1, dcMask, &rejReason, rejDetail) &&
					cx0 == 0 && cy0 == 0 && cx1 == (sint32)ext.width && cy1 > 0 && cy1 <= (sint32)ext.height)
				{
					LatteTexture_ConsumeDeferredRtSyncClipped(cb0, cx0, cy0, cx1, cy1);
					consumed = true;
				}
				else if (strcmp(rejReason, "ok") == 0)
				{
					rejReason = "cov_shape";
					rejDetail = (uint32)(((cx0 & 0xFF) << 24) | ((cy0 & 0xFF) << 16) | ((cx1 & 0xFF) << 8) | (cy1 & 0xFF));
				}
			}
			if (!consumed)
			{
				static std::atomic<uint32> s_rejLog{ 0 };
				const uint32 rn = s_rejLog.fetch_add(1, std::memory_order_relaxed);
				if (rn < 12 || (rn % 2000) == 0)
					cemuLog_log(LogType::Force, "WYSYNCCLIP rej #{}: f={} phys={:08x} reason={} det={:#x}",
						rn, LatteGPUState.frameCounter, cb0->physAddress, rejReason ? rejReason : "null", rejDetail);
				LatteTexture_FlushDeferredRtSync(cb0);
			}
		}
	}
	// OE383b: draw sampling conflict ordering + shadow-pass state (opt-in clrprof=1)
	if (WyPerf_ClrBreakProfEnabled())
	{
		const uint64 l_wyClrCmdId = GetCurrentCommandBufferId();
		WyPerf_ClrProfOnDrawBegin(l_wyClrCmdId);
		const VkDescriptorSetInfo* l_wyClrDS[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
		for (const VkDescriptorSetInfo* l_ds : l_wyClrDS)
		{
			if (!l_ds)
				continue;
			for (LatteTextureView* l_view : l_ds->list_referencedViews)
				WyPerf_ClrProfTouchView(l_view, WYCLR_EV_SAMPLE, l_wyClrCmdId);
			for (const auto& l_tb : l_ds->wyTexBindings)
				if (l_tb.view)
					WyPerf_ClrProfTouchView(l_tb.view, WYCLR_EV_SAMPLE, l_wyClrCmdId);
		}
		// If a sampling conflict flushed the pending clears above, the draw needs a fresh shadow pass.
		WyPerf_ClrProfOnDrawBegin(l_wyClrCmdId);
	}
	// OE383i: A-copy shadow diagnostic: sampled/SSBO-style views may conflict with a pending copy
	if (WyPerf_CopyShadowEnabled())
	{
		const uint64 l_wyCsCmdId = GetCurrentCommandBufferId();
		const VkDescriptorSetInfo* l_wyCsDS[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
		for (const VkDescriptorSetInfo* l_ds : l_wyCsDS)
		{
			if (!l_ds)
				continue;
			for (LatteTextureView* l_view : l_ds->list_referencedViews)
				WyPerf_CopyShadowTouchDrawView(l_view, l_wyCsCmdId);
			for (const auto& l_tb : l_ds->wyTexBindings)
				if (l_tb.view)
					WyPerf_CopyShadowTouchDrawView(l_tb.view, l_wyCsCmdId);
		}
		// RT/DS attachment accesses happen on this draw regardless of whether the real
		// path takes the early same-FBO reuse branch; touch them before that decision.
		for (int i = 0; i < 8; ++i)
			if (fboVk && fboVk->colorBuffer[i].texture)
				WyPerf_CopyShadowTouchDrawView(fboVk->colorBuffer[i].texture, l_wyCsCmdId, true);
		if (fboVk && fboVk->depthBuffer.texture)
			WyPerf_CopyShadowTouchDrawView(fboVk->depthBuffer.texture, l_wyCsCmdId, true);
	}
	// OE371: 若本 draw 采样的纹理还有延迟 clear 未执行，先结束当前 pass 并补清，保证语义顺序
#ifdef __ANDROID__
	wyFlushClearsIfSampled();
#endif
	// note - vertex/geometry self dependency needs renderpass split

	auto& currentSelfDependencyInfo = m_state.m_curRenderpassSelfDependencyInfo;
	if (m_state.descriptorSetsChanged || m_state.activeRenderpassFBO != fboVk || m_wyForceRecomputeSelfDep)
	{
		if (s_wyHasCachedPixelSelfDep &&
			!m_wyForceRecomputeSelfDep &&
			s_wyCachedPixelSelfDepFbo == fboVk &&
			s_wyCachedPixelSelfDepDs == m_state.activePixelDS &&
			(!m_state.activeVertexDS || m_state.activeVertexDS->list_fboCandidates.empty()) &&
			(!m_state.activeGeometryDS || m_state.activeGeometryDS->list_fboCandidates.empty()))
		{
			currentSelfDependencyInfo = s_wyCachedPixelSelfDepMask;
		}
		else
		{
			currentSelfDependencyInfo = fboVk->CheckForSelfDependency(m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS);
		}
	}
	s_wyHasCachedPixelSelfDep = false;
	// Color attachment sample(s) redirected to independent clean snapshot image(s).
	if (m_wyColorShadowTargetCount > 0 && fboVk)
	{
		bool l_hasColTarget = false;
		for (int i = 0; i < 8; ++i)
		{
			if (fboVk->colorBuffer[i].texture && wyIsColorShadowTarget(fboVk->colorBuffer[i].texture->baseTexture))
			{
				l_hasColTarget = true;
				break;
			}
		}
		if (l_hasColTarget && !currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency() &&
			(currentSelfDependencyInfo.GetAspectMask() & ~VK_IMAGE_ASPECT_COLOR_BIT) == 0)
			currentSelfDependencyInfo.aspectMaskFlags = 0;
		else
			m_wyColorShadowTargetCount = 0;
	}
	// OE382 prototype: pixel sample of the 720p depth attachment is redirected to an independent
	// shadow copy, so it no longer forms a live-attachment self-dependency. Keep other aspects intact.
	if (m_wyDepthShadowTarget && fboVk && fboVk->depthBuffer.texture &&
		static_cast<LatteTextureVk*>(fboVk->depthBuffer.texture->baseTexture) == m_wyDepthShadowTarget)
	{
		if (!currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency() &&
			(currentSelfDependencyInfo.GetAspectMask() & ~(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) == 0)
			currentSelfDependencyInfo.aspectMaskFlags = 0;
		else
			m_wyDepthShadowTarget = nullptr; // unexpected mixture: fall back to normal split
	}

	auto vkObjRenderPass = fboVk->GetRenderPassObj();
	auto vkObjFramebuffer = fboVk->GetFramebufferObj();
	const VkExtent2D l_wyD720Ext = fboVk->GetExtend();
	const bool l_wyD720 = WyPerf_Depth720DiagEnabled() && l_wyD720Ext.width == 1280 && l_wyD720Ext.height == 720;
	const bool l_wyDepthAspectSampled = (currentSelfDependencyInfo.GetAspectMask() & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;

	auto& l_dc = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
	// OE365c: depth self-dep 的 draw 只要不写 depth/stencil（允许 Z_ENABLE 只读测试），且当前 pass 尚未写深度
	// （内存中的 depth 已是最新），就无需切分。旧逻辑只看"采样了 depth 附件"。
	const bool wyDepthNotWritten = !l_dc.get_Z_WRITE_ENABLE() && !l_dc.get_STENCIL_ENABLE() && !l_dc.get_BACK_STENCIL_ENABLE();
	const bool wyDrawWritesDepth = l_dc.get_Z_WRITE_ENABLE() || l_dc.get_STENCIL_ENABLE() || l_dc.get_BACK_STENCIL_ENABLE();
	const bool wyOnlyDepthDep = currentSelfDependencyInfo.HasSelfDependency() && !currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency() &&
		(currentSelfDependencyInfo.GetAspectMask() & ~(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) == 0;
	// OE381w: audit sync_inputTexturesChanged(false) when relaxing depth: if any sampled FBO candidate was written in this
	// same flush, sync would emit a non-BY_REGION memory barrier inside the open render pass (invalid Vulkan). In that
	// case reject the relax so the normal split ends the pass first and the barrier runs outside a render pass.
	LatteTexture* l_wyD720DepthTex = nullptr;
	LatteTextureView* l_wyD720DepthView = nullptr;
	if (l_wyD720)
	{
		l_wyD720DepthView = LatteMRT::GetDepthAttachment();
		if (l_wyD720DepthView)
			l_wyD720DepthTex = l_wyD720DepthView->baseTexture;
	}
	// OE382: all 720p depth writes go through per-texture/subresource write generations (no global
	// dirty bit). Unknown/untracked writes are counted separately; sampling refreshes only the
	// subresources whose generation has advanced since the last observed sampling.
	const auto l_wyD720MarkAttachmentWrite = [&]()
	{
		if (!WyPerf_Depth720TrackEnabled())
			return;
		// Track any 1280x720 depth texture attached to the current FBO, including non-720p FBOs
		// (a 720p depth surface can be bound as an attachment of a smaller/larger render target).
		LatteTextureView* l_view = LatteMRT::GetDepthAttachment();
		if (!l_view)
			return;
		auto* l_tex = (LatteTextureVk*)l_view->baseTexture;
		if (!l_tex || !l_tex->isDepth || l_tex->width != 1280 || l_tex->height != 720)
			return;
		if (!l_tex->wyD720Tracked)
			l_tex->wyD720InitTracking();
		l_tex->wyD720MarkWrite(l_view->firstMip, l_view->numMip, l_view->firstSlice, l_view->numSlice);
		performanceMonitor.wyD720WrAttach++;
	};
	const auto l_wyD720SampleRefresh = [&]()
	{
		if (!l_wyD720)
			return;
		performanceMonitor.wyD720SampleOnset++;
		const LatteTextureView* l_liveLiveView = LatteMRT::GetDepthAttachment();
		const LatteTextureVk* l_liveDepth = l_liveLiveView ? static_cast<LatteTextureVk*>(l_liveLiveView->baseTexture) : nullptr;
		bool matched = false;
		const VkDescriptorSetInfo* l_dsList[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
		for (const VkDescriptorSetInfo* l_ds : l_dsList)
		{
			if (!l_ds) continue;
			for (const auto& l_tb : l_ds->wyTexBindings)
			{
				LatteTextureVk* l_tex = l_tb.baseTexture;
				if (!l_tex || !l_tex->isDepth || l_tex->width != 1280 || l_tex->height != 720)
					continue;
				if (!l_tex->wyD720Tracked)
					l_tex->wyD720InitTracking();
				matched = true;
				if (l_tex == l_liveDepth)
					performanceMonitor.wyD720SampleLive++;
				sint32 firstMip = 0, mipCount = l_tex->mipLevels, firstSlice = 0, sliceCount = l_tex->depth;
				if (l_tb.view)
				{
					firstMip = l_tb.view->firstMip; mipCount = l_tb.view->numMip;
					firstSlice = l_tb.view->firstSlice; sliceCount = l_tb.view->numSlice;
				}
				// Also detect writes that bypassed explicit tracking: engine write/update counters are
				// advanced by the guest texture tracker on many write paths. If they advanced while our
				// per-subresource generation stayed clean, mark dirty and count it as an unknown source.
				const bool l_seenBefore = l_tex->wyD720WriteSeen;
				const bool l_hadDirty = l_tex->wyD720AnyDirty(firstMip, mipCount, firstSlice, sliceCount);
				const bool l_eventChanged = l_tex->wyD720NoteEvents();
				if (!l_hadDirty && l_eventChanged)
				{
					l_tex->wyD720MarkWrite(firstMip, mipCount, firstSlice, sliceCount);
					performanceMonitor.wyD720UnknownChange++;
					if (l_tex == l_liveDepth)
						performanceMonitor.wyD720UnknownLive++;
				}
				if (l_tex->wyD720TakeRefresh(firstMip, mipCount, firstSlice, sliceCount))
				{
					performanceMonitor.wyD720Refresh++;
					if (!l_seenBefore)
						performanceMonitor.wyD720RefreshUnknown++;
				}
			}
		}
		// Do not fall back to the live attachment here: if the sampled binding was not found in the
		// descriptor metadata, the tracking is incomplete and must be reported (unmatched), not hidden.
		if (!matched)
			performanceMonitor.wyD720SampleUnmatched++;
	};
	const auto l_wyInputWriteFlushRequired = [&]() -> bool
	{
		bool any = false;
		bool anyOther = false;
		const VkDescriptorSetInfo* l_dsList[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
		for (int l_stageIdx = 0; l_stageIdx < 3; ++l_stageIdx)
		{
			const VkDescriptorSetInfo* l_ds = l_dsList[l_stageIdx];
			if (!l_ds) continue;
			for (const auto& l_tex : l_ds->list_fboCandidates)
			{
				if (l_ds == m_state.activePixelDS && m_wyDepthShadowTarget && l_tex == (LatteTexture*)m_wyDepthShadowTarget)
					continue; // OE382: redirected to independent shadow copy
				if (l_ds == m_state.activePixelDS && m_wyColorShadowTargetCount > 0 && wyIsColorShadowTarget(l_tex))
					continue; // color attachment redirected to independent snapshot copy
				const uint64 l_syncedEpoch = l_tex->isDepth ? m_state.wyDepthReadSyncEpoch[l_stageIdx] : m_state.wyColorReadSyncEpoch[l_stageIdx];
				if (l_syncedEpoch == ~0ull || l_tex->m_vkFlushIndex_write > l_syncedEpoch)
				{
					any = true;
					if (l_wyD720)
					{
						const LatteTexture* l_texPtr = (const LatteTexture*)l_tex;
						if (l_wyD720DepthTex && l_texPtr == l_wyD720DepthTex)
						{
							performanceMonitor.wyD720CandDepth++;
						}
						else
						{
							anyOther = true;
							bool isFbo = false;
							for (auto* l_fboTex : fboVk->GetTextures())
								if ((const LatteTexture*)l_fboTex == l_texPtr) { isFbo = true; break; }
							if (isFbo)
								performanceMonitor.wyD720CandOtherFbo++;
							else
								performanceMonitor.wyD720CandNonFbo++;
						}
					}
				}
			}
		}
		if (l_wyD720 && anyOther)
			performanceMonitor.wyD720BarrierOther++;
		return any;
	};
	const bool wyOnlyDepthDepAnyStage = currentSelfDependencyInfo.HasSelfDependency() &&
		(currentSelfDependencyInfo.GetAspectMask() & ~(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) == 0;
	const bool wyDepthROAllowed = wyDepthReadOnlyPassEnabled() && UseG2BOptLayout() && !UseAttachmentFeedbackLoop() &&
		!m_featureControl.deviceExtensions.dynamic_rendering && fboVk && fboVk->depthBuffer.texture != nullptr;
	const bool wyRelaxDepthPre = wyOnlyDepthDep && wyDepthNotWritten && !s_wyPassDepthTouched && m_state.activeRenderpassFBO == fboVk;
	// OE381w: audit potential in-pass barrier independent of the deprelax switch. If any sampled FBO candidate was
	// written in this same flush, sync_inputTexturesChanged would emit a non-BY_REGION memory barrier inside the
	// open render pass (invalid Vulkan); rejecting the relax forces the normal split and moves the barrier after endRenderPass.
	const bool wyDepthRelaxBarrierBlocked = wyRelaxDepthPre && m_state.descriptorSetsChanged && l_wyInputWriteFlushRequired();
	const bool wyRelaxDepthDep = wyDepRelaxEnabled() && wyRelaxDepthPre && !wyDepthRelaxBarrierBlocked;
	const bool wyDepthROHandlesSelfDep = wyDepthROAllowed && m_state.activeRenderpassFBO == fboVk && m_state.wyPassDepthReadOnly &&
		wyOnlyDepthDepAnyStage && wyDepthNotWritten && !(m_state.descriptorSetsChanged && l_wyInputWriteFlushRequired());
	const bool wyRelaxNeedsInPassBarrier = wyRelaxDepthPre && wyDepthRelaxBarrierBlocked && !wyDepthROHandlesSelfDep;
	// 若之前放宽过 depth 采样或当前是只读深度 pass，现在来了一个会写深度的 draw，则先切分保证写后读分离与可写 layout
	const bool wyForceSplitForWrite = m_state.activeRenderpassFBO == fboVk && (s_wyPassDepthSampled || m_state.wyPassDepthReadOnly) && wyDrawWritesDepth;

	bool feedbackLoopHandlesSelfDependency = UseAttachmentFeedbackLoop() && currentSelfDependencyInfo.HasSelfDependency() && !currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency();
	bool selfDependencyNeedsPassSplit = currentSelfDependencyInfo.HasSelfDependency() && !feedbackLoopHandlesSelfDependency && !wyRelaxDepthDep && !wyDepthROHandlesSelfDep;
	if (selfDependencyNeedsPassSplit && WyS1bProbe::Enabled())
		WyS1bProbe::OnSelfDepSplit((uint32_t)currentSelfDependencyInfo.GetAspectMask(), currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency());
	// if the current renderpass is already the one we want to use, we dont have to do anything
	auto wyDsHasPendingTransferWriteRp = [&](const VkDescriptorSetInfo* ds, bool isVertexStage) -> bool {
		const uint64 l_syncedSeq = isVertexStage ? m_state.wyVsTransferSyncSeq : m_state.wyGsTransferSyncSeq;
		if (!ds || l_syncedSeq >= m_state.wyTransferWriteSeq)
			return false;
		for (LatteTextureView* v : ds->list_referencedViews)
			if (v && v->baseTexture && static_cast<LatteTextureVk*>(v->baseTexture)->m_wyTransferWriteSeq > l_syncedSeq)
				return true;
		return false;
	};
	const bool wyNeedVsGsTransferSync = wyDsHasPendingTransferWriteRp(m_state.activeVertexDS, true) ||
		wyDsHasPendingTransferWriteRp(m_state.activeGeometryDS, false);
	bool overridePassReuse = wyForceSplitForWrite || wyRelaxNeedsInPassBarrier || wyNeedVsGsTransferSync || (selfDependencyNeedsPassSplit && (GetConfig().vk_accurate_barriers || m_state.activePipelineInfo->neverSkipAccurateBarrier));

	// OE383k: B shadow model decision for this draw. Mirrors the reuse branch above but
	// evaluates it against the hypothetical shadow pass/depth history, never the actual
	// activeRenderpassFBO (which may already be null after the real B copy break).
	if (WyPerf_CopyShadowEnabled() && WyPerf_CopyShadowBShadowOpenFor((uint64)(uintptr_t)fboVk))
	{
		bool l_cbTouched = false, l_cbSampled = false;
		WyPerf_CopyShadowBGetShadowDepth(l_cbTouched, l_cbSampled);
		const bool l_cbDepthSampledAspect = (currentSelfDependencyInfo.GetAspectMask() & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
		const bool l_cbRelaxPre = wyOnlyDepthDep && wyDepthNotWritten && !l_cbTouched;
		const bool l_cbRelaxBarrierBlocked = l_cbRelaxPre && m_state.descriptorSetsChanged && l_wyInputWriteFlushRequired();
		const bool l_cbRelax = wyDepRelaxEnabled() && l_cbRelaxPre && !l_cbRelaxBarrierBlocked;
		const bool l_cbForceSplitWrite = l_cbSampled && wyDrawWritesDepth;
		const bool l_cbSelfDepSplit = currentSelfDependencyInfo.HasSelfDependency() && !feedbackLoopHandlesSelfDependency && !l_cbRelax;
		bool l_cbUnknown = false;
		bool l_cbSelfDepOverride = false;
		if (l_cbSelfDepSplit)
		{
			if (!m_state.activePipelineInfo)
				l_cbUnknown = true;
			else
				l_cbSelfDepOverride = GetConfig().vk_accurate_barriers || m_state.activePipelineInfo->neverSkipAccurateBarrier;
		}
		const bool l_cbForced = l_cbForceSplitWrite || l_cbRelaxBarrierBlocked || l_cbSelfDepOverride;
		// Hypothetical reuse branch calls sync_inputTexturesChanged(feedbackLoop) when
		// descriptorSetsChanged || feedbackLoopHandlesSelfDependency. If that would emit a
		// memory barrier we cannot prove legal inside the shadow pass, force a split.
		bool l_cbWouldBarrier = false;
		if (m_state.descriptorSetsChanged || feedbackLoopHandlesSelfDependency)
		{
			bool l_writeFlush = feedbackLoopHandlesSelfDependency || l_wyInputWriteFlushRequired();
			if (l_writeFlush && feedbackLoopHandlesSelfDependency && !m_state.descriptorSetsChanged &&
				!m_state.colorBufferSyncPending && currentSelfDependencyInfo.GetAspectMask() == VK_IMAGE_ASPECT_COLOR_BIT)
				l_writeFlush = false;
			l_cbWouldBarrier = l_writeFlush;
		}
		WyPerf_CopyShadowBOnDrawDecision((uint64)(uintptr_t)fboVk, l_cbForced, l_cbUnknown,
			l_cbRelax, wyDrawWritesDepth, l_cbDepthSampledAspect, l_cbWouldBarrier);
	}

	auto wyFboHasPendingAttachClear = [&]() -> bool {
		if (!fboVk || !wyHasAnyPendingAttachClear())
			return false;
		for (int i = 0; i < 8; ++i)
			if (fboVk->colorBuffer[i].texture && wyHasPendingAttachClear(fboVk->colorBuffer[i].texture->baseTexture))
				return true;
		if (fboVk->depthBuffer.texture && wyHasPendingAttachClear(fboVk->depthBuffer.texture->baseTexture))
			return true;
		return false;
	};
	const bool l_wyPendingAttachOnFbo = wyFboHasPendingAttachClear();
	auto wyPartialAreaContainsDraw = [&]() -> bool {
		if (!m_state.wyPassHasPartialRenderArea)
			return true;
		const auto& pa = m_state.wyPassRenderArea;
		const int64_t px0 = pa.offset.x, py0 = pa.offset.y;
		const int64_t px1 = px0 + (int64_t)pa.extent.width;
		const int64_t py1 = py0 + (int64_t)pa.extent.height;
		const VkRect2D& sc = m_state.currentScissorRect;
		const int64_t sx0 = sc.offset.x, sy0 = sc.offset.y;
		const int64_t sx1 = sx0 + (int64_t)sc.extent.width;
		const int64_t sy1 = sy0 + (int64_t)sc.extent.height;
		if (sx0 < px0 || sy0 < py0 || sx1 > px1 || sy1 > py1)
			return false;
		const VkViewport& vp = m_state.currentViewport;
		const double vx0 = (double)vp.x + std::min(0.0, (double)vp.width);
		const double vx1 = (double)vp.x + std::max(0.0, (double)vp.width);
		const double vy0 = (double)vp.y + std::min(0.0, (double)vp.height);
		const double vy1 = (double)vp.y + std::max(0.0, (double)vp.height);
		if (std::floor(vx0) < (double)px0 || std::floor(vy0) < (double)py0 ||
			std::ceil(vx1) > (double)px1 || std::ceil(vy1) > (double)py1)
			return false;
		return true;
	};
	const bool l_wyPartialReuseOk = wyPartialAreaContainsDraw();
	if (!l_wyPartialReuseOk)
	{
		static std::atomic<uint32> s_wyPartReuseBreak{ 0 };
		const uint32 l_prb = s_wyPartReuseBreak.fetch_add(1, std::memory_order_relaxed);
		if (l_prb < 16 || (l_prb % 2000u) == 0u)
			cemuLog_log(LogType::Force, "WYPARTDC reuse-break #{}: f={} area=({},{} {}x{}) vp=({:.1f},{:.1f} {:.1f}x{:.1f}) sc=({},{} {}x{})",
				l_prb, LatteGPUState.frameCounter, m_state.wyPassRenderArea.offset.x, m_state.wyPassRenderArea.offset.y,
				m_state.wyPassRenderArea.extent.width, m_state.wyPassRenderArea.extent.height,
				m_state.currentViewport.x, m_state.currentViewport.y, m_state.currentViewport.width, m_state.currentViewport.height,
				m_state.currentScissorRect.offset.x, m_state.currentScissorRect.offset.y,
				m_state.currentScissorRect.extent.width, m_state.currentScissorRect.extent.height);
	}
	if (!overridePassReuse && !l_wyPendingAttachOnFbo && l_wyPartialReuseOk && m_state.activeRenderpassFBO == fboVk)
	{
		if (WyPerf_B1ShadowEnabled())
		{
			const uint32 l_b1Buf = m_commandBufferIndex;
			const sint32 l_b1Slot = l_b1Buf < kWyB1MaxCmdBuffers ? m_gpuPassTsOpen[l_b1Buf] : -1;
			if (l_b1Slot >= 0)
			{
				const VkDescriptorSetInfo* l_b1DS[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
				for (const VkDescriptorSetInfo* l_ds : l_b1DS)
				{
					if (!l_ds)
						continue;
					for (LatteTextureView* l_view : l_ds->list_referencedViews)
						WyPerf_B1ShadowNoteSampleView(l_b1Buf, (uint32)l_b1Slot, l_view);
					for (const auto& l_tb : l_ds->wyTexBindings)
						if (l_tb.view)
							WyPerf_B1ShadowNoteSampleView(l_b1Buf, (uint32)l_b1Slot, l_tb.view);
				}
			}
		}
		if (m_state.descriptorSetsChanged || feedbackLoopHandlesSelfDependency)
			sync_inputTexturesChanged(feedbackLoopHandlesSelfDependency);
		if (UseAttachmentFeedbackLoop() && currentSelfDependencyInfo.GetAspectMask() != m_state.feedbackLoopImageAspect)
		{
			m_state.feedbackLoopImageAspect = currentSelfDependencyInfo.GetAspectMask();
			vkCmdSetAttachmentFeedbackLoopEnableEXT(m_state.currentCommandBuffer, currentSelfDependencyInfo.GetAspectMask());
		}
		if (wyRelaxDepthDep)
		{
			performanceMonitor.wyDepRelaxN++; // OE365b
			performanceMonitor.wySameSplitActualRelax++; // OE381w: actual early-return reuses due to deprelax
			if (l_wyD720)
				performanceMonitor.wyD720RelaxHit++;
			if (l_wyD720 && l_wyDepthAspectSampled && !s_wyPassDepthSampled)
				l_wyD720SampleRefresh();
			s_wyPassDepthSampled = true;
		}
		if (wyDrawWritesDepth)
		{
			if (l_wyD720 && !s_wyPassDepthTouched)
				performanceMonitor.wyD720WriteOnset++;
			l_wyD720MarkAttachmentWrite();
			s_wyPassDepthTouched = true;
		}
		if (wyG2BPassMergeEnabled())
			wyG2BPassNoteSampled();
		{
			const uint32 l_wyTmask = LatteGPUState.contextNew.CB_TARGET_MASK.get_MASK() & LatteGPUState.contextRegister[mmCB_SHADER_MASK];
			auto* l_wyPs = LatteSHRC_GetActivePixelShader();
			const uint8 l_wyPsOut = l_wyPs ? l_wyPs->pixelColorOutputMask : 0;
			const bool l_wyScEmpty = (m_state.currentScissorRect.extent.width == 0 || m_state.currentScissorRect.extent.height == 0);
			for (int i = 0; i < 8; ++i)
				if (fboVk->colorBuffer[i].texture && (((l_wyTmask >> (i * 4)) & 0xFu) != 0))
				{
					AndWellUSelfFeedback::R17WgNoteWrite(fboVk->colorBuffer[i].texture, (uint32)i, l_wyPsOut, l_wyScEmpty);
					AndWellUSelfFeedback::RecordColorAttachmentWrite(fboVk->colorBuffer[i].texture);
					AndWellUSelfFeedback::R17RecRecordWrite(fboVk->colorBuffer[i].texture, fboVk, (uint32)i, GetCurrentCommandBufferId(), m_state.activePipelineInfo);
					if (WyR17Probes::M3Mode() == 1 && fboVk->colorBuffer[i].texture->baseTexture)
					{
						const uint32_t a3 = fboVk->colorBuffer[i].texture->baseTexture->physAddress;
						if (WyR17Probes::TargetRtIndex(a3) >= 0)
						{
							const VkExtent2D ex = fboVk->GetExtend();
							const VkRect2D& sc = m_state.currentScissorRect;
							const VkViewport& vp = m_state.currentViewport;
							const int32_t vx0 = (int32_t)std::floor(vp.x);
							const int32_t vx1 = (int32_t)std::ceil(vp.x + std::fabs(vp.width));
							const int32_t vy0 = (int32_t)std::floor(vp.height < 0.0f ? (vp.y + vp.height) : vp.y);
							const int32_t vy1 = (int32_t)std::ceil(vp.height < 0.0f ? vp.y : (vp.y + vp.height));
							const int32_t x0 = std::max<int32_t>(0, std::max(sc.offset.x, vx0));
							const int32_t y0 = std::max<int32_t>(0, std::max(sc.offset.y, vy0));
							const int32_t x1 = std::min<int32_t>((int32_t)ex.width, std::min(sc.offset.x + (int32_t)sc.extent.width, vx1));
							const int32_t y1 = std::min<int32_t>((int32_t)ex.height, std::min(sc.offset.y + (int32_t)sc.extent.height, vy1));
							const bool scFull = (ex.width > 0 && ex.height > 0 && x1 > x0 && y1 > y0 &&
								(double)(x1 - x0) * (double)(y1 - y0) >= 0.99 * (double)ex.width * (double)ex.height);
							bool provFull = false; const char* rejR = "not_sc_full"; uint32_t rejD = 0;
							if (scFull && m_state.activePipelineInfo)
							{
								const auto& lcr = LatteGPUState.contextNew;
								const uint64_t vpH = ((uint64_t)(uint32_t)vx0 << 32) ^ ((uint64_t)(uint32_t)vx1 << 16) ^ (uint64_t)(uint32_t)vy0 ^ (uint64_t)(uint32_t)vy1;
								const uint64_t scH = ((uint64_t)(uint32_t)sc.offset.x << 32) ^ ((uint64_t)(uint32_t)sc.extent.width << 16) ^ (uint64_t)(uint32_t)sc.offset.y ^ (uint64_t)(uint32_t)sc.extent.height;
								WyR17Probes::M3Tracker::ProofKey pk{
									m_state.activePipelineInfo->vertexShader ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL,
									m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL,
									((uint64_t)ex.width << 32) | ex.height, vpH, scH,
									(uint32_t)lcr.CB_COLOR_CONTROL.get_BLEND_MASK(),
									(uint32_t)lcr.CB_TARGET_MASK.get_MASK(),
									(uint32_t)lcr.DB_DEPTH_CONTROL.get_Z_WRITE_ENABLE()
								};
								WyR17Probes::M3Tracker::ProofVal pv{};
								if (!WyR17Probes::M3Tracker::Inst().LookupProof(pk, pv))
								{
									sint32 cx0=0, cy0=0, cx1=0, cy1=0; uint32 pMask=0, pDet=0; const char* pR=nullptr;
									const bool ok = wyProveFirstDrawCoveredRect(fboVk, fboVk->GetRenderPassObj(), false, true, cx0, cy0, cx1, cy1, pMask, &pR, pDet);
									pv.ok = (ok && (pMask & (1u << (16u + (uint32)i))) != 0u && cx1 > cx0 && cy1 > cy0 &&
										(double)(cx1 - cx0) * (double)(cy1 - cy0) >= 0.99 * (double)ex.width * (double)ex.height);
									pv.reason = pv.ok ? "ok" : (pR ? pR : "partial_cov");
									pv.detail = pDet;
									WyR17Probes::M3Tracker::Inst().StoreProof(pk, pv);
								}
								provFull = pv.ok; rejR = pv.reason; rejD = pv.detail;
							}
							WyR17Probes::M3Tracker::Inst().OnDraw(a3, ex.width, ex.height, x0, y0, x1, y1, scFull, provFull, rejR, rejD);
						}
					}
				}
		}
		return;
	}
	CachedFBOVk* o59Prev = m_state.activeRenderpassFBO; // OE349o59 (nullptr if an external op already ended it)
	void* o59LastEnded = s_o59LastEnded;
	bool l_wyResumeKind = false; // OE366b: 本次 pass 开始是否是 same-FBO 重开/被外部打断后的恢复
	if (WyPerf_FboSwDiagEnabled())
		WyPerf_FboSwTopoSyncBegin();
	if (WyPerf_ClrBreakProfEnabled())
		WyPerf_ClrProfSetPassRequestFbo((uint32)((uintptr_t)fboVk & 0xFFFFFFFFu));
	if (WyPerf_FboSwDiagEnabled())
		s_wySwTargetFbo = (o59Prev != fboVk) ? fboVk : nullptr;
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowSetPassRequestFbo((uint64)(uintptr_t)fboVk);
	draw_endRenderPass((o59Prev == fboVk) ? WyFboBrkSetSame : WyFboBrkSetSwitch); // OE381v
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowSetPassRequestFbo(0);
	if (WyPerf_FboSwDiagEnabled())
		s_wySwTargetFbo = nullptr;
	if (WyPerf_ClrBreakProfEnabled())
		WyPerf_ClrProfSetPassRequestFbo(0);
	// OE383b: attachment use conflicts must flush deferred clears before this new pass starts
	if (WyPerf_ClrBreakProfEnabled())
	{
		const uint64 l_wyClrCmdId = GetCurrentCommandBufferId();
		for (int i = 0; i < 8; ++i)
			if (fboVk->colorBuffer[i].texture)
				WyPerf_ClrProfTouchView(fboVk->colorBuffer[i].texture, WYCLR_EV_ATTACH, l_wyClrCmdId);
		if (fboVk->depthBuffer.texture)
			WyPerf_ClrProfTouchView(fboVk->depthBuffer.texture, WYCLR_EV_ATTACH, l_wyClrCmdId);
	}
	{
		if (o59Prev == fboVk)
			{
				l_wyResumeKind = true;
				performanceMonitor.wyNbSameFbo++; performanceMonitor.wyFrSame++; // OE349o80 per-frame too
				// OE381w: same-event condition accounting for same-FBO splits (all predicates evaluated on this event)
				{
					auto& l_pm = performanceMonitor;
					l_pm.wySameSplitTot++;
					if (l_wyD720)
					{
						l_pm.wyD720Split++;
						if (wyOnlyDepthDep) l_pm.wyD720SameDepth++;
						if (wyOnlyDepthDep && wyDepthNotWritten && !s_wyPassDepthTouched) l_pm.wyD720WouldRelax++;
						if (wyDepthRelaxBarrierBlocked) l_pm.wyD720BarrierBlock++;
					}
					if (wyOnlyDepthDep) l_pm.wySameSplitDepthOnly++;
					if (wyDepthNotWritten) l_pm.wySameSplitReadOnly++;
					if (s_wyPassDepthTouched) l_pm.wySameSplitPassTouched++;
					if (!currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency()) l_pm.wySameSplitNoNonPixelDep++;
					if (wyOnlyDepthDep && wyDepthNotWritten && !s_wyPassDepthTouched) l_pm.wySameSplitRelaxWouldHit++;
					if (wyRelaxNeedsInPassBarrier) l_pm.wySameSplitBarrierAvoid++;
					if (selfDependencyNeedsPassSplit) l_pm.wySameSplitSelfDep++;
					if (wyForceSplitForWrite) l_pm.wySameSplitForceWrite++;
					if (currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency()) l_pm.wySameSplitNonPixelDep++;
					if (currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency() && wyOnlyDepthDep) l_pm.wySameSplitVertexDep++;
					if (currentSelfDependencyInfo.HasSelfDependency() && !wyOnlyDepthDep) l_pm.wySameSplitColorOrMixed++;
				}
				// OE365: 细分 same-FBO 重开原因（color / depth / VS-GS / 其它）
				const VkImageAspectFlags l_depMask = currentSelfDependencyInfo.GetAspectMask();
				if (!currentSelfDependencyInfo.HasSelfDependency())
					performanceMonitor.wySplitOth++;
				else if (currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency())
					performanceMonitor.wySplitVtx++;
				else if ((l_depMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0)
					performanceMonitor.wySplitCol++;
				else
					performanceMonitor.wySplitDep++;
				{
					auto& l_dc2 = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
					if (l_dc2.get_Z_WRITE_ENABLE()) performanceMonitor.wySplitDepFlags[2]++;
					else if (l_dc2.get_STENCIL_ENABLE() || l_dc2.get_BACK_STENCIL_ENABLE()) performanceMonitor.wySplitDepFlags[3]++;
					else if (l_dc2.get_Z_ENABLE()) performanceMonitor.wySplitDepFlags[1]++;
					else performanceMonitor.wySplitDepFlags[0]++;
					if (s_wyPassDepthTouched) performanceMonitor.wySplitDepTouched++;
				}
			}
		else if ((void*)fboVk == o59LastEnded)
			{ l_wyResumeKind = true; performanceMonitor.wyNbForced++; performanceMonitor.wyFrForced++; }
		else
			performanceMonitor.wyNbSwitch++;
		bool known = false;
		for (uint32 i = 0; i < performanceMonitor.wyFboN; ++i)
			if (performanceMonitor.wyFboSeen[i] == (void*)fboVk) { known = true; break; }
		if (!known && performanceMonitor.wyFboN < 48)
			performanceMonitor.wyFboSeen[performanceMonitor.wyFboN++] = (void*)fboVk;
	}
	WyPerf_CopyShadowBSetupBarriersBegin();
	if (m_state.descriptorSetsChanged)
		sync_inputTexturesChanged();

	const bool l_wyWantDepthRO = wyDepthROAllowed && wyDepthNotWritten && wyOnlyDepthDepAnyStage &&
		!wyHasPendingAttachClear(fboVk->depthBuffer.texture->baseTexture);
	sync_RenderPassLoadTextures(fboVk, l_wyWantDepthRO);
	WyPerf_CopyShadowBSetupBarriersEnd();
	if (WyPerf_FboSwDiagEnabled())
		WyPerf_FboSwTopoSyncEnd();

	// OE361: 新 pass 开始前写 GPU begin 时间戳，并记下该 pass 的 RT 尺寸分桶
	if (m_gpuPassTsPool && m_gpuPassTsActive && m_gpuPassTsActive[m_commandBufferIndex])
	{
		const uint32 l_buf = m_commandBufferIndex;
		const uint32 l_n = m_gpuPassTsNum[l_buf];
		const VkExtent2D l_ext = fboVk->GetExtend();
		const uint32 l_extKey = ((uint32)l_ext.width << 16) | ((uint32)l_ext.height & 0xFFFFu);
		const uint32 l_cf = (uint32)vkObjRenderPass->GetColorFormat(0);
		const uint32 l_df = (uint32)vkObjRenderPass->GetDepthFormat();
		if (l_n < kWyGpuPassTsMax)
		{
			m_gpuPassTsKey[l_buf * kWyGpuPassTsMax + l_n] = l_extKey;
			// OE366b: 记录 FBO 指针低位 + color/depth 格式，用于 [Q] 行按 FBO 归因 GPU 时间
			m_gpuPassTsAux[l_buf * kWyGpuPassTsMax + l_n] = ((uint64)((uintptr_t)fboVk & 0xFFFFFFFFu)) |
				((uint64)l_cf << 32) |
				((uint64)l_df << 40);
			if (m_gpuPassTsMeta) // OE386: clear metadata slot before pass writes it at end
			{
				m_gpuPassTsMeta[l_buf * kWyGpuPassTsMax + l_n] = WyGpuPassMeta{};
				if (WyPerf_B1ShadowEnabled())
					WyPerf_B1ShadowClearRecord(l_buf, l_n);
			}
			vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_gpuPassTsPool, (l_buf * kWyGpuPassTsMax + l_n) * 2);
			m_gpuPassTsNum[l_buf] = l_n + 1;
			m_gpuPassTsOpen[l_buf] = (sint32)l_n;
		}
		else
		{
			if (m_gpuPassTsMeta)
			{
				performanceMonitor.wyPdAllOvf++;
				if (WyPassDetailIsTarget(l_extKey, l_cf, l_df))
					performanceMonitor.wyPdTargetOvf++;
			}
			if (WyPerf_B1ShadowEnabled())
			WyPerf_B1ShadowOnOverflow();
				m_gpuPassTsOpen[l_buf] = -1;
			}
		}
		// V3: record every shader-sampled view (VS/GS/PS descriptors) for pending-STORE consumption tracking.
		if (WyPerf_B1ShadowEnabled())
		{
			const uint32 l_b1Buf = m_commandBufferIndex;
			const sint32 l_b1Slot = l_b1Buf < kWyB1MaxCmdBuffers ? m_gpuPassTsOpen[l_b1Buf] : -1;
			if (l_b1Slot >= 0)
			{
				const VkDescriptorSetInfo* l_b1DS[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
				for (const VkDescriptorSetInfo* l_ds : l_b1DS)
				{
					if (!l_ds)
						continue;
					for (LatteTextureView* l_view : l_ds->list_referencedViews)
						WyPerf_B1ShadowNoteSampleView(l_b1Buf, (uint32)l_b1Slot, l_view);
					for (const auto& l_tb : l_ds->wyTexBindings)
						if (l_tb.view)
							WyPerf_B1ShadowNoteSampleView(l_b1Buf, (uint32)l_b1Slot, l_tb.view);
				}
			}
		}

		if (WyPerf_ClrBreakProfEnabled())
		{
			const VkExtent2D l_wyClrExt = fboVk->GetExtend();
		const bool l_wyClrTarget = (l_wyClrExt.width == 1280 && l_wyClrExt.height == 720 &&
			fboVk->depthBuffer.texture == nullptr && fboVk->colorBuffer[0].texture != nullptr);
		WyPerf_ClrProfPassBegin((uint32)((uintptr_t)fboVk & 0xFFFFFFFFu), (uint64)(uintptr_t)fboVk, l_wyClrTarget, GetCurrentCommandBufferId());
	}
	// OE383i: count every real render-pass begin reached in this process (dynamic or legacy)
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnActualPassBegin((uint64)(uintptr_t)fboVk, GetCurrentCommandBufferId());
	// OE400: honour pending clears as loadOp=CLEAR on this exact pass instead of a separate
	// transfer clear + attachment LOAD. Only whole 2D single-slice/mip textures are ever
	// deferred, so a matching view covers the complete attachment.
	auto l_isWholeView = [](LatteTextureView* v) -> bool {
		return v && v->numSlice == 1 && v->firstMip == 0 && v->numMip == 1;
	};
	for (int i = 0; i < 8; ++i)
	{
		LatteTextureView* v = fboVk->colorBuffer[i].texture;
		if (v && wyHasPendingAttachClear(v->baseTexture) && !l_isWholeView(v))
			wyFlushAttachClears(6, v->baseTexture);
	}
	{
		LatteTextureView* dv = fboVk->depthBuffer.texture;
		if (dv && wyHasPendingAttachClear(dv->baseTexture) && !l_isWholeView(dv))
			wyFlushAttachClears(6, dv->baseTexture);
	}
	auto l_g2bPassBegin = [&](VkRenderPass l_rp, VkFramebuffer l_fb, const char* l_mode, uint32_t l_mask, bool l_dyn,
			const VkRenderingAttachmentInfoKHR* l_colInfo, uint32_t l_colorCap, const VkRenderingAttachmentInfoKHR* l_depInfo)
		{
			if (!G2B::Enabled())
				return;
			const VkExtent2D l_ext = fboVk->GetExtend();
			G2B::Att l_ca[8]{};
			uint32_t l_nc = 0;
			for (uint32_t i = 0; i < 8; ++i)
			{
				LatteTextureView* tv = fboVk->colorBuffer[i].texture;
				if (!tv)
					continue;
				auto* iv = fboVk->GetWyColorBufferImageView(i);
				l_ca[i].view = iv ? (uint64_t)(uintptr_t)iv->m_textureImageView : 0;
				l_ca[i].img = (uint64_t)(uintptr_t)static_cast<LatteTextureVk*>(tv->baseTexture)->GetImageObj()->m_image;
				l_ca[i].fmt = (uint32_t)vkObjRenderPass->GetColorFormat(i);
				VkImageLayout l_def = static_cast<LatteTextureVk*>(tv->baseTexture)->GetDefaultLayout();
				if (l_dyn && l_colInfo && i < l_colorCap)
				{
					l_ca[i].loadOp = (uint32_t)l_colInfo[i].loadOp;
					l_ca[i].storeOp = (uint32_t)l_colInfo[i].storeOp;
					l_ca[i].layout = (uint32_t)l_colInfo[i].imageLayout;
					l_ca[i].finalLayout = (uint32_t)l_colInfo[i].imageLayout;
				}
				else
				{
					l_ca[i].loadOp = (l_mask & (1u << i)) ? 1u : 0u;
					l_ca[i].storeOp = 0u;
					l_ca[i].layout = (uint32_t)l_def;
					l_ca[i].finalLayout = (uint32_t)l_def;
				}
				l_nc = i + 1;
			}
			G2B::Att l_da{};
			bool l_hasDepth = false;
			if (fboVk->depthBuffer.texture)
			{
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				bool l_hasStc = false;
				auto* div = fboVk->GetWyDepthStencilBufferImageView(l_hasStc);
				l_da.view = div ? (uint64_t)(uintptr_t)div->m_textureImageView : 0;
				l_da.img = (uint64_t)(uintptr_t)static_cast<LatteTextureVk*>(dv->baseTexture)->GetImageObj()->m_image;
				l_da.fmt = (uint32_t)vkObjRenderPass->GetDepthFormat();
				VkImageLayout l_def = static_cast<LatteTextureVk*>(dv->baseTexture)->GetDefaultLayout();
				if (l_dyn && l_depInfo)
				{
					l_da.loadOp = (uint32_t)l_depInfo->loadOp;
					l_da.storeOp = (uint32_t)l_depInfo->storeOp;
					l_da.layout = (uint32_t)l_depInfo->imageLayout;
					l_da.finalLayout = (uint32_t)l_depInfo->imageLayout;
				}
				else
				{
					l_da.loadOp = (l_mask & (1u << 8)) ? 1u : 0u;
					l_da.storeOp = 0u;
					l_da.layout = (uint32_t)l_def;
					l_da.finalLayout = (uint32_t)l_def;
				}
				l_hasDepth = true;
			}
			G2B::RpBegin(LatteGPUState.frameCounter, GetCurrentCommandBufferId(), (uint32_t)m_commandBufferIndex,
				(uint64_t)(uintptr_t)l_rp, (uint64_t)(uintptr_t)l_fb, l_ext.width, l_ext.height, l_mode, l_mask,
				l_nc, l_ca, l_hasDepth ? &l_da : nullptr);
		};
		if (m_featureControl.deviceExtensions.dynamic_rendering)
		{
			VkRenderingInfoKHR l_ri = *fboVk->GetRenderingInfo();
			const VkExtent2D l_wyExt = fboVk->GetExtend();
			const bool l_wyAreaExact = l_ri.renderArea.offset.x == 0 && l_ri.renderArea.offset.y == 0 &&
				l_ri.renderArea.extent.width == l_wyExt.width && l_ri.renderArea.extent.height == l_wyExt.height;
			VkRenderingAttachmentInfoKHR l_col[8];
			uint64_t l_g2bTokC[8]{}, l_g2bBytesC[8]{};
			VkClearColorValue l_g2bValC[8]{};
			bool l_g2bHitC[8]{}, l_g2bOldC[8]{};
			if (l_ri.colorAttachmentCount > 0)
			{
				for (uint32 i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
				{
					l_col[i] = l_ri.pColorAttachments[i];
					LatteTextureView* v = fboVk->colorBuffer[i].texture;
					if (l_isWholeView(v))
					{
						VkClearColorValue cv{};
						if (wyConsumePendingColorClear(v->baseTexture, (uint32)v->firstSlice, cv))
						{
							l_col[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
							l_col[i].clearValue.color = cv;
							l_g2bOldC[i] = true;
						}
					}
				}
				l_ri.pColorAttachments = l_col;
			}
			VkRenderingAttachmentInfoKHR l_dep{}, l_stc{};
			bool l_g2bHitD = false, l_g2bOldD = false, l_hasStc = false;
			bool l_g2bClearDepD = false, l_g2bClearStcD = false;
			uint64_t l_g2bTokD = 0, l_g2bBytesD = 0;
			VkClearDepthStencilValue l_g2bValD{};
			if (l_ri.pDepthAttachment)
			{
				l_dep = *l_ri.pDepthAttachment;
				l_hasStc = l_ri.pStencilAttachment != nullptr;
				if (l_hasStc)
					l_stc = *l_ri.pStencilAttachment;
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				if (l_isWholeView(dv))
				{
					VkClearDepthStencilValue cv{};
					bool cd = false, cs = false;
					if (wyConsumePendingDepthClear(dv->baseTexture, (uint32)dv->firstSlice, cv, cd, cs))
					{
						if (cd)
						{
							l_dep.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
							l_dep.clearValue.depthStencil = cv;
						}
						if (cs && l_hasStc)
						{
							l_stc.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
							l_stc.clearValue.depthStencil = cv;
						}
						l_g2bOldD = true;
					}
				}
				l_ri.pDepthAttachment = &l_dep;
				if (l_hasStc)
					l_ri.pStencilAttachment = &l_stc;
			}
			// G-2C.3: peek queued clears as loadOp=CLEAR, then commit only after every attachment
			// has been checked and no unmatched attachment overlaps the pending queue.
			if (l_wyAreaExact)
			{
				for (uint32 i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
				{
					LatteTextureView* v = fboVk->colorBuffer[i].texture;
					if (!v || l_g2bOldC[i] || l_col[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)
						continue;
					VkClearColorValue cv{};
					uint64_t tok = 0, by = 0;
					if (wyG2BPeekColorClear(v->baseTexture, v, (uint32)v->firstSlice, (uint32)v->firstMip, l_wyExt.width, l_wyExt.height, cv, tok, by))
					{
						l_g2bHitC[i] = true;
						l_g2bTokC[i] = tok;
						l_g2bBytesC[i] = by;
						l_g2bValC[i] = cv;
					}
				}
				if (l_ri.pDepthAttachment)
				{
					LatteTextureView* dv = fboVk->depthBuffer.texture;
					const bool l_aspectOk = dv && ((dv->baseTexture->hasStencil != 0) == l_hasStc);
					if (dv && !l_g2bOldD && l_dep.loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR && l_aspectOk)
					{
						VkClearDepthStencilValue cv{};
						bool cd = false, cs = false;
						uint64_t tok = 0, by = 0;
						if (wyG2BPeekDepthClear(dv->baseTexture, dv, (uint32)dv->firstSlice, (uint32)dv->firstMip, l_wyExt.width, l_wyExt.height, cv, cd, cs, tok, by))
						{
							l_g2bHitD = true;
							l_g2bTokD = tok;
							l_g2bBytesD = by;
							l_g2bValD = cv;
							l_g2bClearDepD = cd;
							l_g2bClearStcD = cs;
						}
					}
				}
			}
			// Any attachment with a queued clear that could not be consumed must force
			// materialization before this pass starts (never leave a stale clear pending).
			bool l_g2bFlushed = false;
			for (uint32 i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
			{
				LatteTextureView* v = fboVk->colorBuffer[i].texture;
				if (v && !l_g2bOldC[i] && !l_g2bHitC[i] && l_col[i].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)
					if (wyG2BAnyPendingOverlapsTexture(v->baseTexture, "pass-attach"))
						l_g2bFlushed = true;
			}
			if (l_ri.pDepthAttachment)
			{
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				if (dv && !l_g2bOldD && !l_g2bHitD && l_dep.loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)
					if (wyG2BAnyPendingOverlapsTexture(dv->baseTexture, "pass-attach"))
						l_g2bFlushed = true;
			}
			if (l_g2bFlushed)
			{
				for (uint32 i = 0; i < 8; ++i)
				{
					l_g2bHitC[i] = false; l_g2bTokC[i] = 0; l_g2bBytesC[i] = 0;
				}
				l_g2bHitD = false; l_g2bTokD = 0; l_g2bBytesD = 0;
			}
			for (uint32 i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
			{
				if (!l_g2bHitC[i])
					continue;
				l_col[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
				l_col[i].clearValue.color = l_g2bValC[i];
			}
			if (l_g2bHitD)
			{
				if (l_g2bClearDepD)
				{
					l_dep.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
					l_dep.clearValue.depthStencil = l_g2bValD;
				}
				if (l_hasStc && l_g2bClearStcD)
				{
					l_stc.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
					l_stc.clearValue.depthStencil = l_g2bValD;
				}
			}
			for (uint32 i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
				if (l_g2bHitC[i])
					wyG2BCommitConsumed(l_g2bTokC[i], l_g2bBytesC[i]);
			if (l_g2bHitD)
				wyG2BCommitConsumed(l_g2bTokD, l_g2bBytesD);
			if (WyDeadStoreCensus::Enabled())
			{
				for (uint32 i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
				{
					LatteTextureView* v = fboVk->colorBuffer[i].texture;
					if (!v || !v->baseTexture)
						continue;
					const uint32_t l_lo = (uint32_t)l_col[i].loadOp;
					const bool l_killOk = l_wyAreaExact && l_isWholeView(v) && (l_lo == (uint32_t)VK_ATTACHMENT_LOAD_OP_CLEAR || l_lo == (uint32_t)VK_ATTACHMENT_LOAD_OP_DONT_CARE);
					WyDeadStoreCensus::OnAttachBegin(v->baseTexture, (uint32)v->firstMip, (uint32)v->firstSlice, l_lo, l_killOk, LatteGPUState.frameCounter);
				}
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				if (dv && dv->baseTexture)
				{
					const uint32_t l_dlo = (uint32_t)l_dep.loadOp;
					const uint32_t l_slo = l_hasStc ? (uint32_t)l_stc.loadOp : l_dlo;
					const bool l_cleared = (l_dlo == (uint32_t)VK_ATTACHMENT_LOAD_OP_CLEAR || l_dlo == (uint32_t)VK_ATTACHMENT_LOAD_OP_DONT_CARE) &&
						(!l_hasStc || l_slo == (uint32_t)VK_ATTACHMENT_LOAD_OP_CLEAR || l_slo == (uint32_t)VK_ATTACHMENT_LOAD_OP_DONT_CARE);
					const bool l_killOk = l_wyAreaExact && l_isWholeView(dv) && l_cleared;
					WyDeadStoreCensus::OnAttachBegin(dv->baseTexture, (uint32)dv->firstMip, (uint32)dv->firstSlice, l_dlo, l_killOk, LatteGPUState.frameCounter);
				}
			}
			vkCmdBeginRenderingKHR(m_state.currentCommandBuffer, &l_ri);
			{
				// G-2C.3 op-model estimated attachment bytes (actual loadOp/storeOp x bpp x area).
				const uint64 l_area = (uint64)l_ri.renderArea.extent.width * (uint64)l_ri.renderArea.extent.height;
				for (uint32 i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
				{
					if (l_ri.pColorAttachments[i].imageView == VK_NULL_HANDLE)
						continue;
					const uint64 l_bytes = l_area * WyVkFormatBpp(vkObjRenderPass->GetColorFormat(i));
					if (l_ri.pColorAttachments[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
						performanceMonitor.wyAttLoadEstBytes += l_bytes;
					if (l_ri.pColorAttachments[i].storeOp == VK_ATTACHMENT_STORE_OP_STORE)
						performanceMonitor.wyAttStoreEstBytes += l_bytes;
				}
				if (l_ri.pDepthAttachment && l_ri.pDepthAttachment->imageView != VK_NULL_HANDLE)
				{
					const uint64 l_bytes = l_area * WyVkFormatBpp(vkObjRenderPass->GetDepthFormat());
					if (l_ri.pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
						performanceMonitor.wyAttLoadEstBytes += l_bytes;
					if (l_ri.pDepthAttachment->storeOp == VK_ATTACHMENT_STORE_OP_STORE)
						performanceMonitor.wyAttStoreEstBytes += l_bytes;
				}
				uint32_t l_g2bMask = 0;
				for (uint32_t i = 0; i < l_ri.colorAttachmentCount && i < 8; ++i)
					if (l_ri.pColorAttachments[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) l_g2bMask |= (1u << i);
				if (l_ri.pDepthAttachment && l_ri.pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) l_g2bMask |= (1u << 8);
				if (l_ri.pStencilAttachment && l_ri.pStencilAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) l_g2bMask |= (1u << 9);
				VkFramebuffer l_g2bFb = fboVk->GetFramebufferObj() ? fboVk->GetFramebufferObj()->m_frameBuffer : VK_NULL_HANDLE;
				l_g2bPassBegin(VK_NULL_HANDLE, l_g2bFb, "dynamic", l_g2bMask, true, l_ri.pColorAttachments, l_ri.colorAttachmentCount, l_ri.pDepthAttachment);
			}
		}
		else
		{
			// Legacy VkRenderPass path (Adreno 630 has no VK_KHR_dynamic_rendering): lazily pick a
			// render-pass variant whose loadOp is CLEAR for exactly the attachments with a pending
			// GX2 clear, and supply the matching clear values at vkCmdBeginRenderPass.
			VkRenderPass renderPass = vkObjRenderPass->m_renderPass;
			VkFramebuffer framebuffer = vkObjFramebuffer->m_frameBuffer;
			VkExtent2D extend = fboVk->GetExtend();
			std::array<VkClearValue, 10> l_wyClearValues{};
			uint32_t l_wyClearMask = 0;
			uint32_t l_wyAttIdx = 0;
			uint32_t l_attIdxOfSlot[8]{};
			uint32_t l_depthAttIdx = 0;
			bool l_oldHit[9]{};
			for (uint32 i = 0; i < 8; ++i)
			{
				LatteTextureView* v = fboVk->colorBuffer[i].texture;
				if (!v)
					continue;
				l_attIdxOfSlot[i] = l_wyAttIdx;
				if (l_isWholeView(v))
				{
					VkClearColorValue cv{};
					if (wyConsumePendingColorClear(v->baseTexture, (uint32)v->firstSlice, cv))
					{
						l_wyClearMask |= (1u << i);
						l_wyClearValues[l_wyAttIdx].color = cv;
						l_oldHit[i] = true;
					}
				}
				++l_wyAttIdx;
			}
			const bool l_hasDepth = fboVk->depthBuffer.texture != nullptr;
			if (l_hasDepth)
			{
				l_depthAttIdx = l_wyAttIdx;
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				if (l_isWholeView(dv))
				{
					VkClearDepthStencilValue cv{};
					bool cd = false, cs = false;
					if (wyConsumePendingDepthClear(dv->baseTexture, (uint32)dv->firstSlice, cv, cd, cs))
					{
						if (cd)
							l_wyClearMask |= (1u << 8);
						if (cs && dv->baseTexture->hasStencil)
							l_wyClearMask |= (1u << 9);
						l_wyClearValues[l_wyAttIdx].depthStencil = cv;
						l_oldHit[8] = true;
					}
				}
				++l_wyAttIdx;
			}
			// G-2C.3: peek queued clears for this pass's attachments (no commit yet).
			uint64_t l_g2bTok[9]{}, l_g2bBytes[9]{};
			VkClearValue l_g2bVal[9]{};
			bool l_g2bHit[9]{}, l_g2bClearDep[9]{}, l_g2bClearStc[9]{};
			for (uint32 i = 0; i < 8; ++i)
			{
				LatteTextureView* v = fboVk->colorBuffer[i].texture;
				if (!v || l_oldHit[i])
					continue;
				VkClearColorValue cv{};
				uint64_t tok = 0, by = 0;
				if (wyG2BPeekColorClear(v->baseTexture, v, (uint32)v->firstSlice, (uint32)v->firstMip, extend.width, extend.height, cv, tok, by))
				{
					l_g2bHit[i] = true;
					l_g2bTok[i] = tok;
					l_g2bBytes[i] = by;
					l_g2bVal[i].color = cv;
				}
			}
			if (l_hasDepth && !l_oldHit[8])
			{
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				VkClearDepthStencilValue cv{};
				bool cd = false, cs = false;
				uint64_t tok = 0, by = 0;
				if (wyG2BPeekDepthClear(dv->baseTexture, dv, (uint32)dv->firstSlice, (uint32)dv->firstMip, extend.width, extend.height, cv, cd, cs, tok, by))
				{
					l_g2bHit[8] = true;
					l_g2bTok[8] = tok;
					l_g2bBytes[8] = by;
					l_g2bVal[8].depthStencil = cv;
					l_g2bClearDep[8] = cd;
					l_g2bClearStc[8] = cs;
				}
			}
			bool l_g2bFlushed = false;
			for (uint32 i = 0; i < 8; ++i)
			{
				LatteTextureView* v = fboVk->colorBuffer[i].texture;
				if (v && !l_oldHit[i] && !l_g2bHit[i])
					if (wyG2BAnyPendingOverlapsTexture(v->baseTexture, "pass-attach"))
						l_g2bFlushed = true;
			}
			if (l_hasDepth)
			{
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				if (dv && !l_oldHit[8] && !l_g2bHit[8])
					if (wyG2BAnyPendingOverlapsTexture(dv->baseTexture, "pass-attach"))
						l_g2bFlushed = true;
			}
			if (l_g2bFlushed)
			{
				for (uint32 i = 0; i < 9; ++i)
				{
					l_g2bHit[i] = false; l_g2bTok[i] = 0; l_g2bBytes[i] = 0;
				}
			}
			for (uint32 i = 0; i < 8; ++i)
			{
				if (!l_g2bHit[i])
					continue;
				l_wyClearMask |= (1u << i);
				l_wyClearValues[l_attIdxOfSlot[i]].color = l_g2bVal[i].color;
			}
			if (l_g2bHit[8])
			{
				if (l_g2bClearDep[8])
					l_wyClearMask |= (1u << 8);
				if (l_g2bClearStc[8])
					l_wyClearMask |= (1u << 9);
				l_wyClearValues[l_depthAttIdx].depthStencil = l_g2bVal[8].depthStencil;
			}
			const bool l_wyUseDepthROVariant = l_wyWantDepthRO && l_hasDepth && ((l_wyClearMask & ((1u << 8) | (1u << 9))) == 0);
			if (l_wyUseDepthROVariant)
				l_wyClearMask |= CachedFBOVk::kWyRpMaskDepthReadOnly;
			else if (l_wyWantDepthRO && l_hasDepth && fboVk->depthBuffer.texture)
				static_cast<LatteTextureVk*>(fboVk->depthBuffer.texture->baseTexture)->m_vkFlushIndex_write = m_state.currentFlushIndex;
			// Generic proven fullscreen color overwrite -> LOAD_OP_DONT_CARE (bits 16..23) on color-only passes
			// whose color attachments would otherwise open with LOAD_OP_LOAD.
			bool l_wyWantPartDc = false;
			VkRect2D l_wyPartArea{};
			if (m_state.wyFirstDrawUsesPp && !l_hasDepth && fboVk->colorBuffer[0].texture)
			{
				l_wyClearMask &= ~1u; // ping-pong full overwrite supersedes any cleared state
				l_wyClearMask |= (1u << 16u);
			}
			else if (wyFsOvwEnabled() && m_wyFirstDrawInfo.valid && (!l_hasDepth || wyLsOptEnabled()) && !l_wyUseDepthROVariant && !m_state.activeGeometryDS)
			{
				bool l_anyLoadColor = false;
				for (uint32 i = 0; i < 8; ++i)
				{
					if (fboVk->colorBuffer[i].texture && (l_wyClearMask & (1u << i)) == 0u)
					{
						l_anyLoadColor = true;
						break;
					}
				}
				const bool l_anyLoadDepth = wyLsOptEnabled() && l_hasDepth && (l_wyClearMask & (1u << 8)) == 0u;
				if (l_anyLoadColor || l_anyLoadDepth)
				{
					const bool l_unhandledSelfDep = selfDependencyNeedsPassSplit && !m_wyFirstDrawInfo.hasPixelShadowOverride;
					uint32 l_dcMask = 0;
					const char* l_dcReason = nullptr;
					uint32 l_dcDetail = 0;
					const bool l_dcOk = wyCanDontCareFullscreenColorPass(fboVk, vkObjRenderPass, l_unhandledSelfDep, l_dcMask, &l_dcReason, l_dcDetail);
					static std::atomic<uint32> s_dcAcc{ 0 }, s_dcRej{ 0 }, s_dcLogAcc{ 0 };
					static std::mutex s_dcRejMtx;
					static std::unordered_set<uint64> s_dcSeenRej;
					if (l_dcOk)
					{
						for (uint32 i = 0; i < 8; ++i)
						{
							if ((l_dcMask & (1u << (16u + i))) != 0u && (l_wyClearMask & (1u << i)) == 0u)
								l_wyClearMask |= (1u << (16u + i));
						}
						if (wyLsOptEnabled() && (l_dcMask & CachedFBOVk::kWyRpMaskDepthDontCare) != 0u && (l_wyClearMask & (1u << 8)) == 0u)
							l_wyClearMask |= CachedFBOVk::kWyRpMaskDepthDontCare;
						const uint32 n = s_dcAcc.fetch_add(1, std::memory_order_relaxed);
						if (s_dcLogAcc.load(std::memory_order_relaxed) < 24 || (n % 2000u) == 0u)
						{
							s_dcLogAcc.fetch_add(1, std::memory_order_relaxed);
							cemuLog_log(LogType::Force, "WYFSOVW accept #{}: f={} {}x{} cf={} mask={:x} vs={:016x} ps={:016x} v={}",
								n, LatteGPUState.frameCounter, extend.width, extend.height,
								(uint32)vkObjRenderPass->GetColorFormat(0), l_dcMask,
								m_state.activePipelineInfo && m_state.activePipelineInfo->vertexShader ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL,
								m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL,
								l_dcDetail);
						}
					}
					else
					{
						if (wyPartDcEnabled() && l_dcReason &&
							(strcmp(l_dcReason, "vp_partial") == 0 || strcmp(l_dcReason, "scissor_partial") == 0) &&
							!l_hasDepth && fboVk->colorBuffer[0].texture && (l_wyClearMask & 1u) == 0u)
						{
							bool hasOtherCb = false;
							for (uint32 i = 1; i < 8; ++i)
								if (fboVk->colorBuffer[i].texture) { hasOtherCb = true; break; }
							if (!hasOtherCb)
							{
								sint32 cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
								uint32 pMask = 0, pDet = 0;
								const char* pReason = nullptr;
								if (wyProveFirstDrawCoveredRect(fboVk, vkObjRenderPass, l_unhandledSelfDep, true, cx0, cy0, cx1, cy1, pMask, &pReason, pDet) &&
									(pMask & (1u << 16u)) != 0u &&
									cx0 >= 0 && cy0 >= 0 && cx1 <= (sint32)extend.width && cy1 <= (sint32)extend.height &&
									cx1 > cx0 && cy1 > cy0 &&
									(cx0 > 0 || cy0 > 0 || cx1 < (sint32)extend.width || cy1 < (sint32)extend.height))
								{
									l_wyClearMask |= (1u << 16u) | CachedFBOVk::kWyRpMaskKeepInitLayout;
									l_wyWantPartDc = true;
									l_wyPartArea.offset = { cx0, cy0 };
									l_wyPartArea.extent = { (uint32)(cx1 - cx0), (uint32)(cy1 - cy0) };
									static std::atomic<uint32> s_pdcAcc{ 0 };
									const uint32 pn = s_pdcAcc.fetch_add(1, std::memory_order_relaxed);
									if (pn < 16 || (pn % 2000u) == 0u)
										cemuLog_log(LogType::Force, "WYPARTDC accept #{}: f={} {}x{} area=({},{} {}x{}) ps={:016x}",
											pn, LatteGPUState.frameCounter, extend.width, extend.height,
											cx0, cy0, cx1 - cx0, cy1 - cy0,
											m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL);
								}
							}
						}
						s_dcRej.fetch_add(1, std::memory_order_relaxed);
						AndWellUSelfFeedback::R17ProbeNoteEvalRej(l_dcReason, l_dcDetail);
						if (m_state.activePipelineInfo && m_wyFirstDrawInfo.count <= 6 &&
							l_dcReason && strcmp(l_dcReason, "blend") != 0 && strcmp(l_dcReason, "cwm") != 0)
						{
							const uint64 key = ((m_state.activePipelineInfo->vertexShader ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL) ^
								((m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL) << 1));
							std::lock_guard<std::mutex> lk(s_dcRejMtx);
							if (s_dcSeenRej.size() < 24 && s_dcSeenRej.insert(key).second)
							{
								cemuLog_log(LogType::Force, "WYFSOVW reject #{}: f={} {}x{} cf={} reason={} detail={} vs={:016x} ps={:016x} cnt={}",
									(uint32)s_dcSeenRej.size(), LatteGPUState.frameCounter, extend.width, extend.height,
									(uint32)vkObjRenderPass->GetColorFormat(0), l_dcReason, l_dcDetail,
									m_state.activePipelineInfo->vertexShader ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL,
									m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL,
									m_wyFirstDrawInfo.count);
							}
						}
					}
					static std::atomic<uint32> s_dcLastSumFrame{ 0 };
					const uint32 fc = LatteGPUState.frameCounter;
					if (fc > 0 && (fc % 1000u) == 0u && s_dcLastSumFrame.exchange(fc) != fc)
					{
						cemuLog_log(LogType::Force, "WYFSOVW sum: f={} accept={} reject={}", fc, s_dcAcc.load(), s_dcRej.load());
					}
				}
			}
			for (uint32 i = 1; i < 8; ++i)
			{
				if (fboVk->colorBuffer[i].texture && fboVk->colorBuffer[i].texture->baseTexture)
				{
					auto* ct = static_cast<LatteTextureVk*>(fboVk->colorBuffer[i].texture->baseTexture);
					if (ct->WyIsPpAltActive())
						wyPpMaterialize(ct);
				}
			}
			if (fboVk->colorBuffer[0].texture && fboVk->colorBuffer[0].texture->baseTexture)
			{
				auto* c0t = static_cast<LatteTextureVk*>(fboVk->colorBuffer[0].texture->baseTexture);
				if (c0t->WyIsPpAltActive())
				{
					bool hasOtherColor = false;
					for (uint32 i = 1; i < 8; ++i)
						if (fboVk->colorBuffer[i].texture) { hasOtherColor = true; break; }
					if (l_hasDepth || hasOtherColor || !c0t->WyGetPpViewObj())
					{
						wyPpMaterialize(c0t);
					}
					else if ((l_wyClearMask & 1u) != 0u)
					{
						wyPpDiscard(c0t);
					}
					else
					{
						l_wyClearMask |= CachedFBOVk::kWyRpMaskPpAlt;
						c0t->WyGetPpTexObj()->flagForCurrentCommandBuffer();
						c0t->WyGetPpViewObj()->flagForCurrentCommandBuffer();
						c0t->WySetPpAltLayout(c0t->GetDefaultLayout());
					}
				}
			}
			bool l_variantValid = true;
			if (l_wyClearMask)
			{
				auto* l_variant = fboVk->GetWyRenderPassVariant(l_wyClearMask);
				if (!l_variant || !l_variant->renderPass || !l_variant->framebuffer)
				{
					// Never lose a queued clear: materialize the G-2B FIFO and fall back to the base pass.
					bool l_anyG2b = false;
					for (uint32 i = 0; i < 9; ++i)
						if (l_g2bHit[i])
							l_anyG2b = true;
					if (l_anyG2b)
						wyFlushG2BPendingClears(WyFboBrkClear);
					for (uint32 i = 0; i < 9; ++i)
					{
						l_g2bHit[i] = false; l_g2bTok[i] = 0; l_g2bBytes[i] = 0;
					}
					l_wyClearMask = 0;
					l_variantValid = false;
				}
				else
				{
					renderPass = l_variant->renderPass->m_renderPass;
					framebuffer = l_variant->framebuffer->m_frameBuffer;
					l_variant->renderPass->flagForCurrentCommandBuffer();
					l_variant->framebuffer->flagForCurrentCommandBuffer();
				}
			}
			if (l_variantValid)
			{
				for (uint32 i = 0; i < 9; ++i)
					if (l_g2bHit[i])
						wyG2BCommitConsumed(l_g2bTok[i], l_g2bBytes[i]);
			}
			m_state.wyPassDepthReadOnly = (l_variantValid && (l_wyClearMask & CachedFBOVk::kWyRpMaskDepthReadOnly) != 0);
			if (l_variantValid && l_wyWantPartDc)
			{
				m_state.wyPassHasPartialRenderArea = true;
				m_state.wyPassRenderArea = l_wyPartArea;
			}
			else
			{
				m_state.wyPassHasPartialRenderArea = false;
			}
			if (!(l_wyClearMask & ~CachedFBOVk::kWyRpMaskPpAlt) && !l_wyWantPartDc && !l_wyUseDepthROVariant && !m_state.wyFirstDrawUsesPp && !selfDependencyNeedsPassSplit)
			{
				if (!wySubpassPpTryOpenPass(fboVk, renderPass, framebuffer))
				{
					m_state.wyPassOpenVsHash = (m_state.activePipelineInfo && m_state.activePipelineInfo->vertexShader) ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL;
					m_state.wyPassOpenPsHash = (m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader) ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL;
					if (wySubpassReorderTryBegin(fboVk))
					{
						m_state.activeRenderpassFBO = fboVk;
						return;
					}
				}
			}
			m_state.wyPassOpenVsHash = (m_state.activePipelineInfo && m_state.activePipelineInfo->vertexShader) ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL;
			m_state.wyPassOpenPsHash = (m_state.activePipelineInfo && m_state.activePipelineInfo->pixelShader) ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL;
			if (!m_state.wySubpassPpActive)
			{
				wySubpassReorderCheckConflictFbo(fboVk, "rp_open");
				const int l_wyP0 = (fboVk->colorBuffer[0].texture && fboVk->colorBuffer[0].texture->baseTexture &&
					static_cast<LatteTextureVk*>(fboVk->colorBuffer[0].texture->baseTexture)->WyIsPpAltActive()) ? 1 : 0;
				wySubpassReorderNoteColorPassOpen(fboVk, l_wyP0, m_state.wyPassOpenVsHash, m_state.wyPassOpenPsHash);
			}
			VkRenderPassBeginInfo renderPassInfo{};
			renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
			renderPassInfo.renderPass = renderPass;
			renderPassInfo.framebuffer = framebuffer;
			renderPassInfo.renderArea.offset = m_state.wyPassHasPartialRenderArea ? m_state.wyPassRenderArea.offset : VkOffset2D{ 0, 0 };
			renderPassInfo.renderArea.extent = m_state.wyPassHasPartialRenderArea ? m_state.wyPassRenderArea.extent : extend;
			renderPassInfo.clearValueCount = (l_wyClearMask & 0x3FFu) ? l_wyAttIdx : 0;
			renderPassInfo.pClearValues = (l_wyClearMask & 0x3FFu) ? l_wyClearValues.data() : nullptr;
			if (AndWellUSelfFeedback::s_r17BreakTsSlot >= 0)
			{
				if (AndWellUSelfFeedback::s_r17BreakTsCbId == GetCurrentCommandBufferId())
					wyGpuProbeEnd(AndWellUSelfFeedback::s_r17BreakTsSlot);
				AndWellUSelfFeedback::s_r17BreakTsSlot = -1;
			}
			WyS1cProbe::OnRenderPassBegin();
			if (WyDeadStoreCensus::Enabled())
			{
				const bool l_areaFull = renderPassInfo.renderArea.offset.x == 0 && renderPassInfo.renderArea.offset.y == 0 &&
					renderPassInfo.renderArea.extent.width == extend.width && renderPassInfo.renderArea.extent.height == extend.height;
				for (uint32 i = 0; i < 8; ++i)
				{
					LatteTextureView* v = fboVk->colorBuffer[i].texture;
					if (!v || !v->baseTexture)
						continue;
					const bool l_clr = (l_wyClearMask & (1u << i)) != 0;
					const bool l_dc = (l_wyClearMask & (1u << (16 + i))) != 0;
					const uint32_t l_lo = l_clr ? 1u : (l_dc ? 2u : 0u);
					const bool l_killOk = l_areaFull && l_isWholeView(v) && (l_clr || l_dc);
					WyDeadStoreCensus::OnAttachBegin(v->baseTexture, (uint32)v->firstMip, (uint32)v->firstSlice, l_lo, l_killOk, LatteGPUState.frameCounter);
				}
				LatteTextureView* dv = fboVk->depthBuffer.texture;
				if (dv && dv->baseTexture)
				{
					const bool l_ro = (l_wyClearMask & CachedFBOVk::kWyRpMaskDepthReadOnly) != 0;
					const bool l_clr = (l_wyClearMask & (1u << 8)) != 0;
					const bool l_dc = (l_wyClearMask & CachedFBOVk::kWyRpMaskDepthDontCare) != 0;
					const bool l_stcClr = !dv->baseTexture->hasStencil || (l_wyClearMask & (1u << 9)) != 0;
					const uint32_t l_lo = (!l_ro && l_clr && l_stcClr) ? 1u : ((!l_ro && l_dc && l_stcClr) ? 2u : 0u);
					const bool l_killOk = !l_ro && l_areaFull && l_isWholeView(dv) && l_stcClr && (l_clr || l_dc);
					WyDeadStoreCensus::OnAttachBegin(dv->baseTexture, (uint32)dv->firstMip, (uint32)dv->firstSlice, l_lo, l_killOk, LatteGPUState.frameCounter);
				}
			}
			vkCmdBeginRenderPass(m_state.currentCommandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);
			WyS1ePassOpen(fboVk, l_wyClearMask);
			{
				// G-2C.3 op-model estimated attachment bytes for the legacy variant (actual ops).
				const uint64 l_area = (uint64)extend.width * (uint64)extend.height;
				if (m_state.wySubpassPpActive)
				{
					// 2-subpass ping-pong: att0 LOAD+DONT_CARE, att1 DONT_CARE+STORE.
					const uint64 l_bytes = l_area * WyVkFormatBpp(static_cast<LatteTextureViewVk*>(fboVk->colorBuffer[0].texture)->GetFormat());
					performanceMonitor.wyAttLoadEstBytes += l_bytes;
					performanceMonitor.wyAttStoreEstBytes += l_bytes;
				}
				else
				{
					for (uint32 i = 0; i < 8; ++i)
					{
						if (!fboVk->colorBuffer[i].texture)
							continue;
						const uint64 l_bytes = l_area * WyVkFormatBpp(vkObjRenderPass->GetColorFormat(i));
						if ((l_wyClearMask & (1u << i)) == 0 && (l_wyClearMask & (1u << (16u + i))) == 0)
							performanceMonitor.wyAttLoadEstBytes += l_bytes;
						performanceMonitor.wyAttStoreEstBytes += l_bytes;
					}
					if (l_hasDepth)
					{
						const uint64 l_bytes = l_area * WyVkFormatBpp(vkObjRenderPass->GetDepthFormat());
						if ((l_wyClearMask & (1u << 8)) == 0 && (l_wyClearMask & CachedFBOVk::kWyRpMaskDepthDontCare) == 0)
							performanceMonitor.wyAttLoadEstBytes += l_bytes;
						if (!(m_state.wyPassDepthReadOnly && SupportsLoadStoreOpNone()))
							performanceMonitor.wyAttStoreEstBytes += l_bytes;
					}
				}
			}
			l_g2bPassBegin(renderPass, framebuffer, "legacy", l_wyClearMask, false, nullptr, 0, nullptr);
		}

	m_state.activeRenderpassFBO = fboVk;
	if (wyG2BPassMergeEnabled())
	{
		wyG2BPassResetSampled();
		wyG2BPassNoteSampled();
	}
	// OE381j: attribute whether the first pass reopened after a snapshot break is the same FBO
	if (performanceMonitor.wyVtxSnapBrkPendingValid != 0)
	{
		if (performanceMonitor.wyVtxSnapBrkPendingFbo == (uint32)((uintptr_t)fboVk & 0xFFFFFFFFu))
			performanceMonitor.wyVtxSnapBrkReopenSame++;
		else
			performanceMonitor.wyVtxSnapBrkReopenDiff++;
		performanceMonitor.wyVtxSnapBrkPendingValid = 0;
	}
	// OE371: 重置逐 pass draw 统计
	{
		const VkExtent2D l_ext2 = fboVk->GetExtend();
		s_wyPDS = WyPassDrawStat();
		s_wyPDSRecordAll = (m_gpuPassTsMeta != nullptr) || (LatteGPUState.frameCounter == 6402);
		s_wyPDSFbo = (void*)fboVk;
		s_wyPDSExt = ((uint32)l_ext2.width << 16) | ((uint32)l_ext2.height & 0xFFFF);
		s_wyPDSCF = (uint32)vkObjRenderPass->GetColorFormat(0);
		s_wyPDSDF = (uint32)vkObjRenderPass->GetDepthFormat();
		s_wyPDS.fullArea = (uint64)l_ext2.width * (uint64)l_ext2.height;
		s_wyPDSComboActive = s_wyPDSRecordAll;
	}
	if (WyPerf_FboSwDiagEnabled())
	{
		const VkExtent2D l_wyTopoExt = fboVk->GetExtend();
		const bool l_wyTopoSrcLike = l_wyTopoExt.width == 1280 && l_wyTopoExt.height == 720 &&
			fboVk->depthBuffer.texture != nullptr && fboVk->colorBuffer[0].texture != nullptr &&
			((uint32)vkObjRenderPass->GetColorFormat(0) & 0xFFu) == 0x7Au &&
			((uint32)vkObjRenderPass->GetDepthFormat() & 0xFFu) == 0x7Eu;
		WyPerf_FboSwTopoPassBegin((uint64)(uintptr_t)fboVk, l_wyTopoSrcLike);
	}
	// OE365b: 新 pass 开始，重置 depth 读写追踪
	s_wyPassDepthTouched = wyDrawWritesDepth;
	if (l_wyD720 && wyDrawWritesDepth)
		performanceMonitor.wyD720WriteOnset++;
	// OE381w: the first draw of this new pass may already sample the depth attachment as a texture.
	// Track that so a later depth-writing draw in the same pass is forced to split instead of assuming
	// the pass has not sampled depth yet.
	s_wyPassDepthSampled = (currentSelfDependencyInfo.GetAspectMask() & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
	WyPerf_CopyShadowBSetActualNewPassDepth(s_wyPassDepthTouched, s_wyPassDepthSampled);
	// AndWellU fix: vkCmdClearDepthStencilImage issued between renderpasses is not reliably
	// observed by the next renderpass on Adreno 650 (tiled depth). If the depth texture that
	// was just bound has a pending GX2 clear, re-issue it as an in-pass attachment clear,
	// which every driver orders strictly before the draws of this pass.
	{
		const int l_inPassClearMode = wyInPassClearMode();
		LatteTextureView* pendingDepthView = (!m_state.wyPassDepthReadOnly && l_inPassClearMode != 0) ? LatteMRT::GetDepthAttachment() : nullptr;
		if (pendingDepthView)
		{
			float pendingDepthValue = 0.0f;
			uint32 pendingStencilValue = 0;
			if (texture_takePendingDepthClear(pendingDepthView->baseTexture, pendingDepthValue, pendingStencilValue))
			{
				if (l_wyD720)
					performanceMonitor.wyD720InPassClear++;
				l_wyD720MarkAttachmentWrite();
				if (WyPerf_FboSwDiagEnabled())
					WyPerf_FboSwTopoPassDepthClear();
				VkClearAttachment clearAttachment{};
				clearAttachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
				if (pendingDepthView->baseTexture->hasStencil)
					clearAttachment.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
				clearAttachment.clearValue.depthStencil.depth = pendingDepthValue;
				clearAttachment.clearValue.depthStencil.stencil = pendingStencilValue;
				// rectCount=0 with pRects=nullptr violates VUID-vkCmdClearAttachments-rectCount-arraylength
				// (invalid usage; Adreno silently ignores it). Always pass an explicit full-target rect.
				// debug.andwellu.inpassclear still selects whether the in-pass re-issue runs at all.
				{
					VkClearRect l_rect{};
					l_rect.baseArrayLayer = 0;
					l_rect.layerCount = 1;
					l_rect.rect.offset = { 0, 0 };
					l_rect.rect.extent = fboVk->GetExtend();
					G2B::Clear((uint64_t)(uintptr_t)static_cast<LatteTextureVk*>(pendingDepthView->baseTexture)->GetImageObj()->m_image, 0,
						(uint32_t)clearAttachment.aspectMask, 0, 0, (int32_t)fboVk->GetExtend().width, (int32_t)fboVk->GetExtend().height,
						0, 1, 0, 1, "InPassDepthClear", 1);
					vkCmdClearAttachments(m_state.currentCommandBuffer, 1, &clearAttachment, 1, &l_rect);
					if (WyPerf_B1ShadowEnabled() && m_gpuPassTsOpen[m_commandBufferIndex] >= 0)
						WyPerf_B1ShadowMarkInPassDepthClear(m_commandBufferIndex, (uint32)m_gpuPassTsOpen[m_commandBufferIndex]);
				}
				performanceMonitor.wyClearDepthCnt++; performanceMonitor.wyClrDRe++; // OE349o56 / OE349fix3
					s_wyPassDepthTouched = true; // OE365b: pass 内清过深度，后续采样前必须 flush
				static std::atomic<uint32> s_inPassDepthClearCount{0};
				uint32 logIdx = s_inPassDepthClearCount.fetch_add(1);
				if (logIdx < 40 || (logIdx % 500) == 0)
					cemuLog_log(LogType::Force, "VKInPassDepthClear #{}: f={} phys={:08x} depth={:.6g} stencil={}",
						logIdx, LatteGPUState.frameCounter, pendingDepthView->baseTexture->physAddress, (double)pendingDepthValue, pendingStencilValue);
			}
		}
	}
	if (l_wyD720 && l_wyDepthAspectSampled)
		l_wyD720SampleRefresh();
	if (wyDrawWritesDepth)
		l_wyD720MarkAttachmentWrite();
	if (UseAttachmentFeedbackLoop() && currentSelfDependencyInfo.GetAspectMask() != m_state.feedbackLoopImageAspect)
	{
		m_state.feedbackLoopImageAspect = currentSelfDependencyInfo.GetAspectMask();
		vkCmdSetAttachmentFeedbackLoopEnableEXT(m_state.currentCommandBuffer, currentSelfDependencyInfo.GetAspectMask());
	}

	vkObjRenderPass->flagForCurrentCommandBuffer();
	vkObjFramebuffer->flagForCurrentCommandBuffer();

	performanceMonitor.vk.numBeginRenderpassPerFrame.increment();
	// OE349o56: attachment volume of this pass (upper bound on tiler load/store traffic)
	{
		const VkExtent2D& ext = fboVk->GetExtend();
		uint64 area = (uint64)ext.width * (uint64)ext.height;
		uint64 bytes = 0;
		for (int i = 0; i < 8; ++i)
		{
			VkFormat cf = vkObjRenderPass->GetColorFormat(i);
			if (cf != VK_FORMAT_UNDEFINED)
				bytes += area * WyVkFormatBpp(cf);
		}
		VkFormat df = vkObjRenderPass->GetDepthFormat();
		if (df != VK_FORMAT_UNDEFINED)
			bytes += area * WyVkFormatBpp(df);
		// upstream hardcodes loadOp=LOAD and storeOp=STORE for every colour/depth attachment
		performanceMonitor.wyAttLoadBytes += bytes;
		performanceMonitor.wyAttStoreBytes += bytes;
		performanceMonitor.wyPassCnt++;
		// OE349o58: is this host RT an upscale of a smaller guest target, and how fat is it?
		{
			float cs[4];
			LatteMRT::GetCurrentFragCoordScale(cs);
			if (cs[0] != 1.0f)
			{
				performanceMonitor.wyResizedPassCnt++;
				if (cs[0] > performanceMonitor.wyScaleMax) performanceMonitor.wyScaleMax = cs[0];
			}
			if (ext.width >= 1280 && ext.height >= 720)
			{
				performanceMonitor.wyFsPassCnt++;
				s_o58FsBeginCmd = performanceMonitor.cmdParseCount;
				s_o58FsOpen = true;
			}
			else
				s_o58FsOpen = false;
		}
		// OE349o57: bucket by exact RT extent so we can see which resolution dominates
		{
			const uint32 extKey = ((uint32)ext.width << 16) | (uint32)ext.height;
			sint32 slot = -1;
			for (int i = 0; i < (int)performanceMonitor.wyExtN; ++i)
			{
				if (performanceMonitor.wyExtKey[i] == extKey) { slot = i; break; }
			}
			if (slot < 0 && performanceMonitor.wyExtN < 32)
			{
				slot = (sint32)performanceMonitor.wyExtN++;
				performanceMonitor.wyExtKey[slot] = extKey;
				performanceMonitor.wyExtBytes[slot] = 0;
				performanceMonitor.wyExtCnt[slot] = 0;
				performanceMonitor.wyExtFr[slot] = 0;
			}
			if (slot >= 0)
			{
				performanceMonitor.wyExtBytes[slot] += bytes;
				performanceMonitor.wyExtCnt[slot]++;
				if (l_wyResumeKind)
					performanceMonitor.wyExtFr[slot]++;
			}
		}
	}
	{
		const uint32 l_wyTmask = LatteGPUState.contextNew.CB_TARGET_MASK.get_MASK() & LatteGPUState.contextRegister[mmCB_SHADER_MASK];
		auto* l_wyPs = LatteSHRC_GetActivePixelShader();
		const uint8 l_wyPsOut = l_wyPs ? l_wyPs->pixelColorOutputMask : 0;
		const bool l_wyScEmpty = (m_state.currentScissorRect.extent.width == 0 || m_state.currentScissorRect.extent.height == 0);
		for (int i = 0; i < 8; ++i)
			if (fboVk->colorBuffer[i].texture && (((l_wyTmask >> (i * 4)) & 0xFu) != 0))
			{
				AndWellUSelfFeedback::R17WgNoteWrite(fboVk->colorBuffer[i].texture, (uint32)i, l_wyPsOut, l_wyScEmpty);
				AndWellUSelfFeedback::RecordColorAttachmentWrite(fboVk->colorBuffer[i].texture);
				AndWellUSelfFeedback::R17RecRecordWrite(fboVk->colorBuffer[i].texture, fboVk, (uint32)i, GetCurrentCommandBufferId(), m_state.activePipelineInfo);
				if (WyR17Probes::M3Mode() == 1 && fboVk->colorBuffer[i].texture->baseTexture)
				{
					const uint32_t a3 = fboVk->colorBuffer[i].texture->baseTexture->physAddress;
					if (WyR17Probes::TargetRtIndex(a3) >= 0)
					{
						const VkExtent2D ex = fboVk->GetExtend();
						const VkRect2D& sc = m_state.currentScissorRect;
						const VkViewport& vp = m_state.currentViewport;
						const int32_t vx0 = (int32_t)std::floor(vp.x);
						const int32_t vx1 = (int32_t)std::ceil(vp.x + std::fabs(vp.width));
						const int32_t vy0 = (int32_t)std::floor(vp.height < 0.0f ? (vp.y + vp.height) : vp.y);
						const int32_t vy1 = (int32_t)std::ceil(vp.height < 0.0f ? vp.y : (vp.y + vp.height));
						const int32_t x0 = std::max<int32_t>(0, std::max(sc.offset.x, vx0));
						const int32_t y0 = std::max<int32_t>(0, std::max(sc.offset.y, vy0));
						const int32_t x1 = std::min<int32_t>((int32_t)ex.width, std::min(sc.offset.x + (int32_t)sc.extent.width, vx1));
						const int32_t y1 = std::min<int32_t>((int32_t)ex.height, std::min(sc.offset.y + (int32_t)sc.extent.height, vy1));
						const bool scFull = (ex.width > 0 && ex.height > 0 && x1 > x0 && y1 > y0 &&
							(double)(x1 - x0) * (double)(y1 - y0) >= 0.99 * (double)ex.width * (double)ex.height);
						bool provFull = false; const char* rejR = "not_sc_full"; uint32_t rejD = 0;
						if (scFull && m_state.activePipelineInfo)
						{
							const auto& lcr = LatteGPUState.contextNew;
							const uint64_t vpH = ((uint64_t)(uint32_t)vx0 << 32) ^ ((uint64_t)(uint32_t)vx1 << 16) ^ (uint64_t)(uint32_t)vy0 ^ (uint64_t)(uint32_t)vy1;
							const uint64_t scH = ((uint64_t)(uint32_t)sc.offset.x << 32) ^ ((uint64_t)(uint32_t)sc.extent.width << 16) ^ (uint64_t)(uint32_t)sc.offset.y ^ (uint64_t)(uint32_t)sc.extent.height;
							WyR17Probes::M3Tracker::ProofKey pk{
								m_state.activePipelineInfo->vertexShader ? m_state.activePipelineInfo->vertexShader->baseHash : 0ULL,
								m_state.activePipelineInfo->pixelShader ? m_state.activePipelineInfo->pixelShader->baseHash : 0ULL,
								((uint64_t)ex.width << 32) | ex.height, vpH, scH,
								(uint32_t)lcr.CB_COLOR_CONTROL.get_BLEND_MASK(),
								(uint32_t)lcr.CB_TARGET_MASK.get_MASK(),
								(uint32_t)lcr.DB_DEPTH_CONTROL.get_Z_WRITE_ENABLE()
							};
							WyR17Probes::M3Tracker::ProofVal pv{};
							if (!WyR17Probes::M3Tracker::Inst().LookupProof(pk, pv))
							{
								sint32 cx0=0, cy0=0, cx1=0, cy1=0; uint32 pMask=0, pDet=0; const char* pR=nullptr;
								const bool ok = wyProveFirstDrawCoveredRect(fboVk, fboVk->GetRenderPassObj(), false, true, cx0, cy0, cx1, cy1, pMask, &pR, pDet);
								pv.ok = (ok && (pMask & (1u << (16u + (uint32)i))) != 0u && cx1 > cx0 && cy1 > cy0 &&
									(double)(cx1 - cx0) * (double)(cy1 - cy0) >= 0.99 * (double)ex.width * (double)ex.height);
								pv.reason = pv.ok ? "ok" : (pR ? pR : "partial_cov");
								pv.detail = pDet;
								WyR17Probes::M3Tracker::Inst().StoreProof(pk, pv);
							}
							provFull = pv.ok; rejR = pv.reason; rejD = pv.detail;
						}
						WyR17Probes::M3Tracker::Inst().OnDraw(a3, ex.width, ex.height, x0, y0, x1, y1, scFull, provFull, rejR, rejD);
					}
				}
			}
	}
}

void VulkanRenderer::draw_endRenderPass(uint8 wyReason, const WyCopyBreakAttr* wyCopyAttr)
{
	wyEndSwapchainPassIfOpen();
	if (wyReason == WyFboBrkSelfSnap && m_state.activeRenderpassFBO)
	{
		{
			auto* f = static_cast<CachedFBOVk*>(m_state.activeRenderpassFBO);
			uint32_t l_colCnt = 0;
			for (uint32 i = 0; i < 8; ++i)
				if (f->colorBuffer[i].texture)
					l_colCnt++;
			AndWellUSelfFeedback::s_lastEndedMrtCount = l_colCnt;
		}
		if (WyS1cProbe::Enabled())
			wyS1cFeatureCensusOnce();
		if (WyR17Probes::SlotStatEnabled())
		{
			auto* f = static_cast<CachedFBOVk*>(m_state.activeRenderpassFBO);
			const void* cols[8]{};
			for (uint32 i = 0; i < 8; ++i)
				cols[i] = f->colorBuffer[i].texture ? f->colorBuffer[i].texture->baseTexture : nullptr;
			const void* dep = f->depthBuffer.texture ? f->depthBuffer.texture->baseTexture : nullptr;
			WyR17Probes::SlotStatTracker::Inst().OnBreak(cols, dep, LatteGPUState.frameCounter);
		}
		if (WyR17Probes::TsEnabled())
		{
			// pseudo-bucket 0xFE000021 attributes GPU time to WyFboBrkSelfSnap (self-snapshot pass break); it is NOT the self-dependency decision
			AndWellUSelfFeedback::s_r17BreakTsSlot = wyGpuProbeBegin(0xFE000021u);
			AndWellUSelfFeedback::s_r17BreakTsCbId = GetCurrentCommandBufferId();
		}
	}
	if (s_o58FsOpen)
	{
		const uint32 nowCmd = performanceMonitor.cmdParseCount;
		if (nowCmd >= s_o58FsBeginCmd) performanceMonitor.wyFsCmdSum += (uint64)(nowCmd - s_o58FsBeginCmd);
		s_o58FsOpen = false;
	}
	if (WyPerf_ClrBreakProfEnabled())
	{
		const uint64 l_wyClrCmdId = GetCurrentCommandBufferId();
		if (m_state.activeRenderpassFBO)
		{
			auto* l_wyFbo = (CachedFBOVk*)m_state.activeRenderpassFBO;
			const VkExtent2D l_wyExt = l_wyFbo->GetExtend();
			const bool l_wyTarget = (l_wyExt.width == 1280 && l_wyExt.height == 720 &&
				l_wyFbo->depthBuffer.texture == nullptr && l_wyFbo->colorBuffer[0].texture != nullptr);
			WyPerf_ClrProfRecordBreak((uint32)((uintptr_t)m_state.activeRenderpassFBO & 0xFFFFFFFFu), l_wyTarget, wyReason == WyFboBrkClear, l_wyClrCmdId);
		}
		else
		{
			// draw_endRenderPass() was a no-op in the original path; after deferring a clear
			// the shadow pass may still be open, so this call would reintroduce a break.
			WyPerf_ClrProfNoopDrawEnd(l_wyClrCmdId, wyReason);
		}
	}
	if (!m_state.activeRenderpassFBO)
	{
		if (m_wySubpassReorderDeferred && wyReason == WyFboBrkClear)
			wySubpassReorderFlush("clear");
		if (WyPerf_B1ShadowEnabled())
			WyPerf_B1ShadowNoteGapDirty((uint32)wyReason);
		// OE383i: record no-op end calls (draw_setRenderPass pass request, copy/clear/readback no-ops)
		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnNoopPassEnd(wyReason, GetCurrentCommandBufferId());
		// G-2C.3: queued clears survive pass end / no-op ends; explicit sync points drain.
		return;
	}
	if (WyDeadStoreCensus::Enabled())
	{
		auto* l_dscFbo = static_cast<CachedFBOVk*>(m_state.activeRenderpassFBO);
		VKRObjectRenderPass* l_dscRp = l_dscFbo->GetRenderPassObj();
		const uint32 l_dscFrame = LatteGPUState.frameCounter;
		for (uint32 i = 0; i < 8; ++i)
		{
			LatteTextureView* v = l_dscFbo->colorBuffer[i].texture;
			if (!v || !v->baseTexture)
				continue;
			auto* tv = static_cast<LatteTextureVk*>(v->baseTexture);
			sint32 ew = 0, eh = 0;
			tv->GetEffectiveSize(ew, eh, v->firstMip);
			const VkFormat vf = l_dscRp ? l_dscRp->GetColorFormat(i) : tv->GetFormat();
			WyDeadStoreCensus::OnStore(v->baseTexture, tv->physAddress, (uint32)v->firstMip, (uint32)v->firstSlice, (uint32)v->numSlice,
				(uint32)vf, false, (uint32)std::max<sint32>(1, ew), (uint32)std::max<sint32>(1, eh),
				(uint64)std::max<uint32>(WyVkFormatBpp(vf), 1u), l_dscFrame);
		}
		LatteTextureView* dv = l_dscFbo->depthBuffer.texture;
		if (dv && dv->baseTexture && !m_state.wyPassDepthReadOnly)
		{
			auto* tv = static_cast<LatteTextureVk*>(dv->baseTexture);
			sint32 ew = 0, eh = 0;
			tv->GetEffectiveSize(ew, eh, dv->firstMip);
			const VkFormat vf = l_dscRp ? l_dscRp->GetDepthFormat() : tv->GetFormat();
			WyDeadStoreCensus::OnStore(dv->baseTexture, tv->physAddress, (uint32)dv->firstMip, (uint32)dv->firstSlice, (uint32)dv->numSlice,
				(uint32)vf, true, (uint32)std::max<sint32>(1, ew), (uint32)std::max<sint32>(1, eh),
				(uint64)std::max<uint32>(WyVkFormatBpp(vf), 1u), l_dscFrame);
		}
	}
	if (WyPerf_FboSwDiagEnabled())
	{
		WyPerf_FboSwTopoPassEnd((uint64)(uintptr_t)m_state.activeRenderpassFBO);
		if (wyReason == WyFboBrkSetSwitch && s_wySwTargetFbo)
		{
			WyFboSwDesc l_src{}, l_dst{};
			WyBuildFboSwDesc((CachedFBOVk*)m_state.activeRenderpassFBO, l_src);
			WyBuildFboSwDesc(s_wySwTargetFbo, l_dst);
			WyPerf_FboSwRecordSwitch(l_src, l_dst);
			s_wySwTargetFbo = nullptr;
		}
	}
	// OE381v: opt-in per-FBO / per-caller-category render-pass break accounting
	{
		const bool l_pdsMatch = (s_wyPDSFbo == (const void*)m_state.activeRenderpassFBO);
		const uint32 l_ext = l_pdsMatch ? s_wyPDSExt : 0;
		const uint32 l_fmt = l_pdsMatch ? ((s_wyPDSCF & 0xFFu) | ((s_wyPDSDF & 0xFFu) << 8)) : 0;
		WyPerf_RecordFboBreak(wyReason, m_state.activeRenderpassFBO, l_ext, l_fmt);
		if (wyReason == WyFboBrkCopy && WyPerf_CopyAttrEnabled())
			WyPerf_RecordFboCopyBreak(m_state.activeRenderpassFBO, wyCopyAttr);
	}
	if (performanceMonitor.wyVtxSnapBrkPendingValid != 0)
	{
		performanceMonitor.wyVtxSnapBrkOther++;
		performanceMonitor.wyVtxSnapBrkPendingValid = 0;
	}
	// G-2B Round 41 (G28): Inspect 6cf00-style cf=64 (1280x720) passes at anchor frame 6402
	if (LatteGPUState.frameCounter == 6402 && m_state.activeRenderpassFBO)
	{
		CachedFBOVk* l_f = (CachedFBOVk*)m_state.activeRenderpassFBO;
		const VkExtent2D l_e = l_f->GetExtend();
		VKRObjectRenderPass* l_rp = l_f->GetRenderPassObj();
		const uint32 l_cf = l_rp ? (uint32)l_rp->GetColorFormat(0) : 0;
		const uint32 l_df = l_rp ? (uint32)l_rp->GetDepthFormat() : 0;
		if (l_e.width == 1280 && l_e.height == 720 && l_cf == 64)
		{
			static uint32 s_wyCf64Cnt = 0;
			if (s_wyCf64Cnt < 4)
			{
				s_wyCf64Cnt++;
				uint32 l_nCol = 0;
				uint32 l_cAddrs[8]{};
				for (int ci = 0; ci < 8; ++ci)
				{
					if (l_f->colorBuffer[ci].texture && l_f->colorBuffer[ci].texture->baseTexture)
					{
						l_cAddrs[ci] = l_f->colorBuffer[ci].texture->baseTexture->physAddress;
						l_nCol++;
					}
				}
				const uint32 l_dp = (l_f->depthBuffer.texture && l_f->depthBuffer.texture->baseTexture) ? l_f->depthBuffer.texture->baseTexture->physAddress : 0;
				cemuLog_log(LogType::Force, "WYCF64 #{}: f=6402 fbo={:05x} nCol={} cf={} df={} c0={:08x} c1={:08x} c2={:08x} c3={:08x} dp={:08x} rsn={} draws={}",
					s_wyCf64Cnt, (uint32)((uintptr_t)l_f & 0xFFFFFu), l_nCol, l_cf, l_df,
					l_cAddrs[0], l_cAddrs[1], l_cAddrs[2], l_cAddrs[3], l_dp, (uint32)wyReason, s_wyPDS.draws);
			}
		}
	}
	// G-2B Round 32 (G23): 1-shot dump of ALL render passes (all resolutions) at f=6402 (anchor)
	// to inspect interleaving between 1280x720, 640x368, 1024x2048, and 864x480.
	if (LatteGPUState.frameCounter == 6402 && m_state.activeRenderpassFBO)
	{
		static uint32 s_wyAllPassSeq = 0;
		if (s_wyAllPassSeq < 80)
		{
			CachedFBOVk* l_f = (CachedFBOVk*)m_state.activeRenderpassFBO;
			const VkExtent2D l_e = l_f->GetExtend();
			s_wyAllPassSeq++;
			VKRObjectRenderPass* l_rp = l_f->GetRenderPassObj();
			const uint32 l_cf = l_rp ? (uint32)l_rp->GetColorFormat(0) : 0;
			const uint32 l_df = l_rp ? (uint32)l_rp->GetDepthFormat() : 0;
			const uint32 l_c0p = (l_f->colorBuffer[0].texture && l_f->colorBuffer[0].texture->baseTexture) ? l_f->colorBuffer[0].texture->baseTexture->physAddress : 0;
			const uint32 l_dp = (l_f->depthBuffer.texture && l_f->depthBuffer.texture->baseTexture) ? l_f->depthBuffer.texture->baseTexture->physAddress : 0;
			const VkRenderingInfoKHR* l_ri = l_f->GetRenderingInfo();
			const int l_cL = (l_ri && l_ri->colorAttachmentCount > 0 && l_ri->pColorAttachments) ? (int)l_ri->pColorAttachments[0].loadOp : -1;
			const int l_cS = (l_ri && l_ri->colorAttachmentCount > 0 && l_ri->pColorAttachments) ? (int)l_ri->pColorAttachments[0].storeOp : -1;
			const int l_dL = (l_ri && l_ri->pDepthAttachment) ? (int)l_ri->pDepthAttachment->loadOp : -1;
			const int l_dS = (l_ri && l_ri->pDepthAttachment) ? (int)l_ri->pDepthAttachment->storeOp : -1;
			const sint32 l_tsSlot = m_gpuPassTsPool ? m_gpuPassTsOpen[m_commandBufferIndex] : -1;
			cemuLog_log(LogType::Force, "WYALLPASS #{} ts={}: {}x{} fbo={:05x} cf={} df={} c0={:08x} dp={:08x} rsn={} draws={} verts={} fd={} vs={:016x} ps={:016x} pipe={:016x} op=c{}/{}d{}/{}",
				s_wyAllPassSeq, l_tsSlot, l_e.width, l_e.height, (uint32)((uintptr_t)l_f & 0xFFFFFu),
				l_cf, l_df, l_c0p, l_dp, (uint32)wyReason, s_wyPDS.draws, (unsigned long long)s_wyPDS.verts,
				s_wyPDS.fullDraws, (unsigned long long)s_wyPDS.vsHash, (unsigned long long)s_wyPDS.psHash, (unsigned long long)s_wyPDS.pipeHash,
				l_cL, l_cS, l_dL, l_dS);
		}
	}
	s_o59LastEnded = m_state.activeRenderpassFBO; // OE349o59
	// OE349o60: bucket this break by caller
	{
		const uint64 ra = (uint64)(uintptr_t)__builtin_return_address(0);
		const uint64 base = (uint64)(uintptr_t)&performanceMonitor;
		const int64_t delta = (ra >= base) ? (int64_t)(ra - base) : -(int64_t)(base - ra);
		sint32 slot = -1;
		for (uint32 i = 0; i < performanceMonitor.wyEndN; ++i)
			if (performanceMonitor.wyEndRa[i] == delta) { slot = (sint32)i; break; }
		if (slot < 0 && performanceMonitor.wyEndN < 24)
		{
			slot = (sint32)performanceMonitor.wyEndN++;
			performanceMonitor.wyEndRa[slot] = delta;
			performanceMonitor.wyEndCnt[slot] = 0;
		}
		if (slot >= 0) performanceMonitor.wyEndCnt[slot]++;
	}
	// OE371: 逐 pass draw 统计日志
#ifdef __ANDROID__
	if (s_wyPDSLeft == 0 && s_wyPDSLogged == 0 && ((++s_wyPDSCheckTick & 31) == 0))
	{
		char l_pd[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.pdrawlog", l_pd) > 0 && l_pd[0] == '1')
			s_wyPDSLeft = 200;
	}
	if (s_wyPDSLeft > 0)
	{
		s_wyPDSLeft--;
		s_wyPDSLogged++;
		cemuLog_log(LogType::Force, "OE371PD f={} fbo={:08x} ext={:08x} cf={:02x} df={:02x} draws={} verts={} vs={:016x} ps={:016x} prim={} fc={} lc={} fa={} fd={} sa={}",
			LatteGPUState.frameCounter, (uint32)((uintptr_t)m_state.activeRenderpassFBO & 0xFFFFFFFFu), s_wyPDSExt,
			(uint32)s_wyPDSCF, (uint32)s_wyPDSDF, s_wyPDS.draws, (unsigned long long)s_wyPDS.verts,
			(unsigned long long)s_wyPDS.vsHash, (unsigned long long)s_wyPDS.psHash, s_wyPDS.prim,
			s_wyPDS.firstCount, s_wyPDS.lastCount, s_wyPDS.fullArea, s_wyPDS.fullDraws, (unsigned long long)s_wyPDS.scissorArea);
		if (s_wyPDSLeft == 0)
			cemuLog_log(LogType::Force, "OE371PD end total={}", s_wyPDSLogged);
	}
#endif
	// OE383i: feed the shadow model immediately before the real pass end (actual state still open)
	if (WyPerf_CopyShadowEnabled())
	{
		auto* l_wyCsFbo = (CachedFBOVk*)m_state.activeRenderpassFBO;
		const VkExtent2D l_wyCsExt = l_wyCsFbo->GetExtend();
		const bool l_wyCsTarget = (l_wyCsExt.width == 1280 && l_wyCsExt.height == 720 &&
			l_wyCsFbo->depthBuffer.texture == nullptr && l_wyCsFbo->colorBuffer[0].texture != nullptr);
		WyPerf_CopyShadowOnPassEnd((uint64)(uintptr_t)l_wyCsFbo, wyReason, wyCopyAttr, l_wyCsTarget,
			GetCurrentCommandBufferId(), s_wyPassDepthTouched, s_wyPassDepthSampled);
	}
	if (m_featureControl.deviceExtensions.dynamic_rendering)
		vkCmdEndRenderingKHR(m_state.currentCommandBuffer);
	else
	{
		if (m_wySubpassReorderRecording)
		{
			wySubpassReorderEndRecording();
			m_state.activeRenderpassFBO = nullptr;
			m_state.wyPassDepthReadOnly = false;
			m_state.wyPassHasPartialRenderArea = false;
			m_state.resetCommandBufferState();
			return;
		}
		if (m_state.wySubpassPpActive && m_state.wySubpassPpStage == 0)
			wySubpassPpFallbackCopy();
		WyS1ePassEnd(m_state.activeRenderpassFBO);
		occlusionQuery_notifyBeforeEndRenderPass();
		vkCmdEndRenderPass(m_state.currentCommandBuffer);
	}
	G2B::RpEnd(LatteGPUState.frameCounter, wyReason, GetCurrentCommandBufferId());
	// OE361: 该 pass 的 GPU end 时间戳（与 begin 成对，dt 即本 pass 的 GPU 耗时）
	if (m_gpuPassTsPool && m_gpuPassTsActive && m_gpuPassTsActive[m_commandBufferIndex])
	{
		const uint32 l_buf = m_commandBufferIndex;
		const sint32 l_slot = m_gpuPassTsOpen[l_buf];
		if (l_slot >= 0)
		{
			vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_gpuPassTsPool, (l_buf * kWyGpuPassTsMax + (uint32)l_slot) * 2 + 1);
			// OE386: capture per-pass metadata directly into this timestamp slot (no GPU query, no later FBO lookup)
			if (m_gpuPassTsMeta)
			{
				WyGpuPassMeta& l_m = m_gpuPassTsMeta[l_buf * kWyGpuPassTsMax + (uint32)l_slot];
				l_m = WyGpuPassMeta{};
				l_m.reason = wyReason; // OE394: preserve actual pass-end reason in the timestamp slot
				CachedFBOVk* l_fbo = (CachedFBOVk*)m_state.activeRenderpassFBO;
				if (l_fbo)
				{
					const VkExtent2D l_ext = l_fbo->GetExtend();
					VKRObjectRenderPass* l_rp = l_fbo->GetRenderPassObj();
					l_m.fboFull = (uint64)(uintptr_t)l_fbo;
					l_m.ext = ((uint32)l_ext.width << 16) | ((uint32)l_ext.height & 0xFFFFu);
					if (l_rp)
					{
						l_m.cf = (uint32)l_rp->GetColorFormat(0);
						l_m.df = (uint32)l_rp->GetDepthFormat();
					}
					l_m.draws = s_wyPDS.draws;
					l_m.verts = s_wyPDS.verts;
					l_m.vsHash = s_wyPDS.vsHash;
					l_m.psHash = s_wyPDS.psHash;
					l_m.pipeHash = s_wyPDS.pipeHash;
					l_m.multiVS = s_wyPDS.multiVS ? 1 : 0;
					l_m.multiPS = s_wyPDS.multiPS ? 1 : 0;
					l_m.multiPipe = s_wyPDS.multiPipe ? 1 : 0;
					l_m.scissorArea = s_wyPDS.scissorArea;
					if (s_wyPDS.comboOverflow)
					{
						l_m.comboOvf = 1;
					}
					else if (s_wyPDS.comboN > 0)
					{
						uint32 l_best = 0;
						for (uint32 i = 1; i < s_wyPDS.comboN; ++i)
							if (s_wyPDS.combos[i].draws > s_wyPDS.combos[l_best].draws)
								l_best = i;
						l_m.domVS = s_wyPDS.combos[l_best].vsHash;
						l_m.domPS = s_wyPDS.combos[l_best].psHash;
						l_m.domDraws = s_wyPDS.combos[l_best].draws;
					}
					const VkRenderingInfoKHR* l_ri = l_fbo->GetRenderingInfo();
					// OE394: CachedFBOVk creates both m_vkRenderingInfo and VKRObjectRenderPass with the same
					// attachment presence and fixed LOAD/STORE ops (color/depth LOAD+STORE; stencil LOAD+STORE
					// only when present, else DONT_CARE). Thus l_ri reflects actual ops even when legacy render
					// passes are used; only a missing RenderingInfo is treated as attachment-unknown.
					const bool l_attKnown = (l_ri != nullptr);
					l_m.attKnown = l_attKnown ? 1 : 0;
					if (l_attKnown)
					{
						uint64 l_area = (uint64)l_ri->renderArea.extent.width * (uint64)l_ri->renderArea.extent.height;
						if (l_area == 0)
							l_area = (uint64)l_ext.width * (uint64)l_ext.height;
						l_m.area = l_area;
						for (uint32 i = 0; i < l_ri->colorAttachmentCount && i < 8; ++i)
						{
							const auto& l_att = l_ri->pColorAttachments[i];
							if (l_att.imageView == VK_NULL_HANDLE)
								continue;
							l_m.colorCount++;
							const uint32 l_bpp = l_rp ? (uint32)WyVkFormatBpp(l_rp->GetColorFormat(i)) : 4u;
							const uint64 l_bytes = l_area * (uint64)l_bpp;
							if (l_att.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) { l_m.loadMask |= (1u << i); l_m.loadBytes += l_bytes; }
							if (l_att.storeOp == VK_ATTACHMENT_STORE_OP_STORE) { l_m.storeMask |= (1u << i); l_m.storeBytes += l_bytes; }
						}
						if (l_ri->pDepthAttachment && l_ri->pDepthAttachment->imageView != VK_NULL_HANDLE)
						{
							l_m.depthPresent = 1;
							const uint32 l_bpp = l_rp ? (uint32)WyVkFormatBpp(l_rp->GetDepthFormat()) : 4u;
							const uint64 l_bytes = l_area * (uint64)l_bpp;
							if (l_ri->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) { l_m.loadMask |= (1u << 8); l_m.loadBytes += l_bytes; }
							if (l_ri->pDepthAttachment->storeOp == VK_ATTACHMENT_STORE_OP_STORE) { l_m.storeMask |= (1u << 8); l_m.storeBytes += l_bytes; }
						}
						if (l_ri->pStencilAttachment && l_ri->pStencilAttachment->imageView != VK_NULL_HANDLE)
						{
							l_m.stencilPresent = 1;
							if (l_ri->pStencilAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) l_m.loadMask |= (1u << 9);
							if (l_ri->pStencilAttachment->storeOp == VK_ATTACHMENT_STORE_OP_STORE) l_m.storeMask |= (1u << 9);
						}
					}
					else
					{
						// OE394: legacy render passes / missing RenderingInfo are not actual dynamic-rendering ops;
						// mark attKnown=0 instead of reporting zero masks as real LOAD/STORE state.
						l_m.area = (uint64)l_ext.width * (uint64)l_ext.height;
					}
					l_m.valid = 1;
				}
				if (l_fbo && WyPerf_B1ShadowEnabled())
				{
					WyB1PassRec l_rec{};
					l_rec.fboFull = l_m.fboFull;
					l_rec.ext = l_m.ext;
					l_rec.cf = l_m.cf;
					l_rec.df = l_m.df;
					l_rec.loadBytes = l_m.loadBytes;
					l_rec.storeBytes = l_m.storeBytes;
					l_rec.area = l_m.area;
					l_rec.scissorArea = l_m.scissorArea;
					l_rec.loadMask = l_m.loadMask;
					l_rec.storeMask = l_m.storeMask;
					l_rec.draws = l_m.draws;
					l_rec.colorCount = (uint8)l_m.colorCount;
					l_rec.depthPresent = (uint8)l_m.depthPresent;
					l_rec.stencilPresent = (uint8)l_m.stencilPresent;
					l_rec.attKnown = (uint8)l_m.attKnown;
					l_rec.reason = (uint8)wyReason;
					l_rec.frameId = LatteGPUState.frameCounter;
					LatteTextureView* l_views[9] = { nullptr };
					for (uint32 i = 0; i < 8; ++i)
						l_views[i] = l_fbo->colorBuffer[i].texture;
					l_views[8] = l_fbo->depthBuffer.texture;
					VKRObjectRenderPass* l_rpB1 = l_fbo->GetRenderPassObj();
					const uint32 l_depthBpp = l_rpB1 ? (uint32)WyVkFormatBpp(l_rpB1->GetDepthFormat()) : 4u;
					for (uint32 a = 0; a < 9; ++a)
					{
						LatteTextureView* l_v = l_views[a];
						if (!l_v || !l_v->baseTexture)
							continue;
						LatteTexture* l_bt = l_v->baseTexture;
						l_rec.texId[a] = (uint64)(uintptr_t)l_bt;
						l_rec.texPhys[a] = (uint32)l_bt->physAddress;
						l_rec.texShape[a] = ((uint32)l_v->firstMip & 0xFFu) |
							(((uint32)l_v->numMip & 0xFFu) << 8) |
							(((uint32)l_v->firstSlice & 0xFFu) << 16) |
							(((uint32)l_v->numSlice & 0xFFu) << 24);
						uint32 l_rlo = 0, l_rhi = 0;
						if (WyPerf_B1TextureViewRange(l_v, l_rlo, l_rhi))
						{
							l_rec.texRangeLo[a] = l_rlo;
							l_rec.texRangeHi[a] = l_rhi;
							l_rec.texRangeKnownMask |= (1u << a);
						}
						else
						{
							l_rec.texRangeUnknownMask |= (1u << a);
						}
						const uint32 l_bpp = (a == 8) ? l_depthBpp : (l_rpB1 ? (uint32)WyVkFormatBpp(l_rpB1->GetColorFormat(a)) : 4u);
						l_rec.attBytes[a] = l_m.area * (uint64)l_bpp;
					}
					uint8 l_alias = 0;
					for (uint32 a = 0; a < 9 && !l_alias; ++a)
					{
						if (!l_rec.texId[a])
							continue;
						const bool l_aKnown = ((l_rec.texRangeKnownMask >> a) & 1u) != 0;
						for (uint32 b = a + 1; b < 9; ++b)
						{
							if (!l_rec.texId[b])
								continue;
							bool l_hit = (l_rec.texId[a] == l_rec.texId[b]);
							if (!l_hit && l_aKnown && ((l_rec.texRangeKnownMask >> b) & 1u) != 0)
							{
								// V3: physical range intersection, not just equal base address.
								l_hit = l_rec.texRangeLo[a] < l_rec.texRangeHi[b] && l_rec.texRangeLo[b] < l_rec.texRangeHi[a];
							}
							if (l_hit)
							{
								l_alias = 1;
								break;
							}
						}
					}
					l_rec.aliasRisk = l_alias;
					WyPerf_B1ShadowRecordPass(l_buf, (uint32)l_slot, l_rec);
				}
			}
		}
		m_gpuPassTsOpen[l_buf] = -1;
	}
	sync_RenderPassStoreTextures(m_state.activeRenderpassFBO);
	m_state.activeRenderpassFBO = nullptr;
	m_state.wyPassDepthReadOnly = false;
	m_state.wyPassHasPartialRenderArea = false;
	m_state.wySubpassPpActive = false;
	m_state.wySubpassPpStage = 0;
	m_state.wySubpassPpSrcParity = 0;
	m_state.wySubpassPpFbo = nullptr;
	m_state.wySubpassPpTarget = nullptr;
	if (m_wySubsetOrigFbo != nullptr)
	{
		m_state.activeFBO = m_wySubsetOrigFbo;
		m_wySubsetOrigFbo = nullptr;
	}
	// OE371: 当前 pass 结束后，先补执行延迟的 clear，再允许调用方开始下一个 pass / copy
	wyFlushDeferredClears();
	// Stage 3 S3-1A: drain deferred streamout copies right after the pass naturally ends.
	if (!m_wyPendingStreamoutCopies.empty())
		wyFlushPendingStreamoutCopies();
	// Stage 3 S3-1B: flush deferred occlusion query copies & resets right after pass end.
	occlusionQuery_notifyAfterEndRenderPass();
	// G-2B Round 4: drain deferred non-active-FBO image copies right after the pass naturally ends.
	if (wyG2BHasPendingCopies())
		wyFlushG2BPendingCopies(nullptr);
	// G-2B Round 4: honor deferred threshold submit right after natural pass end (no mid-pass split).
	if (m_wyPendingThresholdSubmit && wyReason != WyFboBrkSubmit)
	{
		m_wyPendingThresholdSubmit = false;
		if (WyCmdStatsEnabled())
			performanceMonitor.c1SubThr.fetch_add(1, std::memory_order_relaxed);
		G2B::SetSubmitTag("threshold");
		SubmitCommandBuffer();
	}
	// G-2C.3: G-2B queue deliberately survives natural pass end for next-pass loadOp=CLEAR consumption.
}

// Defined in the Common renderer
void LatteDraw_handleSpecialState8_clearAsDepth();

// transfer depth buffer data to color buffer
void VulkanRenderer::draw_handleSpecialState5()
{
	LatteMRT::UpdateCurrentFBO();
	LatteRenderTarget_updateViewport();

	LatteTextureView* colorBuffer = LatteMRT::GetColorAttachment(0);
	LatteTextureView* depthBuffer = LatteMRT::GetDepthAttachment();

	sint32 vpWidth, vpHeight;
	LatteMRT::GetVirtualViewportDimensions(vpWidth, vpHeight);

#ifdef __ANDROID__
	static const bool s_wyCopyDiag4 = []() {
		char l_cp[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.copylog", l_cp) > 0 && l_cp[0] == '1';
	}();
	if (s_wyCopyDiag4)
	{
		static std::atomic<uint32> s_wySp5Log{0};
		const uint32 l_n4 = s_wySp5Log.fetch_add(1);
		if (l_n4 < 24)
			cemuLog_log(LogType::Force, "OE376c origin=Sp5 n={} f={} src={:p} dep={} dst={:p} dep={} sp={:08x} dp={:08x} vp={}x{}",
				l_n4, LatteGPUState.frameCounter, (void*)depthBuffer->baseTexture, (int)depthBuffer->baseTexture->isDepth, (void*)colorBuffer->baseTexture, (int)colorBuffer->baseTexture->isDepth,
				depthBuffer->baseTexture->physAddress, colorBuffer->baseTexture->physAddress, vpWidth, vpHeight);
	}
#endif
	surfaceCopy_copySurfaceWithFormatConversion(
		depthBuffer->baseTexture, depthBuffer->firstMip, depthBuffer->firstSlice,
		colorBuffer->baseTexture, colorBuffer->firstMip, colorBuffer->firstSlice,
		vpWidth, vpHeight);
}

// OE379: gated wall + thread CPU scope accounting for draw staging (debug.andwellu.drawprof=1)
struct WyDpScopeTimer
{
	bool on;
	uint64 t0;
	uint64 c0;
	uint64* accNs;
	uint64* accCpu;
	uint32* accCnt;
	uint32* accFail;
	WyDpScopeTimer(bool enable, uint64* ns, uint64* cpu, uint32* cnt, uint32* fail)
		: on(enable), t0(enable ? PPCTimer_getRawTsc() : 0),
		  c0(enable ? WyPerf_GetThreadCpuNs() : 0), accNs(ns), accCpu(cpu), accCnt(cnt), accFail(fail) {}
	~WyDpScopeTimer()
	{
		if (!on)
			return;
		const uint64 t1 = PPCTimer_getRawTsc();
		const uint64 c1 = WyPerf_GetThreadCpuNs();
		*accNs += t1 - t0;
		(*accCnt)++;
		if (c0 != kWyCpuNsInvalid && c1 != kWyCpuNsInvalid && c1 >= c0)
			*accCpu += c1 - c0;
		else
			(*accFail)++;
	}
};

void WyCpProfAddBegNs(uint64 ns);
bool WyCpProfIsActive();

static inline bool WyBegProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_on = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.begprof", p) > 0 && p[0] == '1';
	}();
	return s_on;
#else
	return false;
#endif
}

struct WyBegProfState
{
	uint32 curFrame{ 0xFFFFFFFFu };
	uint64 wallShd{ 0 }, wallMrt{ 0 }, wallTex{ 0 }, wallTot{ 0 };
	uint64 cpuTot{ 0 };
	uint32 calls{ 0 };
	uint32 maxSingleMs10{ 0 };
	void Flush(uint32 newFrame)
	{
		if (curFrame != 0xFFFFFFFFu && wallTot > 0)
		{
			const double totW = (double)PPCTimer_tscToMicroseconds(wallTot) * 1e-3;
			const double totC = (double)cpuTot * 1e-6;
			if (totW >= 20.0 || (curFrame >= 2750 && curFrame <= 3050 && totW >= 12.0))
			{
				const double shdW = (double)PPCTimer_tscToMicroseconds(wallShd) * 1e-3;
				const double mrtW = (double)PPCTimer_tscToMicroseconds(wallMrt) * 1e-3;
				const double texW = (double)PPCTimer_tscToMicroseconds(wallTex) * 1e-3;
				const double restW = totW - (shdW + mrtW + texW);
				cemuLog_log(LogType::Force,
					"[BEGPROF] f={} calls={} totW={:.2f}ms totC={:.2f}ms | shd={:.2f} mrt={:.2f} tex={:.2f} rest={:.2f}",
					curFrame, calls, totW, totC, shdW, mrtW, texW, restW > 0.0 ? restW : 0.0);
			}
		}
		curFrame = newFrame;
		wallShd = wallMrt = wallTex = wallTot = cpuTot = 0;
		calls = maxSingleMs10 = 0;
	}
};
static thread_local WyBegProfState s_wyBegProf;

// G-2B Round 41 (G28): save/restore DB_DEPTH_CONTROL when WYDRET forces depth/stencil off for color-only FBO merge
static bool s_wyDRetForceDsSaved = false;
static Latte::LATTE_DB_DEPTH_CONTROL s_wyDRetSavedDc{};

void VulkanRenderer::draw_beginSequence()
{
	const bool l_wyBegProf = WyBegProfEnabled();
	if (l_wyBegProf && s_wyBegProf.curFrame != LatteGPUState.frameCounter)
		s_wyBegProf.Flush(LatteGPUState.frameCounter);
	const uint64 l_wyBpWall0 = l_wyBegProf ? PPCTimer_getRawTsc() : 0;
	const uint64 l_wyBpCpu0 = l_wyBegProf ? WyPerf_GetThreadCpuNs() : 0;
	struct WyBpTotGuard
	{
		bool on;
		uint64 w0, c0;
		~WyBpTotGuard()
		{
			if (!on) return;
			const uint64 w1 = PPCTimer_getRawTsc();
			const uint64 c1 = WyPerf_GetThreadCpuNs();
			if (w1 >= w0) s_wyBegProf.wallTot += (w1 - w0);
			if (c0 != kWyCpuNsInvalid && c1 != kWyCpuNsInvalid && c1 >= c0) s_wyBegProf.cpuTot += (c1 - c0);
			s_wyBegProf.calls++;
		}
	} l_wyBpTotGuard{ l_wyBegProf, l_wyBpWall0, l_wyBpCpu0 };

	const bool l_wyCpBegOn = WyCpProfIsActive();
	const uint64 l_wyCpBegT0 = l_wyCpBegOn ? WyPerf_GetThreadCpuNs() : 0;
	struct WyCpBegGuard
	{
		bool on;
		uint64 t0;
		~WyCpBegGuard()
		{
			if (!on) return;
			const uint64 t1 = WyPerf_GetThreadCpuNs();
			if (t0 != kWyCpuNsInvalid && t1 != kWyCpuNsInvalid && t1 >= t0)
				WyCpProfAddBegNs(t1 - t0);
		}
	} l_wyCpBegGuard{ l_wyCpBegOn, l_wyCpBegT0 };
	const bool l_wyDp = WyPerf_DrawProfEnabled();
	WyDpScopeTimer l_wyDpScope(l_wyDp, &performanceMonitor.wyDpBeginNs, &performanceMonitor.wyDpBeginCpuNs, &performanceMonitor.wyDpBeginCnt, &performanceMonitor.wyDpBeginCpuFail);
	uint64 l_wyDpT = l_wyDp ? PPCTimer_getRawTsc() : 0;
	m_state.drawSequenceSkip = false;
	m_state.drawSequenceSkipReason = 0; // OE349o80

	bool streamoutEnable = LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0;

	// update shader state
	const uint64 l_bpShd0 = l_wyBegProf ? PPCTimer_getRawTsc() : 0;
	LatteSHRC_UpdateActiveShaders();
	if (l_wyBegProf) s_wyBegProf.wallShd += (PPCTimer_getRawTsc() - l_bpShd0);
	if (l_wyDp)
	{
		const uint64 l_wyNow = PPCTimer_getRawTsc();
		performanceMonitor.wyDpBeginStageNs[0] += l_wyNow - l_wyDpT;
		l_wyDpT = l_wyNow;
	}
	if (LatteGPUState.activeShaderHasError)
	{
		cemuLog_logDebugOnce(LogType::Force, "Skipping drawcalls due to shader error");
		m_state.drawSequenceSkip = true;
		m_state.drawSequenceSkipReason = 3; // OE349o80 shader error
		performanceMonitor.wySkNoRT++;
		performanceMonitor.wySkTot++;
		cemu_assert_debug(false);
		return;
	}

	// update render target and texture state
	LatteGPUState.requiresTextureBarrier = false;
	while (true)
	{
		LatteGPUState.repeatTextureInitialization = false;
		const uint64 l_bpMrt0 = l_wyBegProf ? PPCTimer_getRawTsc() : 0;
		const bool l_mrtOk = LatteMRT::UpdateCurrentFBO();
		if (l_wyBegProf) s_wyBegProf.wallMrt += (PPCTimer_getRawTsc() - l_bpMrt0);
		if (!l_mrtOk)
		{
			debug_printf("Rendertarget invalid\n");
			m_state.drawSequenceSkip = true;
			m_state.drawSequenceSkipReason = 2; // OE349o80 no/invalid render target
			performanceMonitor.wySkNoRT++;
			performanceMonitor.wySkTot++;
			return; // no render target
		}

		if (!hasValidFramebufferAttached && !streamoutEnable)
		{
			debug_printf("Drawcall with no color buffer or depth buffer attached\n");
			m_state.drawSequenceSkip = true;
			m_state.drawSequenceSkipReason = 2; // OE349o80 no/invalid render target
			performanceMonitor.wySkNoRT++;
			performanceMonitor.wySkTot++;
			return; // no render target
		}
		const uint64 l_bpTex0 = l_wyBegProf ? PPCTimer_getRawTsc() : 0;
		LatteTexture_updateTextures();
		if (l_wyBegProf) s_wyBegProf.wallTex += (PPCTimer_getRawTsc() - l_bpTex0);
		if (!LatteGPUState.repeatTextureInitialization)
			break;
	}
	if (l_wyDp)
	{
		const uint64 l_wyNow = PPCTimer_getRawTsc();
		performanceMonitor.wyDpBeginStageNs[1] += l_wyNow - l_wyDpT;
		l_wyDpT = l_wyNow;
	}

	// apply render target
	LatteMRT::ApplyCurrentState();
	// Generic fail-closed skip for unpresented GamePad DRC-only render targets (debug.andwellu.drcskip=0 opts out).
	if (!streamoutEnable && m_occlusionQueries.list_currentlyActiveQueries.empty() && WyDrcSkip_GlobalAllowed() && m_state.activeFBO)
	{
		CachedFBOVk* l_drcFbo = static_cast<CachedFBOVk*>(m_state.activeFBO);
		bool l_drcEligible = true;
		uint32 l_drcColorCount = 0;
		const uint32 l_fc = LatteGPUState.frameCounter;
		for (uint32 i = 0; i < 8; ++i)
		{
			LatteTextureView* v = l_drcFbo->colorBuffer[i].texture;
			if (!v || !v->baseTexture) continue;
			++l_drcColorCount;
			uint32 l_drcStart = 0, l_drcSize = 0;
			LatteTexture_GetPhysicalRange(v->baseTexture, l_drcStart, l_drcSize);
			if (v->baseTexture->enableReadback || !LatteTexture_IsDrcTrackable(v->baseTexture) ||
				!WyDrcSkip_CanSkipPhys(l_drcStart, l_drcSize, l_fc))
			{
				l_drcEligible = false;
				break;
			}
		}
		if (l_drcEligible && l_drcColorCount > 0 && l_drcFbo->depthBuffer.texture && l_drcFbo->depthBuffer.texture->baseTexture)
		{
			LatteTexture* dt = l_drcFbo->depthBuffer.texture->baseTexture;
			uint32 l_drcStart = 0, l_drcSize = 0;
			LatteTexture_GetPhysicalRange(dt, l_drcStart, l_drcSize);
			if (dt->enableReadback || !LatteTexture_IsDrcTrackable(dt) ||
				!WyDrcSkip_CanSkipPhys(l_drcStart, l_drcSize, l_fc))
				l_drcEligible = false;
		}
		if (l_drcEligible && l_drcColorCount > 0)
		{
			auto* vs = LatteSHRC_GetActiveVertexShader();
			auto* ps = LatteSHRC_GetActivePixelShader();
			auto* gs = LatteSHRC_GetActiveGeometryShader();
			auto* vsVk = (vs && vs->shader) ? static_cast<RendererShaderVk*>(vs->shader) : nullptr;
			auto* psVk = (ps && ps->shader) ? static_cast<RendererShaderVk*>(ps->shader) : nullptr;
			if (!gs && vsVk && vsVk->IsCompiled() && vsVk->HasNoMemorySideEffects() &&
				(!ps || (psVk && psVk->IsCompiled() && psVk->HasNoMemorySideEffects())))
			{
				m_state.drawSequenceSkip = true;
				m_state.drawSequenceSkipReason = 5; // unpresented DRC-only target
				WyDrcSkip_GetState().skipDraws.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			else
			{
				static std::atomic<uint32> s_drcRejLog{ 0 };
				const uint32 ri = s_drcRejLog.fetch_add(1, std::memory_order_relaxed);
				if (ri < 12)
					cemuLog_log(LogType::Force, "WYDRCSKIP rej #{}: f={} gs={} vsComp={} vsNM={} ps={} psComp={} psNM={}",
						ri, l_fc, gs ? 1 : 0, (vsVk && vsVk->IsCompiled()) ? 1 : 0, (vsVk && vsVk->HasNoMemorySideEffects()) ? 1 : 0,
						ps ? 1 : 0, (psVk && psVk->IsCompiled()) ? 1 : 0, (psVk && psVk->HasNoMemorySideEffects()) ? 1 : 0);
			}
		}
	}
	// G-2B Round 31 (G22) + Round 41 (G28): General depth-attachment retention merge.
	// When switching from an open color+depth render pass to a color-only FBO with identical
	// color attachments and extent, retain the open FBO unconditionally. By API semantics,
	// depth/stencil test & write are no-ops when the target FBO has no depth attachment, so we
	// temporarily force Z_ENABLE/Z_WRITE_ENABLE/STENCIL_ENABLE/BACK_STENCIL_ENABLE off for this
	// draw (restored in draw_endSequence), picking/compiling the no-depth pipeline variant and
	// avoid a full GMEM STORE+LOAD split.
	s_wyDRetForceDsSaved = false;
	if (CachedFBOVk* l_prevFbo = m_state.activeRenderpassFBO)
	{
		CachedFBOVk* l_curFbo = m_state.activeFBO;
		if (l_curFbo && l_curFbo != l_prevFbo &&
			l_prevFbo->depthBuffer.texture != nullptr &&
			l_curFbo->depthBuffer.texture == nullptr)
		{
			auto& l_dc = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
			const bool l_dsOff = !l_dc.get_Z_ENABLE() && !l_dc.get_Z_WRITE_ENABLE() &&
				!l_dc.get_STENCIL_ENABLE() && !l_dc.get_BACK_STENCIL_ENABLE();
			const VkExtent2D l_pe = l_prevFbo->GetExtend();
			const VkExtent2D l_ce = l_curFbo->GetExtend();
			if (l_pe.width == l_ce.width && l_pe.height == l_ce.height &&
				!wyHasPendingAttachClear(l_prevFbo->depthBuffer.texture->baseTexture))
			{
				bool l_sameColor = true;
				for (int ci = 0; ci < 8; ++ci)
				{
					if (l_prevFbo->colorBuffer[ci].texture != l_curFbo->colorBuffer[ci].texture)
					{
						l_sameColor = false;
						break;
					}
				}
				if (l_sameColor)
				{
					if (!l_dsOff)
					{
						s_wyDRetSavedDc = l_dc;
						s_wyDRetForceDsSaved = true;
						l_dc.set_Z_ENABLE(false);
						l_dc.set_Z_WRITE_ENABLE(false);
						l_dc.set_STENCIL_ENABLE(false);
						l_dc.set_BACK_STENCIL_ENABLE(false);
					}
					m_state.activeFBO = l_prevFbo;
					static uint64 s_wyDRetCnt = 0;
					static uint64 s_wyDRetForceCnt = 0;
					s_wyDRetCnt++;
					if (!l_dsOff) s_wyDRetForceCnt++;
					if (s_wyDRetCnt <= 4 || (!l_dsOff && s_wyDRetForceCnt <= 8) || (s_wyDRetCnt % 5000) == 0)
						cemuLog_log(LogType::Force, "WYDRET #{}(force={}): f={} kept={}x{} prev={:05x} orig={:05x}",
							s_wyDRetCnt, s_wyDRetForceCnt, LatteGPUState.frameCounter, l_pe.width, l_pe.height,
							(uint32)((uintptr_t)l_prevFbo & 0xFFFFFu), (uint32)((uintptr_t)l_curFbo & 0xFFFFFu));
				}
			}
		}
	}
	if (l_wyDp)
	{
		const uint64 l_wyNow = PPCTimer_getRawTsc();
		performanceMonitor.wyDpBeginStageNs[2] += l_wyNow - l_wyDpT;
		l_wyDpT = l_wyNow;
	}

	// viewport and scissor box
	LatteRenderTarget_updateViewport();
	LatteRenderTarget_updateScissorBox();
	if (l_wyDp)
	{
		const uint64 l_wyNow = PPCTimer_getRawTsc();
		performanceMonitor.wyDpBeginStageNs[3] += l_wyNow - l_wyDpT;
		l_wyDpT = l_wyNow;
	}

	// check for conditions which would turn the drawcalls into no-ops
	bool rasterizerEnable = LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL() == false;

	// GX2SetSpecialState(0, true) enables DX_RASTERIZATION_KILL, but still expects depth writes to happen? -> Research which stages are disabled by DX_RASTERIZATION_KILL exactly
	// for now we use a workaround:
	if (!LatteGPUState.contextNew.PA_CL_VTE_CNTL.get_VPORT_X_OFFSET_ENA())
		rasterizerEnable = true;

	// OE349o80 FIX: the o79 version had no braces here, so wySkRast/wySkTot counted EVERY
	// draw_beginSequence call instead of only the KILL drops. Braced + tagged with a reason.
	if (rasterizerEnable == false && streamoutEnable == false)
	{
		m_state.drawSequenceSkip = true;
		m_state.drawSequenceSkipReason = 1; // DX_RASTERIZATION_KILL
		performanceMonitor.wySkRast++;
		performanceMonitor.wySkTot++;
	}
}

// ---- AndWellU diagnostic: read-only draw-state logger -----------------------------------------------
// Everything in this section only *reads* GX2 registers, emulated memory and already-bound
// renderer objects, then writes to the log. It never modifies pipeline state, bindings, caches,
// command buffers, GPU synchronization or any game-visible behaviour.
static bool DebugPhysReadable(uint32 physAddr, uint32 size)
{
	// Wii U physical map: MEM1 0x00000000+0x02000000, MEM2 0x10000000+0x40000000,
	// FGBUCKET/TILINGAPERTURE 0xE0000000+0x0A000000, MEM1 aperture 0xF4000000+0x02000000
	auto inRange = [](uint32 a, uint32 base, uint32 len) -> bool { return a >= base && (a - base) < len; };
	const uint32 end = physAddr + size;
	if (end < physAddr)
		return false;
	if (inRange(physAddr, 0x00000000, 0x02000000) && inRange(end, 0x00000000, 0x02000000)) return true;
	if (inRange(physAddr, 0x10000000, 0x40000000) && inRange(end, 0x10000000, 0x40000000)) return true;
	if (inRange(physAddr, 0xE0000000, 0x0A000000) && inRange(end, 0xE0000000, 0x0A000000)) return true;
	if (inRange(physAddr, 0xF4000000, 0x02000000) && inRange(end, 0xF4000000, 0x02000000)) return true;
	return false;
}

static float DebugBitsToFloat(uint32 x)
{
	float f;
	memcpy(&f, &x, 4);
	return f;
}

static float DebugHalfToFloat(uint16 h)
{
	const uint32 sign = ((uint32)(h >> 15)) << 31;
	uint32 exp = (h >> 10) & 0x1F;
	uint32 man = h & 0x3FF;
	uint32 out;
	if (exp == 0)
	{
		if (man == 0)
			out = sign;
		else
		{
			exp = 127 - 15 + 1;
			while ((man & 0x400) == 0)
			{
				man <<= 1;
				exp--;
			}
			man &= 0x3FF;
			out = sign | (exp << 23) | (man << 13);
		}
	}
	else if (exp == 31)
		out = sign | 0x7F800000 | (man << 13);
	else
		out = sign | ((exp - 15 + 127) << 23) | (man << 13);
	return DebugBitsToFloat(out);
}

static std::string DebugDecodeAttr(const uint8* p, const LatteParsedFetchShaderAttribute* a)
{
	const uint32 fmt = (uint32)a->format;
	const uint32 endian = (uint32)a->endianSwap;
	auto rd32 = [&](uint32 k) -> uint32 { uint32 x; memcpy(&x, p + k * 4, 4); return endian == 2 ? _swapEndianU32(x) : x; };
	auto rd16 = [&](uint32 k) -> uint16 { uint16 x; memcpy(&x, p + k * 2, 2); return (endian == 1 || endian == 2) ? _swapEndianU16(x) : x; };
	char buf[192];
	std::string s;
	switch (fmt)
	{
	case 0x0E: // 32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g)", DebugBitsToFloat(rd32(0)));
		s = buf;
		break;
	case 0x1E: // 32_32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g,%.4g)", DebugBitsToFloat(rd32(0)), DebugBitsToFloat(rd32(1)));
		s = buf;
		break;
	case 0x30: // 32_32_32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g,%.4g,%.4g)", DebugBitsToFloat(rd32(0)), DebugBitsToFloat(rd32(1)), DebugBitsToFloat(rd32(2)));
		s = buf;
		break;
	case 0x23: // 32_32_32_32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g,%.4g,%.4g,%.4g)", DebugBitsToFloat(rd32(0)), DebugBitsToFloat(rd32(1)), DebugBitsToFloat(rd32(2)), DebugBitsToFloat(rd32(3)));
		s = buf;
		break;
	case 0x1A: // 8_8_8_8
	{
		const uint8* b = p;
		if (a->nfa == 0 && a->isSigned)
			snprintf(buf, sizeof(buf), "sn8(%d,%d,%d,%d)->(%.3f,%.3f,%.3f,%.3f)", (sint8)b[0], (sint8)b[1], (sint8)b[2], (sint8)b[3], (sint8)b[0] / 127.0f, (sint8)b[1] / 127.0f, (sint8)b[2] / 127.0f, (sint8)b[3] / 127.0f);
		else if (a->nfa == 0)
			snprintf(buf, sizeof(buf), "un8(%u,%u,%u,%u)->(%.3f,%.3f,%.3f,%.3f)", b[0], b[1], b[2], b[3], b[0] / 255.0f, b[1] / 255.0f, b[2] / 255.0f, b[3] / 255.0f);
		else
			snprintf(buf, sizeof(buf), "%s8(%u,%u,%u,%u)", a->isSigned ? "s" : "u", b[0], b[1], b[2], b[3]);
		s = buf;
		break;
	}
	case 0x19: // 2_10_10_10
	{
		const uint32 x = rd32(0);
		snprintf(buf, sizeof(buf), "2_10_10_10 raw=%08x -> (%u,%u,%u,%u) / (%.3f,%.3f,%.3f,%.3f)", x, x & 0x3FF, (x >> 10) & 0x3FF, (x >> 20) & 0x3FF, (x >> 30) & 0x3FF,
			(x & 0x3FF) / 1023.0f, ((x >> 10) & 0x3FF) / 1023.0f, ((x >> 20) & 0x3FF) / 1023.0f, ((x >> 30) & 0x3FF) / 3.0f);
		s = buf;
		break;
	}
	case 0x1F: // 16_16_16_16
		snprintf(buf, sizeof(buf), "un16(%u,%u,%u,%u)->(%.4f,%.4f,%.4f,%.4f)", rd16(0), rd16(1), rd16(2), rd16(3), rd16(0) / 65535.0f, rd16(1) / 65535.0f, rd16(2) / 65535.0f, rd16(3) / 65535.0f);
		s = buf;
		break;
	case 0x20: // 16_16_16_16_FLOAT
		snprintf(buf, sizeof(buf), "hf(%.4g,%.4g,%.4g,%.4g)", DebugHalfToFloat(rd16(0)), DebugHalfToFloat(rd16(1)), DebugHalfToFloat(rd16(2)), DebugHalfToFloat(rd16(3)));
		s = buf;
		break;
	default:
		snprintf(buf, sizeof(buf), "raw(%08x %08x %08x %08x)", rd32(0), rd32(1), rd32(2), rd32(3));
		s = buf;
		break;
	}
	return s;
}

static std::string DebugFloats(const float* f, uint32 n)
{
	std::string s;
	char buf[48];
	for (uint32 i = 0; i < n; i++)
	{
		uint32 bits;
		memcpy(&bits, f + i, 4);
		snprintf(buf, sizeof(buf), "%s%.4g@%08x", i ? " " : "", (double)f[i], bits);
		s += buf;
	}
	return s;
}

static std::string DebugDescribeView(LatteTextureView* v)
{
	if (!v)
		return "none";
	LatteTexture* t = v->baseTexture;
	char buf[160];
	snprintf(buf, sizeof(buf), "%08x %dx%dx%d fmt=%04x dim=%d mip=%d/%d slice=%d/%d depth=%d gpuUpd=%d updFrame=%u",
		t->physAddress, t->width, t->height, t->depth, (uint32)t->format, (uint32)t->dim,
		v->firstMip, v->numMip, v->firstSlice, v->numSlice, t->isDepth ? 1 : 0, t->isUpdatedOnGPU ? 1 : 0, t->lastDataUpdateFrameCounter);
	return buf;
}

void VulkanRenderer::g2bLogDraw(uint32 count, uint32 hostIndexCount, uint32 instanceCount, uint32 baseVertex, uint32 primitiveMode, bool indexed, class PipelineInfo* pipeline_info, VkDescriptorSet dsV, VkDescriptorSet dsP, VkDescriptorSet dsG)
{
	if (!G2B::Enabled() || !pipeline_info)
		return;
	G2B::DrawInfo d{};
	d.frame = LatteGPUState.frameCounter;
	d.cmdId = GetCurrentCommandBufferId();
	d.cmdBufIdx = (uint32)m_commandBufferIndex;
	CachedFBOVk* l_fbo = m_state.activeRenderpassFBO;
	VKRObjectRenderPass* l_rp = l_fbo ? l_fbo->GetRenderPassObj() : nullptr;
	d.rp = l_rp ? (uint64_t)(uintptr_t)l_rp->m_renderPass : 0;
	d.fb = (l_fbo && l_fbo->GetFramebufferObj()) ? (uint64_t)(uintptr_t)l_fbo->GetFramebufferObj()->m_frameBuffer : 0;
	d.indexed = indexed ? 1u : 0u;
	d.count = count;
	d.indexCount = hostIndexCount;
	d.instanceCount = instanceCount;
	d.firstIndex = 0;
	d.baseVertex = baseVertex;
	d.prim = primitiveMode;
	d.vsHash = pipeline_info->vertexShader ? pipeline_info->vertexShader->baseHash : 0;
	d.psHash = pipeline_info->pixelShader ? pipeline_info->pixelShader->baseHash : 0;
	d.pipeHash = pipeline_info->stateHash;
	const auto& l_dc = LatteGPUState.contextNew.DB_DEPTH_CONTROL;
	d.depthTest = l_dc.get_Z_ENABLE() != 0;
	d.depthWrite = l_dc.get_Z_WRITE_ENABLE() != 0;
	d.depthCmp = (uint32_t)l_dc.get_Z_FUNC();
	d.stencilTest = (l_dc.get_STENCIL_ENABLE() != 0 || l_dc.get_BACK_STENCIL_ENABLE() != 0) ? 1u : 0u;
	d.stencilWrite = (l_dc.get_STENCIL_ENABLE() != 0 || l_dc.get_BACK_STENCIL_ENABLE() != 0) ? 1u : 0u;
	d.colorWriteMask = LatteGPUState.contextNew.CB_TARGET_MASK.get_MASK();
	d.blendMask = LatteGPUState.contextNew.CB_COLOR_CONTROL.get_BLEND_MASK();
	d.vpX = m_state.currentViewport.x; d.vpY = m_state.currentViewport.y;
	d.vpW = m_state.currentViewport.width; d.vpH = m_state.currentViewport.height;
	d.scX = m_state.currentScissorRect.offset.x; d.scY = m_state.currentScissorRect.offset.y;
	d.scW = m_state.currentScissorRect.extent.width; d.scH = m_state.currentScissorRect.extent.height;
	d.dsV = (uint64_t)(uintptr_t)dsV; d.dsP = (uint64_t)(uintptr_t)dsP; d.dsG = (uint64_t)(uintptr_t)dsG;
	d.dsVCls = G2B::ClassifyDs(d.dsV);
	d.dsPCls = G2B::ClassifyDs(d.dsP);
	d.dsGCls = G2B::ClassifyDs(d.dsG);
	uint32 l_activeVb = 0;
	for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS; ++i)
	{
		VkBuffer l_buf = m_state.currentVertexBinding[i].buffer;
		if (l_buf == VK_NULL_HANDLE)
			l_buf = m_state.wyVertexBoundBuffer[i];
		if (l_buf == VK_NULL_HANDLE)
			continue;
		if (l_activeVb < 4)
		{
			d.vbBuf[l_activeVb] = (uint64_t)(uintptr_t)l_buf;
			d.vbOff[l_activeVb] = m_state.wyVertexBoundValid[i] ? m_state.wyVertexBoundOffset[i] : m_state.currentVertexBinding[i].offset;
		}
		l_activeVb++;
	}
	d.vbN = std::min<uint32>(l_activeVb, 4u);
	if (l_activeVb > 4)
		d.incompleteResourceState = 1;
	if (indexed)
	{
		d.ibBuf = (uint64_t)(uintptr_t)m_state.wyIndexBoundBuffer;
		d.ibOff = m_state.wyIndexBoundOffset;
		if (!d.ibBuf)
			d.incompleteResourceState = 1;
	}
	const VkDescriptorSetInfo* l_ds[3] = { m_state.activeVertexDS, m_state.activePixelDS, m_state.activeGeometryDS };
	for (const VkDescriptorSetInfo* l_d : l_ds)
	{
		if (!l_d)
			continue;
		for (const auto& l_tb : l_d->wyTexBindings)
		{
			if (!l_tb.view || !l_tb.baseTexture)
				continue;
			if (d.sampleN >= G2B::kMaxSamples)
			{
				d.incompleteResourceState = 1;
				break;
			}
			d.sampleBinding[d.sampleN] = l_tb.binding;
			d.sampleView[d.sampleN] = (uint64_t)(uintptr_t)l_tb.imageInfo.imageView;
			d.sampleImg[d.sampleN] = (uint64_t)(uintptr_t)l_tb.baseTexture->GetImageObj()->m_image;
			d.sampleN++;
		}
	}
	if (!l_fbo || !l_rp)
		d.incompleteResourceState = 1;
	else
	{
		for (uint32 i = 0; i < 8; ++i)
		{
			LatteTextureView* l_tv = l_fbo->colorBuffer[i].texture;
			if (!l_tv)
				continue;
			auto* l_iv = l_fbo->GetWyColorBufferImageView(i);
			d.color[i].view = l_iv ? (uint64_t)(uintptr_t)l_iv->m_textureImageView : 0;
			d.color[i].img = (uint64_t)(uintptr_t)static_cast<LatteTextureVk*>(l_tv->baseTexture)->GetImageObj()->m_image;
			d.color[i].fmt = (uint32_t)l_rp->GetColorFormat(i);
			d.nColor = i + 1;
		}
		if (l_fbo->depthBuffer.texture)
		{
			LatteTextureView* l_dv = l_fbo->depthBuffer.texture;
			bool l_hasStc = false;
			auto* l_div = l_fbo->GetWyDepthStencilBufferImageView(l_hasStc);
			d.depth.view = l_div ? (uint64_t)(uintptr_t)l_div->m_textureImageView : 0;
			d.depth.img = (uint64_t)(uintptr_t)static_cast<LatteTextureVk*>(l_dv->baseTexture)->GetImageObj()->m_image;
			d.depth.fmt = (uint32_t)l_rp->GetDepthFormat();
		}
	}
	// R1 does not issue push-constant changes; mark whether setup path used dynamic state (viewport/scissor always set by draw path)
	d.pushConstMarker = 1;
	G2B::Draw(d);
}

extern void WyG2BGetCopyDeferStats(uint64& defCnt, uint64& flCnt, uint64& gdCnt);
extern uint64 WyG2BGetClrDefHitTotal();

// G-2B Round 5/6: frame-wide CP thread profiler (only logs in-game >=200 draws/f, self-stops after 16 lines)
namespace WyCpProf
{
	static uint32 s_linesPrinted = 0;
	static uint32 s_lastFrame = 0;
	static uint32 s_framesAccum = 0;
	static uint64 s_startCpThrNs = 0;
	static uint64 s_firstCnt = 0;
	static uint64 s_contCnt = 0;
	static uint64 s_nsBeg = 0;
	static uint64 s_nsUnif = 0;
	static uint64 s_nsIdx = 0;
	static uint64 s_nsBuf = 0;
	static uint64 s_nsPipe = 0;
	static uint64 s_nsDesc = 0;
	static uint64 s_nsSetRP = 0;
	static uint64 s_nsVkDraw = 0;
	static uint64 s_nsCont = 0;
	static uint64 s_nsEndSeq = 0;
	static uint64 s_nsSubmit = 0;
	static uint64 s_nsCopyClr = 0;
	static uint64 s_nsSurfSync = 0;
	static uint64 s_nsTryRec = 0;
	static uint64 s_nsCpReg = 0;
	static uint64 s_nsCpInd = 0;
	static uint64 s_nsCpDrw = 0;
	static uint64 s_nsBindVb = 0;
	static uint64 s_nsUploadParts = 0;
	static uint64 s_trClean = 0;
	static uint64 s_trMatch = 0;
	static uint64 s_trMis = 0;
	static uint64 s_trMisFast = 0;
	static uint64 s_trCmpBytes = 0;
	static uint64 s_trDrainTsc = 0;
	static uint64 s_trLockTsc = 0;
	static uint64 s_trCmpTsc = 0;
	static uint64 s_trL1Miss = 0;
	static uint64 s_prevCpyDef = 0;
	static uint64 s_prevCpyFl = 0;
	static uint64 s_prevCpyGd = 0;
	static uint64 s_prevClrHit = 0;
	static uint64 s_nsSyncRam = 0;
	static uint64 s_syncRamCnt = 0;
	static uint64 s_syncRamBytes = 0;
	static uint64 s_nsSyncRamChk = 0;
	static inline bool Active()
	{
#ifdef __ANDROID__
		static const bool s_propOn = [] {
			char p[PROP_VALUE_MAX] = {};
			return __system_property_get("debug.andwellu.cpprof", p) > 0 && p[0] == '1';
		}();
		return s_propOn ? (s_linesPrinted < 64) : (s_linesPrinted < 16);
#else
		return s_linesPrinted < 16;
#endif
	}
	struct ScopedAcc
	{
		uint64& dst;
		uint64 t0;
		bool on;
		ScopedAcc(uint64& d, bool enable) : dst(d), t0(enable ? WyPerf_GetThreadCpuNs() : 0), on(enable) {}
		~ScopedAcc()
		{
			if (!on) return;
			const uint64 t1 = WyPerf_GetThreadCpuNs();
			if (t0 != kWyCpuNsInvalid && t1 != kWyCpuNsInvalid && t1 >= t0)
				dst += (t1 - t0);
		}
	};
	static void MaybeReport()
	{
		if (!Active())
			return;
		const uint32 curF = LatteGPUState.frameCounter;
		if (curF == s_lastFrame)
			return;
		s_lastFrame = curF;
		if (s_startCpThrNs == 0)
		{
			s_startCpThrNs = WyPerf_GetThreadCpuNs();
			WyG2BGetCopyDeferStats(s_prevCpyDef, s_prevCpyFl, s_prevCpyGd);
			s_prevClrHit = WyG2BGetClrDefHitTotal();
		}
#ifdef __ANDROID__
		static const uint32 s_reportEvery = [] {
			char p[PROP_VALUE_MAX] = {};
			return (__system_property_get("debug.andwellu.cpprof", p) > 0 && p[0] == '1') ? 30u : 60u;
		}();
		if (++s_framesAccum < s_reportEvery)
			return;
#else
		if (++s_framesAccum < 60)
			return;
#endif
		const uint64 nowNs = WyPerf_GetThreadCpuNs();
		uint64 cDef = 0, cFl = 0, cGd = 0;
		WyG2BGetCopyDeferStats(cDef, cFl, cGd);
		const uint64 curClrHit = WyG2BGetClrDefHitTotal();
		const double invF = 1.0 / (double)s_framesAccum;
		const double dcPerF = (double)(s_firstCnt + s_contCnt) * invF;
		// Only consume the line budget once in-game so boot/menu never starves anchor logs.
		const double l_minDc =
#ifdef __ANDROID__
			([] { char p[PROP_VALUE_MAX] = {}; return (__system_property_get("debug.andwellu.cpprof", p) > 0 && p[0] == '1'); }()) ? 2000.0 :
#endif
			200.0;
		if (dcPerF >= l_minDc)
		{
			const double totMs = (nowNs != kWyCpuNsInvalid && s_startCpThrNs != kWyCpuNsInvalid && nowNs >= s_startCpThrNs)
				? (double)(nowNs - s_startCpThrNs) * 1e-6 * invF : 0.0;
			const double begMs = (double)s_nsBeg * 1e-6 * invF;
			const double unifMs = (double)s_nsUnif * 1e-6 * invF;
			const double idxMs = (double)s_nsIdx * 1e-6 * invF;
			const double bufMs = (double)s_nsBuf * 1e-6 * invF;
			const double pipeMs = (double)s_nsPipe * 1e-6 * invF;
			const double descMs = (double)s_nsDesc * 1e-6 * invF;
			const double rpMs = (double)s_nsSetRP * 1e-6 * invF;
			const double drwMs = (double)s_nsVkDraw * 1e-6 * invF;
			const double contMs = (double)s_nsCont * 1e-6 * invF;
			const double endMs = (double)s_nsEndSeq * 1e-6 * invF;
			const double subMs = (double)s_nsSubmit * 1e-6 * invF;
			const double cpyMs = (double)s_nsCopyClr * 1e-6 * invF;
			const double surfMs = (double)PPCTimer_tscToMicroseconds(s_nsSurfSync) * 1e-3 * invF;
			const double tryRecMs = (double)PPCTimer_tscToMicroseconds(s_nsTryRec) * 1e-3 * invF;
			const double cpRegMs = (double)PPCTimer_tscToMicroseconds(s_nsCpReg) * 1e-3 * invF;
			const double cpIndMs = (double)PPCTimer_tscToMicroseconds(s_nsCpInd) * 1e-3 * invF;
			const double cpDrwMs = (double)PPCTimer_tscToMicroseconds(s_nsCpDrw) * 1e-3 * invF;
			const double trDrMs = (double)PPCTimer_tscToMicroseconds(s_trDrainTsc) * 1e-3 * invF;
			const double trLkMs = (double)PPCTimer_tscToMicroseconds(s_trLockTsc) * 1e-3 * invF;
			const double trCmMs = (double)PPCTimer_tscToMicroseconds(s_trCmpTsc) * 1e-3 * invF;
			const double bVbMs = (double)PPCTimer_tscToMicroseconds(s_nsBindVb) * 1e-3 * invF;
			const double bUpMs = (double)PPCTimer_tscToMicroseconds(s_nsUploadParts) * 1e-3 * invF;
			const double sRamMs = (double)PPCTimer_tscToMicroseconds(s_nsSyncRam) * 1e-3 * invF;
			const double sRamChkMs = (double)PPCTimer_tscToMicroseconds(s_nsSyncRamChk) * 1e-3 * invF;
			// Note: endSeq/setRP may call SubmitCommandBuffer internally; report sub separately and clamp other >= 0.
			const double sumMs = begMs + unifMs + idxMs + bufMs + pipeMs + descMs + rpMs + drwMs + contMs + endMs + cpyMs;
			const double othMs = totMs > sumMs ? (totMs - sumMs) : 0.0;
			cemuLog_log(LogType::Force,
				"WYCPPROF #{}: f={} dc1={:.0f} dcC={:.0f} tot={:.2f}ms/f | beg={:.2f} unif={:.2f} idx={:.2f} buf={:.2f}(vb={:.2f},up={:.2f},sr={:.2f}[chk={:.2f},n={:.1f},KB={:.0f}]) pipe={:.2f} desc={:.2f} setRP={:.2f} vkDrw={:.2f} cont={:.2f} endSeq={:.2f} sub={:.2f} cpy={:.2f} other={:.2f}(surf={:.2f},reg={:.2f},ind={:.2f},drwO={:.2f},tryRec={:.2f}[dr={:.2f},lk={:.2f},cm={:.2f},miss={:.0f},c={:.0f},m={:.0f},x={:.0f},KB={:.0f}]) | dCpyDef={} dCpyFl={} dCpyGd={} dClrHit={}",
				s_linesPrinted, curF, (double)s_firstCnt * invF, (double)s_contCnt * invF, totMs,
				begMs, unifMs, idxMs, bufMs, bVbMs, bUpMs, sRamMs, sRamChkMs, (double)s_syncRamCnt * invF, (double)s_syncRamBytes / 1024.0 * invF,
				pipeMs, descMs, rpMs, drwMs, contMs, endMs, subMs, cpyMs, othMs, surfMs, cpRegMs, cpIndMs, cpDrwMs, tryRecMs,
				trDrMs, trLkMs, trCmMs, (double)s_trL1Miss * invF,
				(double)s_trClean * invF, (double)s_trMatch * invF, (double)s_trMis * invF, (double)s_trCmpBytes / 1024.0 * invF,
				(unsigned long long)(cDef >= s_prevCpyDef ? (cDef - s_prevCpyDef) : 0ull),
				(unsigned long long)(cFl >= s_prevCpyFl ? (cFl - s_prevCpyFl) : 0ull),
				(unsigned long long)(cGd >= s_prevCpyGd ? (cGd - s_prevCpyGd) : 0ull),
				(unsigned long long)(curClrHit >= s_prevClrHit ? (curClrHit - s_prevClrHit) : 0ull));
			s_linesPrinted++;
		}
		s_framesAccum = 0;
		s_startCpThrNs = nowNs;
		s_prevCpyDef = cDef;
		s_prevCpyFl = cFl;
		s_prevCpyGd = cGd;
		s_prevClrHit = curClrHit;
		s_firstCnt = s_contCnt = 0;
		s_nsBeg = s_nsUnif = s_nsIdx = s_nsBuf = s_nsPipe = s_nsDesc = s_nsSetRP = s_nsVkDraw = s_nsCont = s_nsEndSeq = s_nsSubmit = s_nsCopyClr = 0;
		s_nsSurfSync = s_nsTryRec = s_nsBindVb = s_nsUploadParts = 0;
		s_nsSyncRam = s_syncRamCnt = s_syncRamBytes = s_nsSyncRamChk = 0;
		s_nsCpReg = s_nsCpInd = s_nsCpDrw = 0;
		s_trClean = s_trMatch = s_trMis = s_trMisFast = s_trCmpBytes = 0;
		s_trDrainTsc = s_trLockTsc = s_trCmpTsc = s_trL1Miss = 0;
	}
}

bool WyCpProfIsActive()
{
	return WyCpProf::Active();
}

void WyCpProfAddBegNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsBeg += ns;
}

void WyCpProfAddSubmitNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsSubmit += ns;
}

void WyCpProfAddCopyClrNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsCopyClr += ns;
}

void WyCpProfAddSurfSyncNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsSurfSync += ns;
}

void WyCpProfAddTryRecNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsTryRec += ns;
}

void WyCpProfAddCpRegNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsCpReg += ns;
}

void WyCpProfAddCpIndNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsCpInd += ns;
}

void WyCpProfAddCpDrwNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsCpDrw += ns;
}

void WyCpProfAddTryRecStats(uint32 clean, uint32 match, uint32 mis, uint32 misFast, uint64 cmpBytes)
{
	if (WyCpProf::Active())
	{
		WyCpProf::s_trClean += clean;
		WyCpProf::s_trMatch += match;
		WyCpProf::s_trMis += mis;
		WyCpProf::s_trMisFast += misFast;
		WyCpProf::s_trCmpBytes += cmpBytes;
	}
}

void WyCpProfAddTryRecPhases(uint64 drainTsc, uint64 lockTsc, uint64 cmpTsc, uint32 l1Miss)
{
	if (WyCpProf::Active())
	{
		WyCpProf::s_trDrainTsc += drainTsc;
		WyCpProf::s_trLockTsc += lockTsc;
		WyCpProf::s_trCmpTsc += cmpTsc;
		WyCpProf::s_trL1Miss += l1Miss;
	}
}

void WyCpProfAddBindVbNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsBindVb += ns;
}

void WyCpProfAddUploadPartsNs(uint64 ns)
{
	if (WyCpProf::Active())
		WyCpProf::s_nsUploadParts += ns;
}

void WyCpProfAddSyncRam(uint64 totalTsc, uint64 chkTsc, uint64 bytes)
{
	if (WyCpProf::Active())
	{
		WyCpProf::s_nsSyncRam += totalTsc;
		WyCpProf::s_nsSyncRamChk += chkTsc;
		WyCpProf::s_syncRamCnt++;
		WyCpProf::s_syncRamBytes += bytes;
	}
}

void VulkanRenderer::draw_execute_first(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext)
{
	const bool l_wyDp = WyPerf_DrawProfEnabled();
	const bool l_wyCpP = WyCpProf::Active();
	if (l_wyCpP)
	{
		WyCpProf::s_firstCnt++;
		WyCpProf::MaybeReport();
	}
	const bool l_wyFirstT = WyPerf_DrawFirstTimerEnabled() || l_wyDp; // OE381r: gate draw_execute_first dcSubStage[0..4] timers
	if (m_state.drawSequenceSkip)
	{
		// OE349o80: count the draws we really drop, split by reason, remember the largest one
		if (m_state.drawSequenceSkipReason == 1) { performanceMonitor.wyK0N++; performanceMonitor.wyK0V += count; }
		else if (m_state.drawSequenceSkipReason == 2) performanceMonitor.wyK2N++;
		if (count > performanceMonitor.wySkMaxN)
		{
			performanceMonitor.wySkMaxN = count;
			performanceMonitor.wySkMaxPrim = (uint32)LatteGPUState.contextRegister[mmVGT_PRIMITIVE_TYPE];
			performanceMonitor.wySkMaxReason = m_state.drawSequenceSkipReason;
			performanceMonitor.wySkMaxFbo = m_state.activeFBO;
			LatteDecompilerShader* wvs = LatteSHRC_GetActiveVertexShader();
			LatteDecompilerShader* wps = LatteSHRC_GetActivePixelShader();
			performanceMonitor.wySkMaxVs = wvs ? (uint64)wvs->baseHash : 0;
			performanceMonitor.wySkMaxPs = wps ? (uint64)wps->baseHash : 0;
		}
		return;
	}

	// OE349o81: bucket every draw that is NOT dropped by its active FBO, per frame.
	if (WyPerf_FPSTraceEnabled())
	{
		auto& pm = performanceMonitor;
		pm.wyPfDc++;
		pm.wyPfVtx += count;
		void* wyF = (void*)m_state.activeFBO;
		uint32 wyI = 0;
		for (; wyI < pm.wyPfFN && wyI < 24; wyI++)
			if (pm.wyPfFbo[wyI] == wyF)
				break;
		if (wyI == pm.wyPfFN)
		{
			if (wyI < 24)
			{
				pm.wyPfFbo[wyI] = wyF;
				pm.wyPfFN++;
			}
			else
			{
				pm.wyPfFOvf++;
				wyI = 23; // lump the overflow into the last bucket
			}
		}
		pm.wyPfFboN[wyI]++;
		pm.wyPfFboV[wyI] += count;
	}

	// fast clear color as depth
	if (LatteGPUState.contextNew.GetSpecialStateValues()[8] != 0)
	{
		performanceMonitor.wySp8++; // OE349o80
		LatteDraw_handleSpecialState8_clearAsDepth();
		return;
	}
	else if (LatteGPUState.contextNew.GetSpecialStateValues()[5] != 0)
	{
		performanceMonitor.wySp5++; // OE349o80
		draw_handleSpecialState5();
		return;
	}

	// prepare streamout
	m_streamoutState.verticesPerInstance = count;
	LatteStreamout_PrepareDrawcall(count, instanceCount);
	const uint64 wyT0 = l_wyFirstT ? PPCTimer_getRawTsc() : 0; // OE345 / OE381r
	const uint64 wyCpT0 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;

	// update uniform vars
	LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();

	if (vertexShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, vertexShader, s_vkUniformDataVS);
	if (pixelShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, pixelShader, s_vkUniformDataPS);
	if (geometryShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, geometryShader, s_vkUniformDataGS);
	// store where the read pointer should go after command buffer execution
	m_cmdBufferUniformRingbufIndices[m_commandBufferIndex] = m_uniformVarBufferWriteIndex;

	const uint64 wyT1 = l_wyFirstT ? PPCTimer_getRawTsc() : 0;
	const uint64 wyCpT1 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;
	if (l_wyCpP && wyCpT1 >= wyCpT0) WyCpProf::s_nsUnif += wyCpT1 - wyCpT0;
	performanceMonitor.dcSubStageNs[0] += wyT1 - wyT0; // OE345 uniform vars
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[0] += wyT1 - wyT0;
	// process index data
	const LattePrimitiveMode primitiveMode = static_cast<LattePrimitiveMode>(LatteGPUState.contextRegister[mmVGT_PRIMITIVE_TYPE]);

	Renderer::INDEX_TYPE hostIndexType;
	uint32 hostIndexCount;
	uint32 indexMax = 0;
	Renderer::IndexAllocation indexAllocation;
	LatteIndices_decode(memory_getPointerFromVirtualOffset(indexDataMPTR), indexType, count, primitiveMode, indexMax, hostIndexType, hostIndexCount, indexAllocation);
	VKRSynchronizedHeapAllocator::AllocatorReservation* indexReservation = (VKRSynchronizedHeapAllocator::AllocatorReservation*)indexAllocation.rendererInternal;
	// update index binding
	if (hostIndexType != INDEX_TYPE::NONE)
	{
		uint32 indexBufferIndex = indexReservation->bufferIndex;
		uint32 indexBufferOffset = indexReservation->bufferOffset;
		if (m_state.activeIndexBufferOffset != indexBufferOffset || m_state.activeIndexBufferIndex != indexBufferIndex || m_state.activeIndexType != hostIndexType)
		{
			m_state.activeIndexType = hostIndexType;
			m_state.activeIndexBufferOffset = indexBufferOffset;
			m_state.activeIndexBufferIndex = indexBufferIndex;
			VkIndexType vkType;
			if (hostIndexType == INDEX_TYPE::U16)
				vkType = VK_INDEX_TYPE_UINT16;
			else if (hostIndexType == INDEX_TYPE::U32)
				vkType = VK_INDEX_TYPE_UINT32;
			else
				cemu_assert(false);
			vkCmdBindIndexBuffer(m_state.currentCommandBuffer, indexReservation->vkBuffer, indexBufferOffset, vkType);
			// AndWellU: shadow-record for buffer_wyRebindIfOrphaned() (mid-draw submit repair)
			m_state.wyIndexBoundBuffer = indexReservation->vkBuffer;
			m_state.wyIndexBoundOffset = indexBufferOffset;
			m_state.wyIndexBoundBufferIndex = indexBufferIndex;
			m_state.wyIndexBoundType = vkType;
			m_state.wyIndexBindGen = m_state.wyBindGeneration;
			m_state.wyIndexBindValid = true;
			m_state.wyIndexBoundGuestAddr = indexDataMPTR;
			m_state.wyIndexBoundGuestSize = (uint32)count * 4u;
		}
	}

	const uint64 wyT2 = l_wyFirstT ? PPCTimer_getRawTsc() : 0;
	const uint64 wyCpT2 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;
	if (l_wyCpP && wyCpT2 >= wyCpT1) WyCpProf::s_nsIdx += wyCpT2 - wyCpT1;
	performanceMonitor.dcSubStageNs[1] += wyT2 - wyT1; // OE345 index decode+bind
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[1] += wyT2 - wyT1;
	if (m_useHostMemoryForCache)
	{
		// direct memory access (Wii U memory space imported as a Vulkan buffer), update buffer bindings
		draw_updateVertexBuffersDirectAccess();
		LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
		if (vertexShader)
			draw_updateUniformBuffersDirectAccess(vertexShader, mmSQ_VTX_UNIFORM_BLOCK_START, LatteConst::ShaderType::Vertex);
		LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();
		if (geometryShader)
			draw_updateUniformBuffersDirectAccess(geometryShader, mmSQ_GS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Geometry);
		LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
		if (pixelShader)
			draw_updateUniformBuffersDirectAccess(pixelShader, mmSQ_PS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Pixel);
	}
	else
	{
		// synchronize vertex and uniform cache and update buffer bindings
		uint8 stageUniformModifiedMask = 0;
		LatteBufferCache_Sync(indexMax + baseVertex, baseInstance, instanceCount, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, stageUniformModifiedMask);
	}

	const uint64 wyT3 = l_wyFirstT ? PPCTimer_getRawTsc() : 0;
	const uint64 wyCpT3 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;
	if (l_wyCpP && wyCpT3 >= wyCpT2) WyCpProf::s_nsBuf += wyCpT3 - wyCpT2;
	performanceMonitor.dcSubStageNs[2] += wyT3 - wyT2; // OE345 vertex/uniform buffer access
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[2] += wyT3 - wyT2;
	wyTrySubsetFboStayInPass();
	PipelineInfo* pipeline_info = draw_getOrCreateGraphicsPipeline(count);
	m_state.activePipelineInfo = pipeline_info;
	debug_recordDrawcall();
	{
		static std::atomic<uint32> s_drawLogCount{0};
		uint32 drawIndex = s_drawLogCount.fetch_add(1, std::memory_order_relaxed);
		s_currentDrawIndex.store(drawIndex, std::memory_order_relaxed);
		LatteTextureView* trackC0 = LatteMRT::GetColorAttachment(0);
		bool padHasPixelShader = pipeline_info->pixelShader != nullptr;
		bool padClearShader = padHasPixelShader && pipeline_info->pixelShader->baseHash == 0xd2a97b2fb99411a5ULL;
		if (trackC0 && trackC0->baseTexture->physAddress == 0xF4FF1800 && (count > 3 || (padHasPixelShader && !padClearShader)))
			s_padContentDrawIndex.store(drawIndex);
		if (trackC0 && trackC0->baseTexture->physAddress == 0xF4FF1800)
			LatteRenderTarget_setPadSurfacePhys(0xF4FF1800);
		if (trackC0 && trackC0->baseTexture->width >= 1920 && trackC0->baseTexture->height >= 1080 &&
			(uint32)trackC0->baseTexture->format == 0x001A && trackC0->baseTexture->physAddress != 0xF4000800 &&
			!trackC0->baseTexture->isDepth && !padClearShader)
		{
			LatteRenderTarget_setLastTVColorPhys(trackC0->baseTexture->physAddress);
			s_lastTVDrawIndex.store(drawIndex);
			LatteTC_MarkTextureStillInUse(trackC0->baseTexture);
		}
		DebugLastDrawcall& rec = m_lastDrawcalls[(m_lastDrawcallIndex + (uint32)m_lastDrawcalls.size() - 1) % (uint32)m_lastDrawcalls.size()];
		rec.vertexShaderHash = pipeline_info->vertexShader ? pipeline_info->vertexShader->baseHash : 0;
		rec.pixelShaderHash = pipeline_info->pixelShader ? pipeline_info->pixelShader->baseHash : 0;
		rec.vertexCount = count;
		rec.instanceCount = instanceCount;
		rec.baseVertex = (sint32)baseVertex;
		rec.baseInstance = (sint32)baseInstance;
		rec.primitiveMode = (uint32)primitiveMode;
	}

	const uint64 wyT4 = l_wyFirstT ? PPCTimer_getRawTsc() : 0;
	const uint64 wyCpT4 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;
	if (l_wyCpP && wyCpT4 >= wyCpT3) WyCpProf::s_nsPipe += wyCpT4 - wyCpT3;
	performanceMonitor.dcSubStageNs[3] += wyT4 - wyT3; // OE345 pipeline+debug record+pad track
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[3] += wyT4 - wyT3;
	auto vkObjPipeline = pipeline_info->m_vkrObjPipeline;
	if (vkObjPipeline->GetPipeline() == VK_NULL_HANDLE)
	{
		// invalid/uninitialized pipeline
		m_state.activeVertexDS = nullptr;
		m_state.drawSequenceSkip = true;
		m_state.drawSequenceSkipReason = 4; // OE349o80 pipeline handle not ready
		performanceMonitor.wySkPipe++;
		performanceMonitor.wyK1N++;
		performanceMonitor.wySkTot++;
		return;
	}

	VkDescriptorSetInfo *vertexDS = nullptr, *pixelDS = nullptr, *geometryDS = nullptr;
	draw_prepareDescriptorSets(pipeline_info, vertexDS, pixelDS, geometryDS);
	m_state.activeVertexDS = vertexDS;
	m_state.activePixelDS = pixelDS;
	m_state.activeGeometryDS = geometryDS;
	m_state.descriptorSetsChanged = true;

	VkDescriptorSet pixelSetOverride = VK_NULL_HANDLE;
	VkDescriptorSet pixelSetMirrorOverride = VK_NULL_HANDLE;
	bool l_pixelOverrideIsPp = false;
	LatteTextureVk* l_wyDeferSubpassPpTex = nullptr;
	VkDescriptorSet vertexSetOverride = VK_NULL_HANDLE;
	VkDescriptorSet geometrySetOverride = VK_NULL_HANDLE;
	m_state.wyFirstDrawUsesPp = false;
	if (m_state.wySubpassPpActive && (m_state.wySubpassPpStage == 1 || m_state.activeFBO != m_state.wySubpassPpFbo || m_state.activeGeometryDS != nullptr))
		draw_endRenderPass(WyFboBrkSetSwitch);

	// Temporarily expose first-draw params so wy_tryFsOvwPingPong can prove full-RT overwrite before SelfSnap.
	m_wyFirstDrawInfo.valid = true;
	m_wyFirstDrawInfo.baseVertex = baseVertex;
	m_wyFirstDrawInfo.baseInstance = baseInstance;
	m_wyFirstDrawInfo.instanceCount = instanceCount;
	m_wyFirstDrawInfo.count = count;
	m_wyFirstDrawInfo.indexType = hostIndexType;
	m_wyFirstDrawInfo.hostIndexCount = hostIndexCount;
	m_wyFirstDrawInfo.hostIndexMem = indexAllocation.mem;
	m_wyFirstDrawInfo.primitiveMode = primitiveMode;
	m_wyFirstDrawInfo.hasPixelShadowOverride = false;
	m_wyFirstDrawInfo.useMirrorVS = false;
	m_wyFirstDrawInfo.dynamicOffsetsVS = nullptr;
	m_wyFirstDrawInfo.numDynOffsetsVS = 0;

	// AndWellU: flush any deferred same-phys RT sync for textures sampled by this draw (or not cb0).
	if (LatteTexture_HasAnyDeferredRtSync())
	{
		LatteTexture* cb0 = (m_state.activeFBO && m_state.activeFBO->colorBuffer[0].texture) ? m_state.activeFBO->colorBuffer[0].texture->baseTexture : nullptr;
		LatteTexture_FlushAllDeferredRtSyncs(cb0);
		if (cb0 && cb0->wySyncDeferred)
		{
			const VkDescriptorSetInfo* dsArr[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
			bool cb0Sampled = false;
			for (const auto* d : dsArr)
			{
				if (!d) continue;
				for (const auto& tb : d->wyTexBindings)
					if (tb.baseTexture == cb0) { cb0Sampled = true; break; }
				if (cb0Sampled) break;
			}
			if (cb0Sampled)
				LatteTexture_FlushDeferredRtSync(cb0);
		}
	}
	// AndWellU: pixel stage self-dependency handling.
	// - color self-dep -> try zero-copy fsovw ping-pong first, else legacy snapshot path;
	// - depth self-dep -> cached depth720 shadow path (reuses snapshots until the depth is written again).
	s_wyHasCachedPixelSelfDep = false;
	if (pixelDS && m_state.activeFBO && !UseAttachmentFeedbackLoop())
	{
		auto selfDep = m_state.activeFBO->CheckForSelfDependency(nullptr, nullptr, pixelDS);
		s_wyHasCachedPixelSelfDep = true;
		s_wyCachedPixelSelfDepFbo = m_state.activeFBO;
		s_wyCachedPixelSelfDepDs = pixelDS;
		s_wyCachedPixelSelfDepMask = selfDep;
		if ((selfDep.aspectMaskFlags & VK_IMAGE_ASPECT_COLOR_BIT) != 0)
		{
			LatteTextureVk* selfTex = nullptr;
			for (auto& tb : pixelDS->wyTexBindings)
			{
				if (!tb.baseTexture)
					continue;
				for (auto& cb : m_state.activeFBO->colorBuffer)
				{
					if (cb.texture && static_cast<LatteTextureVk*>(cb.texture->baseTexture) == tb.baseTexture)
					{
						selfTex = tb.baseTexture;
						break;
					}
				}
				if (selfTex)
					break;
			}
			if (selfTex)
			{
				if (((m_state.wySubpassPpActive && m_state.wySubpassPpStage == 0 &&
					  m_state.activeFBO == m_state.wySubpassPpFbo && selfTex == m_state.wySubpassPpTarget) ||
					 (m_wySubpassReorderDeferred &&
					  m_state.activeFBO == m_wySubpassReorderFbo && selfTex == m_wySubpassReorderTarget)) &&
					!m_state.activeGeometryDS)
				{
					l_wyDeferSubpassPpTex = selfTex;
				}
				else
				{
					if (m_state.wySubpassPpActive)
						draw_endRenderPass(WyFboBrkSelfSnap);
					pixelSetOverride = wy_resolveColorReadOnlyShadow(pixelDS);
					if (pixelSetOverride == VK_NULL_HANDLE)
					{
						pixelSetOverride = wy_tryFsOvwPingPong(pixelDS, selfTex, pixelSetMirrorOverride);
						if (pixelSetOverride != VK_NULL_HANDLE)
						{
							l_pixelOverrideIsPp = true;
						}
						else
						{
							if (selfTex->WyIsPpAltActive())
								wyPpMaterialize(selfTex);
							pixelSetOverride = wy_getSelfFeedbackSnapshotDS(pixelDS, selfTex);
						}
					}
				}
			}
		}
		else if (WyPerf_Depth720CopyEnabled() && !(wyDepthReadOnlyPassEnabled() && UseG2BOptLayout() && !m_featureControl.deviceExtensions.dynamic_rendering))
		{
			// OE382: D32 single-mip/slice, no-alias, read-only depth shadow; skipped when generic read-only depth pass is active.
			pixelSetOverride = wy_resolveDepth720Shadow(pixelDS);
		}
	}
	m_wyFirstDrawInfo.valid = false;
	const uint64 l_wyDpT5 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[4] += l_wyDpT5 - wyT4;

	// OE349o67c: resolve dynamic offsets BEFORE draw_setRenderPass(). With the ring active a
	// failing uniform resolve runs wyRingFillUniform() which ends the currently open render
	// pass; doing that after setRenderPass would end the pass opened FOR THIS DRAW and leave
	// the vkCmdDraw outside any render pass (lost output -> corrupted frame).
	uint32_t dynamicOffsets[17 * 2];
	uint32_t dynamicOffsetsG[17];
	sint32 numDynOffsetsVS = 0;
	sint32 numDynOffsetsPS = 0;
	sint32 numDynOffsetsG = 0;
	bool useMirrorVS = false, useMirrorPS = false, useMirrorG = false;
	s_wyPixelOverrideThisDraw = (pixelSetOverride != VK_NULL_HANDLE);
	if (vertexDS && pixelDS)
	{
		useMirrorVS = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsetsVS, pipeline_info, vertexDS);
		useMirrorPS = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets + numDynOffsetsVS, numDynOffsetsPS, pipeline_info, pixelDS);
	}
	else if (vertexDS)
	{
		useMirrorVS = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsetsVS, pipeline_info, vertexDS);
	}
	else if (pixelDS)
	{
		useMirrorPS = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets, numDynOffsetsPS, pipeline_info, pixelDS);
	}
	if (geometryDS)
		useMirrorG = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, dynamicOffsetsG, numDynOffsetsG, pipeline_info, geometryDS);
	WyDiagMarkDrawDS(vertexDS);
	WyDiagMarkDrawDS(pixelDS);
	WyDiagMarkDrawDS(geometryDS);
	if (l_wyDeferSubpassPpTex != nullptr)
	{
		if (!m_state.wySubpassPpActive && m_wySubpassReorderDeferred)
		{
			const int curParity = l_wyDeferSubpassPpTex->WyIsPpAltActive() ? 1 : 0;
			wySubpassReorderTryMergeWithFlip(m_state.activeFBO, l_wyDeferSubpassPpTex, curParity);
		}
		if (m_state.wySubpassPpActive && m_state.wySubpassPpStage == 0 &&
			wySubpassPpTryFlipDraw(pipeline_info, vertexDS, pixelDS, l_wyDeferSubpassPpTex,
				dynamicOffsets, numDynOffsetsVS, useMirrorVS,
				dynamicOffsets + numDynOffsetsVS, numDynOffsetsPS, useMirrorPS,
				hostIndexType, hostIndexCount, indexAllocation.mem, count, instanceCount, baseVertex, baseInstance, primitiveMode))
		{
			m_wyPrevVertexShadowBound = false;
			m_wyPrevPixelShadowBound = false;
			if (l_wyCpP)
			{
				const uint64 wyCpEnd = WyPerf_GetThreadCpuNs();
				if (wyCpEnd >= wyCpT4) WyCpProf::s_nsVkDraw += wyCpEnd - wyCpT4;
			}
			return;
		}
		if (m_state.wySubpassPpActive)
			draw_endRenderPass(WyFboBrkSelfSnap);
		m_wyFirstDrawInfo.valid = true;
		m_wyFirstDrawInfo.baseVertex = baseVertex;
		m_wyFirstDrawInfo.baseInstance = baseInstance;
		m_wyFirstDrawInfo.instanceCount = instanceCount;
		m_wyFirstDrawInfo.count = count;
		m_wyFirstDrawInfo.indexType = hostIndexType;
		m_wyFirstDrawInfo.hostIndexCount = hostIndexCount;
		m_wyFirstDrawInfo.hostIndexMem = indexAllocation.mem;
		m_wyFirstDrawInfo.primitiveMode = primitiveMode;
		m_wyFirstDrawInfo.hasPixelShadowOverride = false;
		m_wyFirstDrawInfo.useMirrorVS = useMirrorVS;
		m_wyFirstDrawInfo.dynamicOffsetsVS = dynamicOffsets;
		m_wyFirstDrawInfo.numDynOffsetsVS = numDynOffsetsVS;
		pixelSetOverride = wy_tryFsOvwPingPong(pixelDS, l_wyDeferSubpassPpTex, pixelSetMirrorOverride);
		if (pixelSetOverride != VK_NULL_HANDLE)
		{
			l_pixelOverrideIsPp = true;
		}
		else
		{
			if (l_wyDeferSubpassPpTex->WyIsPpAltActive())
				wyPpMaterialize(l_wyDeferSubpassPpTex);
			pixelSetOverride = wy_getSelfFeedbackSnapshotDS(pixelDS, l_wyDeferSubpassPpTex);
		}
		m_wyFirstDrawInfo.valid = false;
		s_wyPixelOverrideThisDraw = (pixelSetOverride != VK_NULL_HANDLE);
	}
	// Atomic fallback: if the uniform path ends up selecting the normal mirror descriptor while the
	// depth shadow has no mirror variant, cancel the shadow override BEFORE draw_setRenderPass so
	// the original self-dependency split/barrier path is restored for this draw.
	if (m_wyDepthShadowTarget != nullptr && useMirrorPS &&
		(!pixelDS || pixelDS->wyShadowMirrorDS == VK_NULL_HANDLE))
	{
		m_wyDepthShadowTarget = nullptr;
		pixelSetOverride = VK_NULL_HANDLE;
		s_wyPixelOverrideThisDraw = false;
	}
	if (m_wyColorShadowTargetCount > 0 && useMirrorPS &&
		(!pixelDS || pixelDS->wyShadowMirrorDS == VK_NULL_HANDLE))
	{
		m_wyColorShadowTargetCount = 0;
		pixelSetOverride = VK_NULL_HANDLE;
		s_wyPixelOverrideThisDraw = false;
	}
	auto wyRequireShadowMirror = [&](VkDescriptorSetInfo* ds, VkDescriptorSet ov, bool useMirror)
	{
		if (ov == VK_NULL_HANDLE || !useMirror)
			return;
		if (ds && ds->wyShadowMirrorDS != VK_NULL_HANDLE)
			return;
		performanceMonitor.wyOptSelfDepUnsafe++;
		std::string l_msg = fmt::format("OE403: shadow descriptor has no mirror variant (stage={})", ds ? (uint32)ds->shaderType : 0u);
		cemuLog_log(LogType::Force, "{}", l_msg.c_str());
		UnrecoverableError(l_msg.c_str());
	};
	// Copilot V3.2 blocker 3: never bind a non-mirror shadow descriptor with mirror-buffer offsets.
	wyRequireShadowMirror(vertexDS, vertexSetOverride, useMirrorVS);
	wyRequireShadowMirror(geometryDS, geometrySetOverride, useMirrorG);
	if (!l_pixelOverrideIsPp)
		wyRequireShadowMirror(pixelDS, pixelSetOverride, useMirrorPS);
	else if (useMirrorPS && pixelSetMirrorOverride == VK_NULL_HANDLE)
	{
		cemuLog_log(LogType::Force, "OE403: missing pp read mirror descriptor set");
		UnrecoverableError("OE403: missing pp read mirror descriptor set");
	}
	m_wyPrevDrawUsedDepthShadow = (m_wyDepthShadowTarget != nullptr);
	m_wyPrevDrawUsedColorShadow = (m_wyColorShadowTargetCount > 0);

	// Resolve pp-alt descriptor overrides before draw_setRenderPass(): if an alt descriptor cannot
	// be built, wyResolvePpAltDS materializes the texture which ends the current render pass. Doing
	// that after the pass for this draw was opened would leave vkCmdDraw outside any render pass.
	VkDescriptorSet l_wyPpAltV = VK_NULL_HANDLE, l_wyPpAltP = VK_NULL_HANDLE, l_wyPpAltG = VK_NULL_HANDLE;
	if (LatteTextureVk::s_wyAnyPpAltActiveCount.load(std::memory_order_relaxed) > 0)
	{
		if (vertexDS && vertexSetOverride == VK_NULL_HANDLE)
			l_wyPpAltV = wyResolvePpAltDS(vertexDS, useMirrorVS, true);
		if (pixelDS && pixelSetOverride == VK_NULL_HANDLE)
			l_wyPpAltP = wyResolvePpAltDS(pixelDS, useMirrorPS, true);
		if (geometryDS && geometrySetOverride == VK_NULL_HANDLE)
			l_wyPpAltG = wyResolvePpAltDS(geometryDS, useMirrorG, true);
	}

	// OE375: orphaned vertex binds must be re-resolved before draw_setRenderPass(): resolving may spill
	buffer_wyPrepareOrphanedRebind();
	const uint64 wyCpT5 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;
	if (l_wyCpP && wyCpT5 >= wyCpT4) WyCpProf::s_nsDesc += wyCpT5 - wyCpT4;
	const uint64 l_wyDpT6 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[5] += l_wyDpT6 - l_wyDpT5;
	// G-2B Round 46: 1-shot check at f=6402 whether f4f61800 is sampled by any pixel shader
	if (LatteGPUState.frameCounter == 6402 && pixelDS)
	{
		for (const auto& l_tb : pixelDS->wyTexBindings)
		{
			if (l_tb.baseTexture && l_tb.baseTexture->physAddress == 0xF4F61800u)
			{
				s_wyF4f6SampleHits++;
				if (s_wyF4f6SampleHits <= 6)
				{
					const VkExtent2D l_ce = m_state.activeFBO ? m_state.activeFBO->GetExtend() : VkExtent2D{0,0};
					const uint32 l_c0p = (m_state.activeFBO && m_state.activeFBO->colorBuffer[0].texture && m_state.activeFBO->colorBuffer[0].texture->baseTexture) ? m_state.activeFBO->colorBuffer[0].texture->baseTexture->physAddress : 0;
					cemuLog_log(LogType::Force, "WY_SAMP_F4F6 #{}: f=6402 dst={}x{} c0={:08x} fbo={:05x}",
						s_wyF4f6SampleHits, l_ce.width, l_ce.height, l_c0p, (uint32)((uintptr_t)m_state.activeFBO & 0xFFFFFu));
				}
				break;
			}
		}
	}
	else if (!s_wyF4f6SumPrinted && LatteGPUState.frameCounter > 6402)
	{
		s_wyF4f6SumPrinted = true;
		cemuLog_log(LogType::Force, "WY_SAMP_F4F6_SUM: totalHits={} (in f=6402)", s_wyF4f6SampleHits);
	}
	m_wyFirstDrawInfo.valid = true;
	m_wyFirstDrawInfo.baseVertex = baseVertex;
	m_wyFirstDrawInfo.baseInstance = baseInstance;
	m_wyFirstDrawInfo.instanceCount = instanceCount;
	m_wyFirstDrawInfo.count = count;
	m_wyFirstDrawInfo.indexType = hostIndexType;
	m_wyFirstDrawInfo.hostIndexCount = hostIndexCount;
	m_wyFirstDrawInfo.hostIndexMem = indexAllocation.mem;
	m_wyFirstDrawInfo.primitiveMode = primitiveMode;
	m_wyFirstDrawInfo.hasPixelShadowOverride = (pixelSetOverride != VK_NULL_HANDLE);
	m_wyFirstDrawInfo.useMirrorVS = useMirrorVS;
	m_wyFirstDrawInfo.dynamicOffsetsVS = dynamicOffsets;
	m_wyFirstDrawInfo.numDynOffsetsVS = numDynOffsetsVS;
	if (m_wySubpassReorderDeferred)
	{
		if (pixelDS)
			for (const auto& tb : pixelDS->wyTexBindings)
				wySubpassReorderCheckConflictTex(tb.baseTexture, false, "ps_read");
		if (vertexDS)
			for (const auto& tb : vertexDS->wyTexBindings)
				wySubpassReorderCheckConflictTex(tb.baseTexture, false, "vs_read");
	}
	if (pixelSetOverride != VK_NULL_HANDLE)
		s_wyHasCachedPixelSelfDep = false;
	draw_setRenderPass();
	s_wyHasCachedPixelSelfDep = false;
	m_wyFirstDrawInfo.valid = false;
	m_state.wyFirstDrawUsesPp = false;
	const uint64 wyCpT6 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;
	if (l_wyCpP && wyCpT6 >= wyCpT5) WyCpProf::s_nsSetRP += wyCpT6 - wyCpT5;
	const uint64 l_wyDpT7 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[6] += l_wyDpT7 - l_wyDpT6;

	if (m_wySubpassReorderRecording)
		wySubpassReorderRecordReads(vertexDS, pixelDS);
	VkPipeline l_wyBindPipeFirst = vkObjPipeline->GetPipeline();
	if (m_state.wySubpassPpActive && m_state.wySubpassPpStage == 0)
	{
		VkPipeline sp0 = wySubpassPpGetOrBuildSubpass0Pipe(pipeline_info, m_state.wySubpassPpFbo);
		if (sp0 != VK_NULL_HANDLE)
		{
			l_wyBindPipeFirst = sp0;
		}
		else
		{
			draw_endRenderPass(WyFboBrkSetSwitch);
			draw_setRenderPass();
		}
	}
	if (m_state.currentPipeline != l_wyBindPipeFirst)
	{
		vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, l_wyBindPipeFirst);
		vkObjPipeline->flagForCurrentCommandBuffer();
		m_state.currentPipeline = l_wyBindPipeFirst;
		// depth bias
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(true);
	}
	else
	{
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(false);
	}
	// update blend constants
	if (pipeline_info->usesBlendConstants)
		draw_updateVkBlendConstants();
	const uint64 l_wyDpT8 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[7] += l_wyDpT8 - l_wyDpT7;
	// update descriptor sets (offsets prepared above, before draw_setRenderPass)
	auto pickStageSet = [&](VkDescriptorSetInfo* ds, VkDescriptorSet overrideSet, bool useMirror, VkDescriptorSet ppAltPre) -> VkDescriptorSet
	{
		if (overrideSet != VK_NULL_HANDLE)
		{
			if (ds == pixelDS && l_pixelOverrideIsPp)
				return useMirror ? pixelSetMirrorOverride : overrideSet;
			if (useMirror)
			{
				if (ds && ds->wyShadowMirrorDS != VK_NULL_HANDLE)
					return ds->wyShadowMirrorDS;
				std::string l_msg = fmt::format("OE403: missing shadow mirror descriptor set (stage={})", ds ? (uint32)ds->shaderType : 0u);
				cemuLog_log(LogType::Force, "{}", l_msg.c_str());
				UnrecoverableError(l_msg.c_str());
			}
			return overrideSet;
		}
		if (ppAltPre != VK_NULL_HANDLE)
			return ppAltPre;
		if (useMirror)
		{
			if (ds && ds->wyMirrorDS != VK_NULL_HANDLE)
				return ds->wyMirrorDS;
			std::string l_msg = fmt::format("OE403: missing uniform mirror descriptor set (stage={})", ds ? (uint32)ds->shaderType : 0u);
			cemuLog_log(LogType::Force, "{}", l_msg.c_str());
			UnrecoverableError(l_msg.c_str());
		}
		return ds->m_vkObjDescriptorSet->descriptorSet;
	};
	VkDescriptorSet l_g2bV = VK_NULL_HANDLE, l_g2bP = VK_NULL_HANDLE, l_g2bG = VK_NULL_HANDLE;
	if (vertexDS && pixelDS)
	{
		l_g2bV = pickStageSet(vertexDS, vertexSetOverride, useMirrorVS, l_wyPpAltV);
		l_g2bP = pickStageSet(pixelDS, pixelSetOverride, useMirrorPS, l_wyPpAltP);
		draw_bindDescriptorSetsVSPS(vkObjPipeline->m_pipelineLayout, l_g2bV, (uint32)numDynOffsetsVS, l_g2bP, (uint32)numDynOffsetsPS, dynamicOffsets);
	}
	else if (vertexDS)
	{
		VkDescriptorSet vertexSet = pickStageSet(vertexDS, vertexSetOverride, useMirrorVS, l_wyPpAltV);
		l_g2bV = vertexSet;
		draw_bindDescriptorSetStage(vkObjPipeline->m_pipelineLayout, 0, vertexSet, (uint32)numDynOffsetsVS, dynamicOffsets);
	}
	else if (pixelDS)
	{
		VkDescriptorSet pixelSet = pickStageSet(pixelDS, pixelSetOverride, useMirrorPS, l_wyPpAltP);
		l_g2bP = pixelSet;
		draw_bindDescriptorSetStage(vkObjPipeline->m_pipelineLayout, 1, pixelSet, (uint32)numDynOffsetsPS, dynamicOffsets);
	}
	if (geometryDS)
	{
		VkDescriptorSet geomSet = pickStageSet(geometryDS, geometrySetOverride, useMirrorG, l_wyPpAltG);
		l_g2bG = geomSet;
		draw_bindDescriptorSetStage(vkObjPipeline->m_pipelineLayout, 2, geomSet, (uint32)numDynOffsetsG, dynamicOffsetsG);
	}
	const uint64 l_wyDpT9 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[8] += l_wyDpT9 - l_wyDpT8;
	// draw
	buffer_wyRebindIfOrphaned(); // AndWellU: repair vertex/index binds orphaned by a mid-draw submit
	if (WyPerf_FboSwTopoNeedsDraw())
	{
		const bool l_wySwShadowActive = pixelSetOverride != VK_NULL_HANDLE;
		const LatteTexture* l_wySwShadow = nullptr;
		if (l_wySwShadowActive)
		{
			if (pixelDS && pixelDS->wyShadowTarget)
				l_wySwShadow = (const LatteTexture*)pixelDS->wyShadowTarget;
			else if (m_wyDepthShadowTarget)
				l_wySwShadow = (const LatteTexture*)m_wyDepthShadowTarget;
		}
		WyFboSwTopoNoteDraw(m_state.activeRenderpassFBO, vertexDS, pixelDS, geometryDS,
			l_wySwShadow, l_wySwShadowActive, useMirrorPS);
	}
	if (hostIndexType != INDEX_TYPE::NONE)
		vkCmdDrawIndexed(m_state.currentCommandBuffer, hostIndexCount, instanceCount, 0, baseVertex, baseInstance);
	else
		vkCmdDraw(m_state.currentCommandBuffer, count, instanceCount, baseVertex, baseInstance);
	// OE403 V3.2: remember which shadow descriptors were actually bound so the next continued
	// draw rebinds (and restores the normal descriptor) even when uniforms did not change.
	m_wyPrevVertexShadowBound = (vertexSetOverride != VK_NULL_HANDLE);
	m_wyPrevPixelShadowBound = (pixelSetOverride != VK_NULL_HANDLE);

	g2bLogDraw(count, hostIndexType != INDEX_TYPE::NONE ? hostIndexCount : 0, instanceCount, baseVertex, (uint32)primitiveMode, hostIndexType != INDEX_TYPE::NONE, pipeline_info, l_g2bV, l_g2bP, l_g2bG);
	LatteStreamout_FinishDrawcall(m_useHostMemoryForCache);
	// OE371: 逐 pass 诊断统计
	WyPD_RecordDraw(count, hostIndexType != INDEX_TYPE::NONE ? hostIndexCount : 0, (uint32)primitiveMode,
		pipeline_info->vertexShader ? pipeline_info->vertexShader->baseHash : 0,
		pipeline_info->pixelShader ? pipeline_info->pixelShader->baseHash : 0,
		pipeline_info->stateHash, m_state.currentScissorRect);
	WyS1cNoteDraw((CachedFBOVk*)(m_state.activeRenderpassFBO ? m_state.activeRenderpassFBO : m_state.activeFBO), m_state.currentScissorRect);
	if (l_wyFirstT)
		performanceMonitor.dcSubStageNs[4] += PPCTimer_getRawTsc() - wyT4; // OE345 descriptor+encode+draw
	if (l_wyCpP)
	{
		const uint64 wyCpT7 = WyPerf_GetThreadCpuNs();
		if (wyCpT7 >= wyCpT6) WyCpProf::s_nsVkDraw += wyCpT7 - wyCpT6;
	}
	if (l_wyDp)
		performanceMonitor.wyDpFirstStageNs[9] += PPCTimer_getRawTsc() - l_wyDpT9;
}

void VulkanRenderer::draw_execute_continued(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext)
{
	const bool l_wyCpContOn = WyCpProf::Active();
	WyCpProf::ScopedAcc l_wyCpContScope(WyCpProf::s_nsCont, l_wyCpContOn);
	s_wyHasCachedPixelSelfDep = false;
	if (l_wyCpContOn)
		WyCpProf::s_contCnt++;
	const bool l_wyDp = WyPerf_DrawProfEnabled();
	if (m_state.drawSequenceSkip)
	{
		// OE349o80: count the draws we really drop, split by reason, remember the largest one
		if (m_state.drawSequenceSkipReason == 1) { performanceMonitor.wyK0N++; performanceMonitor.wyK0V += count; }
		else if (m_state.drawSequenceSkipReason == 2) performanceMonitor.wyK2N++;
		if (count > performanceMonitor.wySkMaxN)
		{
			performanceMonitor.wySkMaxN = count;
			performanceMonitor.wySkMaxPrim = (uint32)LatteGPUState.contextRegister[mmVGT_PRIMITIVE_TYPE];
			performanceMonitor.wySkMaxReason = m_state.drawSequenceSkipReason;
			performanceMonitor.wySkMaxFbo = m_state.activeFBO;
			LatteDecompilerShader* wvs = LatteSHRC_GetActiveVertexShader();
			LatteDecompilerShader* wps = LatteSHRC_GetActivePixelShader();
			performanceMonitor.wySkMaxVs = wvs ? (uint64)wvs->baseHash : 0;
			performanceMonitor.wySkMaxPs = wps ? (uint64)wps->baseHash : 0;
		}
		return;
	}

	// OE349o81: bucket every draw that is NOT dropped by its active FBO, per frame.
	if (WyPerf_FPSTraceEnabled())
	{
		auto& pm = performanceMonitor;
		pm.wyPfDc++;
		pm.wyPfVtx += count;
		void* wyF = (void*)m_state.activeFBO;
		uint32 wyI = 0;
		for (; wyI < pm.wyPfFN && wyI < 24; wyI++)
			if (pm.wyPfFbo[wyI] == wyF)
				break;
		if (wyI == pm.wyPfFN)
		{
			if (wyI < 24)
			{
				pm.wyPfFbo[wyI] = wyF;
				pm.wyPfFN++;
			}
			else
			{
				pm.wyPfFOvf++;
				wyI = 23; // lump the overflow into the last bucket
			}
		}
		pm.wyPfFboN[wyI]++;
		pm.wyPfFboV[wyI] += count;
	}

	// fast clear color as depth
	if (LatteGPUState.contextNew.GetSpecialStateValues()[8] != 0)
	{
		performanceMonitor.wySp8++; // OE349o80
		LatteDraw_handleSpecialState8_clearAsDepth();
		return;
	}
	else if (LatteGPUState.contextNew.GetSpecialStateValues()[5] != 0)
	{
		performanceMonitor.wySp5++; // OE349o80
		draw_handleSpecialState5();
		return;
	}

	// prepare streamout
	m_streamoutState.verticesPerInstance = count;
	LatteStreamout_PrepareDrawcall(count, instanceCount);

	// update uniform vars
	uint64 l_wyDpT0 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();

	uint8 stageUniformModifiedMask = 0; // one bit for each stage (using SHADER_STAGE_INDEX_* as bit index). Set if any uniform data has been modified and needs to be reuploaded
	if (vertexShader)
		uniformData_updateUniformVarsIncremental(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, vertexShader, stageUniformModifiedMask, s_vkUniformDataVS, drawcallContext.aluConstVSDirty, drawcallContext.vsUniformBufferDirtyMask);
	if (pixelShader)
		uniformData_updateUniformVarsIncremental(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, pixelShader, stageUniformModifiedMask, s_vkUniformDataPS, drawcallContext.aluConstPSDirty, drawcallContext.psUniformBufferDirtyMask);
	if (geometryShader)
		uniformData_updateUniformVarsIncremental(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, geometryShader, stageUniformModifiedMask, s_vkUniformDataGS, false, drawcallContext.gsUniformBufferDirtyMask);
	if (WyR17Probes::S1kEnabled())
		AndWellUS1k::FlushPending(m_state.activePipelineInfo, pixelShader, s_vkUniformDataPS, (uint32)sizeof(s_vkUniformDataPS), LatteGPUState.frameCounter);
	// store where the read pointer should go after command buffer execution
	m_cmdBufferUniformRingbufIndices[m_commandBufferIndex] = m_uniformVarBufferWriteIndex;
	uint64 l_wyDpT1 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[0] += l_wyDpT1 - l_wyDpT0;

	// process index data
	const LattePrimitiveMode primitiveMode = static_cast<LattePrimitiveMode>(LatteGPUState.contextRegister[mmVGT_PRIMITIVE_TYPE]);

	Renderer::INDEX_TYPE hostIndexType;
	uint32 hostIndexCount;
	uint32 indexMax = 0;
	Renderer::IndexAllocation indexAllocation;
	LatteIndices_decode(memory_getPointerFromVirtualOffset(indexDataMPTR), indexType, count, primitiveMode, indexMax, hostIndexType, hostIndexCount, indexAllocation);
	VKRSynchronizedHeapAllocator::AllocatorReservation* indexReservation = (VKRSynchronizedHeapAllocator::AllocatorReservation*)indexAllocation.rendererInternal;
	// update index binding
	if (hostIndexType != INDEX_TYPE::NONE)
	{
		uint32 indexBufferIndex = indexReservation->bufferIndex;
		uint32 indexBufferOffset = indexReservation->bufferOffset;
		if (m_state.activeIndexBufferOffset != indexBufferOffset || m_state.activeIndexBufferIndex != indexBufferIndex || m_state.activeIndexType != hostIndexType)
		{
			m_state.activeIndexType = hostIndexType;
			m_state.activeIndexBufferOffset = indexBufferOffset;
			m_state.activeIndexBufferIndex = indexBufferIndex;
			VkIndexType vkType;
			if (hostIndexType == INDEX_TYPE::U16)
				vkType = VK_INDEX_TYPE_UINT16;
			else if (hostIndexType == INDEX_TYPE::U32)
				vkType = VK_INDEX_TYPE_UINT32;
			else
				cemu_assert(false);
			vkCmdBindIndexBuffer(m_state.currentCommandBuffer, indexReservation->vkBuffer, indexBufferOffset, vkType);
			// AndWellU: shadow-record for buffer_wyRebindIfOrphaned() (mid-draw submit repair)
			m_state.wyIndexBoundBuffer = indexReservation->vkBuffer;
			m_state.wyIndexBoundOffset = indexBufferOffset;
			m_state.wyIndexBoundBufferIndex = indexBufferIndex;
			m_state.wyIndexBoundType = vkType;
			m_state.wyIndexBindGen = m_state.wyBindGeneration;
			m_state.wyIndexBindValid = true;
			m_state.wyIndexBoundGuestAddr = indexDataMPTR;
			m_state.wyIndexBoundGuestSize = (uint32)count * 4u;
		}
	}
	uint64 l_wyDpT2 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[1] += l_wyDpT2 - l_wyDpT1;

	if (m_useHostMemoryForCache)
	{
		// direct memory access (Wii U memory space imported as a Vulkan buffer), update buffer bindings
		draw_updateVertexBuffersDirectAccess();
		LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
		if (vertexShader)
			draw_updateUniformBuffersDirectAccess(vertexShader, mmSQ_VTX_UNIFORM_BLOCK_START, LatteConst::ShaderType::Vertex);
		LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();
		if (geometryShader)
			draw_updateUniformBuffersDirectAccess(geometryShader, mmSQ_GS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Geometry);
		LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
		if (pixelShader)
			draw_updateUniformBuffersDirectAccess(pixelShader, mmSQ_PS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Pixel);
	}
	else
	{
		// synchronize vertex and uniform cache and update buffer bindings
		LatteBufferCache_Sync(indexMax + baseVertex, baseInstance, instanceCount, drawcallContext.vertexBufferDirtyMask, drawcallContext.vsUniformBufferDirtyMask, drawcallContext.psUniformBufferDirtyMask, drawcallContext.gsUniformBufferDirtyMask, stageUniformModifiedMask, true, drawcallContext.vertexBufferCleanMask);
	}
	uint64 l_wyDpT3 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[2] += l_wyDpT3 - l_wyDpT2;

	m_state.descriptorSetsChanged = m_wyForceRecomputeSelfDep;
	PipelineInfo* pipeline_info = m_state.activePipelineInfo;
	// recalculate the part of the pipeline hash that can change during fast draws
	if (m_state.activePipelineInfo->minimalStateHash != draw_calculateMinimalGraphicsPipelineHash(vertexShader->compatibleFetchShader, LatteGPUState.contextNew)) [[unlikely]]
	{
		// pipeline changed
		pipeline_info = draw_getOrCreateGraphicsPipeline(count);
		m_state.activePipelineInfo = pipeline_info;
		// if the pipeline is changed then we also need to get the descriptor sets
		draw_prepareDescriptorSets(pipeline_info, m_state.activeVertexDS, m_state.activePixelDS, m_state.activeGeometryDS);
		m_state.descriptorSetsChanged = true;
		stageUniformModifiedMask = 0x7;
	}
	else
	{
		// sanity check that we are using the right pipeline
#ifdef CEMU_DEBUG_ASSERT
		auto pipeline_info2 = draw_getOrCreateGraphicsPipeline(count);
		if (pipeline_info != pipeline_info2)
		{
			cemu_assert_debug(false);
		}
#endif
	}

	auto vkObjPipeline = pipeline_info->m_vkrObjPipeline;
	uint64 l_wyDpT4 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[3] += l_wyDpT4 - l_wyDpT3;
	if (vkObjPipeline->GetPipeline() == VK_NULL_HANDLE)
	{
		// invalid/uninitialized pipeline
		m_state.drawSequenceSkip = true;
		m_state.drawSequenceSkipReason = 4; // OE349o80 pipeline handle not ready
		performanceMonitor.wySkPipe++;
		performanceMonitor.wyK1N++;
		performanceMonitor.wySkTot++;
		return;
	}

	VkDescriptorSetInfo *vertexDS = nullptr, *pixelDS = nullptr, *geometryDS = nullptr;
	if (m_state.activeVertexDS)
	{
		vertexDS = m_state.activeVertexDS;
		pixelDS = m_state.activePixelDS;
		geometryDS = m_state.activeGeometryDS;
	}
	else
	{
		cemu_assert(false); // should never happen unless draw_prepareDescriptorSets can fail?
	}
	WyDiagMarkDrawDS(vertexDS);
	WyDiagMarkDrawDS(pixelDS);
	WyDiagMarkDrawDS(geometryDS);

	// OE349o67c: ring-active uniform buffer bindings resolve to a fresh ring slot every draw
	uint64 l_wyDpT5 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[4] += l_wyDpT5 - l_wyDpT4;
	// (each re-upload lands in a new slot), so the descriptor bind can no longer be skipped
	// on unchanged state, and the offsets must be prepared BEFORE draw_setRenderPass() for
	// the same reason as in draw_execute_first (fills end the currently open pass)
	const bool wyRingForceVS = m_wyRingActive && pipeline_info->dynamicOffsetInfo.hasUniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX];
	const bool wyRingForcePS = m_wyRingActive && pipeline_info->dynamicOffsetInfo.hasUniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT];

	uint32_t dynamicOffsets[17 * 2];
	uint32_t dynamicOffsetsG[17];
	VkDescriptorSet dsArray[2];
	sint32 dsArraySize = 0;
	sint32 dsArrayBase = 0;
	sint32 numDynOffsets = 0;
	sint32 numDynOffsetsVS = 0;
	bool useMirrorVS = false, useMirrorPS = false, useMirrorG = false;
	const bool l_wyContAfterShadow = m_wyForceRecomputeSelfDep;
	const bool l_wyPpGlobal = LatteTextureVk::s_wyAnyPpAltActiveCount.load(std::memory_order_relaxed) > 0;
	VkDescriptorSet pixelShadowDS = VK_NULL_HANDLE;
	VkDescriptorSet vertexShadowDS = VK_NULL_HANDLE;
	VkDescriptorSet geometryShadowDS = VK_NULL_HANDLE;
	if (l_wyContAfterShadow && pixelDS && pixelShadowDS == VK_NULL_HANDLE)
	{
		if (m_wyPrevDrawUsedColorShadow)
			pixelShadowDS = wy_resolveColorReadOnlyShadow(pixelDS);
		if (pixelShadowDS == VK_NULL_HANDLE)
			pixelShadowDS = wy_resolveDepth720Shadow(pixelDS);
	}
	s_wyPixelOverrideThisDraw = (pixelShadowDS != VK_NULL_HANDLE);
	const bool l_wyForceVertexBind = l_wyContAfterShadow || l_wyPpGlobal || (vertexShadowDS != VK_NULL_HANDLE) || m_wyPrevVertexShadowBound;
	const bool l_wyForcePixelBind = l_wyContAfterShadow || l_wyPpGlobal || (pixelShadowDS != VK_NULL_HANDLE) || m_wyPrevPixelShadowBound;
	if (vertexDS && ((stageUniformModifiedMask&(1<<VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX)) || wyRingForceVS || l_wyForceVertexBind))
	{
		sint32 tmpNumDynOffsets = 0;
		dsArray[0] = vertexDS->m_vkObjDescriptorSet->descriptorSet;
		useMirrorVS = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, tmpNumDynOffsets, pipeline_info, vertexDS);
		if (useMirrorVS)
		{
			if (vertexDS->wyMirrorDS == VK_NULL_HANDLE)
			{
				std::string l_msg = "OE403: missing uniform mirror descriptor set (stage=vertex, continued)";
				cemuLog_log(LogType::Force, "{}", l_msg.c_str());
				UnrecoverableError(l_msg.c_str());
			}
			dsArray[0] = vertexDS->wyMirrorDS;
		}
		if (vertexShadowDS != VK_NULL_HANDLE)
		{
			if (!useMirrorVS)
				dsArray[0] = vertexShadowDS;
			else if (vertexDS->wyShadowMirrorDS != VK_NULL_HANDLE)
				dsArray[0] = vertexDS->wyShadowMirrorDS;
			else
			{
				performanceMonitor.wyOptSelfDepUnsafe++;
				std::string l_msg = "OE403: shadow descriptor has no mirror variant (stage=vertex, continued)";
				cemuLog_log(LogType::Force, "{}", l_msg.c_str());
				UnrecoverableError(l_msg.c_str());
			}
		}
		else if (l_wyPpGlobal)
		{
			if (VkDescriptorSet ppAlt = wyResolvePpAltDS(vertexDS, useMirrorVS); ppAlt != VK_NULL_HANDLE)
				dsArray[0] = ppAlt;
		}
		dsArraySize = 1;
		numDynOffsetsVS = tmpNumDynOffsets;
		numDynOffsets += tmpNumDynOffsets;
	}
	m_wyPrevVertexShadowBound = (vertexShadowDS != VK_NULL_HANDLE);
	// Continued draws after a depth-shadow draw must rebind the pixel descriptor even when the
	// uniform state is unchanged: the previous draw's shadow DS may differ (or must be restored
	// to the normal/mirror variant after a mirror fallback).
	if (pixelDS && ((stageUniformModifiedMask&(1<<VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT)) || wyRingForcePS || l_wyForcePixelBind))
	{
		sint32 tmpNumDynOffsets = 0;
		dsArrayBase = 1 - dsArraySize;
		dsArray[dsArraySize] = pixelDS->m_vkObjDescriptorSet->descriptorSet;
		useMirrorPS = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets + numDynOffsets, tmpNumDynOffsets, pipeline_info, pixelDS);
		if (useMirrorPS)
		{
			if (pixelDS->wyMirrorDS == VK_NULL_HANDLE)
			{
				std::string l_msg = "OE403: missing uniform mirror descriptor set (stage=pixel, continued)";
				cemuLog_log(LogType::Force, "{}", l_msg.c_str());
				UnrecoverableError(l_msg.c_str());
			}
			dsArray[dsArraySize] = pixelDS->wyMirrorDS;
		}
		if (pixelShadowDS != VK_NULL_HANDLE)
		{
			if (!useMirrorPS)
			{
				dsArray[dsArraySize] = pixelShadowDS;
			}
			else if (pixelDS->wyShadowMirrorDS != VK_NULL_HANDLE)
			{
				dsArray[dsArraySize] = pixelDS->wyShadowMirrorDS;
			}
			else
			{
				// Atomic mirror fallback: no mirror-uniform shadow variant -> cancel the shadow
				// override before draw_setRenderPass so the normal self-dependency split runs.
				m_wyDepthShadowTarget = nullptr;
				m_wyColorShadowTargetCount = 0;
				pixelShadowDS = VK_NULL_HANDLE;
				s_wyPixelOverrideThisDraw = false;
			}
		}
		else if (l_wyPpGlobal)
		{
			if (VkDescriptorSet ppAlt = wyResolvePpAltDS(pixelDS, useMirrorPS); ppAlt != VK_NULL_HANDLE)
				dsArray[dsArraySize] = ppAlt;
		}
		dsArraySize++;
		numDynOffsets += tmpNumDynOffsets;
	}
	m_wyPrevPixelShadowBound = (pixelShadowDS != VK_NULL_HANDLE);
	if (l_wyContAfterShadow)
	{
		m_wyPrevDrawUsedDepthShadow = (m_wyDepthShadowTarget != nullptr);
		m_wyPrevDrawUsedColorShadow = (m_wyColorShadowTargetCount > 0);
	}
	sint32 numDynOffsetsG = 0;
	if (geometryDS)
	{
		useMirrorG = draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, dynamicOffsetsG, numDynOffsetsG, pipeline_info, geometryDS);
		if (useMirrorG && geometryDS->wyMirrorDS != VK_NULL_HANDLE)
		{
			// geometry descriptor is bound after the combined vertex+pixel bind below
		}
	}

	// Resolve geometry pp-alt override before draw_setRenderPass() for the same reason as the first path.
	VkDescriptorSet l_wyPpAltG = VK_NULL_HANDLE;
	if (l_wyPpGlobal && geometryDS && geometryShadowDS == VK_NULL_HANDLE)
		l_wyPpAltG = wyResolvePpAltDS(geometryDS, useMirrorG, true);

	// OE375: re-resolve orphaned vertex binds before opening the renderpass (spill may end a pass)
	buffer_wyPrepareOrphanedRebind();
	if (m_state.wyPassHasPartialRenderArea)
	{
		const auto& pa = m_state.wyPassRenderArea;
		const auto& sc = m_state.currentScissorRect;
		const int64_t pax0 = pa.offset.x, pay0 = pa.offset.y;
		const int64_t pax1 = pax0 + (int64_t)pa.extent.width;
		const int64_t pay1 = pay0 + (int64_t)pa.extent.height;
		const int64_t scx0 = sc.offset.x, scy0 = sc.offset.y;
		const int64_t scx1 = scx0 + (int64_t)sc.extent.width;
		const int64_t scy1 = scy0 + (int64_t)sc.extent.height;
		bool l_inside = !(scx0 < pax0 || scy0 < pay0 || scx1 > pax1 || scy1 > pay1);
		if (l_inside)
		{
			const VkViewport& vp = m_state.currentViewport;
			const double vx0 = (double)vp.x + std::min(0.0, (double)vp.width);
			const double vx1 = (double)vp.x + std::max(0.0, (double)vp.width);
			const double vy0 = (double)vp.y + std::min(0.0, (double)vp.height);
			const double vy1 = (double)vp.y + std::max(0.0, (double)vp.height);
			l_inside = !(std::floor(vx0) < (double)pax0 || std::floor(vy0) < (double)pay0 ||
				std::ceil(vx1) > (double)pax1 || std::ceil(vy1) > (double)pay1);
		}
		if (!l_inside)
		{
			static std::atomic<uint32> s_wyPartContBreak{ 0 };
			const uint32 l_pcb = s_wyPartContBreak.fetch_add(1, std::memory_order_relaxed);
			if (l_pcb < 16 || (l_pcb % 2000u) == 0u)
				cemuLog_log(LogType::Force, "WYPARTDC cont-break #{}: f={} area=({},{} {}x{}) vp=({:.1f},{:.1f} {:.1f}x{:.1f}) sc=({},{} {}x{})",
					l_pcb, LatteGPUState.frameCounter, pa.offset.x, pa.offset.y, pa.extent.width, pa.extent.height,
					m_state.currentViewport.x, m_state.currentViewport.y, m_state.currentViewport.width, m_state.currentViewport.height,
					sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height);
			draw_endRenderPass(WyFboBrkSetSwitch);
		}
	}
	uint64 l_wyDpT6 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[5] += l_wyDpT6 - l_wyDpT5;
	if (m_state.wySubpassPpActive && (m_state.activeFBO != m_state.wySubpassPpFbo || m_state.activeGeometryDS != nullptr))
		draw_endRenderPass(WyFboBrkSetSwitch);
	draw_setRenderPass();
	if (m_wySubpassReorderRecording)
		wySubpassReorderRecordReads(vertexDS, pixelDS);
	uint64 l_wyDpT7 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[6] += l_wyDpT7 - l_wyDpT6;

	VkPipeline l_wyBindPipeCont = vkObjPipeline->GetPipeline();
	if (m_state.wySubpassPpActive && m_state.wySubpassPpStage == 0)
	{
		VkPipeline sp0 = wySubpassPpGetOrBuildSubpass0Pipe(pipeline_info, m_state.wySubpassPpFbo);
		if (sp0 != VK_NULL_HANDLE)
		{
			l_wyBindPipeCont = sp0;
		}
		else
		{
			draw_endRenderPass(WyFboBrkSetSwitch);
			draw_setRenderPass();
		}
	}
	else if (m_state.wySubpassPpActive && m_state.wySubpassPpStage == 1)
	{
		bool samplesTgt = false;
		if (pixelDS)
			for (const auto& tb : pixelDS->wyTexBindings)
				if (tb.baseTexture == m_state.wySubpassPpTarget) { samplesTgt = true; break; }
		if (vertexDS && !samplesTgt)
			for (const auto& tb : vertexDS->wyTexBindings)
				if (tb.baseTexture == m_state.wySubpassPpTarget) { samplesTgt = true; break; }
		VkPipeline sp1 = samplesTgt ? VK_NULL_HANDLE : wySubpassPpGetOrBuildSubpass1Pipe(pipeline_info, m_state.wySubpassPpFbo);
		if (sp1 != VK_NULL_HANDLE)
		{
			l_wyBindPipeCont = sp1;
		}
		else
		{
			draw_endRenderPass(WyFboBrkSetSwitch);
			draw_setRenderPass();
		}
	}
	if (m_state.currentPipeline != l_wyBindPipeCont)
	{
		vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, l_wyBindPipeCont);
		vkObjPipeline->flagForCurrentCommandBuffer();
		m_state.currentPipeline = l_wyBindPipeCont;
		// depth bias
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(true);
	}
	else
	{
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(false);
	}

	// update blend constants
	if (pipeline_info->usesBlendConstants)
		draw_updateVkBlendConstants();

	uint64 l_wyDpT8 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[7] += l_wyDpT8 - l_wyDpT7;
	// update descriptor sets (offsets prepared above, before draw_setRenderPass)
	if (dsArraySize == 1)
	{
		draw_bindDescriptorSetStage(vkObjPipeline->m_pipelineLayout, (uint32)dsArrayBase, dsArray[0], (uint32)numDynOffsets, dynamicOffsets);
	}
	else if (dsArraySize == 2)
	{
		draw_bindDescriptorSetsVSPS(vkObjPipeline->m_pipelineLayout, dsArray[0], (uint32)numDynOffsetsVS, dsArray[1], (uint32)(numDynOffsets - numDynOffsetsVS), dynamicOffsets);
	}

	// if (vertexDS && pixelDS)
	// {
	// 	// update vertex and pixel descriptor set in a single call to vkCmdBindDescriptorSets
	// 	sint32 numDynOffsetsVS;
	// 	sint32 numDynOffsetsPS;
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsetsVS, pipeline_info);
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets + numDynOffsetsVS, numDynOffsetsPS, pipeline_info);
	//
	// 	VkDescriptorSet dsArray[2];
	// 	dsArray[0] = vertexDS->m_vkObjDescriptorSet->descriptorSet;
	// 	dsArray[1] = pixelDS->m_vkObjDescriptorSet->descriptorSet;
	//
	// 	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 0, 2, dsArray, numDynOffsetsVS + numDynOffsetsPS, dynamicOffsets);
	// }
	// else if (vertexDS)
	// {
	// 	sint32 numDynOffsets;
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsets, pipeline_info);
	// 	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 0, 1, &vertexDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	// }
	// else if (pixelDS)
	// {
	// 	sint32 numDynOffsets;
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets, numDynOffsets, pipeline_info);
	// 	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 1, 1, &pixelDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	// }
	VkDescriptorSet l_g2bGeomSet = VK_NULL_HANDLE;
	if (geometryDS)
	{
		// OE349o67c: offsets already prepared before draw_setRenderPass()
		VkDescriptorSet geomSet = geometryDS->m_vkObjDescriptorSet->descriptorSet;
		if (useMirrorG)
		{
			if (geometryDS->wyMirrorDS == VK_NULL_HANDLE)
			{
				std::string l_msg = "OE403: missing uniform mirror descriptor set (stage=geometry, continued)";
				cemuLog_log(LogType::Force, "{}", l_msg.c_str());
				UnrecoverableError(l_msg.c_str());
			}
			geomSet = geometryDS->wyMirrorDS;
		}
		if (geometryShadowDS != VK_NULL_HANDLE)
		{
			if (!useMirrorG)
				geomSet = geometryShadowDS;
			else if (geometryDS->wyShadowMirrorDS != VK_NULL_HANDLE)
				geomSet = geometryDS->wyShadowMirrorDS;
			else
			{
				performanceMonitor.wyOptSelfDepUnsafe++;
				std::string l_msg = "OE403: shadow descriptor has no mirror variant (stage=geometry, continued)";
				cemuLog_log(LogType::Force, "{}", l_msg.c_str());
				UnrecoverableError(l_msg.c_str());
			}
		}
		else if (l_wyPpGlobal)
		{
			if (l_wyPpAltG != VK_NULL_HANDLE)
				geomSet = l_wyPpAltG;
		}
		l_g2bGeomSet = geomSet;
		draw_bindDescriptorSetStage(vkObjPipeline->m_pipelineLayout, 2, geomSet, (uint32)numDynOffsetsG, dynamicOffsetsG);
	}

	uint64 l_wyDpT9 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[8] += l_wyDpT9 - l_wyDpT8;
	// draw
	buffer_wyRebindIfOrphaned(); // AndWellU: repair vertex/index binds orphaned by a mid-draw submit
	if (WyPerf_FboSwTopoNeedsDraw())
	{
		const bool l_wySwShadowActive = pixelShadowDS != VK_NULL_HANDLE;
		const LatteTexture* l_wySwShadow = nullptr;
		if (l_wySwShadowActive)
		{
			if (pixelDS && pixelDS->wyShadowTarget)
				l_wySwShadow = (const LatteTexture*)pixelDS->wyShadowTarget;
			else if (m_wyDepthShadowTarget)
				l_wySwShadow = (const LatteTexture*)m_wyDepthShadowTarget;
		}
		WyFboSwTopoNoteDraw(m_state.activeRenderpassFBO, vertexDS, pixelDS, geometryDS,
			l_wySwShadow, l_wySwShadowActive, useMirrorPS);
	}
	if (hostIndexType != INDEX_TYPE::NONE)
		vkCmdDrawIndexed(m_state.currentCommandBuffer, hostIndexCount, instanceCount, 0, baseVertex, baseInstance);
	else
		vkCmdDraw(m_state.currentCommandBuffer, count, instanceCount, baseVertex, baseInstance);

	{
		VkDescriptorSet l_g2bV = VK_NULL_HANDLE, l_g2bP = VK_NULL_HANDLE;
		if (dsArraySize > 0)
		{
			if (dsArrayBase == 0)
			{
				if (vertexDS) l_g2bV = dsArray[0];
				if (pixelDS) l_g2bP = dsArray[vertexDS ? 1 : 0];
			}
			else
				l_g2bP = dsArray[0];
		}
		g2bLogDraw(count, hostIndexType != INDEX_TYPE::NONE ? hostIndexCount : 0, instanceCount, baseVertex, (uint32)primitiveMode, hostIndexType != INDEX_TYPE::NONE, pipeline_info, l_g2bV, l_g2bP, l_g2bGeomSet);
	}
	LatteStreamout_FinishDrawcall(m_useHostMemoryForCache);
	// OE371: 逐 pass 诊断统计
	WyPD_RecordDraw(count, hostIndexType != INDEX_TYPE::NONE ? hostIndexCount : 0, (uint32)primitiveMode,
		pipeline_info->vertexShader ? pipeline_info->vertexShader->baseHash : 0,
		pipeline_info->pixelShader ? pipeline_info->pixelShader->baseHash : 0,
		pipeline_info->stateHash, m_state.currentScissorRect);
	WyS1cNoteDraw((CachedFBOVk*)(m_state.activeRenderpassFBO ? m_state.activeRenderpassFBO : m_state.activeFBO), m_state.currentScissorRect);
	if (l_wyDp)
		performanceMonitor.wyDpContStageNs[9] += PPCTimer_getRawTsc() - l_wyDpT9;
}

void VulkanRenderer::draw_execute(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext)
{
	const bool l_wyDp = WyPerf_DrawProfEnabled();
	const uint64 l_wyDpT0 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	const bool l_wyContAfterShadow = !drawcallContext.isFirst && (m_wyPrevDrawUsedDepthShadow || m_wyPrevDrawUsedColorShadow);
	if (drawcallContext.isFirst)
	{
		m_wyPrevDrawUsedDepthShadow = false; // continued draws keep/update it themselves so skipped draws don't drop it
		m_wyPrevDrawUsedColorShadow = false;
		m_wyPrevVertexShadowBound = false;
		m_wyPrevPixelShadowBound = false;
	}
	m_wyForceRecomputeSelfDep = l_wyContAfterShadow;
	m_wyDepthShadowTarget = nullptr;
	m_wyColorShadowTargetCount = 0;
	const uint64 l_wyDpC0 = l_wyDp ? WyPerf_GetThreadCpuNs() : 0;
	const bool l_wyDpSkip = l_wyDp && m_state.drawSequenceSkip;
	// OE345: measure CPU time of the drawcall processing path
	performanceMonitor.gpuTime_dcSubmitCpu.beginMeasuring();
	if (drawcallContext.isFirst)
	{
		draw_execute_first(baseVertex, baseInstance, instanceCount, count, indexDataMPTR, indexType, drawcallContext);
		performanceMonitor.dcFirstCount++;
	}
	else
	{
		draw_execute_continued(baseVertex, baseInstance, instanceCount, count, indexDataMPTR, indexType, drawcallContext);
		performanceMonitor.dcContinuedCount++;
	}
	m_state.colorBufferSyncPending = false;
	LatteGPUState.drawCallCounter++;
	performanceMonitor.gpuTime_dcSubmitCpu.endMeasuring();
	if (l_wyDp)
	{
		const uint64 l_wyDt = PPCTimer_getRawTsc() - l_wyDpT0;
		const uint64 l_wyDc1 = WyPerf_GetThreadCpuNs();
		const bool l_wyCpuOk = l_wyDpC0 != kWyCpuNsInvalid && l_wyDc1 != kWyCpuNsInvalid && l_wyDc1 >= l_wyDpC0;
		const uint64 l_wyDc = l_wyCpuOk ? (l_wyDc1 - l_wyDpC0) : 0;
		if (drawcallContext.isFirst)
		{
			performanceMonitor.wyDpFirstNs += l_wyDt;
			performanceMonitor.wyDpFirstCpuNs += l_wyDc;
			performanceMonitor.wyDpFirstCnt++;
			if (!l_wyCpuOk)
				performanceMonitor.wyDpFirstCpuFail++;
			if (l_wyDpSkip)
				performanceMonitor.wyDpFirstSkip++;
		}
		else
		{
			performanceMonitor.wyDpContNs += l_wyDt;
			performanceMonitor.wyDpContCpuNs += l_wyDc;
			performanceMonitor.wyDpContCnt++;
			if (!l_wyCpuOk)
				performanceMonitor.wyDpContCpuFail++;
			if (l_wyDpSkip)
				performanceMonitor.wyDpContSkip++;
		}
	}
}

// used in place of vertex/uniform caching when direct memory access is possible
void VulkanRenderer::draw_updateVertexBuffersDirectAccess()
{
	LatteFetchShader* parsedFetchShader = LatteSHRC_GetActiveFetchShader();
	if (!parsedFetchShader)
		return;
	for (auto& bufferGroup : parsedFetchShader->bufferGroups)
	{
		uint32 bufferIndex = bufferGroup.attributeBufferIndex;
		uint32 bufferBaseRegisterIndex = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufferIndex * 7;
		MPTR bufferAddress = LatteGPUState.contextRegister[bufferBaseRegisterIndex + 0];
		uint32 bufferSize = LatteGPUState.contextRegister[bufferBaseRegisterIndex + 1] + 1;
		uint32 bufferStride = (LatteGPUState.contextRegister[bufferBaseRegisterIndex + 2] >> 11) & 0xFFFF;

		if (bufferAddress == MPTR_NULL) [[unlikely]]
		{
			bufferAddress = 0x10000000;
		}
		if (m_state.currentVertexBinding[bufferIndex].offset == bufferAddress)
			continue;
		cemu_assert_debug(bufferAddress < 0x50000000);
		VkBuffer attrBuffer = m_importedMem;
		VkDeviceSize attrOffset = bufferAddress - m_importedMemBaseAddress;
		vkCmdBindVertexBuffers(m_state.currentCommandBuffer, bufferIndex, 1, &attrBuffer, &attrOffset);
	}
}

void VulkanRenderer::draw_updateUniformBuffersDirectAccess(LatteDecompilerShader* shader, const uint32 uniformBufferRegOffset, LatteConst::ShaderType shaderType)
{
	if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
	{
		for(const auto& buf : shader->list_quickBufferList)
		{
			sint32 i = buf.index;
			MPTR physicalAddr = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 0];
			uint32 uniformSize = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 1] + 1;

			if (physicalAddr == MPTR_NULL) [[unlikely]]
			{
				cemu_assert_unimplemented();
				continue;
			}
			uniformSize = std::min<uint32>(uniformSize, buf.size);

			cemu_assert_debug(physicalAddr < 0x50000000);

			uint32 bufferIndex = i;
			cemu_assert_debug(bufferIndex < 16);

			switch (shaderType)
			{
			case LatteConst::ShaderType::Vertex:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			case LatteConst::ShaderType::Geometry:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			case LatteConst::ShaderType::Pixel:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			default:
				UNREACHABLE;
			}
		}
	}
}

void VulkanRenderer::debug_recordDrawcall()
{
	if (!m_state.activePipelineInfo)
		return;
	DebugLastDrawcall& rec = m_lastDrawcalls[m_lastDrawcallIndex];
	rec.stateHash = m_state.activePipelineInfo->stateHash;
	rec.minimalStateHash = m_state.activePipelineInfo->minimalStateHash;
	rec.viewportX = m_state.currentViewport.x;
	rec.viewportY = m_state.currentViewport.y;
	rec.viewportWidth = m_state.currentViewport.width;
	rec.viewportHeight = m_state.currentViewport.height;
	m_lastDrawcallIndex = (m_lastDrawcallIndex + 1) % (uint32)m_lastDrawcalls.size();
}

void VulkanRenderer::draw_endSequence()
{
	if (s_wyDRetForceDsSaved)
	{
		LatteGPUState.contextNew.DB_DEPTH_CONTROL = s_wyDRetSavedDc;
		s_wyDRetForceDsSaved = false;
	}
	const bool l_wyDp = WyPerf_DrawProfEnabled();
	const bool l_wyCpP = WyCpProf::Active();
	const uint64 wyCpEndT0 = l_wyCpP ? WyPerf_GetThreadCpuNs() : 0;
	const uint64 l_wyDpT0 = l_wyDp ? PPCTimer_getRawTsc() : 0;
	const uint64 l_wyDpC0 = l_wyDp ? WyPerf_GetThreadCpuNs() : 0;
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	// post-drawcall logic: a DRC-skipped draw must not mark its render targets as GPU-written.
	if (pixelShader && !(m_state.drawSequenceSkip && m_state.drawSequenceSkipReason == 5))
		LatteRenderTarget_trackUpdates();
	bool hasReadback = LatteTextureReadback_Update();
	debug_recordDrawcall();
	m_recordedDrawcalls++;
	if (hasReadback || (m_recordedDrawcalls >= m_submitThreshold && (m_state.activeRenderpassFBO == nullptr || m_recordedDrawcalls >= m_submitThreshold * 2u)))
	{
		m_wyPendingThresholdSubmit = false;
		if (WyCmdStatsEnabled())
		{
			if (hasReadback)
				performanceMonitor.c1SubRb.fetch_add(1, std::memory_order_relaxed);
			else
				performanceMonitor.c1SubThr.fetch_add(1, std::memory_order_relaxed);
		}
		G2B::SetSubmitTag(hasReadback ? "readback" : "threshold");
		SubmitCommandBuffer();
	}
	else if (m_recordedDrawcalls >= m_submitThreshold)
	{
		m_wyPendingThresholdSubmit = true;
	}
	if (l_wyCpP)
	{
		const uint64 wyCpEndT1 = WyPerf_GetThreadCpuNs();
		if (wyCpEndT1 >= wyCpEndT0) WyCpProf::s_nsEndSeq += wyCpEndT1 - wyCpEndT0;
	}
	if (l_wyDp)
	{
		const uint64 l_wyDt = PPCTimer_getRawTsc() - l_wyDpT0;
		const uint64 l_wyDc1 = WyPerf_GetThreadCpuNs();
		performanceMonitor.wyDpEndNs += l_wyDt;
		if (l_wyDpC0 != kWyCpuNsInvalid && l_wyDc1 != kWyCpuNsInvalid && l_wyDc1 >= l_wyDpC0)
			performanceMonitor.wyDpEndCpuNs += l_wyDc1 - l_wyDpC0;
		else
			performanceMonitor.wyDpEndCpuFail++;
		performanceMonitor.wyDpEndCnt++;
	}
}

void VulkanRenderer::debug_genericBarrier()
{
	draw_endRenderPass();

	VkMemoryBarrier memoryBarrier{};
	memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	memoryBarrier.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
		VK_ACCESS_INDEX_READ_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT |
		VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_HOST_READ_BIT |
		VK_ACCESS_HOST_WRITE_BIT |
		VK_ACCESS_MEMORY_READ_BIT |
		VK_ACCESS_MEMORY_WRITE_BIT;

	memoryBarrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
		VK_ACCESS_INDEX_READ_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT |
		VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_HOST_READ_BIT |
		VK_ACCESS_HOST_WRITE_BIT |
		VK_ACCESS_MEMORY_READ_BIT |
		VK_ACCESS_MEMORY_WRITE_BIT;

	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnBarrier(GetCurrentCommandBufferId());
	vkCmdPipelineBarrier(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
}
