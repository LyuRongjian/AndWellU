#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include <vector>
#include <utility>
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LatteTextureLoader.h"

#include "Cafe/HW/Latte/Renderer/Renderer.h"
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#ifdef ENABLE_OPENGL
#include "Cafe/HW/Latte/Renderer/OpenGL/OpenGLRenderer.h"
#include "Cafe/HW/Latte/Renderer/OpenGL/LatteTextureGL.h"
#include "Cafe/HW/Latte/Renderer/OpenGL/LatteTextureViewGL.h"
#endif

struct TexScaleXY
{
	float xy[2];
};

struct
{
	TexScaleXY perUnit[Latte::GPU_LIMITS::NUM_TEXTURES_PER_STAGE]; // stores actualResolution/effectiveResolution ratio for each texture
}LatteTextureScale[static_cast<size_t>(LatteConst::ShaderType::TotalCount)] = { };

float* LatteTexture_getEffectiveTextureScale(LatteConst::ShaderType shaderType, sint32 texUnit)
{
	cemu_assert_debug(texUnit >= 0 && texUnit < Latte::GPU_LIMITS::NUM_TEXTURES_PER_STAGE);
	return LatteTextureScale[static_cast<size_t>(shaderType)].perUnit[texUnit].xy;
}

void LatteTexture_setEffectiveTextureScale(LatteConst::ShaderType shaderType, sint32 texUnit, float u, float v)
{
	cemu_assert_debug(texUnit >= 0 && texUnit < Latte::GPU_LIMITS::NUM_TEXTURES_PER_STAGE);
	float* t = LatteTextureScale[static_cast<size_t>(shaderType)].perUnit[texUnit].xy;
	t[0] = u;
	t[1] = v;
}

LatteTextureUploadResult LatteTextureLoader_UpdateTextureSliceData(LatteTexture* tex, uint32 sliceIndex, uint32 mipIndex, MPTR physImagePtr, MPTR physMipPtr, Latte::E_DIM dim, uint32 width, uint32 height, uint32 depth, uint32 mipLevels, uint32 pitch, Latte::E_HWTILEMODE tileMode, uint32 swizzle, bool dumpTex, uint64* wyDiagOutHash = nullptr, uint32* wyDiagOutHashBytes = nullptr, WyDiagUploadOut* wyDiagOut = nullptr);

static inline uint64 WyDiagCombineHash(uint64 acc, uint64 v)
{
	acc ^= v + 0x9e3779b97f4a7c15ULL + (acc << 6) + (acc >> 2);
	return acc;
}

bool LatteTexture_ReloadData(LatteTexture* tex)
{
	const bool l_wasDataDefined = tex->isDataDefined;
	tex->reloadCount++;
	static const bool s_texBig = []() {
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.texbig", p) > 0 && p[0] == '1';
#else
		return false;
#endif
	}();
	const auto l_tbT0 = s_texBig ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	extern thread_local double g_wyTbDetMs, g_wyTbZcMs, g_wyTbGpuMs, g_wyTbAccMs, g_wyTbRstMs, g_wyTbBegMs, g_wyTbSupMs;
	extern thread_local uint32 g_wyTbGpuCnt, g_wyTbCpuCnt;
	if (s_texBig) { g_wyTbDetMs = g_wyTbZcMs = g_wyTbGpuMs = g_wyTbAccMs = g_wyTbRstMs = g_wyTbBegMs = g_wyTbSupMs = 0.0; g_wyTbGpuCnt = g_wyTbCpuCnt = 0; }
	tex->wyLastReloadAllSlices = false;
	const bool l_traceEligible = LatteTexture_WyDiagEnabled() && (tex->mipLevels >= 2 && std::max(tex->width, tex->height) <= 256);
	const bool l_traceDetail = l_traceEligible && (tex->reloadCount <= 2 || tex->wyDiagRecreateOfId != 0 || (tex->reloadCount % 100) == 0);
	uint64 l_wyDiagUploadHash = 14695981039346656037ULL;
	uint32 l_wyDiagUploadHashBytes = 0;
	uint64 l_wyDiagPayloadHash = 14695981039346656037ULL;
	uint32 l_wyDiagPayloadBytes = 0;
	uint32 l_wyDiagSrcSkipMask = 0;
	uint32 l_wyDiagPaySkipMask = 0;
	uint32 l_wyDiagReadTrackedSlices = 0;
	uint32 l_wyDiagReadUntrackedSlices = 0;
	uint32 l_wyDiagReadOverrunSlices = 0;
	uint32 l_wyDiagReadMaxSpan = 0;
	uint32 l_wyDiagReadMaxOverrun = 0;
	uint32 l_wyDiagReadOps = 0;
	bool allSlicesUploaded = true;
	uint32 l_countUploaded = 0, l_countCleared = 0, l_countSkipped = 0, l_countError = 0;
	std::vector<std::pair<sint32, sint32>> l_freshSkippedSlices;
	auto l_loadSlice = [&](sint32 sliceIndex, sint32 mipIndex)
	{
		WyDiagUploadOut l_out{};
		l_out.wantMipLog = l_traceDetail;
		l_out.trackReadsRequested = l_traceDetail;
		l_out.hashPayloadEligible = l_traceEligible;
		const LatteTextureUploadResult l_result = LatteTextureLoader_UpdateTextureSliceData(tex, sliceIndex, mipIndex, tex->physAddress, tex->physMipAddress, tex->dim, tex->width, tex->height, tex->depth, tex->mipLevels, tex->pitch, tex->tileMode, tex->swizzle, true,
			l_traceEligible ? &l_wyDiagUploadHash : nullptr, l_traceEligible ? &l_wyDiagUploadHashBytes : nullptr, l_traceEligible ? &l_out : nullptr);
		if (l_traceEligible)
		{
			l_wyDiagSrcSkipMask |= l_out.srcSkipMask;
			l_wyDiagPaySkipMask |= (l_out.payloadSkipMask & ~2u);
			if (l_out.payloadBytes > 0)
			{
				if (l_wyDiagPayloadBytes == 0xFFFFFFFFu || l_wyDiagPayloadBytes > 4u * 1024u * 1024u - l_out.payloadBytes)
				{
					l_wyDiagPayloadBytes = 0xFFFFFFFFu;
					l_wyDiagPaySkipMask |= 2u;
				}
				else
				{
					l_wyDiagPayloadHash = WyDiagCombineHash(l_wyDiagPayloadHash, l_out.payloadHash);
					l_wyDiagPayloadBytes += l_out.payloadBytes;
				}
			}
			else if (l_out.payloadSkipMask & 1u)
			{
				l_wyDiagPaySkipMask |= 1u;
			}
			if (l_out.readAttempted)
			{
				if (l_out.readTracked)
				{
					l_wyDiagReadTrackedSlices++;
					l_wyDiagReadMaxSpan = std::max(l_wyDiagReadMaxSpan, l_out.readSpan);
					l_wyDiagReadMaxOverrun = std::max(l_wyDiagReadMaxOverrun, l_out.readMaxOverrun);
					if (l_out.readOverrunOps > 0)
						l_wyDiagReadOverrunSlices++;
				}
				else
				{
					l_wyDiagReadUntrackedSlices++;
				}
				l_wyDiagReadOps += l_out.readOps;
			}
		}
		switch (l_result)
		{
		case LatteTextureUploadResult::Uploaded: l_countUploaded++; break;
		case LatteTextureUploadResult::Cleared: l_countCleared++; allSlicesUploaded = false; break;
		case LatteTextureUploadResult::Skipped:
			l_countSkipped++;
			allSlicesUploaded = false;
			if (!l_wasDataDefined)
				l_freshSkippedSlices.emplace_back(sliceIndex, mipIndex);
			break;
		case LatteTextureUploadResult::Error: l_countError++; allSlicesUploaded = false; break;
		}
	};
	const auto l_tbBbuT0 = s_texBig ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	if (g_renderer)
		g_renderer->texture_beginBatchUpload(tex);
	const double l_tbBbuMs = s_texBig ? std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbBbuT0).count() : 0.0;
	for(sint32 mip=0; mip<tex->mipLevels; mip++)
	{
		if(tex->dim == Latte::E_DIM::DIM_2D_ARRAY ||
			tex->dim == Latte::E_DIM::DIM_2D_ARRAY_MSAA )
		{
			sint32 numSlices = std::max(tex->depth, 1);
			for(sint32 s=0; s<numSlices; s++)
				l_loadSlice(s, mip);
		}
		else if( tex->dim == Latte::E_DIM::DIM_CUBEMAP )
		{
			cemu_assert_debug((tex->depth % 6) == 0);
			sint32 numFullCubeMaps = tex->depth/6; // number of cubemaps (if numFullCubeMaps is >1 then this texture is a cubemap array)
			for(sint32 s=0; s<numFullCubeMaps*6; s++)
				l_loadSlice(s, mip);
		}
		else if( tex->dim == Latte::E_DIM::DIM_3D )
		{
			sint32 mipDepth = std::max(tex->depth>>mip, 1);
			for(sint32 s=0; s<mipDepth; s++)
			{
				l_loadSlice(s, mip);
			}
		}
		else
		{
			// load slice 0
			l_loadSlice(0, mip);
		}
	}
	const auto l_tbEndT0 = s_texBig ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	if (g_renderer)
		g_renderer->texture_endBatchUpload(tex);
	if (s_texBig)
	{
		const auto l_tbEnd = std::chrono::steady_clock::now();
		const double l_tbEndMs = std::chrono::duration<double, std::milli>(l_tbEnd - l_tbEndT0).count();
		const double l_tbMs = std::chrono::duration<double, std::milli>(l_tbEnd - l_tbT0).count();
		static uint32 s_tfFrame = 0xFFFFFFFFu;
		static uint32 s_tfCnt = 0, s_tfNew = 0, s_tfRel = 0, s_tfGpuN = 0, s_tfCpuN = 0, s_tfNonBcN = 0;
		static double s_tfMs = 0.0, s_tfBigMs = 0.0, s_tfSmMs = 0.0;
		const uint32 l_curF = LatteGPUState.frameCounter;
		if (l_curF != s_tfFrame)
		{
			if (s_tfFrame != 0xFFFFFFFFu && (s_tfMs >= 25.0 || s_tfCnt >= 20))
				cemuLog_log(LogType::Force, "[TEXFRAME] f={} n={} new={} rel={} totMs={:.2f} (big>=3={:.2f} sm<3={:.2f} gpuN={} cpuBcN={} nonBcN={})",
					s_tfFrame, s_tfCnt, s_tfNew, s_tfRel, s_tfMs, s_tfBigMs, s_tfSmMs, s_tfGpuN, s_tfCpuN, s_tfNonBcN);
			s_tfFrame = l_curF;
			s_tfCnt = s_tfNew = s_tfRel = s_tfGpuN = s_tfCpuN = s_tfNonBcN = 0;
			s_tfMs = s_tfBigMs = s_tfSmMs = 0.0;
		}
		s_tfCnt++;
		if (tex->reloadCount == 1) s_tfNew++; else s_tfRel++;
		if (g_wyTbGpuCnt > 0) s_tfGpuN++;
		else if (tex->format == Latte::E_GX2SURFFMT::BC1_UNORM || tex->format == Latte::E_GX2SURFFMT::BC1_SRGB ||
			tex->format == Latte::E_GX2SURFFMT::BC3_UNORM || tex->format == Latte::E_GX2SURFFMT::BC3_SRGB ||
			tex->format == Latte::E_GX2SURFFMT::BC4_UNORM || tex->format == Latte::E_GX2SURFFMT::BC5_UNORM) s_tfCpuN++;
		else s_tfNonBcN++;
		s_tfMs += l_tbMs;
		if (l_tbMs >= 3.0) s_tfBigMs += l_tbMs; else s_tfSmMs += l_tbMs;
		if (l_tbMs >= 3.0)
		{
			const bool l_isBc1 = (tex->format == Latte::E_GX2SURFFMT::BC1_UNORM || tex->format == Latte::E_GX2SURFFMT::BC1_SRGB);
			const bool l_isBc3 = (tex->format == Latte::E_GX2SURFFMT::BC3_UNORM || tex->format == Latte::E_GX2SURFFMT::BC3_SRGB);
			const uint64 l_basePx = (uint64)std::max(1, tex->width) * (uint64)std::max(1, tex->height) * (uint64)std::max(1, tex->depth);
			const uint64 l_mipFactor = (tex->mipLevels > 1) ? 4ull : 3ull;
			const uint64 l_decBytes = (l_basePx * 4ull * l_mipFactor) / 3ull;
			const uint64 l_cmpBytes = l_isBc1 ? (l_decBytes / 8ull) : (l_isBc3 ? (l_decBytes / 4ull) : 0ull);
			cemuLog_log(LogType::Force, "[TEXBIG] f={} tex={:p} phys=0x{:08x} mip=0x{:08x} seq={} reason={} dim={} {}x{}x{} mips={} fmt=0x{:x} tm={} rb={} def={} decMB={:.1f} cmpMB={:.1f} took={:.2f}ms (bbu={:.2f} beg={:.2f} sup={:.2f} det={:.2f} zc={:.2f} gpuRec={:.2f} acc={:.2f} rst={:.2f} end={:.2f} gpuSl={} cpuSl={})",
				LatteGPUState.frameCounter, (const void*)tex, tex->physAddress, tex->physMipAddress, tex->reloadCount,
				(tex->reloadCount == 1) ? "new" : (l_wasDataDefined ? "reload" : "redef"),
				(int)tex->dim, tex->width, tex->height, tex->depth, tex->mipLevels,
				(int)tex->format, (int)tex->tileMode, tex->enableReadback ? 1 : 0, l_wasDataDefined ? 1 : 0,
				(double)l_decBytes / (1024.0 * 1024.0), (double)l_cmpBytes / (1024.0 * 1024.0), l_tbMs,
				l_tbBbuMs, g_wyTbBegMs, g_wyTbSupMs, g_wyTbDetMs, g_wyTbZcMs, g_wyTbGpuMs, g_wyTbAccMs, g_wyTbRstMs, l_tbEndMs, g_wyTbGpuCnt, g_wyTbCpuCnt);
		}
	}
	if (!l_wasDataDefined && l_countSkipped > 0 && g_renderer)
	{
		// A brand-new texture whose some slices failed source validation would otherwise stay in
		// VK_IMAGE_LAYOUT_UNDEFINED for those slices. Give them a deterministic zero clear once
		// on creation so the initial state is well-defined and reproducible after eviction+recreate.
		// Never do this on reloads: Skipped on an existing texture intentionally preserves its content.
		for (const auto& l_skipped : l_freshSkippedSlices)
		{
			if (tex->isDepth)
				g_renderer->texture_clearDepthSlice(tex, (uint32)l_skipped.first, l_skipped.second, true, tex->hasStencil, 0.0f, 0);
			else
				g_renderer->texture_clearColorSlice(tex, l_skipped.first, l_skipped.second, 0.0f, 0.0f, 0.0f, 0.0f);
		}
	}
	// AndWellU fix15h:
	//  - wyLastReloadAllSlices is true only when every mip/slice uploaded from own guest RAM (rule C,
	//    default eviction positive evidence until the provenance mechanism is validated).
	//  - wyRamRestorable keeps fix15d/e rule (skipped/mixed with cleared==0 && error==0; cleared/error
	//    stay non-restorable) so debug.andwellu.texrb=1 can switch to rule B at runtime without rebuild.
	//  - wyContentNotFromOwnRam is monotonic and NOT cleared here in the first round (see fix15h cross).
	if (l_traceEligible)
	{
		// fix15k-diag: commit source/payload baselines only after every slice/mip uploaded successfully.
		// A failed/partial reload keeps the last successful baseline; a full reload whose summary was
		// skipped/incomplete invalidates the baseline instead of letting an older digest masquerade as newest.
		tex->wyDiagUploadHashEligible = true;
		tex->wyDiagPayloadHashEligible = true;
		tex->wyDiagSourceSkipMask = l_wyDiagSrcSkipMask;
		tex->wyDiagPayloadSkipMask = l_wyDiagPaySkipMask;
		tex->wyDiagReadSlicesTracked = l_wyDiagReadTrackedSlices;
		tex->wyDiagReadSlicesUntracked = l_wyDiagReadUntrackedSlices;
		tex->wyDiagReadSlicesOverrun = l_wyDiagReadOverrunSlices;
		tex->wyDiagReadMaxSpan = l_wyDiagReadMaxSpan;
		tex->wyDiagReadMaxOverrun = l_wyDiagReadMaxOverrun;
		tex->wyDiagReadTotalOps = l_wyDiagReadOps;
		if (allSlicesUploaded)
		{
			if (l_wyDiagUploadHashBytes > 0 && l_wyDiagUploadHashBytes != 0xFFFFFFFFu)
			{
				tex->wyDiagUploadHash = l_wyDiagUploadHash;
				tex->wyDiagUploadHashBytes = l_wyDiagUploadHashBytes;
				tex->wyDiagUploadHashValid = true;
			}
			else
			{
				tex->wyDiagUploadHash = 0;
				tex->wyDiagUploadHashBytes = l_wyDiagUploadHashBytes;
				tex->wyDiagUploadHashValid = false;
			}
			if (l_wyDiagPayloadBytes > 0 && l_wyDiagPayloadBytes != 0xFFFFFFFFu && (l_wyDiagPaySkipMask & (1u | 2u | 4u)) == 0)
			{
				tex->wyDiagPayloadHash = l_wyDiagPayloadHash;
				tex->wyDiagPayloadHashBytes = l_wyDiagPayloadBytes;
				tex->wyDiagPayloadHashValid = true;
			}
			else
			{
				tex->wyDiagPayloadHash = 0;
				tex->wyDiagPayloadHashBytes = l_wyDiagPayloadBytes;
				tex->wyDiagPayloadHashValid = false;
			}
		}
		if (l_traceDetail)
		{
			cemuLog_log(LogType::Force, "AndWellUTexDiagTx: id={} recreateOf={} sameKey={} reload={} phys={:08x} physMip={:08x} dim={} fmt={:04x} texWHtD={}x{}x{} mips={} pitch={} swz={:04x} tile={:02x} uploaded={} cleared={} skipped={} error={} allSlices={} srcHash={:016x} srcBytes={} srcValid={} srcSkip={} payHash={:016x} payBytes={} payValid={} paySkip={} readTrackedSlices={} readUntrackedSlices={} readOverrunSlices={} readMaxSpan={} readMaxOverrun={} readOps={} droppedMipLines={}",
				tex->wyDiagId, tex->wyDiagRecreateOfId, tex->wyDiagRecreateSameKey ? 1 : 0, tex->reloadCount,
				tex->physAddress, tex->physMipAddress, (uint32)tex->dim, (uint32)tex->format,
				tex->width, tex->height, tex->depth, tex->mipLevels, tex->pitch, tex->swizzle, (uint32)tex->tileMode,
				l_countUploaded, l_countCleared, l_countSkipped, l_countError, allSlicesUploaded ? 1 : 0,
				tex->wyDiagUploadHash, tex->wyDiagUploadHashBytes, tex->wyDiagUploadHashValid ? 1 : 0, l_wyDiagSrcSkipMask,
				tex->wyDiagPayloadHash, tex->wyDiagPayloadHashBytes, tex->wyDiagPayloadHashValid ? 1 : 0, l_wyDiagPaySkipMask,
				l_wyDiagReadTrackedSlices, l_wyDiagReadUntrackedSlices, l_wyDiagReadOverrunSlices,
				l_wyDiagReadMaxSpan, l_wyDiagReadMaxOverrun, l_wyDiagReadOps, tex->wyDiagTraceDroppedMipLines);
		}
	}
	tex->wyLastReloadAllSlices = allSlicesUploaded;
	if (allSlicesUploaded)
	{
		tex->lastUpdateEventCounter = LatteTexture_getNextUpdateEventCounter();
		tex->wyDynSynced = false;
		tex->wyRamRestorable = true;
	}
	else
	{
		if (l_countSkipped > 0)
		{
			tex->wyRamRestorable = (l_countCleared == 0 && l_countError == 0);
			tex->lastUpdateEventCounter = LatteTexture_getNextUpdateEventCounter();
		}
		else
		{
			tex->wyRamRestorable = false;
		}
		static std::atomic<uint32> s_wyReloadFailLog{ 0 };
		const uint32 l_idx = s_wyReloadFailLog.fetch_add(1, std::memory_order_relaxed);
		if (l_idx < 20 || (l_idx % 500) == 0)
			cemuLog_log(LogType::Force, "AndWellUUploadIncomplete[{}]: frame={} addr={:08x} {}x{} fmt={:04x} uploaded={} cleared={} skipped={} error={} wyDynSynced={} ramRestorable={} reload={} wasDefined={}",
				l_idx, LatteGPUState.frameCounter, tex->physAddress, tex->width, tex->height, (uint32)tex->format,
				l_countUploaded, l_countCleared, l_countSkipped, l_countError, tex->wyDynSynced ? 1 : 0, tex->wyRamRestorable ? 1 : 0,
				tex->reloadCount, l_wasDataDefined ? 1 : 0);
	}
	return allSlicesUploaded;
}

bool WyB1ProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_b1Prof = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.b1prof", p) > 0 && p[0] == '1';
	}();
	return s_b1Prof;
#else
	return false;
#endif
}

static uint64 s_b1SubCr = 0, s_b1SubRel = 0, s_b1SubDec = 0, s_b1SubUp = 0, s_b1SubAlc = 0, s_b1SubZc = 0;
static uint32 s_b1SubTexN = 0, s_b1SubSliceN = 0;

void WyB1ProfAddDecodeUpload(uint64 decTsc, uint64 upTsc)
{
	s_b1SubDec += decTsc;
	s_b1SubUp += upTsc;
	s_b1SubSliceN++;
}

void WyB1ProfAddRelSub(uint64 alcTsc, uint64 zcTsc)
{
	s_b1SubAlc += alcTsc;
	s_b1SubZc += zcTsc;
}

LatteTextureView* LatteTexture_CreateTexture(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth)
{
	const bool l_b1p = WyB1ProfEnabled();
	const uint64 l_cr0 = l_b1p ? PPCTimer_getRawTsc() : 0;
	const auto tex = g_renderer->texture_createTextureEx(dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth);
	if (l_b1p) { s_b1SubCr += PPCTimer_getRawTsc() - l_cr0; s_b1SubTexN++; }

	// init slice/mip info array
	LatteTexture_InitSliceAndMipInfo(tex);
	LatteTexture_RegisterTextureMemoryOccupancy(tex);
	cemu_assert_debug(mipLevels != 0);

	LatteTexture_WyDiagOnCreateBegin(tex);
	const uint64 l_rel0 = l_b1p ? PPCTimer_getRawTsc() : 0;
	LatteTexture_ReloadData(tex);
	if (l_b1p) { s_b1SubRel += PPCTimer_getRawTsc() - l_rel0; }
	LatteTexture_WyDiagOnCreate(tex);
	LatteTC_MarkTextureStillInUse(tex);
	LatteTC_RegisterTexture(tex);

	// create initial view that maps to the whole texture
	tex->baseView = tex->GetOrCreateView(0, tex->mipLevels, 0, tex->depth);
	return tex->baseView;
}

Latte::E_GX2SURFFMT LatteTexture_ReconstructGX2Format(const Latte::LATTE_SQ_TEX_RESOURCE_WORD1_N& texUnitWord1, const Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N& texUnitWord4)
{
	Latte::E_GX2SURFFMT gx2Format = (Latte::E_GX2SURFFMT)texUnitWord1.get_DATA_FORMAT();
	auto nfa = texUnitWord4.get_NUM_FORM_ALL();
	if (nfa == Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N::E_NUM_FORMAT_ALL::NUM_FORMAT_SCALED)
		gx2Format |= Latte::E_GX2SURFFMT::FMT_BIT_FLOAT;
	else if (nfa == Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N::E_NUM_FORMAT_ALL::NUM_FORMAT_INT)
		gx2Format |= Latte::E_GX2SURFFMT::FMT_BIT_INT;

	if(texUnitWord4.get_FORCE_DEGAMMA())
		gx2Format |= Latte::E_GX2SURFFMT::FMT_BIT_SRGB;

	if (texUnitWord4.get_FORMAT_COMP_X() == Latte::LATTE_SQ_TEX_RESOURCE_WORD4_N::E_FORMAT_COMP::COMP_SIGNED)
		gx2Format |= Latte::E_GX2SURFFMT::FMT_BIT_SIGNED;

	return gx2Format;
}

void LatteTexture_updateTexturesForStage(LatteDecompilerShader* shaderContext, uint32 glBackendBaseTexUnit, _LatteRegisterSetTextureUnit* texRegBase)
{
#ifdef __ANDROID__
	static const bool s_b1Prof = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.b1prof", p) > 0 && p[0] == '1';
	}();
#else
	static const bool s_b1Prof = false;
#endif
	extern void WyB1ProfAdd(uint64 mapTsc, uint64 reloadTsc, uint64 dynTsc, uint64 chgTsc, uint32 mapN, uint32 reloadN, uint32 l1MissN);
	uint64 bpMap = 0, bpReload = 0, bpDyn = 0, bpChg = 0;
	uint32 bpMapN = 0, bpReloadN = 0, bpL1MissN = 0;

	// G-2B Round 6 + ag_p45: per-host-unit 4-way L1 register-to-view cache (invalidated whenever LatteTextureViewLookupCache changes)
	constexpr uint32 kTexUnitL1Ways = 4;
	struct WyTexUnitL1Entry
	{
		uint64 lookupGen{ 0 };
		uint32 words[6]{};
		bool isDepthSampler{ false };
		LatteTextureView* view{ nullptr };
		uint32 swizzle{ 0 };
		MPTR physMipAddr{ 0 };
		uint32 viewFirstMip{ 0 };
		uint32 viewNumMips{ 0 };
	};
	struct WyTexUnitL1Set
	{
		uint32 nextSlot{ 0 };
		WyTexUnitL1Entry ways[kTexUnitL1Ways]{};
	};
	static WyTexUnitL1Set s_texUnitL1[LATTE_NUM_MAX_TEX_UNITS]{};
	const uint64 l_lookupGen = LatteTextureViewLookupCache::GetLookupCacheGeneration();

	for (sint32 z = 0; z < shaderContext->textureUnitListCount; z++)
	{
		sint32 textureIndex = shaderContext->textureUnitList[z];
		const auto& texRegister = texRegBase[textureIndex];

		// get physical address of texture data
		MPTR physAddr = (texRegister.word2.get_BASE_ADDRESS() << 8);
		if (physAddr == MPTR_NULL)
			continue; // invalid data

		const bool isDepthSampler = shaderContext->textureUsesDepthCompare[textureIndex];
		const uint32 hostUnit = (uint32)textureIndex + glBackendBaseTexUnit;
		const uint32* rawWords = reinterpret_cast<const uint32*>(&texRegister);
		LatteTextureView* textureView = nullptr;
		uint32 swizzle = 0;
		MPTR physMipAddr = 0;
		uint32 viewFirstMip = 0;
		uint32 viewNumMips = 0;

		if (hostUnit < LATTE_NUM_MAX_TEX_UNITS)
		{
			const WyTexUnitL1Set& set = s_texUnitL1[hostUnit];
			for (uint32 w = 0; w < kTexUnitL1Ways; ++w)
			{
				const WyTexUnitL1Entry& l1 = set.ways[w];
				if (l1.lookupGen == l_lookupGen && l1.view != nullptr && l1.isDepthSampler == isDepthSampler &&
					l1.words[0] == rawWords[0] && l1.words[1] == rawWords[1] && l1.words[2] == rawWords[2] &&
					l1.words[3] == rawWords[3] && l1.words[4] == rawWords[4] && l1.words[5] == rawWords[5])
				{
					textureView = l1.view;
					swizzle = l1.swizzle;
					physMipAddr = l1.physMipAddr;
					viewFirstMip = l1.viewFirstMip;
					viewNumMips = l1.viewNumMips;
					break;
				}
			}
		}

		if (textureView == nullptr)
		{
			physMipAddr = (texRegister.word3.get_MIP_ADDRESS() << 8);

			// word0
			const auto word0 = texRegister.word0;
			auto dim = word0.get_DIM();
			uint32 pitch = (word0.get_PITCH() + 1) << 3;
			uint32 width = word0.get_WIDTH() + 1;
			auto tileMode = word0.get_TILE_MODE();
			// word1
			const auto word1 = texRegister.word1;
			uint32 depth = word1.get_DEPTH();
			if (dim == Latte::E_DIM::DIM_2D_ARRAY || dim == Latte::E_DIM::DIM_3D || dim == Latte::E_DIM::DIM_2D_ARRAY_MSAA || dim == Latte::E_DIM::DIM_1D_ARRAY)
			{
				depth = depth + 1;
			}
			else
			{
				if (dim == Latte::E_DIM::DIM_CUBEMAP)
					depth = 6 * (depth + 1);
				if (depth == 0)
					depth = 1;
			}
			uint32 height = word1.get_HEIGHT() + 1;
			if (dim == Latte::E_DIM::DIM_1D || dim == Latte::E_DIM::DIM_1D_ARRAY)
				height = 1;
			if (Latte::IsCompressedFormat(word1.get_DATA_FORMAT()))
				pitch /= 4;
			// view slice
			const auto word4 = texRegister.word4;
			const auto word5 = texRegister.word5;

			uint32 viewFirstSlice = word5.get_BASE_ARRAY();
			uint32 viewNumSlices = word5.get_LAST_ARRAY() + 1 - viewFirstSlice;

			viewFirstMip = word4.get_BASE_LEVEL();
			viewNumMips = word5.get_LAST_LEVEL() + 1 - viewFirstMip;

			cemu_assert_debug(viewNumMips != 0);

			Latte::E_GX2SURFFMT format = LatteTexture_ReconstructGX2Format(word1, word4);

			// todo - AA
			if (dim == Latte::E_DIM::DIM_2D_MSAA)
			{
				// MSAA only supports one mip level?
				// without this we encounter a crash in The Mysterious Cities of Gold: Secret Paths due to it setting mip count to 2 and leaving mip pointer on an invalid uninitialized value
				viewFirstMip = 0;
				viewNumMips = 1;
			}

			// swizzle
			if (Latte::TM_IsMacroTiled(tileMode))
			{
				// extract swizzle bits from pointer if macro-tiled
				swizzle = (physAddr & 0x700);
				physAddr &= ~0x700;
			}

			// look for already existing texture
			if (!isDepthSampler)
				textureView = LatteTextureViewLookupCache::lookup(physAddr, width, height, depth, pitch, viewFirstMip, viewNumMips, viewFirstSlice, viewNumSlices, format, dim);
			else
				textureView = LatteTextureViewLookupCache::lookupWithColorOrDepthType(physAddr, width, height, depth, pitch, viewFirstMip, viewNumMips, viewFirstSlice, viewNumSlices, format, dim, true);
			if (!textureView)
			{
				// view not found, create a new mapping which will also create a new texture if necessary
				const uint64 t0 = s_b1Prof ? PPCTimer_getRawTsc() : 0;
				textureView = LatteTexture_CreateMapping(physAddr, physMipAddr, width, height, depth, pitch, tileMode, swizzle, viewFirstMip, viewNumMips, viewFirstSlice, viewNumSlices, format, dim, dim, isDepthSampler);
				if (s_b1Prof) { bpMap += PPCTimer_getRawTsc() - t0; bpMapN++; }
				if (textureView == nullptr)
					continue;
				LatteGPUState.repeatTextureInitialization = true;
			}
			else if (hostUnit < LATTE_NUM_MAX_TEX_UNITS)
			{
				if (s_b1Prof) bpL1MissN++;
				WyTexUnitL1Set& set = s_texUnitL1[hostUnit];
				WyTexUnitL1Entry& l1 = set.ways[set.nextSlot];
				set.nextSlot = (set.nextSlot + 1) & (kTexUnitL1Ways - 1);
				l1.lookupGen = l_lookupGen;
				l1.words[0] = rawWords[0];
				l1.words[1] = rawWords[1];
				l1.words[2] = rawWords[2];
				l1.words[3] = rawWords[3];
				l1.words[4] = rawWords[4];
				l1.words[5] = rawWords[5];
				l1.isDepthSampler = isDepthSampler;
				l1.view = textureView;
				l1.swizzle = swizzle;
				l1.physMipAddr = physMipAddr;
				l1.viewFirstMip = viewFirstMip;
				l1.viewNumMips = viewNumMips;
			}
		}

#ifdef ENABLE_OPENGL
		if (g_renderer->GetType() == RendererAPI::OpenGL)
		{
			// on OpenGL, texture views and sampler parameters are tied together (we are avoiding sampler objects due to driver bugs)
			// in order to emulate different sampler parameters when a texture is bound multiple times we create extra views
			OpenGLRenderer* rendererGL = static_cast<OpenGLRenderer*>(g_renderer.get());

			// if this texture is bound multiple times then use alternative views
			if (textureView->lastTextureBindIndex == LatteGPUState.textureBindCounter)
			{
				LatteTextureViewGL* textureViewGL = (LatteTextureViewGL*)textureView;
				// get next unused alternative texture view
				while (true)
				{
					textureViewGL = textureViewGL->GetAlternativeView();
					if (textureViewGL->lastTextureBindIndex != LatteGPUState.textureBindCounter)
						break;
				}
				textureView = textureViewGL;
			}
			textureView->lastTextureBindIndex = LatteGPUState.textureBindCounter;
			rendererGL->renderstate_updateTextureSettingsGL(shaderContext, textureView, textureIndex + glBackendBaseTexUnit, texRegister.word4, textureIndex, isDepthSampler);
		}
#endif

		g_renderer->texture_setLatteTexture(textureView, textureIndex + glBackendBaseTexUnit);
		// update if data changed
		bool swizzleChanged = false;
		if (textureView->baseTexture->swizzle != swizzle)
		{
			debug_printf("BaseSwizzle diff prev %08x new %08x rt %08x tm %d\n", textureView->baseTexture->swizzle, swizzle, textureView->baseTexture->lastRenderTargetSwizzle, textureView->baseTexture->tileMode);
			if (swizzle == textureView->baseTexture->lastRenderTargetSwizzle)
			{
				// last render to texture updated the swizzle and we can assume the texture data is still valid
				textureView->baseTexture->swizzle = textureView->baseTexture->lastRenderTargetSwizzle;
			}
			else
			{
				// reload texture
				swizzleChanged = true;
			}
		}
		else if ((viewFirstMip + viewNumMips) > 1 && (textureView->baseTexture->physMipAddress != physMipAddr))
		{
			debug_printf("MipPhys/Swizzle change diff prev %08x new %08x tm %d\n", textureView->baseTexture->physMipAddress, physMipAddr, textureView->baseTexture->tileMode);
			swizzleChanged = true;
			cemu_assert_debug(physMipAddr != MPTR_NULL);
		}
		// check for changes
		// AndWellU: unified guard decision (honors debug.andwellu.guard=0 just like LatteTexture.cpp)
		LatteTexture* l_baseTexture = textureView->baseTexture;
		const uint64 bpC0 = s_b1Prof ? PPCTimer_getRawTsc() : 0;
		const bool l_textureChanged = LatteTC_HasTextureChanged(l_baseTexture);
		if (s_b1Prof) bpChg += PPCTimer_getRawTsc() - bpC0;
		const bool l_guardBlocks = l_textureChanged && LatteTexture_GuardBlocksRamReload("legacy", l_baseTexture);
		if ((l_textureChanged && !l_guardBlocks) || swizzleChanged)
		{
			debug_printf("Reload texture 0x%08x res %dx%d memRange %08x-%08x SwizzleChange: %s\n", l_baseTexture->physAddress, l_baseTexture->width, l_baseTexture->height, l_baseTexture->texDataPtrLow, l_baseTexture->texDataPtrHigh, swizzleChanged ? "yes" : "no");
			// update swizzle / changed mip address
			if (swizzleChanged)
			{
				l_baseTexture->swizzle = swizzle;
				if ((viewFirstMip + viewNumMips) > 1)
				{
					l_baseTexture->physMipAddress = physMipAddr;
				}
			}
			debug_printf("Reload reason: Data-change when bound as texture (new hash 0x%08x)\n", l_baseTexture->texDataHash2);
			static const bool s_tbReload = []() {
#if defined(__ANDROID__)
				char p[PROP_VALUE_MAX] = { 0 };
				return __system_property_get("debug.andwellu.texbig", p) > 0 && p[0] == '1';
#else
				return false;
#endif
			}();
			if (s_tbReload && l_baseTexture->depth >= 16 && std::max(l_baseTexture->width, l_baseTexture->height) >= 512)
			{
				cemuLog_log(LogType::Force, "[TEXRELOAD-WHY] f={} tex={:p} phys=0x{:08x} mip=0x{:08x} {}x{}x{} mips={} fmt=0x{:x} seq={} chg={} guard={} swzChg={} oldSwz=0x{:x} newSwz=0x{:x} oldMip=0x{:08x} newMip=0x{:08x} hash=0x{:08x}",
					LatteGPUState.frameCounter, (const void*)l_baseTexture, l_baseTexture->physAddress, l_baseTexture->physMipAddress,
					l_baseTexture->width, l_baseTexture->height, l_baseTexture->depth, l_baseTexture->mipLevels, (int)l_baseTexture->format,
					l_baseTexture->reloadCount, l_textureChanged ? 1 : 0, l_guardBlocks ? 1 : 0, swizzleChanged ? 1 : 0,
					l_baseTexture->swizzle, swizzle, l_baseTexture->physMipAddress, physMipAddr, l_baseTexture->texDataHash2);
			}
			const uint64 bpR0 = s_b1Prof ? PPCTimer_getRawTsc() : 0;
			LatteTexture_ReloadData(l_baseTexture);
			if (s_b1Prof) { bpReload += PPCTimer_getRawTsc() - bpR0; bpReloadN++; }
		}
		LatteTexture* baseTexture = textureView->baseTexture;
		if (baseTexture->reloadFromDynamicTextures)
		{
			const uint64 bpD0 = s_b1Prof ? PPCTimer_getRawTsc() : 0;
			LatteTexture_UpdateCacheFromDynamicTextures(baseTexture);
			if (s_b1Prof) bpDyn += PPCTimer_getRawTsc() - bpD0;
			baseTexture->reloadFromDynamicTextures = false;
		}
		LatteTC_MarkTextureStillInUse(baseTexture);

		// check if barrier is necessary
		if ((sint32)(LatteGPUState.drawCallCounter - baseTexture->lastUnflushedRTDrawcallIndex) < 2)
		{
			LatteGPUState.requiresTextureBarrier = true;
			baseTexture->lastUnflushedRTDrawcallIndex = 0;
		}
		// update scale
		float texScaleU, texScaleV;
		if (baseTexture->overwriteInfo.hasResolutionOverwrite == false)
		{
			texScaleU = 1.0f;
			texScaleV = 1.0f;
		}
		else
		{
			texScaleU = (float)baseTexture->overwriteInfo.width / (float)baseTexture->width;
			texScaleV = (float)baseTexture->overwriteInfo.height / (float)baseTexture->height;
		}
		LatteTexture_setEffectiveTextureScale(shaderContext->shaderType, textureIndex, texScaleU, texScaleV);
	}
	if (s_b1Prof)
		WyB1ProfAdd(bpMap, bpReload, bpDyn, bpChg, bpMapN, bpReloadN, bpL1MissN);
}

void WyB1ProfAdd(uint64 mapTsc, uint64 reloadTsc, uint64 dynTsc, uint64 chgTsc, uint32 mapN, uint32 reloadN, uint32 l1MissN)
{
	static uint64 s_map = 0, s_reload = 0, s_dyn = 0, s_chg = 0;
	static uint64 s_curFrameMap = 0, s_maxFrameMap = 0;
	static uint32 s_maxFrameMapF = 0;
	static uint32 s_mapN = 0, s_reloadN = 0, s_l1MissN = 0, s_lastF = 0, s_fAccum = 0;
	s_map += mapTsc; s_reload += reloadTsc; s_dyn += dynTsc; s_chg += chgTsc;
	s_mapN += mapN; s_reloadN += reloadN; s_l1MissN += l1MissN;
	s_curFrameMap += mapTsc;
	const uint32 cf = LatteGPUState.frameCounter;
	if (cf == s_lastF) return;
	if (s_curFrameMap > s_maxFrameMap) { s_maxFrameMap = s_curFrameMap; s_maxFrameMapF = s_lastF; }
	s_curFrameMap = 0;
	s_lastF = cf;
	if (++s_fAccum < 30) return;
	const double mapMs = (double)PPCTimer_tscToMicroseconds(s_map) * 1e-3;
	const double maxMapMs = (double)PPCTimer_tscToMicroseconds(s_maxFrameMap) * 1e-3;
	const double relMs = (double)PPCTimer_tscToMicroseconds(s_reload) * 1e-3;
	const double dynMs = (double)PPCTimer_tscToMicroseconds(s_dyn) * 1e-3;
	const double chgMs = (double)PPCTimer_tscToMicroseconds(s_chg) * 1e-3;
	if (cf >= 3000 && (mapMs + relMs + dynMs + chgMs >= 5.0))
	{
		const double crMs = (double)PPCTimer_tscToMicroseconds(s_b1SubCr) * 1e-3;
		const double relSubMs = (double)PPCTimer_tscToMicroseconds(s_b1SubRel) * 1e-3;
		const double decMs = (double)PPCTimer_tscToMicroseconds(s_b1SubDec) * 1e-3;
		const double upMs = (double)PPCTimer_tscToMicroseconds(s_b1SubUp) * 1e-3;
		const double alcMs = (double)PPCTimer_tscToMicroseconds(s_b1SubAlc) * 1e-3;
		const double zcMs = (double)PPCTimer_tscToMicroseconds(s_b1SubZc) * 1e-3;
		cemuLog_log(LogType::Force, "[B1PROF] f={} map={:.2f}ms({} max={:.2f}ms@f{}) [cr={:.2f}ms({}) rel={:.2f}ms alc={:.2f}ms zc={:.2f}ms dec={:.2f}ms up={:.2f}ms sl={}] reload={:.2f}ms({}) dyn={:.2f}ms chg={:.2f}ms l1Miss={}",
			cf, mapMs, s_mapN, maxMapMs, s_maxFrameMapF, crMs, s_b1SubTexN, relSubMs, alcMs, zcMs, decMs, upMs, s_b1SubSliceN, relMs, s_reloadN, dynMs, chgMs, s_l1MissN);
	}
	s_map = s_reload = s_dyn = s_chg = 0;
	s_maxFrameMap = 0; s_maxFrameMapF = 0;
	s_mapN = s_reloadN = s_l1MissN = s_fAccum = 0;
	s_b1SubCr = s_b1SubRel = s_b1SubDec = s_b1SubUp = s_b1SubAlc = s_b1SubZc = 0;
	s_b1SubTexN = s_b1SubSliceN = 0;
}

// initialize textures used by the current drawcall
// Sets LatteGPUState.repeatTextureInitialization to true if a new texture mapping was created (indicating that this function must be called again)
// also sets LatteGPUState.requiresTextureBarrier to true if texture barrier is required
void LatteTexture_updateTextures()
{
	LatteGPUState.textureBindCounter++;
	// pixel shader
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	if (pixelShader)
		LatteTexture_updateTexturesForStage(pixelShader, LATTE_CEMU_PS_TEX_UNIT_BASE, LatteGPUState.contextNew.SQ_TEX_START_PS);
	// vertex shader
	LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
	cemu_assert_debug(vertexShader != nullptr);
	LatteTexture_updateTexturesForStage(vertexShader, LATTE_CEMU_VS_TEX_UNIT_BASE, LatteGPUState.contextNew.SQ_TEX_START_VS);
	// geometry shader
	LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();
	if (geometryShader)
		LatteTexture_updateTexturesForStage(geometryShader, LATTE_CEMU_GS_TEX_UNIT_BASE, LatteGPUState.contextNew.SQ_TEX_START_GS);
}

sint32 LatteTexture_getEffectiveWidth(LatteTexture* texture)
{
	if (texture->overwriteInfo.hasResolutionOverwrite)
		return texture->overwriteInfo.width;
	return texture->width;
}

// returns true if the two textures have the same rescale factor
bool LatteTexture_doesEffectiveRescaleRatioMatch(LatteTexture* texture1, sint32 mipLevel1, LatteTexture* texture2, sint32 mipLevel2)
{
	double widthRatio1 = (double)LatteTexture_getEffectiveWidth(texture1) / (double)texture1->width;
	double widthRatio2 = (double)LatteTexture_getEffectiveWidth(texture2) / (double)texture2->width;
	// the difference between the factors must be less than 5%
	double diff = widthRatio1 / widthRatio2;
	if (abs(1.0 - diff) > 0.05)
	{
		return false;
	}
	return true;
}

void LatteTexture_scaleToEffectiveSize(LatteTexture* texture, sint32* x, sint32* y, sint32 mipLevel)
{
	if( texture->overwriteInfo.hasResolutionOverwrite == false )
		return;
	*x = *x * std::max(1,texture->overwriteInfo.width>>mipLevel) / std::max(1,texture->width>>mipLevel);
	*y = *y * std::max(1,texture->overwriteInfo.height>>mipLevel) / std::max(1, texture->height>>mipLevel);
}

uint64 _textureUpdateEventCounter = 1;

uint64 LatteTexture_getNextUpdateEventCounter()
{
	uint64 counter = _textureUpdateEventCounter;
	_textureUpdateEventCounter++;
	return counter;
}

void LatteTexture_init()
{
}
