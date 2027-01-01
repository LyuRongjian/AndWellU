#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/WyAttribSnapshot.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/WyClrShadowState.h"
#include "Cafe/HW/Latte/Core/WyCopyShadowState.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Espresso/PPCCpuProf.h" // OE363: [C]/[I] 归因
#include "Cafe/HW/Latte/Core/WyTraceWriter.h"
#if defined(ANDWELLU_ENABLE_JITMAP_DIAG) && ANDWELLU_ENABLE_JITMAP_DIAG
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h" // OE399: jitmap diagnostic
#endif
#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "WindowSystem.h"
#if defined(__ANDROID__)
extern "C" void WyLazyWatch_GetStats(uint32_t* protectOk, uint32_t* protectFail, uint32_t* faults);
extern "C" int WyLazyWatch_IsProcessEnabled();
#endif
#include "config/ActiveSettings.h"
#include "Cemu/Logging/CemuLogging.h"
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <string>
#include <ctime>
#include <atomic>
#include <mutex>
#if defined(__linux__) || defined(__ANDROID__)
#include <time.h>
#endif
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

static void WyTracePrintf(FILE* f, const char* fmt, ...);
static void WyTracePuts(FILE* f, const char* text);

performanceMonitor_t performanceMonitor{};

uint64 WyPerf_GetThreadCpuNs()
{
#if defined(__linux__) || defined(__ANDROID__)
	struct timespec ts{};
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
		return (uint64)ts.tv_sec * 1000000000ULL + (uint64)ts.tv_nsec;
#endif
	return kWyCpuNsInvalid;
}

bool WyPerf_WallProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.wallprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE395: opt-in lightweight wait attribution + coarse timeline (debug.andwellu.waitprof=1)
struct WyWaitEventRec
{
	uint64 startTsc;
	uint64 endTsc;
	uint32 cat;
	uint32 core;
};
static constexpr uint32 kWyWaitEventMax = 4096;
static WyWaitEventRec s_wyWaitEvents[kWyWaitEventMax]{};
static std::atomic<uint32> s_wyWaitEventWritten{0};
static std::atomic<uint32> s_wyWaitEventDropped{0};
static std::atomic<bool> s_wyWaitEventClosed{false};
static uint32 s_wyWaitPrintedEvents = 0;

bool WyPerf_WaitProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.waitprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE396: S1(c) opt-in global off switch for WyAttribSnapshot cache path (debug.andwellu.wysnapoff=1, default off).
// When enabled, GX2SetAttribBuffer/LatteBufferData fall back exactly to upstream LatteBufferCache_retrieveDataInCache.
bool WyPerf_AttribSnapOffEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.wysnapoff", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// C1: opt-in per-slot VkCommandPool path (debug.andwellu.cmdpool=1, default off)
bool WyCmdPoolEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.cmdpool", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// C1: opt-in read-only submit/reset/vertex statistics (debug.andwellu.cmdstats=1, default off)
bool WyCmdStatsEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.cmdstats", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// C2: zero-semantic ring drop / vertex scratch optimization (debug.andwellu.c2=1, default off)
bool WyC2Enabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.c2", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

// C3a: opt-in remove redundant pre-present submit (debug.andwellu.c3a=1, default off)
bool WyC3AEnabled()
{
#ifdef __ANDROID__
	// G-2B Round 70: default ON (opt-out via debug.andwellu.c3a=0). Eliminates redundant pre-present
	// submit (merges into acq's semaphore-free submit): fps 25.92, Wavg 44.92->37.76ms, Wp50 40.27->34.49ms (29.0fps!),
	// CPthrCpu 25.18->21.76ms, overlay 27.25fps, anchorDc=927 clean.
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.c3a", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_enabled;
#else
	return true;
#endif
}

// VtxDirty: opt-in clean vertex command/binding fast path (debug.andwellu.vtxdirty=1, default off)
// Android only, and only meaningful when the recorded-snapshot page-watch path (vtxlazyrec=1)
// is active and the snapshot path is not disabled.
bool WyVtxDirtyEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		const bool requested = __system_property_get("debug.andwellu.vtxdirty", p) > 0 && p[0] == '1';
		return requested && WyPerf_VtxLazyRecEnabled() && !WyPerf_AttribSnapOffEnabled();
	}();
	return s_enabled;
#else
	return false;
#endif
}

bool WyVtxDirtyDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxdirtydiag", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

void WyPerf_CpThreadCpuTick()
{
	if (!WyCmdStatsEnabled())
		return;
	static thread_local uint32 s_tick = 0;
	if ((++s_tick & 0xFFu) != 0)
		return;
	static thread_local uint64 s_prev = 0;
	const uint64 l_now = WyPerf_GetThreadCpuNs();
	if (s_prev != 0 && l_now != kWyCpuNsInvalid && l_now >= s_prev)
		performanceMonitor.c1CpThrCpuTotalNs.fetch_add(l_now - s_prev, std::memory_order_relaxed);
	s_prev = l_now;
}

// OE397: S1(b) opt-in GX2DrawDone read-only attribution (debug.andwellu.ddprof=1, default off)
bool WyPerf_FrameCorrEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.framecorr", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE398: S1(a) same-frame correlation probe (debug.andwellu.framecorr=1, default off)
bool WyPerf_DrawDoneProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		char q[PROP_VALUE_MAX] = { 0 };
		const bool dd = __system_property_get("debug.andwellu.ddprof", p) > 0 && p[0] == '1';
		const bool fc = __system_property_get("debug.andwellu.framecorr", q) > 0 && q[0] == '1';
		return dd || fc;
	}();
	return s_enabled;
#else
	return false;
#endif
}

// G-2B Round 76 (lightweight C1 long-tail probe): per-frame c8/c2 individual durations + C1 host CPU delta + CPU IDs.
static std::atomic<uint64> s_wyC8DursTsc[4]{};
static std::atomic<uint32> s_wyC8DurIdx{ 0 };
static std::atomic<uint64> s_wyC2DursTsc[4]{};
static std::atomic<uint32> s_wyC2DurIdx{ 0 };
static std::atomic<uint64> s_wyC1CpuNs{ 0 };
static std::atomic<uint64> s_wyC1WallNs{ 0 };
static std::atomic<int> s_wyC1LastCpu{ -1 };
static std::atomic<int> s_wyCpLastCpu{ -1 };
static std::atomic<uint64> s_wyC6MaxTsc{ 0 };

void WyPerf_WaitProfRecordInterval(uint32 cat, uint64 startTsc, uint64 endTsc, uint32 core)
{
	if (cat >= 9 || endTsc <= startTsc)
		return;
	if (WyPerf_FrameCorrEnabled())
		WyPerf_FrameCorrNoteWait(cat, startTsc, endTsc, core);
	const uint64 tsc = endTsc - startTsc;
	if (cat == 8)
	{
		const uint32 idx = s_wyC8DurIdx.fetch_add(1, std::memory_order_relaxed);
		if (idx < 4)
			s_wyC8DursTsc[idx].store(tsc, std::memory_order_relaxed);
#if defined(__ANDROID__)
		s_wyCpLastCpu.store(sched_getcpu(), std::memory_order_relaxed);
#endif
	}
	else if (cat == 2)
	{
		const uint32 idx = s_wyC2DurIdx.fetch_add(1, std::memory_order_relaxed);
		if (idx < 4)
			s_wyC2DursTsc[idx].store(tsc, std::memory_order_relaxed);
#if defined(__ANDROID__)
		if (core == 1)
		{
			struct timespec tsC{}, tsW{};
			if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &tsC) == 0 && clock_gettime(CLOCK_MONOTONIC, &tsW) == 0)
			{
				s_wyC1CpuNs.store((uint64)tsC.tv_sec * 1000000000ULL + (uint64)tsC.tv_nsec, std::memory_order_relaxed);
				s_wyC1WallNs.store((uint64)tsW.tv_sec * 1000000000ULL + (uint64)tsW.tv_nsec, std::memory_order_relaxed);
			}
			s_wyC1LastCpu.store(sched_getcpu(), std::memory_order_relaxed);
		}
#endif
	}
	else if (cat == 6 && core == 1)
	{
		uint64 prevMax = s_wyC6MaxTsc.load(std::memory_order_relaxed);
		while (tsc > prevMax && !s_wyC6MaxTsc.compare_exchange_weak(prevMax, tsc, std::memory_order_relaxed)) {}
	}
	performanceMonitor.wyWaitTsc[cat].fetch_add(tsc, std::memory_order_relaxed);
	performanceMonitor.wyWaitCnt[cat].fetch_add(1, std::memory_order_relaxed);
	if ((cat == 6 || cat == 7) && core < 3)
	{
		performanceMonitor.wyWaitCoreIdleTsc[core].fetch_add(tsc, std::memory_order_relaxed);
		performanceMonitor.wyWaitCoreIdleCnt[core].fetch_add(1, std::memory_order_relaxed);
	}
	if (core < 3)
	{
		performanceMonitor.wyWaitCoreTsc[core][cat].fetch_add(tsc, std::memory_order_relaxed);
		performanceMonitor.wyWaitCoreCnt[core][cat].fetch_add(1, std::memory_order_relaxed);
	}
	if (!s_wyWaitEventClosed.load(std::memory_order_relaxed))
	{
		const uint32 idx = s_wyWaitEventWritten.fetch_add(1, std::memory_order_relaxed);
		if (idx < kWyWaitEventMax)
		{
			s_wyWaitEvents[idx].startTsc = startTsc;
			s_wyWaitEvents[idx].endTsc = endTsc;
			s_wyWaitEvents[idx].cat = cat;
			s_wyWaitEvents[idx].core = core;
		}
		else
		{
			s_wyWaitEventDropped.fetch_add(1, std::memory_order_relaxed);
			performanceMonitor.wyWaitDropped.fetch_add(1, std::memory_order_relaxed);
		}
	}
}

bool WyPerf_DrawProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.drawprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE381: opt-in vertex snapshot fast lookup/validation switch (debug.andwellu.vtxsnapfast=1)
bool WyPerf_VtxSnapFastEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.vtxsnapfast", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE385: opt-in publication old-key guard prototype (debug.andwellu.vtxsnapguard=1, default off)
bool WyPerf_VtxSnapGuardEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxsnapguard", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE382: opt-in single-record direct vertex-buffer bind (debug.andwellu.vtxsnapbind=1, default off)
bool WyPerf_VtxSnapDirectBindEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxsnapbind", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

bool WyPerf_VtxWinDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxwindiag", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// B-1R: CPU-shadow sourced snapshot rebuild copies (opt-in, default off; debug.andwellu.vtxshadowsrc=1 enables)
// Combo-only gain: effective only when bcring=1 and the full stack (bushadow/c2/vtxlazyrec/...) is enabled.
bool WyPerf_VtxShadowSrcEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxshadowsrc", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// B-1 diag: sample 1/8 shadow-sourced record pieces and compare shadow vs ring bytes (must report 0 unsafe)
bool WyPerf_VtxShadowDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxshadowdiag", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE383: opt-in vertex-base reuse shadow diagnostic (debug.andwellu.vtxbasediag=1, default off)
bool WyPerf_VtxBaseDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxbasediag", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE383f: opt-in multi-piece contiguous ring direct-bind shadow diagnostic (debug.andwellu.vtxmultidiag=1, default off)
bool WyPerf_VtxMultiDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxmultidiag", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE384: opt-in read-only vertex assembler outcome buckets (debug.andwellu.vtxasmprof=1, default off)
bool WyPerf_VtxAsmProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxasmprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE383: opt-in targeted clear-break attribution for the 1280x720 color-only FBO (default off)
bool WyPerf_ClrBreakProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.clrprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE383b: strict clear-call scope + alias + post-clear event order + shadow-pass diagnostic.
// Calls get an explicit call id and settle on scope exit; an unfinished call is preserved across
// 1-second print intervals. Pending deferred clears are tracked per texture/subresource range and
// resolved by the first subsequent use event (sample/attachment/copy/upload/readback/destroy/submit).
// The shadow pass simulation models skipping matched target-FBO clear pass breaks and counts every
// break that would still be needed (including draw_endRenderPass calls that were no-ops in the real path).
namespace {
constexpr uint32 kWyClrProfMaxFbo = 4;
constexpr uint32 kWyClrProfTopN = 6;
constexpr uint32 kWyClrTrackN = 64;

struct WyClrProfFboSlot
{
	uint32 fbo{};
	uint32 calls{}, colCalls{}, depCalls{}, selfCalls{}, otherCalls{};
	uint32 nzMip{}, nzSlice{};
	uint32 matchedClr{}, unmatchedClr{}, noBrk{}, unknown{};
	uint32 actualBreaks{}, deferredClr{};
	uint32 shNormal{}, shFlush{}, shNoopForce{}, shNoopClearForce{}, shNoopUnk{}, shNoopRaw{};
	uint32 shContClr{}, shDup{}, shSameSkip{}, shSkipNoOpen{};
	uint32 aliasOv{}, aliasNo{}, aliasUnk{};
	uint32 evRes[WYCLR_EV_COUNT]{};
	uint32 evBrk[WYCLR_EV_COUNT]{};
	uint32 topPhys[kWyClrProfTopN]{};
	uint32 topExt[kWyClrProfTopN]{};
	uint32 topFmt[kWyClrProfTopN]{};
	uint32 topFlags[kWyClrProfTopN]{}; // bit0 self, bit1 depth
	uint32 topCalls[kWyClrProfTopN]{};
	uint32 topMatch[kWyClrProfTopN]{};
	uint32 topNoBrk[kWyClrProfTopN]{};
	uint32 topUnknown[kWyClrProfTopN]{};
	uint32 topAliasOv[kWyClrProfTopN]{};
	uint32 topAliasNo[kWyClrProfTopN]{};
	uint32 topAliasUnk[kWyClrProfTopN]{};
	uint32 topOvf{};
};

struct WyClrActiveCall
{
	bool active{};
	uint32 callId{};
	uint32 fbo{};
	uint32 texPhys{}, texExt{}, texFmt{};
	sint32 slice{}, mip{};
	uint32 rangeStart{}, rangeEnd{};
	uint8 isDepth{}, isSelf{}, aliasClass{}; // aliasClass: 0 unknown, 1 non-overlap, 2 overlap
	uint8 state{}; // 0 unresolved, 1 matched clr break, 2 ambiguous/unexpected break
};

struct WyClrTrack
{
	uint32 fbo{};
	uint32 texPhys{}, texExt{}, texFmt{};
	sint32 slice{}, mip{};
	uint32 rangeStart{}, rangeEnd{};
	uint32 clearCalls{}, resolvedCalls{};
	uint32 aliasOv{}, aliasNo{}, aliasUnk{};
	uint32 evRes[WYCLR_EV_COUNT]{};
	uint32 evBrk[WYCLR_EV_COUNT]{};
	uint64 firstCmd{}, lastCmd{};
	uint8 firstEv{ 0xFF }, lastEv{ 0xFF };
	uint32 unkConfl{};
};

WyClrProfFboSlot s_wyClrProfSlots[kWyClrProfMaxFbo];
uint32 s_wyClrProfSlotN = 0;
uint32 s_wyClrProfFboOvf = 0;
WyClrActiveCall s_wyClrActive;
uint32 s_wyClrNextCallId = 0;
WyClrTrack s_wyClrTracks[kWyClrTrackN];
WyClrShadow::TrackTable<kWyClrTrackN> s_wyClrTrackTable;
uint64 s_wyClrTrackTick = 0;
uint32 s_wyClrEvictedTracks = 0;
uint32 s_wyClrEvictedCalls = 0;
uint32 s_wyClrEvictedUnk = 0;
WyClrShadow::State s_wyShadow;
uint32 s_wyShadowBreaks = 0;
uint32 s_wyShadowNormal = 0;
uint32 s_wyShadowFlush = 0;
uint32 s_wyShadowNoop = 0;
uint32 s_wyShadowNoopForce = 0;
uint32 s_wyShadowNoopClearForce = 0;
uint32 s_wyShadowNoopUnk = 0;
uint32 s_wyShadowNoopRaw = 0;
uint32 s_wyShadowContClr = 0;
uint32 s_wyShadowNoopDup = 0;
uint32 s_wyShadowNoopCalls = 0;
uint32 s_wyShadowNoopSame = 0;
uint32 s_wyShadowSkippedClr = 0;
uint32 s_wyShadowNoopCallsTotal = 0;
uint32 s_wyShadowSkipNoOpen = 0;
uint32 s_wyPassReqFbo = 0;
uint64 s_wyClrLastCmd = 0;

WyClrShadow::ClearScope s_wyShClearCtx;

WyClrProfFboSlot* WyClrProfFindOrAdd(uint32 fbo)
{
	for (uint32 i = 0; i < s_wyClrProfSlotN; ++i)
		if (s_wyClrProfSlots[i].fbo == fbo)
			return &s_wyClrProfSlots[i];
	if (s_wyClrProfSlotN >= kWyClrProfMaxFbo)
	{
		s_wyClrProfFboOvf++;
		return nullptr;
	}
	auto& l_slot = s_wyClrProfSlots[s_wyClrProfSlotN++];
	memset(&l_slot, 0, sizeof(l_slot));
	l_slot.fbo = fbo;
	return &l_slot;
}

void WyClrProfSettleActive()
{
	if (!s_wyClrActive.active)
		return;
	WyClrActiveCall l_call = s_wyClrActive;
	s_wyClrActive.active = false;
	s_wyClrActive.state = 0;
	WyClrProfFboSlot* l_slot = WyClrProfFindOrAdd(l_call.fbo);
	if (!l_slot)
		return;
	l_slot->calls++;
	if (l_call.isDepth) l_slot->depCalls++; else l_slot->colCalls++;
	if (l_call.isSelf) l_slot->selfCalls++; else l_slot->otherCalls++;
	if (l_call.mip != 0) l_slot->nzMip++;
	if (l_call.slice != 0) l_slot->nzSlice++;
	if (l_call.aliasClass == 2) l_slot->aliasOv++;
	else if (l_call.aliasClass == 1) l_slot->aliasNo++;
	else l_slot->aliasUnk++;
	const uint32 l_flags = (l_call.isSelf ? 1u : 0u) | (l_call.isDepth ? 2u : 0u);
	int l_top = -1;
	for (uint32 i = 0; i < kWyClrProfTopN; ++i)
	{
		if (l_slot->topCalls[i] && l_slot->topPhys[i] == l_call.texPhys && l_slot->topExt[i] == l_call.texExt &&
			l_slot->topFmt[i] == l_call.texFmt && l_slot->topFlags[i] == l_flags)
		{
			l_top = (int)i;
			break;
		}
	}
	if (l_top < 0)
	{
		for (uint32 i = 0; i < kWyClrProfTopN; ++i)
			if (l_slot->topCalls[i] == 0)
			{
				l_top = (int)i;
				break;
			}
	}
	if (l_top >= 0)
	{
		if (l_slot->topCalls[l_top] == 0)
		{
			l_slot->topPhys[l_top] = l_call.texPhys;
			l_slot->topExt[l_top] = l_call.texExt;
			l_slot->topFmt[l_top] = l_call.texFmt;
			l_slot->topFlags[l_top] = l_flags;
		}
		l_slot->topCalls[l_top]++;
		if (l_call.aliasClass == 2) l_slot->topAliasOv[l_top]++;
		else if (l_call.aliasClass == 1) l_slot->topAliasNo[l_top]++;
		else l_slot->topAliasUnk[l_top]++;
		if (l_call.state == 1)
		{
			l_slot->matchedClr++;
			l_slot->topMatch[l_top]++;
		}
		else if (l_call.state == 2)
		{
			l_slot->unknown++;
			l_slot->topUnknown[l_top]++;
		}
		else
		{
			l_slot->noBrk++;
			l_slot->topNoBrk[l_top]++;
		}
	}
	else
	{
		l_slot->topOvf++;
		if (l_call.state == 1) l_slot->matchedClr++;
		else if (l_call.state == 2) l_slot->unknown++;
		else l_slot->noBrk++;
	}
}

bool WyClrProfQueueDeferred(const WyClrActiveCall& c)
{
	if (!s_wyShadow.CapacityOk())
		return false;
	WyClrShadow::TrackKey l_key{};
	l_key.fbo = c.fbo;
	l_key.texPhys = c.texPhys;
	l_key.texExt = c.texExt;
	l_key.texFmt = c.texFmt;
	l_key.slice = c.slice;
	l_key.mip = c.mip;
	uint32 l_evicted = WyClrShadow::TrackTable<kWyClrTrackN>::kNoEvict;
	const int32_t l_idx = s_wyClrTrackTable.FindOrAlloc(l_key, ++s_wyClrTrackTick, l_evicted);
	if (l_idx < 0)
		return false;
	if (l_evicted != WyClrShadow::TrackTable<kWyClrTrackN>::kNoEvict)
	{
		WyClrTrack& l_old = s_wyClrTracks[l_evicted];
		s_wyClrEvictedTracks++;
		s_wyClrEvictedCalls += l_old.clearCalls;
		s_wyClrEvictedUnk += l_old.unkConfl;
		memset(&l_old, 0, sizeof(l_old));
		l_old.firstEv = 0xFF;
		l_old.lastEv = 0xFF;
	}
	if (!s_wyShadow.Enqueue(1))
		return false;
	WyClrTrack& l_track = s_wyClrTracks[l_idx];
	if (l_track.clearCalls == 0)
	{
		l_track.fbo = c.fbo;
		l_track.texPhys = c.texPhys;
		l_track.texExt = c.texExt;
		l_track.texFmt = c.texFmt;
		l_track.slice = c.slice;
		l_track.mip = c.mip;
		l_track.rangeStart = c.rangeStart;
		l_track.rangeEnd = c.rangeEnd;
	}
	if (l_track.rangeEnd <= l_track.rangeStart && c.rangeEnd > c.rangeStart)
	{
		l_track.rangeStart = c.rangeStart;
		l_track.rangeEnd = c.rangeEnd;
	}
	l_track.clearCalls++;
	s_wyClrTrackTable.MarkPending(l_idx, 1);
	if (c.aliasClass == 2) l_track.aliasOv++;
	else if (c.aliasClass == 1) l_track.aliasNo++;
	else l_track.aliasUnk++;
	return true;
}

static inline uint32 WyClrProfCloseShadowRaw()
{
	if (!s_wyShadow.open)
		return 0;
	return s_wyShadow.Close();
}

static inline bool WyClrRangeOverlap(uint32 a0, uint32 a1, uint32 b0, uint32 b1)
{
	return a0 < b1 && b0 < a1;
}

void WyClrProfResolveTrack(uint32 trackIdx, uint8 event, uint64 cmdBufId, bool unknown)
{
	WyClrShadow::TrackSlot& l_slotMeta = s_wyClrTrackTable.slots[trackIdx];
	if (!l_slotMeta.used || !l_slotMeta.pending)
		return;
	WyClrTrack& t = s_wyClrTracks[trackIdx];
	const uint32 l_n = l_slotMeta.pendingCalls ? l_slotMeta.pendingCalls : 1;
	bool l_brk = false;
	if (s_wyShadow.open)
	{
		const uint32 l_sf = WyClrProfCloseShadowRaw();
		s_wyShadowBreaks++;
		s_wyShadowFlush++;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
			l_ss->shFlush++;
		l_brk = true;
		if (s_wyShadow.actualTargetOpen)
			s_wyShadow.needsReopen = true;
	}
	else
	{
		s_wyShadow.Dequeue(l_n);
	}
	s_wyClrTrackTable.Settle(trackIdx, ++s_wyClrTrackTick);
	t.resolvedCalls += l_n;
	t.evRes[event] += l_n;
	if (l_brk)
		t.evBrk[event] += 1;
	if (t.firstEv == 0xFF)
	{
		t.firstEv = event;
		t.firstCmd = cmdBufId;
	}
	t.lastEv = event;
	t.lastCmd = cmdBufId;
	if (unknown)
		t.unkConfl += l_n;
	if (WyClrProfFboSlot* l_slot = WyClrProfFindOrAdd(t.fbo))
	{
		l_slot->evRes[event] += l_n;
		if (l_brk)
			l_slot->evBrk[event] += 1;
	}
}

bool WyClrProfTrackOverlapsSliceMip(const WyClrTrack& t, LatteTexture* tex, sint32 slice, sint32 mip, bool& unknown)
{
	if (!tex)
	{
		unknown = true;
		return false;
	}
	if (slice < 0 || mip < 0 || slice >= tex->depth || mip >= tex->mipLevels || !tex->sliceMipInfo)
	{
		unknown = true;
		return tex->physAddress == t.texPhys;
	}
	LatteTextureSliceMipInfo* l_smi = tex->GetSliceMipArrayEntry(slice, mip);
	if (!l_smi || l_smi->addrEnd <= l_smi->addrStart)
	{
		unknown = true;
		return tex->physAddress == t.texPhys;
	}
	if (t.rangeEnd <= t.rangeStart)
	{
		unknown = true;
		return tex->physAddress == t.texPhys;
	}
	return WyClrRangeOverlap(t.rangeStart, t.rangeEnd, l_smi->addrStart, l_smi->addrEnd);
}

bool WyClrProfTrackOverlapsView(const WyClrTrack& t, LatteTextureView* view, bool& unknown)
{
	if (!view || !view->baseTexture)
	{
		unknown = true;
		return false;
	}
	LatteTexture* l_tex = view->baseTexture;
	if (view->numMip <= 0 || view->numSlice <= 0 || view->firstMip < 0 || view->firstSlice < 0)
	{
		unknown = true;
		return l_tex->physAddress == t.texPhys;
	}
	bool l_anyUnknown = false;
	for (sint32 m = view->firstMip; m < view->firstMip + view->numMip; ++m)
	{
		if (m < 0 || m >= l_tex->mipLevels)
		{
			l_anyUnknown = true;
			continue;
		}
		const sint32 l_sliceCount = l_tex->Is3DTexture() ? std::max(1, l_tex->depth >> m) : l_tex->depth;
		for (sint32 s = view->firstSlice; s < view->firstSlice + view->numSlice; ++s)
		{
			if (s < 0 || s >= l_sliceCount)
			{
				l_anyUnknown = true;
				continue;
			}
			LatteTextureSliceMipInfo* l_smi = l_tex->GetSliceMipArrayEntry(s, m);
			if (!l_smi || l_smi->addrEnd <= l_smi->addrStart)
			{
				l_anyUnknown = true;
				continue;
			}
			if (t.rangeEnd <= t.rangeStart)
			{
				if (l_tex->physAddress == t.texPhys)
					return true;
				continue;
			}
			if (WyClrRangeOverlap(t.rangeStart, t.rangeEnd, l_smi->addrStart, l_smi->addrEnd))
				return true;
		}
	}
	if (l_anyUnknown)
	{
		unknown = true;
		return true; // unknown view/subresource ranges cannot prove non-overlap
	}
	return false;
}

bool WyClrProfTrackOverlapsTextureAll(const WyClrTrack& t, LatteTexture* tex, bool& unknown)
{
	if (!tex)
	{
		unknown = true;
		return false;
	}
	if (!tex->sliceMipInfo)
	{
		unknown = true;
		return tex->physAddress == t.texPhys;
	}
	bool l_anyUnknown = false;
	for (sint32 m = 0; m < tex->mipLevels; ++m)
	{
		const sint32 l_sliceCount = tex->Is3DTexture() ? std::max(1, tex->depth >> m) : tex->depth;
		for (sint32 s = 0; s < l_sliceCount; ++s)
		{
			LatteTextureSliceMipInfo* l_smi = tex->GetSliceMipArrayEntry(s, m);
			if (!l_smi || l_smi->addrEnd <= l_smi->addrStart)
			{
				l_anyUnknown = true;
				continue;
			}
			if (t.rangeEnd <= t.rangeStart)
			{
				if (tex->physAddress == t.texPhys)
					return true;
				continue;
			}
			if (WyClrRangeOverlap(t.rangeStart, t.rangeEnd, l_smi->addrStart, l_smi->addrEnd))
				return true;
		}
	}
	if (l_anyUnknown)
	{
		unknown = true;
		return true;
	}
	return false;
}

void WyClrProfResolveAllPending(uint8 event, uint64 cmdBufId)
{
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
		if (s_wyClrTrackTable.slots[i].used && s_wyClrTrackTable.slots[i].pending)
			WyClrProfResolveTrack(i, event, cmdBufId, false);
}

void WyClrProfResetInterval()
{
	// Preserve active call and pending clear/shadow state across 1-second intervals;
	// only interval counters are reset so nothing unresolved is lost.
	memset(s_wyClrProfSlots, 0, sizeof(s_wyClrProfSlots));
	s_wyClrProfSlotN = 0;
	s_wyClrProfFboOvf = 0;
	s_wyShadowBreaks = 0;
	s_wyShadowNormal = 0;
	s_wyShadowFlush = 0;
	s_wyShadowNoop = 0;
	s_wyShadowNoopForce = 0;
	s_wyShadowNoopClearForce = 0;
	s_wyShadowNoopUnk = 0;
	s_wyShadowNoopRaw = 0;
	s_wyShadowContClr = 0;
	s_wyShadowNoopDup = 0;
	s_wyShadowNoopCalls = 0;
	s_wyShadowNoopSame = 0;
	s_wyShadowSkippedClr = 0;
	s_wyShadowNoopCallsTotal = 0;
	s_wyShadowSkipNoOpen = 0;
}
}

uint32 WyPerf_ClrProfBeginCall(uint32 fbo, bool isDepth, bool isSelf, uint32 texPhys, uint32 texW, uint32 texH, uint32 texFmt, sint32 sliceIndex, sint32 mipIndex, uint8 aliasClass, uint32 rangeStart, uint32 rangeEnd)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return 0;
	if (s_wyClrActive.active)
	{
		s_wyClrActive.state = 2; // previous call never exited before the next began
		WyClrProfSettleActive();
	}
	uint32 l_id = ++s_wyClrNextCallId;
	if (l_id == 0)
		l_id = ++s_wyClrNextCallId;
	s_wyClrActive = WyClrActiveCall{};
	s_wyClrActive.active = true;
	s_wyClrActive.callId = l_id;
	s_wyClrActive.fbo = fbo;
	s_wyClrActive.isDepth = isDepth ? 1 : 0;
	s_wyClrActive.isSelf = isSelf ? 1 : 0;
	s_wyClrActive.texPhys = texPhys;
	s_wyClrActive.texExt = ((uint32)texW << 16) | ((uint32)texH & 0xFFFFu);
	s_wyClrActive.texFmt = texFmt;
	s_wyClrActive.slice = sliceIndex;
	s_wyClrActive.mip = mipIndex;
	s_wyClrActive.rangeStart = rangeStart;
	s_wyClrActive.rangeEnd = rangeEnd;
	s_wyClrActive.aliasClass = aliasClass;
	s_wyClrActive.state = 0;
	return l_id;
}

void WyPerf_ClrProfEndCall(uint32 callId)
{
	if (!WyPerf_ClrBreakProfEnabled() || callId == 0)
		return;
	if (!s_wyClrActive.active || s_wyClrActive.callId != callId)
		return;
	WyClrProfSettleActive();
}

void WyPerf_ClrProfRecordBreak(uint32 fbo, bool isTarget, bool isClrReason, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	WyClrProfFboSlot* l_slot = isTarget ? WyClrProfFindOrAdd(fbo) : nullptr;
	if (l_slot)
		l_slot->actualBreaks++;
	bool l_matched = false;
	if (s_wyClrActive.active)
	{
		if (s_wyClrActive.state == 0)
		{
			if (isClrReason && s_wyClrActive.fbo == fbo)
			{
				s_wyClrActive.state = 1;
				l_matched = true;
			}
			else
			{
				s_wyClrActive.state = 2;
			}
		}
		else if (s_wyClrActive.state == 1)
		{
			// An extra break inside the same clear call scope makes the match ambiguous.
			s_wyClrActive.state = 2;
		}
	}
	bool l_deferred = false;
	const bool l_shClearOk = (s_wyShClearCtx.active && s_wyShClearCtx.depth != 0 && s_wyShClearCtx.mode == 1);
	if (l_matched && isTarget && isClrReason && l_shClearOk)
	{
		if (WyClrProfQueueDeferred(s_wyClrActive))
		{
			l_deferred = true;
			s_wyShClearCtx.queued = true;
			if (l_slot)
				l_slot->deferredClr++;
			s_wyShadowSkippedClr++;
			if (!s_wyShadow.open)
			{
				s_wyShadowSkipNoOpen++;
				if (l_slot)
					l_slot->shSkipNoOpen++;
			}
		}
	}
	if (!l_matched && isTarget && isClrReason && l_slot)
		l_slot->unmatchedClr++;
	if (!l_deferred)
	{
		if (s_wyShadow.open)
		{
			const uint32 l_sf = WyClrProfCloseShadowRaw();
			s_wyShadowBreaks++;
			s_wyShadowNormal++;
			if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
				l_ss->shNormal++;
			WyClrProfResolveAllPending(WYCLR_EV_OTHER, cmdBufId);
		}
	}
	s_wyShadow.actualTargetOpen = false;
	s_wyShadow.needsReopen = false;
	(void)cmdBufId;
}

void WyPerf_ClrProfNoopDrawEnd(uint64 cmdBufId, uint8 wyReason)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	(void)cmdBufId;
	s_wyShadowNoopCallsTotal++;
	if (!s_wyShadow.open)
		return;
	if (s_wyPassReqFbo != 0 && s_wyPassReqFbo == s_wyShadow.fbo)
	{
		// This no-op end call came from draw_setRenderPass() for the same FBO that our shadow
		// target pass belongs to. Under deferred clears the pass would still be active and
		// draw_setRenderPass() would reuse it without calling draw_endRenderPass.
		s_wyShadowNoopSame++;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(s_wyShadow.fbo))
			l_ss->shSameSkip++;
		return;
	}
	const uint32 l_sf = s_wyShadow.fbo;
	if (wyReason == WyFboBrkClear)
	{
		if (s_wyShClearCtx.active && s_wyShClearCtx.depth != 0)
		{
			if (s_wyShClearCtx.seenNoop)
			{
				// Same logical clear call issuing a second draw_endRenderPass() no-op.
				s_wyShadowNoopDup++;
				if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
					l_ss->shDup++;
				return;
			}
			s_wyShClearCtx.seenNoop = true;
			if (s_wyShClearCtx.mode == 1)
			{
				// With the shadow pass still open, this clear sees an active FBO and qualifies
				// to be deferred as well. Queue one pending track for this logical clear call
				// (if the actual break path did not already queue it) so later touches can
				// resolve its conflict instead of only bumping a counter.
				if (!s_wyShClearCtx.queued)
				{
					WyClrActiveCall l_call{};
					l_call.fbo = s_wyShClearCtx.fbo;
					l_call.texPhys = s_wyShClearCtx.texPhys;
					l_call.texExt = s_wyShClearCtx.texExt;
					l_call.texFmt = s_wyShClearCtx.texFmt;
					l_call.slice = s_wyShClearCtx.slice;
					l_call.mip = s_wyShClearCtx.mip;
					l_call.rangeStart = s_wyShClearCtx.rangeStart;
					l_call.rangeEnd = s_wyShClearCtx.rangeEnd;
					l_call.aliasClass = s_wyShClearCtx.aliasClass;
					if (!WyClrProfQueueDeferred(l_call))
					{
						s_wyShadowNoopCalls++;
						WyClrProfCloseShadowRaw();
						s_wyShadowBreaks++;
						s_wyShadowNoop++;
						s_wyShadowNoopClearForce++;
						s_wyShadow.needsReopen = false;
						if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
							l_ss->shNoopClearForce++;
						WyClrProfResolveAllPending(WYCLR_EV_OTHER, cmdBufId);
						return;
					}
					s_wyShClearCtx.queued = true;
				}
				s_wyShadowContClr++;
				if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
					l_ss->shContClr++;
				return;
			}
			s_wyShadowNoopCalls++;
			WyClrProfCloseShadowRaw();
			s_wyShadowBreaks++;
			s_wyShadowNoop++;
			s_wyShadow.needsReopen = false;
			if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
			{
				if (s_wyShClearCtx.mode == 2)
				{
					s_wyShadowNoopUnk++;
					l_ss->shNoopUnk++;
				}
				else
				{
					s_wyShadowNoopClearForce++;
					l_ss->shNoopClearForce++;
				}
			}
			else if (s_wyShClearCtx.mode == 2)
				s_wyShadowNoopUnk++;
			else
				s_wyShadowNoopClearForce++;
			WyClrProfResolveAllPending(WYCLR_EV_OTHER, cmdBufId);
			return;
		}
		// Clear that did not enter a tracked clear wrapper (raw/swapchain/other path).
		s_wyShadowNoopCalls++;
		WyClrProfCloseShadowRaw();
		s_wyShadowBreaks++;
		s_wyShadowNoop++;
		s_wyShadowNoopRaw++;
		s_wyShadow.needsReopen = false;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
			l_ss->shNoopRaw++;
		WyClrProfResolveAllPending(WYCLR_EV_OTHER, cmdBufId);
		return;
	}
	// Non-clear no-op: forced switch/copy/submit/etc or unknown/other.
	uint8 l_kind = 2;
	switch (wyReason)
	{
	case WyFboBrkSetSame:
	case WyFboBrkSetSwitch:
	case WyFboBrkCopy:
	case WyFboBrkReadback:
	case WyFboBrkQuery:
	case WyFboBrkVtxSnapVertex:
	case WyFboBrkVtxSnapUniform:
	case WyFboBrkSelfSnap:
	case WyFboBrkSubmit:
		l_kind = 0;
		break;
	default:
		l_kind = 2;
		break;
	}
	s_wyShadowNoopCalls++;
	WyClrProfCloseShadowRaw();
	s_wyShadowBreaks++;
	s_wyShadowNoop++;
	if (l_kind == 0)
		s_wyShadowNoopForce++;
	else
		s_wyShadowNoopUnk++;
	if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
	{
		if (l_kind == 0)
			l_ss->shNoopForce++;
		else
			l_ss->shNoopUnk++;
	}
	s_wyShadow.needsReopen = false;
	WyClrProfResolveAllPending(wyReason == WyFboBrkSubmit ? WYCLR_EV_SUBMIT : WYCLR_EV_OTHER, cmdBufId);
}

void WyPerf_ClrProfSetPassRequestFbo(uint32 fbo)
{
	s_wyPassReqFbo = fbo;
}

uint32 WyPerf_ClrProfShadowFbo()
{
	if (!WyPerf_ClrBreakProfEnabled() || !s_wyShadow.open)
		return 0;
	return s_wyShadow.fbo;
}

uint64 WyPerf_ClrProfShadowFboFull()
{
	if (!WyPerf_ClrBreakProfEnabled() || !s_wyShadow.open)
		return 0;
	return s_wyShadow.fboFull;
}

bool WyPerf_ClrProfShadowCapacityOk()
{
	if (!WyPerf_ClrBreakProfEnabled())
		return false;
	return s_wyShadow.CapacityOk();
}

uint32 WyPerf_ClrProfShadowClearEnter(uint8 mode, uint32 fbo, uint32 texPhys, uint32 texW, uint32 texH, uint32 texFmt, sint32 slice, sint32 mip, uint8 aliasClass, uint32 rangeStart, uint32 rangeEnd)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return 0;
	const uint32 l_ext = ((uint32)texW << 16) | ((uint32)texH & 0xFFFFu);
	return s_wyShClearCtx.Enter(mode, fbo, texPhys, l_ext, texFmt, slice, mip, aliasClass, rangeStart, rangeEnd);
}

void WyPerf_ClrProfShadowClearLeave(uint32 token)
{
	if (!WyPerf_ClrBreakProfEnabled() || token == 0)
		return;
	s_wyShClearCtx.Leave(token);
}

void WyPerf_ClrProfOnFboDestroyed(uint64 fboFull)
{
	if (!WyPerf_ClrBreakProfEnabled() || fboFull == 0)
		return;
	uint32 l_closedFbo = 0;
	if (s_wyShadow.OnFboDestroyed(fboFull, l_closedFbo))
	{
		s_wyShadowBreaks++;
		s_wyShadowNormal++;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_closedFbo))
			l_ss->shNormal++;
		WyClrProfResolveAllPending(WYCLR_EV_DESTROY, s_wyClrLastCmd);
	}
	if (s_wyShClearCtx.active && s_wyShClearCtx.fbo == (uint32)(fboFull & 0xFFFFFFFFu))
		s_wyShClearCtx.mode = 0;
}

void WyPerf_ClrProfPassBegin(uint32 fbo, uint64 fboFull, bool isTarget, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	if (isTarget)
	{
		s_wyShadow.actualTargetOpen = true;
		s_wyShadow.lastFbo = fbo;
		s_wyShadow.lastFboFull = fboFull;
		if (!s_wyShadow.open)
		{
			s_wyShadow.Open(fbo, fboFull, true);
		}
		else if (s_wyShadow.fbo != fbo)
		{
			const uint32 l_sf = WyClrProfCloseShadowRaw();
			s_wyShadowBreaks++;
			s_wyShadowNormal++;
			if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
				l_ss->shNormal++;
			WyClrProfResolveAllPending(WYCLR_EV_OTHER, cmdBufId);
			s_wyShadow.Open(fbo, fboFull, true);
		}
		s_wyShadow.needsReopen = false;
	}
	else
	{
		s_wyShadow.actualTargetOpen = false;
		s_wyShadow.needsReopen = false;
		if (s_wyShadow.open)
		{
			const uint32 l_sf = WyClrProfCloseShadowRaw();
			s_wyShadowBreaks++;
			s_wyShadowNormal++;
			if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
				l_ss->shNormal++;
			WyClrProfResolveAllPending(WYCLR_EV_OTHER, cmdBufId);
		}
		s_wyShadow.ClearLastTarget();
	}
}

void WyPerf_ClrProfOnDrawBegin(uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	(void)cmdBufId;
	if (s_wyShadow.needsReopen && s_wyShadow.actualTargetOpen && !s_wyShadow.open && s_wyShadow.lastFboFull != 0)
	{
		s_wyShadow.Open(s_wyShadow.lastFbo, s_wyShadow.lastFboFull, true);
		s_wyShadow.needsReopen = false;
	}
}

void WyPerf_ClrProfOnSubmit(uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	const uint64 l_cmd = cmdBufId ? cmdBufId : s_wyClrLastCmd;
	WyClrProfResolveAllPending(WYCLR_EV_SUBMIT, l_cmd);
	if (s_wyShadow.open)
	{
		const uint32 l_sf = WyClrProfCloseShadowRaw();
		s_wyShadowBreaks++;
		s_wyShadowFlush++;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
			l_ss->shFlush++;
		WyClrProfResolveAllPending(WYCLR_EV_SUBMIT, l_cmd);
	}
	s_wyShadow.ClearLastTarget();
}

void WyPerf_ClrProfTouchView(LatteTextureView* view, uint8 event, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled() || !view)
		return;
	if (event >= WYCLR_EV_COUNT)
		event = WYCLR_EV_OTHER;
	uint64 l_cmd = cmdBufId ? cmdBufId : s_wyClrLastCmd;
	const bool l_wasOpen = s_wyShadow.open;
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		WyClrShadow::TrackSlot& l_meta = s_wyClrTrackTable.slots[i];
		if (!l_meta.used || !l_meta.pending)
			continue;
		WyClrTrack& t = s_wyClrTracks[i];
		bool l_unknown = false;
		if (WyClrProfTrackOverlapsView(t, view, l_unknown))
			WyClrProfResolveTrack(i, event, l_cmd, l_unknown);
	}
	if (l_wasOpen && !s_wyShadow.open)
		WyClrProfResolveAllPending(event, l_cmd);
}

void WyPerf_ClrProfTouchTexture(LatteTexture* tex, sint32 sliceIndex, sint32 mipIndex, uint8 event, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled() || !tex)
		return;
	if (event >= WYCLR_EV_COUNT)
		event = WYCLR_EV_OTHER;
	uint64 l_cmd = cmdBufId ? cmdBufId : s_wyClrLastCmd;
	const bool l_wasOpen = s_wyShadow.open;
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		WyClrShadow::TrackSlot& l_meta = s_wyClrTrackTable.slots[i];
		if (!l_meta.used || !l_meta.pending)
			continue;
		WyClrTrack& t = s_wyClrTracks[i];
		bool l_unknown = false;
		if (WyClrProfTrackOverlapsSliceMip(t, tex, sliceIndex, mipIndex, l_unknown))
			WyClrProfResolveTrack(i, event, l_cmd, l_unknown);
	}
	if (l_wasOpen && !s_wyShadow.open)
		WyClrProfResolveAllPending(event, l_cmd);
}

void WyPerf_ClrProfTouchTextureAll(LatteTexture* tex, uint8 event, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled() || !tex)
		return;
	if (event >= WYCLR_EV_COUNT)
		event = WYCLR_EV_OTHER;
	uint64 l_cmd = cmdBufId ? cmdBufId : s_wyClrLastCmd;
	const bool l_wasOpen = s_wyShadow.open;
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		WyClrShadow::TrackSlot& l_meta = s_wyClrTrackTable.slots[i];
		if (!l_meta.used || !l_meta.pending)
			continue;
		WyClrTrack& t = s_wyClrTracks[i];
		bool l_unknown = false;
		if (WyClrProfTrackOverlapsTextureAll(t, tex, l_unknown))
			WyClrProfResolveTrack(i, event, l_cmd, l_unknown);
	}
	if (l_wasOpen && !s_wyShadow.open)
		WyClrProfResolveAllPending(event, l_cmd);
}

void WyPerf_ClrProfNoteCmdId(uint64 cmdBufId)
{
	s_wyClrLastCmd = cmdBufId;
}

// ============================================================================
// OE383i: A-copy shadow-pass feasibility diagnostic (cpyshadow=1, default off)
// Analysis only: state machine models deferred A, never changes real commands.
// ============================================================================
namespace {
constexpr uint32 kWyCsPendRangeMax = 16;

struct WyCsRange
{
	bool known{};
	uint32 lo{};
	uint32 hi{};
};

struct WyCsPendingRes
{
	LatteTexture* tex{};
	uint64 texId{};
	sint32 mip{};
	sint32 slice{};
	uint32 copyDepth{};
	bool rangeUnknown{true};
	WyCsRange ranges[kWyCsPendRangeMax]{};
};

struct WyCsPending
{
	bool valid{};
	uint64 seq{};
	WyCsPendingRes src{};
	WyCsPendingRes dst{};
};

WyCopyShadow::State s_wyCsState;
WyCsPending s_wyCsPend;
uint64 s_wyCsPassReqFbo = 0;
uint32 s_wyCsOwnCopyDepth = 0;
uint64 s_wyCsOwnCopyBarriers = 0;
uint64 s_wyCsLastCmd = 0;
uint64 s_wyCsEvents = 0;
uint64 s_wyCsEventsNoop = 0;
uint64 s_wyCsNoopReqZero = 0;
uint64 s_wyCsNoopReqOther = 0;
uint64 s_wyCsNoopReqSame = 0;
uint64 s_wyCsNoopFlushReason[WyFboBrkReasonCount]{};
uint64 s_wyCsNoopSameClosed = 0;

inline bool WyCsRangeOverlap(uint32 a0, uint32 a1, uint32 b0, uint32 b1)
{
	return a0 < b1 && b0 < a1;
}

bool WyCsSameImage(LatteTexture* a, LatteTexture* b)
{
	if (!a || !b)
		return false;
	if (a == b)
		return true;
	LatteTextureVk* va = static_cast<LatteTextureVk*>(a);
	LatteTextureVk* vb = static_cast<LatteTextureVk*>(b);
	if (va->wyD720TextureId != 0 && va->wyD720TextureId == vb->wyD720TextureId)
		return true;
	VKRObjectTexture* oa = va->GetImageObj();
	VKRObjectTexture* ob = vb->GetImageObj();
	return oa && ob && oa == ob;
}

void WyCsFillPendingRes(WyCsPendingRes& r, const void* texPtr, uint64 texId, sint32 mip, sint32 slice, uint32 copyDepth)
{
	r = WyCsPendingRes{};
	r.tex = const_cast<LatteTexture*>(static_cast<const LatteTexture*>(texPtr));
	r.texId = texId;
	r.mip = mip;
	r.slice = slice;
	r.copyDepth = copyDepth;
	r.rangeUnknown = true;
	if (!r.tex || copyDepth == 0 || copyDepth > kWyCsPendRangeMax || !r.tex->sliceMipInfo)
		return;
	bool l_anyUnknown = false;
	for (uint32 i = 0; i < copyDepth; ++i)
	{
		const long long l_s64 = (long long)slice + (long long)i;
		if (l_s64 < 0 || l_s64 > 0x7FFFFFFFLL)
		{
			l_anyUnknown = true;
			continue;
		}
		const sint32 l_s = (sint32)l_s64;
		if (mip < 0 || mip >= r.tex->mipLevels || l_s < 0)
		{
			l_anyUnknown = true;
			continue;
		}
		const sint32 l_sliceCount = r.tex->Is3DTexture() ? std::max(1, r.tex->depth >> (mip >= 30 ? 30 : mip)) : r.tex->depth;
		if (l_s >= l_sliceCount)
		{
			l_anyUnknown = true;
			continue;
		}
		LatteTextureSliceMipInfo* e = r.tex->GetSliceMipArrayEntry(l_s, mip);
		if (!e || e->addrEnd <= e->addrStart)
		{
			l_anyUnknown = true;
			continue;
		}
		r.ranges[i].known = true;
		r.ranges[i].lo = e->addrStart;
		r.ranges[i].hi = e->addrEnd;
	}
	r.rangeUnknown = l_anyUnknown;
}

bool WyCsRangesOverlapRes(const WyCsPendingRes& p, uint32 lo, uint32 hi)
{
	if (!p.tex)
		return false;
	if (p.rangeUnknown)
		return true; // cannot prove non-overlap
	for (uint32 i = 0; i < p.copyDepth && i < kWyCsPendRangeMax; ++i)
		if (p.ranges[i].known && WyCsRangeOverlap(p.ranges[i].lo, p.ranges[i].hi, lo, hi))
			return true;
	return false;
}

bool WyCsResOverlapsSubres(const WyCsPendingRes& p, LatteTexture* tex, sint32 slice, sint32 mip)
{
	if (!p.tex || !tex)
		return false;
	if (WyCsSameImage(p.tex, tex))
	{
		if (mip != p.mip)
			return false;
		for (uint32 i = 0; i < p.copyDepth && i < kWyCsPendRangeMax; ++i)
			if (slice == p.slice + (sint32)i)
				return true;
		return false;
	}
	// different image object: guest physical aliases can still overlap
	if (!tex->sliceMipInfo || mip < 0 || mip >= tex->mipLevels || slice < 0)
		return true;
	const sint32 l_sliceCount = tex->Is3DTexture() ? std::max(1, tex->depth >> (mip >= 30 ? 30 : mip)) : tex->depth;
	if (slice >= l_sliceCount)
		return true;
	LatteTextureSliceMipInfo* e = tex->GetSliceMipArrayEntry(slice, mip);
	if (!e || e->addrEnd <= e->addrStart)
		return true;
	return WyCsRangesOverlapRes(p, e->addrStart, e->addrEnd);
}

bool WyCsResOverlapsView(const WyCsPendingRes& p, LatteTextureView* view)
{
	if (!p.tex)
		return false;
	if (!view || !view->baseTexture)
		return true; // unknown family: conservative conflict
	LatteTexture* base = view->baseTexture;
	if (view->numMip <= 0 || view->numSlice <= 0 || view->firstMip < 0 || view->firstSlice < 0)
		return true;
	if (WyCsSameImage(p.tex, base))
	{
		const sint32 l_p0 = p.slice;
		const sint32 l_p1 = p.slice + (sint32)std::max(1u, p.copyDepth);
		for (sint32 m = view->firstMip; m < view->firstMip + view->numMip; ++m)
		{
			if (m != p.mip)
				continue;
			if (base->Is3DTexture())
				return true; // conservative for 3D view/slice semantics
			const sint32 l_v0 = view->firstSlice;
			const sint32 l_v1 = view->firstSlice + view->numSlice;
			if (l_v0 < l_p1 && l_p0 < l_v1)
				return true;
		}
		return false;
	}
	if (!base->sliceMipInfo)
		return true;
	for (sint32 m = view->firstMip; m < view->firstMip + view->numMip; ++m)
	{
		if (m < 0 || m >= base->mipLevels)
			return true;
		const sint32 l_sliceCount = base->Is3DTexture() ? std::max(1, base->depth >> (m >= 30 ? 30 : m)) : base->depth;
		for (sint32 s = view->firstSlice; s < view->firstSlice + view->numSlice; ++s)
		{
			if (s < 0 || s >= l_sliceCount)
				return true;
			LatteTextureSliceMipInfo* e = base->GetSliceMipArrayEntry(s, m);
			if (!e || e->addrEnd <= e->addrStart)
				return true; // unresolved range => unknown, conservative conflict
			if (WyCsRangesOverlapRes(p, e->addrStart, e->addrEnd))
				return true;
		}
	}
	return false;
}

bool WyCsPendConflictsView(LatteTextureView* view)
{
	if (!s_wyCsState.pending || !s_wyCsPend.valid)
		return true;
	return WyCsResOverlapsView(s_wyCsPend.src, view) || WyCsResOverlapsView(s_wyCsPend.dst, view);
}

bool WyCsPendConflictsTextureExact(LatteTexture* tex, sint32 slice, sint32 mip)
{
	if (!s_wyCsState.pending || !s_wyCsPend.valid)
		return true;
	if (!tex)
		return true;
	return WyCsResOverlapsSubres(s_wyCsPend.src, tex, slice, mip) ||
		WyCsResOverlapsSubres(s_wyCsPend.dst, tex, slice, mip);
}

bool WyCsResOverlapsWholeTexture(const WyCsPendingRes& p, LatteTexture* tex)
{
	if (!p.tex || !tex)
		return false;
	if (WyCsSameImage(p.tex, tex))
		return true;
	if (!tex->sliceMipInfo)
		return true;
	for (sint32 m = 0; m < tex->mipLevels; ++m)
	{
		const sint32 l_sliceCount = tex->Is3DTexture() ? std::max(1, tex->depth >> (m >= 30 ? 30 : m)) : tex->depth;
		for (sint32 s = 0; s < l_sliceCount; ++s)
		{
			LatteTextureSliceMipInfo* e = tex->GetSliceMipArrayEntry(s, m);
			if (!e || e->addrEnd <= e->addrStart)
				return true;
			if (WyCsRangesOverlapRes(p, e->addrStart, e->addrEnd))
				return true;
		}
	}
	return false;
}

WyCopyShadow::Reason WyCsMapExtReason(uint8 reason)
{
	switch (reason)
	{
	case WyCopyShadowExtBarrier: return WyCopyShadow::Reason::Barrier;
	case WyCopyShadowExtDestroy: return WyCopyShadow::Reason::Destroy;
	default: return WyCopyShadow::Reason::Resource;
	}
}

WyCopyShadow::Reason WyCsMapPassEndReason(uint8 wyReason)
{
	switch (wyReason)
	{
	case WyFboBrkClear: return WyCopyShadow::Reason::Clear;
	case WyFboBrkQuery: return WyCopyShadow::Reason::Query;
	case WyFboBrkSetSame:
	case WyFboBrkSetSwitch: return WyCopyShadow::Reason::FboSwitch;
	case WyFboBrkSubmit: return WyCopyShadow::Reason::Submit;
	default: return WyCopyShadow::Reason::NormalEnd;
	}
}

// ============================================================================
// OE383j: B-copy topology-only tracking (part of cpyshadow=1, analysis only).
// For each target B break, remember its source FBO/resource pair and classify the
// very next render-pass request as same/different/unknown, plus outside-pass ops
// observed in between. Never delays or rewrites a real Vulkan command.
// ============================================================================
constexpr uint32 kWyCbPairMax = 8;

struct WyCbPair
{
	uint64 fbo{};
	uint64 srcId{};
	uint64 dstId{};
	uint64 brk{};
	uint64 iss{};
	uint64 skip{};
	uint64 reqSame{};
	uint64 reqDiff{};
	uint64 reqUnknown{};
	uint64 ops{};
};

enum WyCbOpKind : uint8
{
	WyCbOpBarrier = 0,
	WyCbOpCopy,
	WyCbOpClear,
	WyCbOpNoop,
	WyCbOpExt,
	WyCbOpSubmit,
	WyCbOpDestroy,
	WyCbOpRawPass,
	WyCbOpCount
};

struct WyCbStats
{
	uint64 breaks{};
	uint64 issued{};
	uint64 skipped{};
	uint64 issNoPend{};
	uint64 overwrite{};
	uint64 pairOvf{};
	uint64 reqSame{};
	uint64 reqDiff{};
	uint64 reqUnknown{};
	uint64 sameWithOps{};
	uint64 diffWithOps{};
	uint64 unkWithOps{};
	uint64 opsAny{};
	uint64 ops[WyCbOpCount]{};
};

struct WyCbPending
{
	bool active{};
	bool issued{};
	sint32 pairIdx{-1};
	uint64 origFbo{};
	uint64 seq{};
	uint8 reqClass{}; // 0 unresolved, 1 same, 2 diff, 3 unknown
	uint64 ops{};
};

WyCbPair s_wyCbPairs[kWyCbPairMax];
uint32 s_wyCbPairN = 0;
WyCbStats s_wyCbStats;
WyCbPending s_wyCbPend;

WyCbPair* WyCbGetPair(uint64 fbo, uint64 srcId, uint64 dstId)
{
	for (uint32 i = 0; i < s_wyCbPairN; ++i)
	{
		WyCbPair& p = s_wyCbPairs[i];
		if (p.fbo == fbo && p.srcId == srcId && p.dstId == dstId)
			return &p;
	}
	if (s_wyCbPairN >= kWyCbPairMax)
	{
		s_wyCbStats.pairOvf++;
		return nullptr;
	}
	WyCbPair& p = s_wyCbPairs[s_wyCbPairN++];
	p = WyCbPair{};
	p.fbo = fbo;
	p.srcId = srcId;
	p.dstId = dstId;
	return &p;
}

WyCbPair* WyCbCurPair()
{
	const sint32 i = s_wyCbPend.pairIdx;
	if (i < 0 || (uint32)i >= s_wyCbPairN)
		return nullptr;
	return &s_wyCbPairs[i];
}

void WyCbOnBreak(uint64 fboFull, const WyCopyBreakAttr* attr)
{
	if (s_wyCbPend.active)
		s_wyCbStats.overwrite++;
	const uint64 l_srcId = attr ? attr->srcTexId : 0;
	const uint64 l_dstId = attr ? attr->dstTexId : 0;
	WyCbPair* l_pair = WyCbGetPair(fboFull, l_srcId, l_dstId);
	s_wyCbStats.breaks++;
	if (l_pair)
		l_pair->brk++;
	s_wyCbPend = WyCbPending{};
	s_wyCbPend.active = true;
	s_wyCbPend.pairIdx = l_pair ? (sint32)(l_pair - s_wyCbPairs) : -1;
	s_wyCbPend.origFbo = fboFull;
	s_wyCbPend.seq = s_wyCbStats.breaks;
}

void WyCbNoteOp(WyCbOpKind kind)
{
	if (!s_wyCbPend.active || !s_wyCbPend.issued || s_wyCbPend.reqClass != 0)
		return;
	s_wyCbStats.opsAny++;
	s_wyCbStats.ops[(size_t)kind]++;
	s_wyCbPend.ops++;
	if (WyCbPair* l_pair = WyCbCurPair())
		l_pair->ops++;
}

void WyCbResolve(uint8 cls)
{
	if (!s_wyCbPend.active || !s_wyCbPend.issued || s_wyCbPend.reqClass != 0)
		return;
	s_wyCbPend.reqClass = cls;
	WyCbPair* l_pair = WyCbCurPair();
	const bool l_hadOps = s_wyCbPend.ops != 0;
	if (cls == 1)
	{
		s_wyCbStats.reqSame++;
		if (l_hadOps) s_wyCbStats.sameWithOps++;
		if (l_pair) l_pair->reqSame++;
	}
	else if (cls == 2)
	{
		s_wyCbStats.reqDiff++;
		if (l_hadOps) s_wyCbStats.diffWithOps++;
		if (l_pair) l_pair->reqDiff++;
	}
	else
	{
		s_wyCbStats.reqUnknown++;
		if (l_hadOps) s_wyCbStats.unkWithOps++;
		if (l_pair) l_pair->reqUnknown++;
	}
	s_wyCbPend.active = false;
	s_wyCbPend.issued = false;
}

bool WyCbIsPendingIssued()
{
	return s_wyCbPend.active && s_wyCbPend.issued && s_wyCbPend.reqClass == 0;
}

// ============================================================================
// OE383k: full B shadow-pass model (independent from A; analysis only).
// ============================================================================
WyCopyShadow::State s_wyCbState;
WyCsPendingRes s_wyCbSrc{};
WyCsPendingRes s_wyCbDst{};
bool s_wyCbResValid = false;
bool s_wyCbShadowDepthTouched = false;
bool s_wyCbShadowDepthSampled = false;
bool s_wyCbLastBeginReused = false;
bool s_wyCbDrawShadowAvailable = false;
bool s_wyCbIgnoreSetupBarriers = false;
uint32 s_wyCbOwnCopyDepth = 0;
uint64 s_wyCbOwnCopyBarriers = 0;

WyCopyShadow::Access WyCbCombineAccess(WyCopyShadow::Access a, WyCopyShadow::Access b)
{
	if (a == WyCopyShadow::Access::Conflict || b == WyCopyShadow::Access::Conflict)
		return WyCopyShadow::Access::Conflict;
	if (a == WyCopyShadow::Access::Unknown || b == WyCopyShadow::Access::Unknown)
		return WyCopyShadow::Access::Unknown;
	return WyCopyShadow::Access::Safe;
}

WyCopyShadow::Access WyCbClassifyOneView(const WyCsPendingRes& r, LatteTextureView* view)
{
	if (!view || !view->baseTexture)
		return WyCopyShadow::Access::Unknown;
	if (view->numMip <= 0 || view->numSlice <= 0 || view->firstMip < 0 || view->firstSlice < 0)
		return WyCopyShadow::Access::Unknown;
	if (!r.tex)
		return WyCopyShadow::Access::Unknown;
	LatteTexture* base = view->baseTexture;
	if (WyCsSameImage(r.tex, base))
	{
		if (base->Is3DTexture() || r.tex->Is3DTexture())
			return WyCopyShadow::Access::Unknown;
		for (sint32 m = view->firstMip; m < view->firstMip + view->numMip; ++m)
		{
			if (m < 0 || m >= base->mipLevels)
				return WyCopyShadow::Access::Unknown;
			if (m != r.mip)
				continue;
			const sint32 l_v0 = view->firstSlice;
			const sint32 l_v1 = view->firstSlice + view->numSlice;
			if (l_v1 > base->depth)
				return WyCopyShadow::Access::Unknown;
			const sint32 l_p0 = r.slice;
			const sint32 l_p1 = r.slice + (sint32)std::max(1u, r.copyDepth);
			if (l_v0 < l_p1 && l_p0 < l_v1)
				return WyCopyShadow::Access::Conflict;
		}
		return WyCopyShadow::Access::Safe;
	}
	// Different image: compare guest physical ranges, but only when both sides are known.
	if (r.rangeUnknown || !base->sliceMipInfo)
		return WyCopyShadow::Access::Unknown;
	for (sint32 m = view->firstMip; m < view->firstMip + view->numMip; ++m)
	{
		if (m < 0 || m >= base->mipLevels)
			return WyCopyShadow::Access::Unknown;
		const sint32 l_sliceCount = base->Is3DTexture() ? std::max(1, base->depth >> (m >= 30 ? 30 : m)) : base->depth;
		for (sint32 s = view->firstSlice; s < view->firstSlice + view->numSlice; ++s)
		{
			if (s < 0 || s >= l_sliceCount)
				return WyCopyShadow::Access::Unknown;
			LatteTextureSliceMipInfo* e = base->GetSliceMipArrayEntry(s, m);
			if (!e || e->addrEnd <= e->addrStart)
				return WyCopyShadow::Access::Unknown;
			if (WyCsRangesOverlapRes(r, e->addrStart, e->addrEnd))
				return WyCopyShadow::Access::Conflict;
		}
	}
	return WyCopyShadow::Access::Safe;
}

WyCopyShadow::Access WyCbClassifyView(LatteTextureView* view)
{
	if (!s_wyCbState.pending || !s_wyCbResValid)
		return WyCopyShadow::Access::Unknown;
	if (!view || !view->baseTexture)
		return WyCopyShadow::Access::Unknown;
	const WyCopyShadow::Access a = WyCbClassifyOneView(s_wyCbSrc, view);
	if (a == WyCopyShadow::Access::Conflict)
		return a;
	const WyCopyShadow::Access b = WyCbClassifyOneView(s_wyCbDst, view);
	return WyCbCombineAccess(a, b);
}

WyCopyShadow::Access WyCbClassifyOneTexture(const WyCsPendingRes& r, LatteTexture* tex, sint32 slice, sint32 mip)
{
	if (!r.tex || !tex)
		return WyCopyShadow::Access::Unknown;
	if (WyCsSameImage(r.tex, tex))
	{
		if (r.tex->Is3DTexture() || tex->Is3DTexture())
			return WyCopyShadow::Access::Unknown;
		if (mip != r.mip)
			return WyCopyShadow::Access::Safe;
		const sint32 l_p0 = r.slice;
		const sint32 l_p1 = r.slice + (sint32)std::max(1u, r.copyDepth);
		return (slice >= l_p0 && slice < l_p1) ? WyCopyShadow::Access::Conflict : WyCopyShadow::Access::Safe;
	}
	if (r.rangeUnknown || !tex->sliceMipInfo)
		return WyCopyShadow::Access::Unknown;
	if (mip < 0 || mip >= tex->mipLevels || slice < 0)
		return WyCopyShadow::Access::Unknown;
	const sint32 l_sliceCount = tex->Is3DTexture() ? std::max(1, tex->depth >> (mip >= 30 ? 30 : mip)) : tex->depth;
	if (slice >= l_sliceCount)
		return WyCopyShadow::Access::Unknown;
	LatteTextureSliceMipInfo* e = tex->GetSliceMipArrayEntry(slice, mip);
	if (!e || e->addrEnd <= e->addrStart)
		return WyCopyShadow::Access::Unknown;
	return WyCsRangesOverlapRes(r, e->addrStart, e->addrEnd) ? WyCopyShadow::Access::Conflict : WyCopyShadow::Access::Safe;
}

WyCopyShadow::Access WyCbClassifyTexture(LatteTexture* tex, sint32 slice, sint32 mip)
{
	if (!s_wyCbState.pending || !s_wyCbResValid)
		return WyCopyShadow::Access::Unknown;
	if (!tex)
		return WyCopyShadow::Access::Unknown;
	const WyCopyShadow::Access a = WyCbClassifyOneTexture(s_wyCbSrc, tex, slice, mip);
	if (a == WyCopyShadow::Access::Conflict)
		return a;
	const WyCopyShadow::Access b = WyCbClassifyOneTexture(s_wyCbDst, tex, slice, mip);
	return WyCbCombineAccess(a, b);
}

void WyCbClearResIfIdle()
{
	if (!s_wyCbState.pending)
		s_wyCbResValid = false;
}

WyCopyShadow::Reason WyCbMapNoopReason(uint8 wyReason)
{
	switch (wyReason)
	{
	case WyFboBrkCopy: return WyCopyShadow::Reason::CopyOther;
	case WyFboBrkClear: return WyCopyShadow::Reason::Clear;
	case WyFboBrkQuery: return WyCopyShadow::Reason::Query;
	case WyFboBrkReadback: return WyCopyShadow::Reason::NormalEnd;
	case WyFboBrkSubmit: return WyCopyShadow::Reason::Submit;
	default: return WyCopyShadow::Reason::Noop;
	}
}
} // anonymous namespace

bool WyPerf_CopyShadowIsTargetA(const WyCopyBreakAttr* a, bool targetPass)
{
	if (!WyPerf_CopyShadowEnabled() || !a || !targetPass)
		return false;
	if (a->entry != WyCopyEntryImgCopy || !a->isImage)
		return false;
	// Exact observed A signature from build20 (persistent resource identities are intentionally
	// not hardcoded; lifecycle IDs are validated non-zero at copy time).
	if (a->srcFmt != 0x0816u || a->dstFmt != 0x001au)
		return false;
	if (a->srcW != 640 || a->srcH != 368 || a->dstW != 640 || a->dstH != 368)
		return false;
	if (a->srcMip != 0 || a->dstMip != 0 || a->srcSlice != 0 || a->dstSlice != 0)
		return false;
	if (a->srcCopyDepth != 1 || a->dstCopyDepth != 1)
		return false;
	if (a->srcCopyW != 640 || a->srcCopyH != 368 || a->dstCopyW != 640 || a->dstCopyH != 368)
		return false;
	if (a->srcX != 0 || a->srcY != 0 || a->dstX != 0 || a->dstY != 0)
		return false;
	if (a->srcUnkSlices != 0 || a->dstUnkSlices != 0)
		return false;
	if ((a->srcRel | a->dstRel) & WYCOPY_REL_UNKNOWN)
		return false;
	if (a->srcTexId == 0 || a->dstTexId == 0 || !a->srcTexPtr || !a->dstTexPtr)
		return false;
	return true;
}

bool WyPerf_CopyShadowIsTargetB(const WyCopyBreakAttr* a, bool targetPass)
{
	if (!WyPerf_CopyShadowEnabled() || !a || !targetPass)
		return false;
	if (a->entry != WyCopyEntryImgCopy || !a->isImage)
		return false;
	// Exact observed B signature from build20:
	// src 704x240/f1a -> dst 684x234/f1a, region 684x234 at (0,0), single slice/mip.
	if (a->srcFmt != 0x001au || a->dstFmt != 0x001au)
		return false;
	if (a->srcW != 704 || a->srcH != 240 || a->dstW != 684 || a->dstH != 234)
		return false;
	if (a->srcMip != 0 || a->dstMip != 0 || a->srcSlice != 0 || a->dstSlice != 0)
		return false;
	if (a->srcCopyDepth != 1 || a->dstCopyDepth != 1)
		return false;
	if (a->srcCopyW != 684 || a->srcCopyH != 234 || a->dstCopyW != 684 || a->dstCopyH != 234)
		return false;
	if (a->srcX != 0 || a->srcY != 0 || a->dstX != 0 || a->dstY != 0)
		return false;
	if (a->srcUnkSlices != 0 || a->dstUnkSlices != 0)
		return false;
	if ((a->srcRel | a->dstRel) & WYCOPY_REL_UNKNOWN)
		return false;
	if (a->srcTexId == 0 || a->dstTexId == 0 || !a->srcTexPtr || !a->dstTexPtr)
		return false;
	return true;
}

void WyPerf_CopyShadowOnActualPassBegin(uint64 fboFull, uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (WyCbIsPendingIssued())
	{
		// A raw/dynamic pass begin without a draw_setRenderPass request cannot be
		// mapped to the original CachedFBOVk: count as conservative unknown.
		WyCbNoteOp(WyCbOpRawPass);
		WyCbResolve(3);
	}
	s_wyCsEvents++;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	s_wyCsState.BeginActualPass(fboFull);
	const bool l_cbReused = s_wyCbState.shadowOpen && s_wyCbState.shadowKey == fboFull;
	s_wyCbLastBeginReused = l_cbReused;
	s_wyCbState.BeginActualPass(fboFull);
	s_wyCbDrawShadowAvailable = false;
}

void WyPerf_CopyShadowOnPassEnd(uint64 fboFull, uint8 wyReason, const WyCopyBreakAttr* attr, bool targetPass, uint64 cmdBufId,
	bool shadowDepthTouched, bool shadowDepthSampled)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	const bool l_cbTarget = (wyReason == WyFboBrkCopy && WyPerf_CopyShadowIsTargetB(attr, targetPass));
	if (l_cbTarget)
		WyCbOnBreak(fboFull, attr);
	s_wyCsEvents++;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	// ---- B shadow model (independent) ----
	if (l_cbTarget)
	{
		s_wyCbShadowDepthTouched = shadowDepthTouched;
		s_wyCbShadowDepthSampled = shadowDepthSampled;
		const uint64 l_beforeSeq = s_wyCbState.pendingSeq;
		s_wyCbState.EndActualPassCopyB();
		if (s_wyCbState.pending && s_wyCbState.pendingSeq != l_beforeSeq)
		{
			WyCsFillPendingRes(s_wyCbSrc, attr->srcTexPtr, attr->srcTexId, attr->srcMip, attr->srcSlice, attr->srcCopyDepth);
			WyCsFillPendingRes(s_wyCbDst, attr->dstTexPtr, attr->dstTexId, attr->dstMip, attr->dstSlice, attr->dstCopyDepth);
			s_wyCbResValid = true;
		}
		else if (!s_wyCbState.pending)
		{
			s_wyCbResValid = false;
		}
	}
	else if (wyReason == WyFboBrkCopy)
	{
		s_wyCbState.EndActualPassCopyOther();
		WyCbClearResIfIdle();
	}
	else
	{
		const bool l_hidden = (wyReason == WyFboBrkSetSame && s_wyCbDrawShadowAvailable &&
			s_wyCbState.shadowOpen && s_wyCbState.actualOpen && fboFull == s_wyCbState.shadowKey);
		if (l_hidden)
			s_wyCbState.EndActualPassHiddenForShadowReuse();
		else
		{
			s_wyCbState.EndActualPassNormal(WyCsMapPassEndReason(wyReason));
			WyCbClearResIfIdle();
		}
	}
	s_wyCbDrawShadowAvailable = false;
	(void)fboFull;
	if (wyReason == WyFboBrkCopy)
	{
		if (WyPerf_CopyShadowIsTargetA(attr, targetPass))
		{
			const uint64 l_beforeSeq = s_wyCsState.pendingSeq;
			s_wyCsState.EndActualPassCopyA();
			if (s_wyCsState.pending && s_wyCsState.pendingSeq != l_beforeSeq)
			{
				s_wyCsPend = WyCsPending{};
				s_wyCsPend.valid = true;
				s_wyCsPend.seq = s_wyCsState.pendingSeq;
				WyCsFillPendingRes(s_wyCsPend.src, attr->srcTexPtr, attr->srcTexId, attr->srcMip, attr->srcSlice, attr->srcCopyDepth);
				WyCsFillPendingRes(s_wyCsPend.dst, attr->dstTexPtr, attr->dstTexId, attr->dstMip, attr->dstSlice, attr->dstCopyDepth);
			}
			else if (!s_wyCsState.pending)
			{
				// second A was conservatively flushed; no new pending deferral
				s_wyCsPend.valid = false;
			}
		}
		else
		{
			s_wyCsState.EndActualPassCopyOther();
			s_wyCsPend.valid = false;
		}
	}
	else
	{
		s_wyCsState.EndActualPassNormal(WyCsMapPassEndReason(wyReason));
		if (!s_wyCsState.pending)
			s_wyCsPend.valid = false;
	}
}

void WyPerf_CopyShadowOnNoopPassEnd(uint8 wyReason, uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (WyCbIsPendingIssued() && s_wyCsPassReqFbo == 0)
	{
		if (wyReason == WyFboBrkCopy)
			WyCbNoteOp(WyCbOpCopy);
		else if (wyReason == WyFboBrkClear)
			WyCbNoteOp(WyCbOpClear);
		else
			WyCbNoteOp(WyCbOpNoop);
	}
	s_wyCsEventsNoop++;
	(void)wyReason;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	const bool l_wasPending = s_wyCsState.pending;
	const bool l_sameRequest = (s_wyCsPassReqFbo != 0 && s_wyCsState.shadowOpen && s_wyCsPassReqFbo == s_wyCsState.shadowKey);
	if (s_wyCsPassReqFbo == 0)
		s_wyCsNoopReqZero++;
	else if (s_wyCsPassReqFbo == s_wyCsState.shadowKey)
		s_wyCsNoopReqSame++;
	else
		s_wyCsNoopReqOther++;
	// OE383i debug: identify the first no-op events that flush pending A
	if (l_wasPending)
	{
		static uint32 s_wyCsNoopDbg = 0;
		if (s_wyCsNoopDbg < 16)
		{
			s_wyCsNoopDbg++;
			cemuLog_log(LogType::Force, "OE383i noopFlush #{:02d} reason={} req={:x} shadowKey={:x} actualKey={:x} same={} cmd={:x}",
				s_wyCsNoopDbg, (uint32)wyReason, (uint64)s_wyCsPassReqFbo, (uint64)s_wyCsState.shadowKey,
				(uint64)s_wyCsState.actualKey, l_sameRequest ? 1u : 0u, (uint64)cmdBufId);
		}
	}
	s_wyCsState.NoopPassEnd(l_sameRequest);
	if (l_wasPending && !s_wyCsState.pending)
		s_wyCsNoopFlushReason[wyReason < WyFboBrkReasonCount ? wyReason : 0]++;
	if (!s_wyCsState.pending)
		s_wyCsPend.valid = false;
	// ---- B shadow model no-op handling ----
	if (s_wyCbState.shadowOpen)
	{
		const bool l_sameB = (s_wyCsPassReqFbo != 0 && s_wyCsPassReqFbo == s_wyCbState.shadowKey);
		if (l_sameB)
		{
			s_wyCbState.NoopPassEnd(true);
		}
		else if (s_wyCsPassReqFbo == 0 && s_wyCbState.pending)
		{
			s_wyCbState.ExternalAccess(WyCopyShadow::Access::Conflict, false, WyCbMapNoopReason(wyReason));
		}
		else
		{
			s_wyCbState.NoopPassEnd(false);
		}
		WyCbClearResIfIdle();
	}
}

void WyPerf_CopyShadowSetPassRequestFbo(uint64 fboFull)
{
	s_wyCsPassReqFbo = fboFull;
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (fboFull != 0)
	{
		if (WyCbIsPendingIssued())
			WyCbResolve(fboFull == s_wyCbPend.origFbo ? 1 : 2);
		WyPerf_CopyShadowBOnPassRequest(fboFull);
	}
}

void WyPerf_CopyShadowTouchDrawView(LatteTextureView* view, uint64 cmdBufId, bool attachment)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCsEvents++;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	if (s_wyCsState.pending && view)
	{
		const bool l_conflict = WyCsPendConflictsView(view);
		s_wyCsState.DrawAccess(l_conflict);
		if (!s_wyCsState.pending)
			s_wyCsPend.valid = false;
	}
	if (s_wyCbState.pending)
	{
		const WyCopyShadow::Access l_acc = WyCbClassifyView(view);
		if (l_acc == WyCopyShadow::Access::Conflict)
		{
			static uint32 s_cbConflictDbg = 0;
			if (s_cbConflictDbg < 12)
			{
				s_cbConflictDbg++;
				LatteTexture* l_base = view ? view->baseTexture : nullptr;
				uint32 l_range0 = 0, l_range1 = 0, l_range2 = 0, l_range3 = 0;
				if (l_base && l_base->sliceMipInfo && view && view->firstSlice >= 0 && view->firstMip >= 0)
				{
					LatteTextureSliceMipInfo* l_e = l_base->GetSliceMipArrayEntry(view->firstSlice, view->firstMip);
					if (l_e) { l_range0 = l_e->addrStart; l_range1 = l_e->addrEnd; }
				}
				if (s_wyCbSrc.tex && s_wyCbSrc.tex->sliceMipInfo)
				{
					LatteTextureSliceMipInfo* l_e = s_wyCbSrc.tex->GetSliceMipArrayEntry(0, 0);
					if (l_e) { l_range2 = l_e->addrStart; l_range3 = l_e->addrEnd; }
				}
				cemuLog_log(LogType::Force, "OE383k CbConflict #{} att={} viewBase={} {}x{} fmt={:x} mip={} slice={} range={:x}-{:x} srcSame={} dstSame={} srcTex={} dstTex={} srcRange={:x}-{:x}",
					s_cbConflictDbg, attachment ? 1 : 0, (void*)l_base,
					l_base ? l_base->width : 0, l_base ? l_base->height : 0, l_base ? (uint32)l_base->format : 0,
					view ? view->firstMip : -1, view ? view->firstSlice : -1, l_range0, l_range1,
					(view && l_base && s_wyCbSrc.tex && s_wyCbSrc.tex == l_base) ? 1 : 0,
					(view && l_base && s_wyCbDst.tex && s_wyCbDst.tex == l_base) ? 1 : 0,
					(void*)s_wyCbSrc.tex, (void*)s_wyCbDst.tex, l_range2, l_range3);
			}
		}
		s_wyCbState.DrawAccess(l_acc);
		WyCbClearResIfIdle();
	}
}

void WyPerf_CopyShadowTouchExternalView(LatteTextureView* view, bool willContinue, uint8 wyReason, uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (WyCbIsPendingIssued())
		WyCbNoteOp(WyCbOpExt);
	if (s_wyCbState.pending)
	{
		const WyCopyShadow::Access l_acc = WyCbClassifyView(view);
		s_wyCbState.ExternalAccess(l_acc, willContinue, WyCsMapExtReason(wyReason));
		WyCbClearResIfIdle();
	}
	if (!s_wyCsState.pending || !view)
		return;
	s_wyCsEvents++;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	const bool l_conflict = WyCsPendConflictsView(view);
	s_wyCsState.ExternalAccess(l_conflict, willContinue, WyCsMapExtReason(wyReason));
	if (!s_wyCsState.pending)
		s_wyCsPend.valid = false;
}

void WyPerf_CopyShadowTouchExternalTexture(LatteTexture* tex, sint32 slice, sint32 mip, bool willContinue, uint8 wyReason, uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (WyCbIsPendingIssued())
		WyCbNoteOp(WyCbOpExt);
	if (s_wyCbState.pending)
	{
		const WyCopyShadow::Access l_acc = WyCbClassifyTexture(tex, slice, mip);
		s_wyCbState.ExternalAccess(l_acc, willContinue, WyCsMapExtReason(wyReason));
		WyCbClearResIfIdle();
	}
	if (!s_wyCsState.pending || !tex)
		return;
	s_wyCsEvents++;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	const bool l_conflict = WyCsPendConflictsTextureExact(tex, slice, mip);
	s_wyCsState.ExternalAccess(l_conflict, willContinue, WyCsMapExtReason(wyReason));
	if (!s_wyCsState.pending)
		s_wyCsPend.valid = false;
}

void WyPerf_CopyShadowOnTextureDestroyed(LatteTexture* tex, uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (WyCbIsPendingIssued())
	{
		WyCbNoteOp(WyCbOpDestroy);
		WyCbResolve(3);
	}
	s_wyCsEvents++;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	if (s_wyCsState.pending)
	{
		// Any texture destruction is a lifetime boundary; conservative flush.
		(void)WyCsResOverlapsWholeTexture(s_wyCsPend.src, tex);
		s_wyCsState.ExternalAccess(true, false, WyCopyShadow::Reason::Destroy);
	}
	if (!s_wyCsState.pending)
		s_wyCsPend.valid = false;
	if (s_wyCbState.actualOpen || s_wyCbState.shadowOpen || s_wyCbState.pending)
		s_wyCbState.DestroyBoundary();
	s_wyCbResValid = false;
}

void WyPerf_CopyShadowOnFboDestroyed(uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (WyCbIsPendingIssued())
	{
		WyCbNoteOp(WyCbOpDestroy);
		WyCbResolve(3);
	}
	s_wyCsEvents++;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	if (s_wyCsState.actualOpen || s_wyCsState.shadowOpen || s_wyCsState.pending)
		s_wyCsState.DestroyBoundary();
	if (!s_wyCsState.pending)
		s_wyCsPend.valid = false;
	if (s_wyCbState.actualOpen || s_wyCbState.shadowOpen || s_wyCbState.pending)
		s_wyCbState.DestroyBoundary();
	s_wyCbResValid = false;
}

void WyPerf_CopyShadowOnBarrier(uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	if (s_wyCsOwnCopyDepth > 0)
	{
		s_wyCsOwnCopyBarriers++;
	}
	else if (WyCbIsPendingIssued())
	{
		WyCbNoteOp(WyCbOpBarrier);
	}
	if (s_wyCsOwnCopyDepth == 0 && s_wyCsState.pending)
	{
		s_wyCsEvents++;
		// A barrier outside A cannot be proven legal inside the hypothetical pass: close & flush.
		s_wyCsState.ExternalAccess(true, true, WyCopyShadow::Reason::Barrier);
		if (!s_wyCsState.pending)
			s_wyCsPend.valid = false;
	}
	// ---- B shadow model barrier handling ----
	if (s_wyCbOwnCopyDepth > 0)
	{
		s_wyCbOwnCopyBarriers++;
		return;
	}
	if (s_wyCbIgnoreSetupBarriers)
		return; // actual new-pass sync barriers do not belong to the hypothetical reuse path
	if (s_wyCbState.pending)
	{
		s_wyCbState.ExternalAccess(WyCopyShadow::Access::Conflict, s_wyCbState.actualOpen, WyCopyShadow::Reason::Barrier);
		WyCbClearResIfIdle();
	}
}

void WyPerf_CopyShadowOnSubmit(uint64 cmdBufId)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (WyCbIsPendingIssued())
	{
		WyCbNoteOp(WyCbOpSubmit);
		// A render pass cannot span submit; classify conservatively as unknown for the
		// topology upper bound (reported separately so it can be refined if needed).
		WyCbResolve(3);
	}
	s_wyCsLastCmd = cmdBufId ? cmdBufId : s_wyCsLastCmd;
	s_wyCsState.SubmitOrCmdBoundary();
	if (!s_wyCsState.pending)
		s_wyCsPend.valid = false;
	if (s_wyCbState.actualOpen || s_wyCbState.shadowOpen || s_wyCbState.pending)
		s_wyCbState.SubmitOrCmdBoundary();
	s_wyCbResValid = false;
}

void WyPerf_CopyShadowOwnCopyBegin()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCsOwnCopyDepth++;
}

void WyPerf_CopyShadowOwnCopyEnd()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (s_wyCsOwnCopyDepth > 0)
		s_wyCsOwnCopyDepth--;
}

void WyPerf_CopyShadowDeferredIssued()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCsState.DeferredIssued();
}

void WyPerf_CopyShadowDeferredSkipped()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCsState.DeferredSkipped();
	s_wyCsPend.valid = false;
}

void WyPerf_CopyShadowBDeferredIssued()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (s_wyCbState.pending)
		s_wyCbState.DeferredIssued();
	if (s_wyCbPend.active && !s_wyCbPend.issued)
	{
		s_wyCbPend.issued = true;
		s_wyCbStats.issued++;
		if (WyCbPair* l_pair = WyCbCurPair())
			l_pair->iss++;
	}
	else
	{
		s_wyCbStats.issNoPend++;
	}
}

void WyPerf_CopyShadowBDeferredSkipped()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (s_wyCbState.pending)
	{
		s_wyCbState.DeferredSkipped();
		s_wyCbResValid = false;
	}
	if (s_wyCbPend.active && !s_wyCbPend.issued)
	{
		s_wyCbStats.skipped++;
		if (WyCbPair* l_pair = WyCbCurPair())
			l_pair->skip++;
		s_wyCbPend.active = false;
	}
	else
	{
		s_wyCbStats.issNoPend++;
	}
}

bool WyPerf_CopyShadowBShadowOpenFor(uint64 fboFull)
{
	if (!WyPerf_CopyShadowEnabled())
		return false;
	return s_wyCbState.pending && s_wyCbState.shadowOpen && s_wyCbState.shadowKey == fboFull;
}

void WyPerf_CopyShadowBGetShadowDepth(bool& touched, bool& sampled)
{
	touched = s_wyCbShadowDepthTouched;
	sampled = s_wyCbShadowDepthSampled;
}

void WyPerf_CopyShadowBOnDrawDecision(uint64 fboFull, bool forcedSplit, bool unknown, bool relaxed,
	bool writesDepth, bool depthSampled, bool shadowBarrier)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (!s_wyCbState.pending || !s_wyCbState.shadowOpen || s_wyCbState.shadowKey != fboFull)
	{
		s_wyCbDrawShadowAvailable = false;
		return;
	}
	if (unknown)
	{
		s_wyCbState.MarkUnknown();
		s_wyCbState.ForcedSplitAtDraw(WyCopyShadow::Reason::Unknown, true);
		s_wyCbShadowDepthTouched = writesDepth;
		s_wyCbShadowDepthSampled = depthSampled;
	}
	else if (forcedSplit)
	{
		s_wyCbState.ForcedSplitAtDraw(WyCopyShadow::Reason::ForcedSplit, true);
		if (s_wyCbState.actualOpen)
		{
			// Shadow pass was reopened for this same draw.
			s_wyCbShadowDepthTouched = writesDepth;
			s_wyCbShadowDepthSampled = depthSampled;
		}
	}
	else if (shadowBarrier)
	{
		// A barrier that the hypothetical reuse path would emit cannot be proven
		// legal inside the shadow pass: conservatively force a split/flush.
		s_wyCbState.ForcedSplitAtDraw(WyCopyShadow::Reason::Barrier, true);
		if (s_wyCbState.actualOpen)
		{
			s_wyCbShadowDepthTouched = writesDepth;
			s_wyCbShadowDepthSampled = depthSampled;
		}
	}
	else
	{
		if (relaxed)
			s_wyCbShadowDepthSampled = true;
		if (writesDepth)
			s_wyCbShadowDepthTouched = true;
	}
	s_wyCbDrawShadowAvailable = s_wyCbState.shadowOpen && s_wyCbState.shadowKey == fboFull;
	WyCbClearResIfIdle();
}

void WyPerf_CopyShadowBOnPassRequest(uint64 fboFull)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (fboFull != 0 && s_wyCbState.shadowOpen && s_wyCbState.shadowKey != fboFull)
	{
		s_wyCbState.ForcedSplitAtDraw(WyCopyShadow::Reason::FboSwitch, false);
		s_wyCbResValid = false;
	}
}

void WyPerf_CopyShadowBSetActualNewPassDepth(bool touched, bool sampled)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (!s_wyCbLastBeginReused)
	{
		s_wyCbShadowDepthTouched = touched;
		s_wyCbShadowDepthSampled = sampled;
	}
}

void WyPerf_CopyShadowBSetupBarriersBegin()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCbIgnoreSetupBarriers = true;
}

void WyPerf_CopyShadowBSetupBarriersEnd()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCbIgnoreSetupBarriers = false;
}

void WyPerf_CopyShadowBOwnCopyBegin()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	s_wyCbOwnCopyDepth++;
}

void WyPerf_CopyShadowBOwnCopyEnd()
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	if (s_wyCbOwnCopyDepth > 0)
		s_wyCbOwnCopyDepth--;
}

void WyPerf_CopyShadowPrintAndResetInterval(FILE* f, const char* tbuf)
{
	if (!WyPerf_CopyShadowEnabled())
		return;
	const WyCopyShadow::State& s = s_wyCsState;
	const WyCopyShadow::Counters& c = s.c;
	const long long l_net = (long long)c.completeActualBegins - (long long)c.completeShadowBegins;
	WyTracePrintf(f,
		"[CS] %s ab=%llu ae=%llu sb=%llu so=%llu sc=%llu "
		"A[brk=%llu,q=%llu,iss=%llu,fl=%llu,can=%llu,a2=%llu,nosh=%llu,iwp=%llu,swp=%llu] "
		"p[skip=%llu,reop=%llu,noop=%llu,nreuse=%llu,asafe=%llu,aconf=%llu,sub=%llu,del=%llu] "
		"iv[done=%llu,inv=%llu,ca=%llu,csb=%llu,caB=%llu,net=%lld] "
		"tail[ao=%d,so=%d,pd=%d,ca=%llu,cs=%llu,ab=%llu,iv=%d] "
		"err[proto=%llu,unk=%llu,invEv=%llu,abort=%llu] "
		"fl[res=%llu,bar=%llu,end=%llu,fbo=%llu,copy=%llu,clr=%llu,qry=%llu,sub=%llu,del=%llu,a2=%llu,noop=%llu,unk=%llu] "
		"ev=%llu,evN=%llu,ownBar=%llu nr[z=%llu,o=%llu,s=%llu] nf[o=%llu,ss=%llu,sw=%llu,clr=%llu,cpy=%llu,rb=%llu,qry=%llu,vv=%llu,vu=%llu,snapBrk=%llu,sub=%llu]\n",
		tbuf,
		(unsigned long long)c.actualBegins, (unsigned long long)c.actualEnds,
		(unsigned long long)c.shadowBegins, (unsigned long long)c.shadowOpens, (unsigned long long)c.shadowCloses,
		(unsigned long long)c.aBreaks, (unsigned long long)c.aQueued, (unsigned long long)c.aIssued,
		(unsigned long long)c.aFlushed, (unsigned long long)c.aCancelled, (unsigned long long)c.aNotDeferredSecondA,
		(unsigned long long)c.aNoShadow, (unsigned long long)c.aIssuedWithoutPending, (unsigned long long)c.aSkippedWithoutPending,
		(unsigned long long)c.skippedReuseBegins, (unsigned long long)c.reopenedAfterFlush,
		(unsigned long long)c.noopCalls, (unsigned long long)c.noopReuseSkips,
		(unsigned long long)c.accessSafe, (unsigned long long)c.accessConflict,
		(unsigned long long)c.submits, (unsigned long long)c.destroys,
		(unsigned long long)c.completeIntervals, (unsigned long long)c.invalidIntervals,
		(unsigned long long)c.completeActualBegins, (unsigned long long)c.completeShadowBegins,
		(unsigned long long)c.completeABreaks, l_net,
		s.actualOpen ? 1 : 0, s.shadowOpen ? 1 : 0, s.pending ? 1 : 0,
		(unsigned long long)s.cur.actualBegins, (unsigned long long)s.cur.shadowBegins, (unsigned long long)s.cur.aBreaks,
		s.intervalValid ? 1 : 0,
		(unsigned long long)c.protoError, (unsigned long long)c.unknown,
		(unsigned long long)c.invalidEvents, (unsigned long long)c.actualAbortedAtBoundary,
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Resource],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Barrier],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::NormalEnd],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::FboSwitch],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::CopyOther],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Clear],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Query],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Submit],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Destroy],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::SecondA],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Noop],
		(unsigned long long)c.flush[(size_t)WyCopyShadow::Reason::Unknown],
		(unsigned long long)s_wyCsEvents, (unsigned long long)s_wyCsEventsNoop,
		(unsigned long long)s_wyCsOwnCopyBarriers,
		(unsigned long long)s_wyCsNoopReqZero, (unsigned long long)s_wyCsNoopReqOther, (unsigned long long)s_wyCsNoopReqSame,
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkOther],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkSetSame],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkSetSwitch],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkClear],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkCopy],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkReadback],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkQuery],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkVtxSnapVertex],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkVtxSnapUniform],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkSelfSnap],
		(unsigned long long)s_wyCsNoopFlushReason[WyFboBrkSubmit]);
	const WyCbStats& b = s_wyCbStats;
	WyTracePrintf(f,
		"[CB] %s B[brk=%llu,iss=%llu,skip=%llu,ow=%llu,np=%llu] req[same=%llu,diff=%llu,unk=%llu] "
		"ops[any=%llu,bar=%llu,cpy=%llu,clr=%llu,noop=%llu,ext=%llu,sub=%llu,del=%llu,raw=%llu] "
		"wops[s=%llu,d=%llu,u=%llu] pair[n=%u,ovf=%llu] tail[a=%d,iss=%d,req=%u,ops=%llu]\n",
		tbuf,
		(unsigned long long)b.breaks, (unsigned long long)b.issued, (unsigned long long)b.skipped,
		(unsigned long long)b.overwrite, (unsigned long long)b.issNoPend,
		(unsigned long long)b.reqSame, (unsigned long long)b.reqDiff, (unsigned long long)b.reqUnknown,
		(unsigned long long)b.opsAny,
		(unsigned long long)b.ops[WyCbOpBarrier], (unsigned long long)b.ops[WyCbOpCopy],
		(unsigned long long)b.ops[WyCbOpClear], (unsigned long long)b.ops[WyCbOpNoop],
		(unsigned long long)b.ops[WyCbOpExt], (unsigned long long)b.ops[WyCbOpSubmit],
		(unsigned long long)b.ops[WyCbOpDestroy], (unsigned long long)b.ops[WyCbOpRawPass],
		(unsigned long long)b.sameWithOps, (unsigned long long)b.diffWithOps, (unsigned long long)b.unkWithOps,
		s_wyCbPairN, (unsigned long long)b.pairOvf,
		s_wyCbPend.active ? 1 : 0, s_wyCbPend.issued ? 1 : 0, (unsigned)s_wyCbPend.reqClass,
		(unsigned long long)s_wyCbPend.ops);
	for (uint32 i = 0; i < s_wyCbPairN; ++i)
	{
		const WyCbPair& p = s_wyCbPairs[i];
		WyTracePrintf(f,
			"[CBP] %s idx=%u fbo=%llx src=%llx dst=%llx brk=%llu iss=%llu skip=%llu "
			"req[s=%llu,d=%llu,u=%llu] ops=%llu\n",
			tbuf, i, (unsigned long long)p.fbo, (unsigned long long)p.srcId, (unsigned long long)p.dstId,
			(unsigned long long)p.brk, (unsigned long long)p.iss, (unsigned long long)p.skip,
			(unsigned long long)p.reqSame, (unsigned long long)p.reqDiff, (unsigned long long)p.reqUnknown,
			(unsigned long long)p.ops);
	}
	const WyCopyShadow::State& bs = s_wyCbState;
	const WyCopyShadow::Counters& bc = bs.c;
	const long long l_bnet = (long long)bs.CompleteNetSavingSigned();
	WyTracePrintf(f,
		"[BS] %s ab=%llu ae=%llu sb=%llu so=%llu sc=%llu "
		"B[brk=%llu,q=%llu,iss=%llu,fl=%llu,can=%llu,a2=%llu,nosh=%llu,iwp=%llu,swp=%llu] "
		"p[skip=%llu,reop=%llu,noop=%llu,nreuse=%llu,asafe=%llu,aconf=%llu,aunk=%llu,sub=%llu,del=%llu] "
		"iv[done=%llu,inv=%llu,ca=%llu,csb=%llu,caB=%llu,net=%lld] "
		"tail[ao=%d,so=%d,pd=%d,ca=%llu,cs=%llu,ab=%llu,iv=%d] "
		"err[proto=%llu,unk=%llu,invEv=%llu,abort=%llu] "
		"fl[res=%llu,bar=%llu,end=%llu,fbo=%llu,copy=%llu,clr=%llu,qry=%llu,sub=%llu,del=%llu,a2=%llu,noop=%llu,unk=%llu,split=%llu] "
		"bar[own=%llu] dpth[t=%d,s=%d,lastReuse=%d] setupIgn=%d drawAvail=%d\n",
		tbuf,
		(unsigned long long)bc.actualBegins, (unsigned long long)bc.actualEnds,
		(unsigned long long)bc.shadowBegins, (unsigned long long)bc.shadowOpens, (unsigned long long)bc.shadowCloses,
		(unsigned long long)bc.aBreaks, (unsigned long long)bc.aQueued, (unsigned long long)bc.aIssued,
		(unsigned long long)bc.aFlushed, (unsigned long long)bc.aCancelled, (unsigned long long)bc.aNotDeferredSecondA,
		(unsigned long long)bc.aNoShadow, (unsigned long long)bc.aIssuedWithoutPending, (unsigned long long)bc.aSkippedWithoutPending,
		(unsigned long long)bc.skippedReuseBegins, (unsigned long long)bc.reopenedAfterFlush,
		(unsigned long long)bc.noopCalls, (unsigned long long)bc.noopReuseSkips,
		(unsigned long long)bc.accessSafe, (unsigned long long)bc.accessConflict, (unsigned long long)bc.unknown,
		(unsigned long long)bc.submits, (unsigned long long)bc.destroys,
		(unsigned long long)bc.completeIntervals, (unsigned long long)bc.invalidIntervals,
		(unsigned long long)bc.completeActualBegins, (unsigned long long)bc.completeShadowBegins,
		(unsigned long long)bc.completeABreaks, l_bnet,
		bs.actualOpen ? 1 : 0, bs.shadowOpen ? 1 : 0, bs.pending ? 1 : 0,
		(unsigned long long)bs.cur.actualBegins, (unsigned long long)bs.cur.shadowBegins, (unsigned long long)bs.cur.aBreaks,
		bs.intervalValid ? 1 : 0,
		(unsigned long long)bc.protoError, (unsigned long long)bc.unknown,
		(unsigned long long)bc.invalidEvents, (unsigned long long)bc.actualAbortedAtBoundary,
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Resource],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Barrier],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::NormalEnd],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::FboSwitch],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::CopyOther],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Clear],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Query],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Submit],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Destroy],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::SecondA],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Noop],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::Unknown],
		(unsigned long long)bc.flush[(size_t)WyCopyShadow::Reason::ForcedSplit],
		(unsigned long long)s_wyCbOwnCopyBarriers,
		s_wyCbShadowDepthTouched ? 1 : 0, s_wyCbShadowDepthSampled ? 1 : 0, s_wyCbLastBeginReused ? 1 : 0,
		s_wyCbIgnoreSetupBarriers ? 1 : 0, s_wyCbDrawShadowAvailable ? 1 : 0);
}

bool WyPerf_VtxSnapMirrorSkipEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.vtxsnapmirror", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

bool WyPerf_VtxSnapMirrorUniEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxsnapmirroruni", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

bool WyPerf_CopySampleEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.copysample", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE381n: opt-in skip of depth/stencil attachment dynamic-update marking for read-only draws
bool WyPerf_DepthWrSkipEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.depthwrskip", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE381q: opt-in fast-pass per-command timing (debug.andwellu.fastpassprof=1, default off; drawprof=1 also enables it)
bool WyPerf_FastPassTimerEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.fastpassprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE381r: opt-in draw_execute_first dcSubStage[0..4] timing (debug.andwellu.drawfirstprof=1, default off; drawprof=1 also enables it)
bool WyPerf_DrawFirstTimerEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.drawfirstprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE381z: opt-in unconditional stage timestamp collection (debug.andwellu.stageprof=1, default off)
bool WyPerf_StageTimingEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.stageprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE381s: opt-in WyTryRecordedSnapshot memcmp diagnostics (debug.andwellu.snapcmpdiag=1, default off)
bool WySnapCmpDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.snapcmpdiag", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE381t: opt-in merged contiguous-page exact snapshot compare (debug.andwellu.snaprun=1, default off)
bool WySnapRunCompareEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.snaprun", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE399 C1: opt-in recorded-snapshot replay page-write-watch fast validation (debug.andwellu.vtxlazyrec=1, default off)
bool WyPerf_VtxLazyRecEnabled()
{
#ifdef __ANDROID__
	// C1 safe8: single process-wide cached config value shared with fsc/recv, so two call
	// sites can never observe different values if the property changes during startup.
	return WyLazyWatch_IsProcessEnabled() != 0;
#else
	return false;
#endif
}

// OE389: opt-in read-only WyInvalidateGpuSnapshotWrites scan diagnostics (debug.andwellu.snapscanprof=1, default off)
bool WySnapScanDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.snapscanprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE382: opt-in 1280x720 depth same-FBO split/content-change feasibility counters (debug.andwellu.depth720diag=1)
bool WyPerf_Depth720DiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.depth720diag", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}


// OE382: opt-in narrow 720p depth read-only snapshot prototype (debug.andwellu.depth720copy=1, default off)
// Correctness: per-snapshot clean generations, texture lifecycle/eviction and continued-draw
// rebinding are handled by AndWellUD720::SnapshotBook and wy_resolveDepth720Shadow().
bool WyPerf_Depth720CopyEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.depth720copy", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

bool WyPerf_Depth720TrackEnabled()
{
	return WyPerf_Depth720DiagEnabled() || WyPerf_Depth720CopyEnabled();
}


// OE381v: opt-in per-FBO render-pass break attribution (debug.andwellu.fbobreakprof=1, default off)
bool WyPerf_FboBreakProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.fbobreakprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE383g: opt-in copy-break entry/resource attribution (debug.andwellu.cpyattr=1, default off)
bool WyPerf_CopyAttrEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.cpyattr", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE383i: opt-in A-copy shadow-pass feasibility diagnostic (debug.andwellu.cpyshadow=1, default off)
bool WyPerf_CopyShadowEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.cpyshadow", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE386: opt-in breakdown of 1280x720/f7a7e GPU pass bucket (debug.andwellu.passdetail=1, default off)
bool WyPerf_GpuPassDetailEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.passdetail", p) > 0 && p[0] == '1')
			return true;
		// S1k diagnostic bundle needs per-pass metadata for its Top-10 pass census.
		char s1k[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.s1k", s1k) > 0 && s1k[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// OE394: opt-in joint grouping for f7a7e passes with 8-15 draws (debug.andwellu.pass815prof=1,
// requires gpuprobe=1 and passdetail=1; actual recording is only reachable when timestamp meta exists).
bool WyPerf_Pass815ProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.pass815prof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// ============================================================================
// OE395: S2 B1 read-only shadow statistics (debug.andwellu.b1shadow=1)
// Requires gpuprobe=1 (pass timestamps) and passdetail=1 (pass metadata/meta slots).
// Models potential G1 LOAD/STORE elimination and G2 same-FBO pass merge from the
// actual pass sequence. It never issues or changes GPU commands or state.
// ============================================================================
bool WyPerf_B1ShadowEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		char pd[PROP_VALUE_MAX] = { 0 };
		char gp[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.b1shadow", p) > 0 && p[0] == '1' &&
			__system_property_get("debug.andwellu.passdetail", pd) > 0 && pd[0] == '1' &&
			__system_property_get("debug.andwellu.gpuprobe", gp) > 0 && gp[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

namespace {
struct WyB1GapState
{
	uint8 open{};
	uint8 reason{};
	uint8 clearValid{};
	uint8 clearDirty{};
	uint8 clearMulti{};
	uint8 clearKind{};
	uint8 clearRangeKnown{};
	uint64 clearTex{};
	uint32 clearSlice{};
	uint32 clearMip{};
	uint32 clearRangeLo{};
	uint32 clearRangeHi{};
};
struct WyB1SampleRange
{
	uint64 texId{};
	uint32 lo{};
	uint32 hi{};
	uint8 known{};
	uint8 pad[3]{};
};
WyB1PassRec s_wyB1Recs[kWyB1MaxCmdBuffers * kWyB1MaxPassSlots]{};
uint8 s_wyB1InPassDepthClear[kWyB1MaxCmdBuffers * kWyB1MaxPassSlots]{};
WyB1SampleRange s_wyB1Samples[kWyB1MaxCmdBuffers * kWyB1MaxPassSlots][kWyB1MaxSampleRanges]{};
uint8 s_wyB1SampleN[kWyB1MaxCmdBuffers * kWyB1MaxPassSlots]{};
uint8 s_wyB1SampleOvf[kWyB1MaxCmdBuffers * kWyB1MaxPassSlots]{};
WyB1GapState s_wyB1Gap{};
// V3-P1 directed verification B: a copy/readback/query/snapshot gap observed while between
// recorded passes in a subsequent command buffer (possibly a copy/readback-only buffer) must
// survive ResetCmdBuf and be attached to the next recorded pass, so pending STOREs are never
// kept across cross-submit copy/readback.
uint8 s_wyB1CarryGapReason = 0;
inline bool WyB1GapMayReadReason(uint8 reason)
{
	return reason == WyFboBrkCopy || reason == WyFboBrkReadback || reason == WyFboBrkQuery ||
		reason == WyFboBrkVtxSnapVertex || reason == WyFboBrkVtxSnapUniform || reason == WyFboBrkSelfSnap;
}
uint32 s_wyB1BufCount = 0;
struct WyB1PendingStore
{
	uint64 tex{};
	uint32 physLo{};
	uint32 physHi{};
	uint32 shape{};
	uint64 bytes{};
	uint32 pass{};
	uint32 originBuf{};
	uint32 frameId{};
	uint8 rangeKnown{};
	uint8 valid{};
	uint8 kind{};
};
WyB1PendingStore s_wyB1PendStores[kWyB1MaxPendingStores]{};
uint32 s_wyB1PendCount = 0;

inline bool WyB1RangeOverlap(uint32 aLo, uint32 aHi, uint32 bLo, uint32 bHi)
{
	return aLo < bHi && bLo < aHi;
}

inline uint32 WyB1PackShape(uint32 firstMip, uint32 numMip, uint32 firstSlice, uint32 numSlice)
{
	return (firstMip & 0xFFu) | ((numMip & 0xFFu) << 8) | ((firstSlice & 0xFFu) << 16) | ((numSlice & 0xFFu) << 24);
}

inline bool WyB1ClearCovers(uint32 shape, uint32 clearSlice, uint32 clearMip)
{
	if (shape == 0)
		return false;
	const uint32 firstMip = shape & 0xFFu;
	const uint32 numMip = (shape >> 8) & 0xFFu;
	const uint32 firstSlice = (shape >> 16) & 0xFFu;
	const uint32 numSlice = (shape >> 24) & 0xFFu;
	// A slice/mip clear covers the whole attachment view only for a single-mip, single-slice view.
	return numMip == 1 && numSlice == 1 && firstMip == clearMip && firstSlice == clearSlice;
}

inline uint32 WyB1AttIndex(uint32 buf, uint32 slot)
{
	return buf * kWyB1MaxPassSlots + slot;
}

inline uint32 WyB1DurBin(uint64 ns)
{
	if (ns < 50000ull) return 0;
	if (ns < 100000ull) return 1;
	if (ns < 200000ull) return 2;
	if (ns < 500000ull) return 3;
	if (ns < 1000000ull) return 4;
	if (ns < 2000000ull) return 5;
	if (ns < 4000000ull) return 6;
	if (ns < 8000000ull) return 7;
	if (ns < 16000000ull) return 8;
	if (ns < 32000000ull) return 9;
	if (ns < 64000000ull) return 10;
	return 11;
}

double WyB1BucketP95Ms(const uint32* cnt, uint32 total, uint64 maxNs)
{
	if (total == 0)
		return 0.0;
	static const double kUpperMs[12] = { 0.05, 0.10, 0.20, 0.50, 1.0, 2.0, 4.0, 8.0, 16.0, 32.0, 64.0, 0.0 };
	const uint32 l_target = (uint32)(((uint64)total * 95ull + 99ull) / 100ull);
	uint64 l_acc = 0;
	for (uint32 b = 0; b < 12; ++b)
	{
		l_acc += cnt[b];
		if (l_acc >= l_target)
		{
			const double l_maxMs = (double)maxNs / 1e6;
			if (b == 11)
				return l_maxMs;
			const double l_up = kUpperMs[b];
			return (l_up < l_maxMs) ? l_up : l_maxMs;
		}
	}
	return (double)maxNs / 1e6;
}
}

// V3: compute the physical byte range covered by a texture view's mips/slices.
uint8 WyPerf_B1TextureViewRange(const LatteTextureView* view, uint32& lo, uint32& hi)
{
	lo = 0;
	hi = 0;
	if (!view || !view->baseTexture)
		return 0;
	LatteTexture* l_bt = view->baseTexture;
	if (view->numMip <= 0 || view->numSlice <= 0 || view->firstMip < 0 || view->firstSlice < 0 || !l_bt->sliceMipInfo)
		return 0;
	bool l_any = false;
	uint32 l_min = 0xFFFFFFFFu;
	uint32 l_max = 0;
	for (sint32 m = view->firstMip; m < view->firstMip + view->numMip; ++m)
	{
		if (m < 0 || m >= l_bt->mipLevels)
			return 0;
		const sint32 l_sliceCount = l_bt->Is3DTexture() ? (l_bt->depth >> m) : l_bt->depth;
		if (l_sliceCount < 1)
			return 0;
		for (sint32 s = view->firstSlice; s < view->firstSlice + view->numSlice; ++s)
		{
			if (s < 0 || s >= l_sliceCount)
				return 0;
			LatteTextureSliceMipInfo* l_ai = l_bt->GetSliceMipArrayEntry(s, m);
			if (!l_ai || l_ai->addrEnd <= l_ai->addrStart)
				return 0;
			if (l_ai->addrStart < l_min)
				l_min = l_ai->addrStart;
			if (l_ai->addrEnd > l_max)
				l_max = l_ai->addrEnd;
			l_any = true;
		}
	}
	if (!l_any || l_max <= l_min)
		return 0;
	lo = l_min;
	hi = l_max;
	return 1;
}

void WyPerf_B1ShadowNoteSampleView(uint32 buf, uint32 slot, const LatteTextureView* view)
{
	if (!WyPerf_B1ShadowEnabled() || buf >= kWyB1MaxCmdBuffers || slot >= kWyB1MaxPassSlots || !view || !view->baseTexture)
		return;
	const uint32 idx = buf * kWyB1MaxPassSlots + slot;
	uint32 l_lo = 0, l_hi = 0;
	const uint8 l_known = WyPerf_B1TextureViewRange(view, l_lo, l_hi);
	const uint64 l_texId = (uint64)(uintptr_t)view->baseTexture;
	const uint32 l_n = s_wyB1SampleN[idx];
	for (uint32 i = 0; i < l_n && i < kWyB1MaxSampleRanges; ++i)
	{
		const WyB1SampleRange& e = s_wyB1Samples[idx][i];
		if (e.texId == l_texId && e.lo == l_lo && e.hi == l_hi && e.known == l_known)
			return;
	}
	if (l_n >= kWyB1MaxSampleRanges)
	{
		s_wyB1SampleOvf[idx] = 1;
		return;
	}
	WyB1SampleRange& e = s_wyB1Samples[idx][l_n];
	e.texId = l_texId;
	e.lo = l_lo;
	e.hi = l_hi;
	e.known = l_known;
	e.pad[0] = e.pad[1] = e.pad[2] = 0;
	s_wyB1SampleN[idx] = (uint8)(l_n + 1);
}

void WyPerf_B1ShadowInit(uint32 cmdBufCount)
{
	s_wyB1BufCount = cmdBufCount > kWyB1MaxCmdBuffers ? kWyB1MaxCmdBuffers : cmdBufCount;
	s_wyB1Gap = WyB1GapState{};
	s_wyB1CarryGapReason = 0;
	s_wyB1PendCount = 0;
	for (uint32 i = 0; i < kWyB1MaxPendingStores; ++i)
		s_wyB1PendStores[i].valid = 0;
	for (uint32 i = 0; i < kWyB1MaxCmdBuffers * kWyB1MaxPassSlots; ++i)
	{
		s_wyB1Recs[i].valid = 0;
		s_wyB1InPassDepthClear[i] = 0;
		s_wyB1SampleN[i] = 0;
		s_wyB1SampleOvf[i] = 0;
	}
}

void WyPerf_B1ShadowResetCmdBuf(uint32 buf)
{
	if (buf >= kWyB1MaxCmdBuffers)
		return;
	s_wyB1Gap = WyB1GapState{};
	for (uint32 s = 0; s < kWyB1MaxPassSlots; ++s)
	{
		const uint32 idx = WyB1AttIndex(buf, s);
		s_wyB1Recs[idx].valid = 0;
		s_wyB1InPassDepthClear[idx] = 0;
		s_wyB1SampleN[idx] = 0;
		s_wyB1SampleOvf[idx] = 0;
	}
}

void WyPerf_B1ShadowClearRecord(uint32 buf, uint32 slot)
{
	if (buf >= kWyB1MaxCmdBuffers || slot >= kWyB1MaxPassSlots)
		return;
	const uint32 idx = WyB1AttIndex(buf, slot);
	s_wyB1Recs[idx].valid = 0;
	s_wyB1InPassDepthClear[idx] = 0;
	s_wyB1SampleN[idx] = 0;
	s_wyB1SampleOvf[idx] = 0;
}

void WyPerf_B1ShadowMarkInPassDepthClear(uint32 buf, uint32 slot)
{
	if (buf >= kWyB1MaxCmdBuffers || slot >= kWyB1MaxPassSlots)
		return;
	s_wyB1InPassDepthClear[WyB1AttIndex(buf, slot)] = 1;
}

void WyPerf_B1ShadowNoteClear(uint64 baseTex, uint32 sliceIndex, uint32 mipIndex, uint8 kind, uint8 full)
{
	if (!WyPerf_B1ShadowEnabled())
		return;
	if (!s_wyB1Gap.open)
	{
		s_wyB1Gap.open = 1;
		s_wyB1Gap.reason = WyFboBrkClear;
	}
	if (!full || baseTex == 0)
	{
		s_wyB1Gap.clearDirty = 1;
		s_wyB1Gap.clearValid = 0;
		s_wyB1Gap.clearRangeKnown = 0;
		s_wyB1Gap.clearRangeLo = 0;
		s_wyB1Gap.clearRangeHi = 0;
		return;
	}
	if (s_wyB1Gap.clearValid || s_wyB1Gap.clearMulti)
	{
		// More than one full clear in the same gap cannot be safely folded into one pass LOAD.
		s_wyB1Gap.clearMulti = 1;
		s_wyB1Gap.clearValid = 0;
		s_wyB1Gap.clearRangeKnown = 0;
		s_wyB1Gap.clearRangeLo = 0;
		s_wyB1Gap.clearRangeHi = 0;
		return;
	}
	s_wyB1Gap.clearValid = 1;
	s_wyB1Gap.clearTex = baseTex;
	s_wyB1Gap.clearSlice = sliceIndex;
	s_wyB1Gap.clearMip = mipIndex;
	s_wyB1Gap.clearKind = kind;
	s_wyB1Gap.clearRangeKnown = 0;
	s_wyB1Gap.clearRangeLo = 0;
	s_wyB1Gap.clearRangeHi = 0;
	LatteTexture* l_tex = (LatteTexture*)(uintptr_t)baseTex;
	if (l_tex && sliceIndex < (uint32)l_tex->depth && mipIndex < (uint32)l_tex->mipLevels && l_tex->sliceMipInfo)
	{
		LatteTextureSliceMipInfo* l_ci = l_tex->GetSliceMipArrayEntry((sint32)sliceIndex, (sint32)mipIndex);
		if (l_ci && l_ci->addrEnd > l_ci->addrStart)
		{
			s_wyB1Gap.clearRangeLo = l_ci->addrStart;
			s_wyB1Gap.clearRangeHi = l_ci->addrEnd;
			s_wyB1Gap.clearRangeKnown = 1;
		}
	}
}

void WyPerf_B1ShadowNoteGapDirty(uint8 reason)
{
	if (!WyPerf_B1ShadowEnabled())
		return;
	if (!s_wyB1Gap.open)
	{
		// Copy/readback-only command buffers have no recorded pass until a later buffer.
		// Preserve the real hook's event across ResetCmdBuf; RecordPass consumes it.
		if (WyB1GapMayReadReason(reason))
			s_wyB1CarryGapReason = reason;
		return;
	}
	if (reason == WyFboBrkClear || reason == WyFboBrkSetSame || reason == WyFboBrkSetSwitch)
		return;
	s_wyB1Gap.reason = reason;
	s_wyB1Gap.clearDirty = 1;
	s_wyB1Gap.clearValid = 0;
	s_wyB1Gap.clearRangeKnown = 0;
}

void WyPerf_B1ShadowOnOverflow()
{
	performanceMonitor.wyB1Overflow++;
}

void WyPerf_B1ShadowNoteQueryFail(uint32 n)
{
	performanceMonitor.wyB1QueryFail += n;
}

void WyPerf_B1ShadowNoteFrame()
{
	if (!WyPerf_B1ShadowEnabled())
		return;
	performanceMonitor.wyB1Frames++;
}

void WyPerf_B1ShadowRecordPass(uint32 buf, uint32 slot, const WyB1PassRec& rec)
{
	if (!WyPerf_B1ShadowEnabled())
		return;
	if (buf >= kWyB1MaxCmdBuffers || slot >= kWyB1MaxPassSlots)
	{
		performanceMonitor.wyB1Overflow++;
		return;
	}
	WyB1PassRec r = rec;
	if (!s_wyB1Gap.open && s_wyB1CarryGapReason != 0)
	{
		s_wyB1Gap = WyB1GapState{};
		s_wyB1Gap.open = 1;
		s_wyB1Gap.reason = s_wyB1CarryGapReason;
	}
	s_wyB1CarryGapReason = 0;
	r.gapReason = s_wyB1Gap.open ? s_wyB1Gap.reason : 0;
	const bool l_gapClearOk = s_wyB1Gap.open && s_wyB1Gap.reason == WyFboBrkClear &&
		s_wyB1Gap.clearValid && !s_wyB1Gap.clearDirty && !s_wyB1Gap.clearMulti;
	r.gapClearValid = l_gapClearOk ? 1 : 0;
	r.gapClearTex = l_gapClearOk ? s_wyB1Gap.clearTex : 0;
	r.gapClearSlice = l_gapClearOk ? s_wyB1Gap.clearSlice : 0;
	r.gapClearMip = l_gapClearOk ? s_wyB1Gap.clearMip : 0;
	r.gapClearKind = l_gapClearOk ? s_wyB1Gap.clearKind : 0;
	r.gapClearRangeKnown = (l_gapClearOk && s_wyB1Gap.clearRangeKnown) ? 1 : 0;
	r.gapClearRangeLo = l_gapClearOk ? s_wyB1Gap.clearRangeLo : 0;
	r.gapClearRangeHi = l_gapClearOk ? s_wyB1Gap.clearRangeHi : 0;
	r.valid = 1;
	s_wyB1Recs[WyB1AttIndex(buf, slot)] = r;
	// The next gap starts as this pass's end reason; any clear/external mark between passes updates it.
	s_wyB1Gap = WyB1GapState{};
	s_wyB1Gap.open = 1;
	s_wyB1Gap.reason = r.reason;
}

void WyPerf_B1ShadowAnalyzeCmdBuf(uint32 buf, uint32 n, const uint64* nsArr)
{
	if (!WyPerf_B1ShadowEnabled() || buf >= kWyB1MaxCmdBuffers || n == 0)
		return;
	if (n > kWyB1MaxPassSlots)
		n = kWyB1MaxPassSlots;
	auto& pm = performanceMonitor;
	uint64 loadSave[kWyB1MaxPassSlots]{};
	uint64 storeSave[kWyB1MaxPassSlots]{};
	uint64 loadClearFold[kWyB1MaxPassSlots]{};
	uint64 loadMergeSave[kWyB1MaxPassSlots]{};
	uint64 storeDontCare[kWyB1MaxPassSlots]{};
	uint64 storeMergeSave[kWyB1MaxPassSlots]{};
	uint8 candFlag[kWyB1MaxPassSlots]{};
	uint8 mergeFlag[kWyB1MaxPassSlots]{};
	uint8 mergeSecondFlag[kWyB1MaxPassSlots]{};
	uint8 unkFlag[kWyB1MaxPassSlots]{};
	// V3: pending STORE queue is persistent across command buffers; frameId disambiguates same-frame submit boundaries.
	WyB1PendingStore* pend = s_wyB1PendStores;
	uint32 pendN = s_wyB1PendCount;
	if (pendN > kWyB1MaxPendingStores)
		pendN = kWyB1MaxPendingStores;
	sint32 prevIdx = -1;

	for (uint32 i = 0; i < n; ++i)
	{
		const uint32 idx = WyB1AttIndex(buf, i);
		const WyB1PassRec& r = s_wyB1Recs[idx];
		if (!r.valid)
			continue;
		pm.wyB1Passes++;
		const bool l_f7 = WyPassDetailIsTarget(r.ext, r.cf, r.df);
		const bool l_attKnown = r.attKnown != 0;
		const bool l_alias = r.aliasRisk != 0;
		bool l_passUnk = false;
		// V3-P1 fix (four-party agreed): stage this pass's new pending STOREs and commit only if the
		// entire pass is proven known; never leave an earlier attachment's pending behind when a later
		// attachment turns the pass unknown.
		WyB1PendingStore l_stage[9]{};
		uint32 l_stageN = 0;
		if (!l_attKnown)
		{
			pm.wyB1AttUnknown++;
			l_passUnk = true;
		}
		else
			pm.wyB1MetaOk++;
		if (l_alias)
		{
			pm.wyB1UnkAlias++;
			l_passUnk = true;
		}
		if (r.draws == 0)
		{
			pm.wyB1UnkNoDraws++;
			l_passUnk = true;
		}
		if (r.stencilPresent)
			pm.wyB1UnkStencil++; // conservative deduction: depth excluded when stencil is attached; stencil bytes never counted
		const bool l_gapFullClear = r.gapReason == WyFboBrkClear && r.gapClearValid != 0;
		const uint32 l_sampIdx = idx;
		const uint32 l_sampN = s_wyB1SampleN[l_sampIdx];
		const bool l_sampOvf = s_wyB1SampleOvf[l_sampIdx] != 0;
		bool l_sampleRangeUnk = false;
		for (uint32 s = 0; s < l_sampN && s < kWyB1MaxSampleRanges; ++s)
			if (!s_wyB1Samples[l_sampIdx][s].known)
				l_sampleRangeUnk = true;
		if (r.texRangeUnknownMask != 0)
		{
			pm.wyB1UnkRangeUnknown++;
			l_passUnk = true;
		}
		// V3: pending STORE from an older frame is true cross-frame unknown, not a same-frame submit boundary.
		for (uint32 p = 0; p < pendN; ++p)
		{
			if (pend[p].valid && pend[p].frameId != r.frameId)
			{
				pm.wyB1UnkCrossFrame++;
				pend[p].valid = 0;
			}
		}
		// V3: any shader sampling (all VS/GS/PS bindings) touching a pending STORE physical range consumes it.
		if (l_sampOvf || l_sampleRangeUnk)
		{
			if (l_sampOvf)
				pm.wyB1UnkSampleOvf++;
			if (l_sampleRangeUnk)
				pm.wyB1UnkRangeUnknown++;
			l_passUnk = true;
			for (uint32 p = 0; p < pendN; ++p)
			{
				if (!pend[p].valid)
					continue;
				if (pend[p].originBuf != buf)
					pm.wyB1CrossUnknownCleared++; // not confirmed consumed: conservative clear due to unknown sampling
				pend[p].valid = 0;
			}
		}
		else
		{
			for (uint32 s = 0; s < l_sampN && s < kWyB1MaxSampleRanges; ++s)
			{
				const WyB1SampleRange& l_s = s_wyB1Samples[l_sampIdx][s];
				if (!l_s.known)
					continue;
				for (uint32 p = 0; p < pendN; ++p)
				{
					if (!pend[p].valid)
						continue;
					bool l_hit = (pend[p].tex != 0 && pend[p].tex == l_s.texId);
					if (!l_hit && pend[p].rangeKnown && l_s.hi > l_s.lo &&
						WyB1RangeOverlap(pend[p].physLo, pend[p].physHi, l_s.lo, l_s.hi))
						l_hit = true;
					if (!l_hit)
						continue;
					if (pend[p].originBuf != buf)
						pm.wyB1CrossSubmitConsumed++;
					pend[p].valid = 0;
				}
			}
		}
		// V3: copy/blit/readback/query or snapshot gaps may touch pending STOREs; conservatively consume them.
		const bool l_gapMayRead = WyB1GapMayReadReason(r.gapReason);
		if (l_gapMayRead)
		{
			for (uint32 p = 0; p < pendN; ++p)
			{
				if (!pend[p].valid)
					continue;
				if (pend[p].originBuf != buf)
					pm.wyB1CrossCopyConsumed++;
				pend[p].valid = 0;
			}
		}

		// A full clear in the gap kills any pending STORE of exactly that attachment (store -> DONT_CARE).
		if (l_gapFullClear && r.gapClearTex != 0)
		{
			if (!r.gapClearRangeKnown)
			{
				pm.wyB1UnkRangeUnknown++;
				l_passUnk = true;
			}
			else
			{
				for (uint32 p = 0; p < pendN; ++p)
				{
					if (!pend[p].valid)
						continue;
					if (pend[p].tex != r.gapClearTex || pend[p].kind != r.gapClearKind ||
						!WyB1ClearCovers(pend[p].shape, r.gapClearSlice, r.gapClearMip))
						continue;
					if (!pend[p].rangeKnown ||
						!WyB1RangeOverlap(pend[p].physLo, pend[p].physHi, r.gapClearRangeLo, r.gapClearRangeHi))
					{
						pm.wyB1UnkRangeUnknown++;
						l_passUnk = true;
						if (pend[p].originBuf != buf)
							pm.wyB1CrossUnknownCleared++;
						pend[p].valid = 0;
						continue;
					}
					if (pend[p].originBuf == buf)
					{
						storeSave[pend[p].pass] += pend[p].bytes;
						storeDontCare[pend[p].pass] += pend[p].bytes;
						candFlag[pend[p].pass] = 1;
					}
					else
					{
						pm.wyB1CrossSubmitStoreResolved++;
					}
					pend[p].valid = 0;
				}
			}
		}

		bool l_mergedWithPrev = false;
		if (prevIdx >= 0)
		{
			const WyB1PassRec& pr = s_wyB1Recs[WyB1AttIndex(buf, (uint32)prevIdx)];
			const bool l_sameFbo = pr.fboFull != 0 && pr.fboFull == r.fboFull;
			bool l_sameAtt = pr.attKnown && r.attKnown && pr.colorCount == r.colorCount &&
				pr.depthPresent == r.depthPresent && pr.stencilPresent == r.stencilPresent;
			if (l_sameAtt)
			{
				for (uint32 a = 0; a < 9; ++a)
				{
					if (pr.texId[a] != r.texId[a] || (pr.texId[a] != 0 && pr.texShape[a] != r.texShape[a]))
					{
						l_sameAtt = false;
						break;
					}
				}
			}
			if (l_sameFbo && l_sameAtt && r.gapReason == WyFboBrkClear)
			{
				bool l_clearIsAttachment = false;
				bool l_clearRangeUnk = false;
				if (l_gapFullClear)
				{
					if (!r.gapClearRangeKnown)
						l_clearRangeUnk = true;
					for (uint32 a = 0; a < 9; ++a)
					{
						if (r.texId[a] != 0 && r.texId[a] == r.gapClearTex)
						{
							l_clearIsAttachment = true;
							break;
						}
						if (pr.texId[a] != 0 && pr.texId[a] == r.gapClearTex)
						{
							l_clearIsAttachment = true;
							break;
						}
						if (r.texId[a] != 0)
						{
							if (!((r.texRangeKnownMask >> a) & 1u))
							{
								l_clearRangeUnk = true;
								l_clearIsAttachment = true;
							}
							else if (r.gapClearRangeKnown && WyB1RangeOverlap(r.gapClearRangeLo, r.gapClearRangeHi, r.texRangeLo[a], r.texRangeHi[a]))
								l_clearIsAttachment = true;
						}
						if (pr.texId[a] != 0)
						{
							if (!((pr.texRangeKnownMask >> a) & 1u))
							{
								l_clearRangeUnk = true;
								l_clearIsAttachment = true;
							}
							else if (r.gapClearRangeKnown && WyB1RangeOverlap(r.gapClearRangeLo, r.gapClearRangeHi, pr.texRangeLo[a], pr.texRangeHi[a]))
								l_clearIsAttachment = true;
						}
					}
					if (l_clearRangeUnk)
					{
						pm.wyB1UnkRangeUnknown++;
						l_passUnk = true;
					}
				}
				if (!l_gapFullClear)
				{
					pm.wyB1UnkSubregion++; // clear gap with subregion/multi/unknown target; not counted
					l_passUnk = true;
				}
				else if (l_clearRangeUnk)
				{
					// V3: unproven clear/attachment range is unknown, never a merge candidate.
				}
				else
				{
					bool l_curSamplesClear = false;
					for (uint32 s = 0; s < l_sampN && s < kWyB1MaxSampleRanges; ++s)
					{
						const WyB1SampleRange& l_s = s_wyB1Samples[idx][s];
						if (!l_s.known)
						{
							l_curSamplesClear = true;
							break;
						}
						if (l_s.texId == r.gapClearTex ||
							(l_s.hi > l_s.lo && WyB1RangeOverlap(l_s.lo, l_s.hi, r.gapClearRangeLo, r.gapClearRangeHi)))
						{
							l_curSamplesClear = true;
							break;
						}
					}
					if (l_curSamplesClear)
					{
						pm.wyB1UnkClearSample++;
						l_passUnk = true;
					}
					else if (!l_clearIsAttachment && !l_alias && pr.aliasRisk == 0 &&
						r.texRangeUnknownMask == 0 && pr.texRangeUnknownMask == 0 &&
						!l_sampOvf && !l_sampleRangeUnk)
					{
						// G2: clear of an unrelated texture broke an otherwise contiguous same-FBO pass pair.
						// Folding/deferring that clear would allow both passes to merge.
						pm.wyB1MergePairs++;
						pm.wyB1MergeElimPasses++;
						if (l_f7 || WyPassDetailIsTarget(pr.ext, pr.cf, pr.df))
							pm.wyB1F7MergePairs++;
						mergeFlag[prevIdx] = 1;
						mergeFlag[i] = 1;
						mergeSecondFlag[i] = 1;
						candFlag[prevIdx] = 1;
						candFlag[i] = 1;
						l_mergedWithPrev = true;
						for (uint32 a = 0; a < 9; ++a)
						{
							if (r.texId[a] == 0 || pr.texId[a] != r.texId[a])
								continue;
							if (a == 8 && r.stencilPresent)
								continue;
							const bool l_prevStore = (a < 8) ? ((pr.storeMask >> a) & 1u) != 0 : ((pr.storeMask >> 8) & 1u) != 0;
							const bool l_curLoad = (a < 8) ? ((r.loadMask >> a) & 1u) != 0 : ((r.loadMask >> 8) & 1u) != 0;
							if (l_prevStore && l_curLoad)
							{
								storeSave[prevIdx] += pr.attBytes[a];
								storeMergeSave[prevIdx] += pr.attBytes[a];
								loadSave[i] += r.attBytes[a];
								loadMergeSave[i] += r.attBytes[a];
							}
						}
					}
				}
			}
			else if (l_sameFbo && r.gapReason == WyFboBrkSetSame)
			{
				pm.wyB1UnkSelfDep++; // same-FBO dependency split is not a merge candidate
				l_passUnk = true;
			}
			else if (l_sameFbo && r.gapReason != WyFboBrkSetSwitch && r.gapReason != WyFboBrkClear)
			{
				pm.wyB1UnkNonClearGap++;
				if (r.gapReason == WyFboBrkCopy || r.gapReason == WyFboBrkReadback || r.gapReason == WyFboBrkQuery)
					pm.wyB1UnkReadbackCopy++;
				l_passUnk = true;
			}
		}

		// Per-attachment G1 candidates and next-use tracking.
		for (uint32 a = 0; a < 9; ++a)
		{
			const uint64 l_tex = r.texId[a];
			if (l_tex == 0)
				continue;
			bool l_lp = false, l_sp = false;
			if (a < 8)
			{
				l_lp = ((r.loadMask >> a) & 1u) != 0;
				l_sp = ((r.storeMask >> a) & 1u) != 0;
			}
			else
			{
				l_lp = ((r.loadMask >> 8) & 1u) != 0;
				l_sp = ((r.storeMask >> 8) & 1u) != 0;
			}
			const bool l_texRangeKnown = ((r.texRangeKnownMask >> a) & 1u) != 0;
			// Cross-resource physical alias check against pending stores (V3: physical range overlap, unknown => unknown).
			for (uint32 p = 0; p < pendN; ++p)
			{
				if (!pend[p].valid || pend[p].tex == l_tex)
					continue;
				if (!l_texRangeKnown || !pend[p].rangeKnown)
				{
					pm.wyB1UnkAlias++;
					l_passUnk = true;
					pend[p].valid = 0;
				}
				else if (WyB1RangeOverlap(pend[p].physLo, pend[p].physHi, r.texRangeLo[a], r.texRangeHi[a]))
				{
					pm.wyB1UnkAlias++;
					l_passUnk = true;
					pend[p].valid = 0;
				}
			}
			// Earlier attachments of this same pass are staged, not yet in pend: apply the same alias check
			// so the pass is conservatively marked unknown; all staged entries are dropped at pass end.
			for (uint32 p = 0; p < l_stageN; ++p)
			{
				if (!l_stage[p].valid || l_stage[p].tex == l_tex)
					continue;
				if (!l_texRangeKnown || !l_stage[p].rangeKnown)
				{
					pm.wyB1UnkAlias++;
					l_passUnk = true;
				}
				else if (WyB1RangeOverlap(l_stage[p].physLo, l_stage[p].physHi, r.texRangeLo[a], r.texRangeHi[a]))
				{
					pm.wyB1UnkAlias++;
					l_passUnk = true;
				}
			}
			if (!l_attKnown || l_alias || r.texRangeUnknownMask != 0 || !l_texRangeKnown)
				continue;
			if (a == 8 && r.stencilPresent)
				continue; // stencil independent channel conservatively excluded
			const uint64 l_bytes = r.attBytes[a];
			if (!l_lp && !l_sp)
				continue;
			if (l_bytes == 0)
			{
				l_passUnk = true;
				continue;
			}
			// LOAD can fold a single full clear in the immediately preceding gap into LOAD_OP_CLEAR.
			if (l_lp && l_gapFullClear && r.gapClearTex == l_tex &&
				r.gapClearKind == (a == 8 ? 2u : 1u) &&
				r.gapClearRangeKnown && l_texRangeKnown &&
				WyB1RangeOverlap(r.gapClearRangeLo, r.gapClearRangeHi, r.texRangeLo[a], r.texRangeHi[a]) &&
				WyB1ClearCovers(r.texShape[a], r.gapClearSlice, r.gapClearMip))
			{
				loadSave[i] += l_bytes;
				loadClearFold[i] += l_bytes;
				candFlag[i] = 1;
			}
			// In-pass full-depth clear consumes the pending clear; depth LOAD could become LOAD_OP_CLEAR.
			if (l_lp && a == 8 && s_wyB1InPassDepthClear[idx] && r.depthPresent && !r.stencilPresent)
			{
				loadSave[i] += l_bytes;
				loadClearFold[i] += l_bytes;
				candFlag[i] = 1;
			}
			// Current attachment use resolves prior pending STORE.
			for (uint32 p = 0; p < pendN; ++p)
			{
				if (!pend[p].valid || pend[p].tex != l_tex)
					continue;
				if (l_lp)
				{
					if (pend[p].originBuf != buf)
						pm.wyB1CrossSubmitConsumed++;
					pend[p].valid = 0; // previous STORE is actually consumed (read/modify-write); not dead
				}
				else if (l_sp)
				{
					// Full overwrite is not proven from metadata; do not count as DONT_CARE.
					pm.wyB1UnkOverwrite++;
					l_passUnk = true;
					pend[p].valid = 0;
				}
				break;
			}
			for (uint32 p = 0; p < l_stageN; ++p)
			{
				if (!l_stage[p].valid || l_stage[p].tex != l_tex)
					continue;
				if (l_lp)
					l_stage[p].valid = 0; // same-pass store then load/RMW: not an outstanding dead store
				else if (l_sp)
				{
					pm.wyB1UnkOverwrite++;
					l_passUnk = true;
					l_stage[p].valid = 0;
				}
				break;
			}
			if (l_sp && l_passUnk)
			{
				// Copilot V3-P1: an already-unknown pass (sample overflow / range unknown / alias / etc.)
				// must never seed a new pending STORE. Otherwise later clear could credit a DONT_CARE
				// candidate for a pass whose sampling set is not fully known.
				pm.wyB1UnkPassStoreSkipped++;
			}
			else if (l_sp)
			{
				bool l_selfSampled = false;
				for (uint32 s = 0; s < l_sampN && s < kWyB1MaxSampleRanges; ++s)
				{
					const WyB1SampleRange& l_s = s_wyB1Samples[idx][s];
					if (!l_s.known)
					{
						l_selfSampled = true;
						break;
					}
					if (l_s.texId == l_tex ||
						(l_s.hi > l_s.lo && WyB1RangeOverlap(l_s.lo, l_s.hi, r.texRangeLo[a], r.texRangeHi[a])))
					{
						l_selfSampled = true;
						break;
					}
				}
				if (l_selfSampled)
				{
					pm.wyB1UnkSampleStore++;
					l_passUnk = true;
				}
				else
				{
					WyB1PendingStore& l_ps = l_stage[l_stageN];
					l_ps = WyB1PendingStore{};
					l_ps.tex = l_tex;
					l_ps.physLo = r.texRangeLo[a];
					l_ps.physHi = r.texRangeHi[a];
					l_ps.shape = r.texShape[a];
					l_ps.bytes = l_bytes;
					l_ps.pass = i;
					l_ps.originBuf = buf;
					l_ps.frameId = r.frameId;
					l_ps.rangeKnown = l_texRangeKnown ? 1 : 0;
					l_ps.valid = 1;
					l_ps.kind = (a == 8 ? 2 : 1);
					l_stageN++;
				}
			}
		}
		uint32 l_stageValidN = 0;
		for (uint32 p = 0; p < l_stageN; ++p)
			if (l_stage[p].valid)
				l_stageValidN++;
		if (!l_passUnk && l_stageValidN > 0)
		{
			uint32 l_freeSlots = (pendN < kWyB1MaxPendingStores) ? (kWyB1MaxPendingStores - pendN) : 0;
			for (uint32 p = 0; p < pendN; ++p)
				if (!pend[p].valid)
					l_freeSlots++;
			if (l_freeSlots < l_stageValidN)
			{
				// Four-party V3-P1 fix condition: insufficient capacity makes the WHOLE pass unknown;
				// no partial commit of staged pending STOREs.
				pm.wyB1PendOvf++;
				l_passUnk = true;
				pm.wyB1UnkPassStoreSkipped += l_stageValidN;
			}
			else
			{
				for (uint32 p = 0; p < l_stageN; ++p)
				{
					if (!l_stage[p].valid)
						continue;
					sint32 l_free = -1;
					for (uint32 q = 0; q < pendN; ++q)
						if (!pend[q].valid)
						{
							l_free = (sint32)q;
							break;
						}
					if (l_free < 0 && pendN < kWyB1MaxPendingStores)
					{
						l_free = (sint32)pendN;
						pendN++;
					}
					if (l_free >= 0)
						pend[l_free] = l_stage[p];
				}
			}
		}
		else if (l_passUnk && l_stageValidN > 0)
		{
			// Later attachment(s) made this pass unknown after earlier STORE attachments were staged:
			// drop all of them and count skipped per affected STORE attachment.
			pm.wyB1UnkPassStoreSkipped += l_stageValidN;
		}
		if (l_passUnk)
			unkFlag[i] = 1;
		prevIdx = (sint32)i;
		(void)l_mergedWithPrev;
	}

	// V3: pending STOREs are carried across command buffers; they become true cross-frame unknown only when
	// a pass with a different frameId is observed (or remain visible as pendingBacklog in [B1K]).
	s_wyB1PendCount = pendN;

	for (uint32 i = 0; i < n; ++i)
	{
		const WyB1PassRec& r = s_wyB1Recs[WyB1AttIndex(buf, i)];
		if (!r.valid)
			continue;
		const uint64 l_ns = nsArr ? nsArr[i] : 0;
		const bool l_f7 = WyPassDetailIsTarget(r.ext, r.cf, r.df);
		pm.wyB1TotalLoadBytes += r.loadBytes;
		pm.wyB1TotalStoreBytes += r.storeBytes;
		pm.wyB1TotalNs += l_ns;
		const bool l_cand = candFlag[i] != 0 || mergeFlag[i] != 0;
		if (candFlag[i])
		{
			pm.wyB1LoadSaveBytes += loadSave[i];
			pm.wyB1StoreSaveBytes += storeSave[i];
			pm.wyB1LoadClearFoldBytes += loadClearFold[i];
			pm.wyB1LoadMergeBytes += loadMergeSave[i];
			pm.wyB1StoreDontCareBytes += storeDontCare[i];
			pm.wyB1StoreMergeBytes += storeMergeSave[i];
		}
		if (l_cand)
		{
			pm.wyB1CandPasses++;
			if (l_ns != 0)
			{
				pm.wyB1CandNs += l_ns;
				if (l_f7)
					pm.wyB1F7CandNs += l_ns;
			}
			else
			{
				pm.wyB1CandNoNs++;
				if (l_f7)
					pm.wyB1F7NoNs++;
			}
			if (l_f7)
				pm.wyB1F7CandPasses++;
		}
		if (l_f7)
		{
			pm.wyB1F7Passes++;
			pm.wyB1F7Ns += l_ns;
			pm.wyB1F7LoadSaveBytes += loadSave[i];
			pm.wyB1F7StoreSaveBytes += storeSave[i];
			pm.wyB1F7LoadClearFoldBytes += loadClearFold[i];
			pm.wyB1F7LoadMergeBytes += loadMergeSave[i];
			pm.wyB1F7StoreDontCareBytes += storeDontCare[i];
			pm.wyB1F7StoreMergeBytes += storeMergeSave[i];
		}
		WyB1Bucket* l_b = nullptr;
		for (uint32 k = 0; k < pm.wyB1BucketN; ++k)
			if (pm.wyB1Buckets[k].fboFull == r.fboFull)
			{
				l_b = &pm.wyB1Buckets[k];
				break;
			}
		if (!l_b && r.fboFull != 0)
		{
			if (pm.wyB1BucketN < kWyB1MaxBuckets)
			{
				l_b = &pm.wyB1Buckets[pm.wyB1BucketN++];
				*l_b = WyB1Bucket{};
				l_b->fboFull = r.fboFull;
				l_b->ext = r.ext;
				l_b->cf = r.cf;
				l_b->df = r.df;
			}
			else
				pm.wyB1BucketOvf++;
		}
		if (l_b)
		{
			l_b->passes++;
			l_b->totalNs += l_ns;
			l_b->loadBytes += r.loadBytes;
			l_b->storeBytes += r.storeBytes;
			if (unkFlag[i])
		{
			l_b->unk++;
			pm.wyB1UnkPasses++;
		}
		if (l_cand)
		{
			l_b->candPasses++;
			l_b->candNs += l_ns;
			l_b->loadSaveBytes += loadSave[i];
			l_b->storeSaveBytes += storeSave[i];
			l_b->loadClearFoldBytes += loadClearFold[i];
			l_b->loadMergeBytes += loadMergeSave[i];
			l_b->storeDontCareBytes += storeDontCare[i];
			l_b->storeMergeBytes += storeMergeSave[i];
		}
		l_b->durCnt[WyB1DurBin(l_ns)]++;
		if (l_ns > l_b->maxNs)
			l_b->maxNs = l_ns;
		if (l_cand)
		{
			l_b->candDurCnt[WyB1DurBin(l_ns)]++;
			if (l_ns > l_b->maxCandNs)
				l_b->maxCandNs = l_ns;
		}
			if (mergeSecondFlag[i])
				l_b->mergePairs++;
		}
	}
	pm.wyB1Unknown = pm.wyB1AttUnknown + pm.wyB1UnkAlias + pm.wyB1UnkSubregion + pm.wyB1UnkSelfDep +
		pm.wyB1UnkNonClearGap + pm.wyB1UnkCrossFrame + pm.wyB1UnkOverwrite + pm.wyB1UnkNoDraws +
		pm.wyB1UnkRangeUnknown + pm.wyB1UnkSampleOvf + pm.wyB1UnkSampleStore + pm.wyB1UnkClearSample +
		pm.wyB1PendOvf;
}

void WyPerf_B1ShadowPrintSecond(FILE* f, const char* tbuf)
{
	if (!WyPerf_B1ShadowEnabled())
		return;
	auto& pm = performanceMonitor;
	const uint32 l_frames = pm.wyB1Frames > 0 ? pm.wyB1Frames : 1;
	const double l_invFrames = 1.0 / (double)l_frames;
	const double l_mb = 1.0 / (1024.0 * 1024.0);
	uint32 l_pendBacklog = 0;
	for (uint32 i = 0; i < s_wyB1PendCount && i < kWyB1MaxPendingStores; ++i)
		if (s_wyB1PendStores[i].valid)
			l_pendBacklog++;
	const double l_candMs = (double)(pm.wyB1CandNs / 1e6);
	const double l_candMsF = l_candMs * l_invFrames;
	const double l_loadSaveMB = (double)(pm.wyB1LoadSaveBytes * l_mb);
	const double l_storeSaveMB = (double)(pm.wyB1StoreSaveBytes * l_mb);
	const double l_loadClearFoldMB = (double)(pm.wyB1LoadClearFoldBytes * l_mb);
	const double l_loadMergeMB = (double)(pm.wyB1LoadMergeBytes * l_mb);
	const double l_storeDontCareMB = (double)(pm.wyB1StoreDontCareBytes * l_mb);
	const double l_storeMergeMB = (double)(pm.wyB1StoreMergeBytes * l_mb);
	const double l_saveMB = l_loadSaveMB + l_storeSaveMB;
	WyTracePrintf(f, "[B1] %s note=uncal_pass_ts frames=%u passes=%u metaOk=%u attUnk=%u ovf=%u qfail=%u candPass=%u candPassTotalMs=%.3f candPassTotalMsF=%.3f mergePairsCand=%u mergePairsRem=%u mergeElimEst=%u mergeablePasses=%u loadSaveMB=%.3f storeSaveMB=%.3f dontCareMB=%.3f g1LoadFoldMB=%.3f g2LoadMergeMB=%.3f g2StoreMergeMB=%.3f saveMB=%.3f saveMBF=%.3f estSaveMsF=uncal loadMB=%.3f storeMB=%.3f totalMs=%.3f\n",
		tbuf, l_frames, pm.wyB1Passes, pm.wyB1MetaOk, pm.wyB1AttUnknown, pm.wyB1Overflow, pm.wyB1QueryFail,
		pm.wyB1CandPasses, l_candMs, l_candMsF,
		pm.wyB1MergePairs, pm.wyB1MergePairs, pm.wyB1MergeElimPasses, pm.wyB1MergeElimPasses,
		l_loadSaveMB, l_storeSaveMB, l_storeDontCareMB, l_loadClearFoldMB, l_loadMergeMB, l_storeMergeMB,
		l_saveMB, l_saveMB * l_invFrames,
		(double)(pm.wyB1TotalLoadBytes * l_mb), (double)(pm.wyB1TotalStoreBytes * l_mb),
		(double)(pm.wyB1TotalNs / 1e6));
	WyTracePrintf(f, "[B1F7] %s passes=%llu totalMs=%.3f candPass=%llu candPassTotalMs=%.3f candPassTotalMsF=%.3f candNoNs=%llu mergePairsCand=%llu mergePairsRem=%llu mergeElimEst=%llu loadSaveMB=%.3f storeSaveMB=%.3f dontCareMB=%.3f g1LoadFoldMB=%.3f g2LoadMergeMB=%.3f g2StoreMergeMB=%.3f estSaveMsF=uncal\n",
		tbuf, (unsigned long long)pm.wyB1F7Passes, (double)(pm.wyB1F7Ns / 1e6),
		(unsigned long long)pm.wyB1F7CandPasses, (double)(pm.wyB1F7CandNs / 1e6),
		(double)(pm.wyB1F7CandNs / 1e6 * l_invFrames), (unsigned long long)pm.wyB1F7NoNs,
		(unsigned long long)pm.wyB1F7MergePairs, (unsigned long long)pm.wyB1F7MergePairs,
		(unsigned long long)pm.wyB1F7MergePairs,
		(double)(pm.wyB1F7LoadSaveBytes * l_mb), (double)(pm.wyB1F7StoreSaveBytes * l_mb),
		(double)(pm.wyB1F7StoreDontCareBytes * l_mb), (double)(pm.wyB1F7LoadClearFoldBytes * l_mb),
		(double)(pm.wyB1F7LoadMergeBytes * l_mb), (double)(pm.wyB1F7StoreMergeBytes * l_mb));
	const uint32 l_unkSum = pm.wyB1AttUnknown + pm.wyB1UnkAlias + pm.wyB1UnkSubregion + pm.wyB1UnkSelfDep +
		pm.wyB1UnkNonClearGap + pm.wyB1UnkCrossFrame + pm.wyB1UnkOverwrite + pm.wyB1UnkNoDraws +
		pm.wyB1UnkRangeUnknown + pm.wyB1UnkSampleOvf + pm.wyB1UnkSampleStore + pm.wyB1UnkClearSample +
		pm.wyB1PendOvf;
	WyTracePrintf(f, "[B1K] %s unk=%u unkPasses=%u alias=%u stencilExcluded=%u selfDep=%u nonClearGap=%u rbCopy=%u subregion=%u crossFrame=%u overwrite=%u noDraws=%u candNoNs=%u rangeUnk=%u sampleOvf=%u sampleStore=%u clearSample=%u crossSubmitConsumed=%u crossCopy=%u crossStoreResolved=%u crossUnknownCleared=%u unkPassStoreSkipped=%u pendOvf=%u pendingBacklog=%u bucketOvf=%u\n",
		tbuf, l_unkSum, pm.wyB1UnkPasses, pm.wyB1UnkAlias, pm.wyB1UnkStencil, pm.wyB1UnkSelfDep,
		pm.wyB1UnkNonClearGap, pm.wyB1UnkReadbackCopy, pm.wyB1UnkSubregion, pm.wyB1UnkCrossFrame,
		pm.wyB1UnkOverwrite, pm.wyB1UnkNoDraws, pm.wyB1CandNoNs, pm.wyB1UnkRangeUnknown,
		pm.wyB1UnkSampleOvf, pm.wyB1UnkSampleStore, pm.wyB1UnkClearSample,
		pm.wyB1CrossSubmitConsumed, pm.wyB1CrossCopyConsumed, pm.wyB1CrossSubmitStoreResolved,
		pm.wyB1CrossUnknownCleared, pm.wyB1UnkPassStoreSkipped,
		pm.wyB1PendOvf, l_pendBacklog, pm.wyB1BucketOvf);
	WyTracePrintf(f, "[B1S] %s mergeablePasses=%u dontCareMB=%.3f g1LoadFoldMB=%.3f g2LoadMergeMB=%.3f g2StoreMergeMB=%.3f unknown=%u mergePairsCand=%u mergePairsRem=%u estSaveMsF=uncal\n",
		tbuf, pm.wyB1MergeElimPasses, l_storeDontCareMB, l_loadClearFoldMB, l_loadMergeMB, l_storeMergeMB,
		l_unkSum, pm.wyB1MergePairs, pm.wyB1MergePairs);
	// Top buckets by candidate pass GPU time upper bound (then total GPU time).
	{
		bool used[kWyB1MaxBuckets]{};
		char bBuf[4096]; bBuf[0] = 0; int bPos = 0;
		for (uint32 j = 0; j < 8 && j < pm.wyB1BucketN; ++j)
		{
			sint32 best = -1;
			uint64 bestKey = 0, bestTot = 0;
			for (uint32 k = 0; k < pm.wyB1BucketN; ++k)
			{
				if (used[k])
					continue;
				const auto& b = pm.wyB1Buckets[k];
				if (best < 0 || b.candNs > bestKey || (b.candNs == bestKey && b.totalNs > bestTot))
				{
					best = (sint32)k;
					bestKey = b.candNs;
					bestTot = b.totalNs;
				}
			}
			if (best < 0)
				break;
			used[best] = true;
			const auto& b = pm.wyB1Buckets[best];
			if (b.passes == 0)
				continue;
			bPos += snprintf(bBuf + bPos, sizeof(bBuf) - bPos,
				"%s%08x/%ux%u/f%02x%02x:p%u,ms%.2f,candP%u,candTotalMs%.2f,candTotalMsF%.2f,mp%u,lsMB%.2f,ssMB%.2f,dcMB%.2f,g1LMB%.2f,g2LMB%.2f,g2SMB%.2f,pLoadMB%.2f,pStoreMB%.2f,unk%u,p95Ms%.2f,maxMs%.2f,candP95Ms%.2f,candMaxMs%.2f",
				(j ? ";" : ""), (uint32)(b.fboFull & 0xFFFFFFFFu), b.ext >> 16, b.ext & 0xFFFF,
				b.cf & 0xFF, b.df & 0xFF, b.passes, (double)(b.totalNs / 1e6),
				b.candPasses, (double)(b.candNs / 1e6), (double)(b.candNs / 1e6 * l_invFrames),
				b.mergePairs, (double)(b.loadSaveBytes * l_mb), (double)(b.storeSaveBytes * l_mb),
				(double)(b.storeDontCareBytes * l_mb), (double)(b.loadClearFoldBytes * l_mb),
				(double)(b.loadMergeBytes * l_mb), (double)(b.storeMergeBytes * l_mb),
				(double)(b.loadBytes * l_mb), (double)(b.storeBytes * l_mb), b.unk,
				WyB1BucketP95Ms(b.durCnt, b.passes, b.maxNs), (double)b.maxNs / 1e6,
				WyB1BucketP95Ms(b.candDurCnt, b.candPasses, b.maxCandNs), (double)b.maxCandNs / 1e6);
			if (bPos >= (int)sizeof(bBuf) - 1)
				break;
		}
		WyTracePrintf(f, "[B1B] %s top=%s\n", tbuf, bBuf[0] ? bBuf : "none");
	}
	// reset
	pm.wyB1Frames = 0; pm.wyB1Passes = 0; pm.wyB1MetaOk = 0; pm.wyB1NoMeta = 0;
	pm.wyB1AttUnknown = 0; pm.wyB1Overflow = 0; pm.wyB1QueryFail = 0;
	pm.wyB1CandPasses = 0; pm.wyB1CandNs = 0; pm.wyB1CandNoNs = 0;
	pm.wyB1MergePairs = 0; pm.wyB1MergeElimPasses = 0;
	pm.wyB1LoadSaveBytes = 0; pm.wyB1StoreSaveBytes = 0;
	pm.wyB1LoadClearFoldBytes = 0; pm.wyB1LoadMergeBytes = 0;
	pm.wyB1StoreDontCareBytes = 0; pm.wyB1StoreMergeBytes = 0;
	pm.wyB1TotalLoadBytes = 0; pm.wyB1TotalStoreBytes = 0; pm.wyB1TotalNs = 0;
	pm.wyB1Unknown = 0; pm.wyB1UnkPasses = 0; pm.wyB1UnkAlias = 0; pm.wyB1UnkStencil = 0; pm.wyB1UnkSelfDep = 0;
	pm.wyB1UnkNonClearGap = 0; pm.wyB1UnkSubregion = 0; pm.wyB1UnkCrossFrame = 0;
	pm.wyB1UnkOverwrite = 0; pm.wyB1UnkNoDraws = 0; pm.wyB1UnkReadbackCopy = 0;
	pm.wyB1UnkRangeUnknown = 0; pm.wyB1UnkSampleOvf = 0; pm.wyB1UnkSampleStore = 0; pm.wyB1UnkClearSample = 0;
	pm.wyB1CrossSubmitConsumed = 0; pm.wyB1CrossCopyConsumed = 0; pm.wyB1CrossSubmitStoreResolved = 0;
	pm.wyB1CrossUnknownCleared = 0; pm.wyB1UnkPassStoreSkipped = 0;
	pm.wyB1PendOvf = 0;
	pm.wyB1F7Passes = 0; pm.wyB1F7Ns = 0; pm.wyB1F7CandPasses = 0; pm.wyB1F7CandNs = 0;
	pm.wyB1F7MergePairs = 0; pm.wyB1F7LoadSaveBytes = 0; pm.wyB1F7StoreSaveBytes = 0; pm.wyB1F7NoNs = 0;
	pm.wyB1F7LoadClearFoldBytes = 0; pm.wyB1F7LoadMergeBytes = 0;
	pm.wyB1F7StoreDontCareBytes = 0; pm.wyB1F7StoreMergeBytes = 0;
	for (uint32 i = 0; i < kWyB1MaxBuckets; ++i)
		pm.wyB1Buckets[i] = WyB1Bucket{};
	pm.wyB1BucketN = 0; pm.wyB1BucketOvf = 0;
}

static inline bool WyP815SameKey(const WyPass815Group& a, const WyPass815Group& b)
{
	return a.pipeHash == b.pipeHash &&
		a.vsHash == b.vsHash &&
		a.psHash == b.psHash &&
		a.area == b.area &&
		a.loadMask == b.loadMask &&
		a.storeMask == b.storeMask &&
		a.domDraws == b.domDraws &&
		a.colorCount == b.colorCount &&
		a.depthPresent == b.depthPresent &&
		a.stencilPresent == b.stencilPresent &&
		a.attKnown == b.attKnown &&
		a.pipeMode == b.pipeMode &&
		a.reason == b.reason;
}

static void WyPerf_RecordPass815(uint64 ns, const WyGpuPassMeta& m)
{
	auto& pm = performanceMonitor;
	WyPass815Group k{};
	k.reason = (m.reason > WyFboBrkOther && m.reason < WyFboBrkReasonCount) ? m.reason : kWyPass815ReasonUnknown;
	k.attKnown = m.attKnown ? 1 : 0;
	if (k.attKnown)
	{
		k.area = (uint32)m.area;
		k.colorCount = (uint8)(m.colorCount > 255 ? 255 : m.colorCount);
		k.depthPresent = m.depthPresent ? 1 : 0;
		k.stencilPresent = m.stencilPresent ? 1 : 0;
		k.loadMask = m.loadMask & 0x3FFu;
		k.storeMask = m.storeMask & 0x3FFu;
	}
	else
	{
		// OE394: keep area (extent fallback) but do not treat zero masks as real attachment operations.
		k.area = (uint32)m.area;
	}
	k.pipeMode = kWyPass815PipeUnknown;
	if (!m.multiPipe && !m.multiVS && !m.multiPS)
	{
		if (m.pipeHash != 0 && m.vsHash != 0 && m.psHash != 0)
		{
			k.pipeMode = kWyPass815PipeSingle;
			k.pipeHash = m.pipeHash;
			k.vsHash = m.vsHash;
			k.psHash = m.psHash;
		}
	}
	else if (!m.comboOvf && m.domVS != 0 && m.domPS != 0 && m.domDraws > 0)
	{
		k.pipeMode = kWyPass815PipeMulti;
		k.vsHash = m.domVS;
		k.psHash = m.domPS;
		k.domDraws = m.domDraws;
	}
	pm.wyP815OkCnt++;
	pm.wyP815OkDraws += m.draws;
	pm.wyP815OkNs += ns;
	const bool l_unknown = (k.attKnown == 0) || (k.pipeMode == kWyPass815PipeUnknown) ||
		(k.reason == kWyPass815ReasonUnknown);
	if (l_unknown)
	{
		pm.wyP815UnkCnt++;
		pm.wyP815UnkDraws += m.draws;
		pm.wyP815UnkNs += ns;
	}
	for (uint32 i = 0; i < pm.wyP815GrpN; ++i)
	{
		if (WyP815SameKey(pm.wyP815Grp[i], k))
		{
			auto& g = pm.wyP815Grp[i];
			g.ns += ns;
			g.draws += m.draws;
			g.cnt++;
			return;
		}
	}
	if (pm.wyP815GrpN < kWyPass815MaxGroups)
	{
		auto& g = pm.wyP815Grp[pm.wyP815GrpN++];
		g = k;
		g.ns = ns;
		g.draws = m.draws;
		g.cnt = 1;
		return;
	}
	pm.wyP815GrpOvfCnt++;
	pm.wyP815GrpOvfDraws += m.draws;
	pm.wyP815GrpOvfNs += ns;
}

static inline uint32 WyPdDurBucketIndex(uint64 ns)
{
	if (ns < 20000) return 0;
	if (ns < 50000) return 1;
	if (ns < 100000) return 2;
	if (ns < 200000) return 3;
	if (ns < 400000) return 4;
	if (ns < 800000) return 5;
	if (ns < 1200000) return 6;
	if (ns < 1600000) return 7;
	if (ns < 2000000) return 8;
	if (ns < 4000000) return 9;
	if (ns < 8000000) return 10;
	return 11;
}

static inline uint32 WyPdDrawBucketIndex(uint32 draws)
{
	if (draws == 0) return 0;
	if (draws == 1) return 1;
	if (draws <= 3) return 2;
	if (draws <= 7) return 3;
	if (draws <= 15) return 4;
	if (draws <= 31) return 5;
	if (draws <= 63) return 6;
	return 7;
}

void WyPerf_RecordGpuPassDetail(uint64 ns, const WyGpuPassMeta& m)
{
	auto& pm = performanceMonitor;
	if (pm.wyPdTargetOk == 0)
	{
		pm.wyPdMinNs = ns;
		pm.wyPdMaxNs = ns;
	}
	else
	{
		if (ns < pm.wyPdMinNs) pm.wyPdMinNs = ns;
		if (ns > pm.wyPdMaxNs) pm.wyPdMaxNs = ns;
	}
	pm.wyPdTargetOk++;
	pm.wyPdNs += ns;
	pm.wyPdDraws += m.draws;
	pm.wyPdVerts += m.verts;
	pm.wyPdArea += m.area;
	pm.wyPdScissorArea += m.scissorArea;
	pm.wyPdLoadBytes += m.loadBytes;
	pm.wyPdStoreBytes += m.storeBytes;
	const uint32 durBucket = WyPdDurBucketIndex(ns);
	pm.wyPdDurCnt[durBucket]++;
	pm.wyPdDurNs[durBucket] += ns;
	const uint32 drawBucket = WyPdDrawBucketIndex(m.draws);
	pm.wyPdDrawCnt[drawBucket]++;
	pm.wyPdDrawNs[drawBucket] += ns;
	// Pipeline grouping: single-pipeline passes by stateHash; multi-pipeline passes stay separate.
	if (m.multiPipe || m.multiVS || m.multiPS)
	{
		pm.wyPdMultiPipeCnt++;
		pm.wyPdMultiPipeNs += ns;
		pm.wyPdMultiPipeDraws += m.draws;
	}
	else
	{
		pm.wyPdSinglePipeCnt++;
		pm.wyPdSinglePipeNs += ns;
		pm.wyPdSinglePipeDraws += m.draws;
		sint32 slot = -1;
		for (uint32 i = 0; i < pm.wyPdPipeN; ++i)
			if (pm.wyPdPipe[i].pipeHash == m.pipeHash) { slot = (sint32)i; break; }
		if (slot < 0 && pm.wyPdPipeN < kWyPassDetailPipeGroups)
		{
			slot = (sint32)pm.wyPdPipeN++;
			auto& g = pm.wyPdPipe[slot];
			g = WyPassDetailPipeGroup{};
			g.pipeHash = m.pipeHash;
			g.vsHash = m.vsHash;
			g.psHash = m.psHash;
		}
		if (slot >= 0)
		{
			pm.wyPdPipe[slot].ns += ns;
			pm.wyPdPipe[slot].cnt++;
			pm.wyPdPipe[slot].draws += m.draws;
		}
		else
		{
			pm.wyPdPipeOthCnt++;
			pm.wyPdPipeOthNs += ns;
			pm.wyPdPipeOthDraws += m.draws;
		}
	}
	// Attachment configuration grouping: actual present attachments, actual LOAD/STORE ops, render area.
	{
		sint32 slot = -1;
		for (uint32 i = 0; i < pm.wyPdAttN; ++i)
		{
			const auto& g = pm.wyPdAtt[i];
			if (g.area == (uint32)m.area && g.colorCount == m.colorCount &&
				g.depthPresent == m.depthPresent && g.loadMask == m.loadMask && g.storeMask == m.storeMask)
			{
				slot = (sint32)i;
				break;
			}
		}
		if (slot < 0 && pm.wyPdAttN < kWyPassDetailAttGroups)
		{
			slot = (sint32)pm.wyPdAttN++;
			auto& g = pm.wyPdAtt[slot];
			g = WyPassDetailAttGroup{};
			g.area = (uint32)m.area;
			g.colorCount = m.colorCount;
			g.depthPresent = m.depthPresent;
			g.loadMask = m.loadMask;
			g.storeMask = m.storeMask;
		}
		if (slot >= 0)
		{
			auto& g = pm.wyPdAtt[slot];
			g.ns += ns;
			g.cnt++;
			g.draws += m.draws;
			g.loadBytes += m.loadBytes;
			g.storeBytes += m.storeBytes;
		}
		else
		{
			pm.wyPdAttOthCnt++;
			pm.wyPdAttOthNs += ns;
			pm.wyPdAttOthDraws += m.draws;
			pm.wyPdAttOthLoad += m.loadBytes;
			pm.wyPdAttOthStore += m.storeBytes;
		}
	}
	// Full-pointer vs low32 distinct counts, to expose pointer-low-bit aliasing in [Q].
	pm.wyPdFboPasses++;
	{
		const uint64 full = m.fboFull;
		bool found = false;
		for (uint32 i = 0; i < pm.wyPdFboFullN; ++i)
			if (pm.wyPdFboFull[i] == full) { found = true; break; }
		if (!found)
		{
			if (pm.wyPdFboFullN < kWyPassDetailFboMax)
				pm.wyPdFboFull[pm.wyPdFboFullN++] = full;
			else
				pm.wyPdFboFullOvf++;
		}
		const uint32 low = (uint32)full;
		bool lowFound = false;
		for (uint32 i = 0; i < pm.wyPdFboLowN; ++i)
			if (pm.wyPdFboLow[i] == low) { lowFound = true; break; }
		if (!lowFound)
		{
			if (pm.wyPdFboLowN < kWyPassDetailFboMax)
				pm.wyPdFboLow[pm.wyPdFboLowN++] = low;
			else
				pm.wyPdFboLowOvf++;
		}
	}
	// OE387: 64+ draw target passes grouped by dominant (VS,PS) pair; each pass counted in one bucket only.
	if (m.draws >= 64)
	{
		pm.wyP64Passes++;
		pm.wyP64Ns += ns;
		pm.wyP64Draws += m.draws;
		if (m.comboOvf)
		{
			pm.wyP64ComboOvfCnt++;
			pm.wyP64ComboOvfNs += ns;
			pm.wyP64ComboOvfDraws += m.draws;
		}
		else if (m.domVS == 0 || m.domPS == 0 || m.domDraws == 0)
		{
			pm.wyP64UnkCnt++;
			pm.wyP64UnkNs += ns;
			pm.wyP64UnkDraws += m.draws;
			pm.wyP64UnkDom += m.domDraws;
		}
		else
		{
			sint32 slot = -1;
			for (uint32 i = 0; i < pm.wyP64PairN; ++i)
			{
				if (pm.wyP64Pair[i].vsHash == m.domVS && pm.wyP64Pair[i].psHash == m.domPS)
				{
					slot = (sint32)i;
					break;
				}
			}
			if (slot < 0 && pm.wyP64PairN < kWyP64PairMax)
			{
				slot = (sint32)pm.wyP64PairN++;
				pm.wyP64Pair[slot] = WyPass64PairGroup{};
				pm.wyP64Pair[slot].vsHash = m.domVS;
				pm.wyP64Pair[slot].psHash = m.domPS;
			}
			if (slot >= 0)
			{
				auto& g = pm.wyP64Pair[slot];
				g.cnt++;
				g.ns += ns;
				g.draws += m.draws;
				g.domDraws += m.domDraws;
			}
			else
			{
				pm.wyP64GrpOvfCnt++;
				pm.wyP64GrpOvfNs += ns;
				pm.wyP64GrpOvfDraws += m.draws;
				pm.wyP64GrpOvfDom += m.domDraws;
			}
		}
	}
	// OE394: optional joint grouping for the f7a7e 8-15 draw bucket; off unless pass815prof=1.
	if (m.draws >= 8 && m.draws <= 15 && WyPerf_Pass815ProfEnabled())
		WyPerf_RecordPass815(ns, m);
}

// OE383e: opt-in switch source->target attribution (debug.andwellu.fboswdiag=1, default off).
// Counts only same reporting window (reset with the 1-second report) and focuses on:
// - ordered source->target FBO pair counts, including a return to the previous source,
// - attachment/subresource relation between the two FBOs,
// - conservative candidate: exact same attachment set/subresources and same layout for every event.
namespace {
constexpr uint32 kWyFboSwMaxPairs = 128;
constexpr uint32 kWyFboSwMaxSrc = 64;

enum WyFboSwFlags : uint32
{
	WYFBO_SW_LAYOUT = 1u << 0,
	WYFBO_SW_SAME_ATT = 1u << 1,
	WYFBO_SW_SHARE = 1u << 2,
	WYFBO_SW_OVERLAP = 1u << 3,
	WYFBO_SW_DISJOINT = 1u << 4,
	WYFBO_SW_UNKNOWN = 1u << 5,
};

struct WyFboSwPair
{
	uint32 src, dst;
	uint32 srcExt, dstExt, srcCf, srcDf, dstCf, dstDf;
	uint32 count, back, candBack;
	uint32 sameAtt, layout, shareOv, shareDis, noShare, cand, unk;
};

struct WyFboSwSrc
{
	uint32 fbo, ext, cf, df;
	uint32 sw, back, candBack, cand, sameAtt, layout, shareOv, shareDis, noShare, unk;
};

struct WyFboSwState
{
	uint32 total, back, candBack, cand, sameAtt, layout, shareOv, shareDis, noShare, unk;
	uint32 pairN, pairOvf, srcN, srcOvf;
	bool haveLast;
	uint32 lastSrc, lastDst;
	uint8 lastCand;
	WyFboSwPair pairs[kWyFboSwMaxPairs];
	WyFboSwSrc srcs[kWyFboSwMaxSrc];
};
WyFboSwState s_wyFboSw;

bool WyFboSwRangesOverlap(uint32 a0, uint32 a1, uint32 b0, uint32 b1)
{
	return a0 < b1 && b0 < a1;
}

const WyFboSwAttach* WyFboSwFindSlot(const WyFboSwDesc& d, uint32 slot)
{
	for (uint32 i = 0; i < d.attachCount && i < 9; ++i)
		if (d.att[i].slot == slot)
			return &d.att[i];
	return nullptr;
}

uint32 WyFboSwCompare(const WyFboSwDesc& src, const WyFboSwDesc& dst)
{
	uint32 l_flags = 0;
	if (src.ext == dst.ext && src.colorMask == dst.colorMask && src.cf == dst.cf && src.df == dst.df)
		l_flags |= WYFBO_SW_LAYOUT;
	bool l_same = (src.attachCount == dst.attachCount) && (src.attachCount <= 9);
	for (uint32 slot = 0; slot < 9 && l_same; ++slot)
	{
		const WyFboSwAttach* a = WyFboSwFindSlot(src, slot);
		const WyFboSwAttach* b = WyFboSwFindSlot(dst, slot);
		if (!a && !b)
			continue;
		if (!a || !b)
		{
			l_same = false;
			break;
		}
		if (a->baseTex != b->baseTex || a->format != b->format ||
			a->firstMip != b->firstMip || a->numMip != b->numMip ||
			a->firstSlice != b->firstSlice || a->numSlice != b->numSlice)
			l_same = false;
	}
	if (l_same)
		l_flags |= WYFBO_SW_SAME_ATT;
	bool l_share = false, l_ov = false, l_dis = false, l_unk = false;
	for (uint32 i = 0; i < src.attachCount && i < 9; ++i)
	{
		const WyFboSwAttach& a = src.att[i];
		if (a.baseTex == 0)
		{
			l_unk = true;
			continue;
		}
		for (uint32 j = 0; j < dst.attachCount && j < 9; ++j)
		{
			const WyFboSwAttach& b = dst.att[j];
			if (b.baseTex == 0)
			{
				l_unk = true;
				continue;
			}
			if (a.baseTex != b.baseTex)
				continue;
			l_share = true;
			if (WyFboSwRangesOverlap(a.firstMip, a.firstMip + a.numMip, b.firstMip, b.firstMip + b.numMip) &&
				WyFboSwRangesOverlap(a.firstSlice, a.firstSlice + a.numSlice, b.firstSlice, b.firstSlice + b.numSlice))
				l_ov = true;
			else
				l_dis = true;
		}
	}
	if (l_share) l_flags |= WYFBO_SW_SHARE;
	if (l_ov) l_flags |= WYFBO_SW_OVERLAP;
	if (l_dis) l_flags |= WYFBO_SW_DISJOINT;
	if (l_unk) l_flags |= WYFBO_SW_UNKNOWN;
	return l_flags;
}

WyFboSwSrc* WyFboSwFindOrAddSrc(const WyFboSwDesc& d)
{
	for (uint32 i = 0; i < s_wyFboSw.srcN; ++i)
		if (s_wyFboSw.srcs[i].fbo == d.fbo)
			return &s_wyFboSw.srcs[i];
	if (s_wyFboSw.srcN >= kWyFboSwMaxSrc)
	{
		s_wyFboSw.srcOvf++;
		return nullptr;
	}
	WyFboSwSrc& s = s_wyFboSw.srcs[s_wyFboSw.srcN++];
	memset(&s, 0, sizeof(s));
	s.fbo = d.fbo;
	s.ext = d.ext;
	s.cf = d.cf;
	s.df = d.df;
	return &s;
}

// OE383e narrow topology check requested for f7a7e (1280x720 color0+depth) -> f7a00 (same 1280x720 color-only).
// Diagnostic only: proves whether color0 image/subresource is identical and counts attachment/depth differences.
constexpr uint32 kWyFboSwTopoMaxSrc = 8;
struct WyFboSwTopoSrc
{
	uint32 fbo;
	uint32 sw, pair, qual;
	uint32 c0Same, c0Diff, c0Unk;
	uint32 otherSame, otherDiff, otherUnk;
	uint32 extSame, depthSrcOnly;
};
struct WyFboSwTopoState
{
	uint32 srcSw, pair, qual, c0Same, c0Diff, c0Unk, otherSame, otherDiff, otherUnk, extSame, depthSrcOnly;
	uint32 srcN, srcOvf;
	WyFboSwTopoSrc srcs[kWyFboSwTopoMaxSrc];
};
WyFboSwTopoState s_wyFboSwTopo;

// OE383e phase-1: low-overhead association of a qualifying f7a7e->f7a00 switch with the source pass
// just ended and the target pass up to its next real end. Diagnostic only; never changes rendering.
struct WyFboSwPassStat
{
	uint32 draws, dTest, dWrite, dStencil, c0Smp, depthSmp;
	uint32 sdVS, sdGS, sdPS, sdAlias, sdShadow, shadowOther, psMirror;
	uint32 smpUnk, depthClr;
};
struct WyFboSwEvent
{
	bool pending, syncAssigned, targetStarted;
	uint64_t targetFull;
	uint32 srcFbo;
	WyFboSwPassStat src, tgt;
	uint32 syncInput, syncLoad;
	uint32 srcAttachCount;
	WyFboSwAttach srcAtt[9];
	bool srcDepthValid;
	uint64_t srcDepthBase, srcDepthImage;
	uint32 srcDepthFirstMip, srcDepthNumMip, srcDepthFirstSlice, srcDepthNumSlice, srcDepthFormat;
	uint32 trigColor, trigSrcDepth, trigOther, trigUnknown;
	uint32 trigVS, trigGS, trigPS;
};
struct WyFboSwAssocState
{
	bool activePass, activeSrcLike;
	uint64_t activeFull, lastFull;
	bool lastSrcLike;
	WyFboSwPassStat pass;
	WyFboSwEvent ev;
	bool syncCounting;
	uint32 syncInput, syncLoad;
	uint32 qual, fin, potQual, potDep, potUnk, trunc, evOvf, tgtZero, srcMiss;
	WyFboSwPassStat srcSum, tgtSum;
	uint32 syncEvInput, syncEvLoad, syncEvBoth, syncEvNone, syncNoTrig;
	uint32 syncInputN, syncLoadN;
	uint32 syncTrigColor, syncTrigSrcDepth, syncTrigOther, syncTrigUnknown;
	uint32 syncTrigVS, syncTrigGS, syncTrigPS;
};
WyFboSwAssocState s_wyFboSwAssoc;

inline void WyFboSwStatAddObs(WyFboSwPassStat& s, const WyFboSwDrawObs& o)
{
	s.draws++;
	if (o.depthTest) s.dTest++;
	if (o.depthWrite) s.dWrite++;
	if (o.stencil) s.dStencil++;
	if (o.sampledColor0) s.c0Smp++;
	if (o.sampledTargetDepth) s.depthSmp++;
	if (o.sampledSrcDepthVS) s.sdVS++;
	if (o.sampledSrcDepthGS) s.sdGS++;
	if (o.sampledSrcDepthPS) s.sdPS++;
	if (o.sampledSrcDepthAlias) s.sdAlias++;
	if (o.shadowSrcDepth) s.sdShadow++;
	if (o.shadowOther) s.shadowOther++;
	if (o.mirrorPS) s.psMirror++;
	if (o.sampleUnknown) s.smpUnk++;
}
inline void WyFboSwStatAccum(WyFboSwPassStat& dst, const WyFboSwPassStat& src)
{
	dst.draws += src.draws;
	dst.dTest += src.dTest;
	dst.dWrite += src.dWrite;
	dst.dStencil += src.dStencil;
	dst.c0Smp += src.c0Smp;
	dst.depthSmp += src.depthSmp;
	dst.sdVS += src.sdVS;
	dst.sdGS += src.sdGS;
	dst.sdPS += src.sdPS;
	dst.sdAlias += src.sdAlias;
	dst.sdShadow += src.sdShadow;
	dst.shadowOther += src.shadowOther;
	dst.psMirror += src.psMirror;
	dst.smpUnk += src.smpUnk;
	dst.depthClr += src.depthClr;
}

void WyFboSwFinalizeTargetEvent(WyFboSwAssocState& a, bool ended)
{
	WyFboSwEvent& e = a.ev;
	if (!e.pending)
		return;
	WyFboSwStatAccum(a.srcSum, e.src);
	WyFboSwStatAccum(a.tgtSum, e.tgt);
	a.syncInputN += e.syncInput;
	a.syncLoadN += e.syncLoad;
	a.syncTrigColor += e.trigColor;
	a.syncTrigSrcDepth += e.trigSrcDepth;
	a.syncTrigOther += e.trigOther;
	a.syncTrigUnknown += e.trigUnknown;
	a.syncTrigVS += e.trigVS;
	a.syncTrigGS += e.trigGS;
	a.syncTrigPS += e.trigPS;
	if (e.syncInput && (e.trigColor + e.trigSrcDepth + e.trigOther + e.trigUnknown) == 0)
		a.syncNoTrig++;
	if (e.syncInput && e.syncLoad) a.syncEvBoth++;
	else if (e.syncInput) a.syncEvInput++;
	else if (e.syncLoad) a.syncEvLoad++;
	else a.syncEvNone++;
	if (!ended)
	{
		a.trunc++;
		a.potUnk++;
	}
	else
	{
		a.fin++;
		if (e.tgt.draws == 0)
		{
			a.tgtZero++;
			a.potUnk++;
		}
		else if (!e.srcDepthValid || e.tgt.smpUnk != 0 || e.tgt.sdAlias != 0)
			a.potUnk++;
		else if (e.tgt.dTest || e.tgt.dWrite || e.tgt.dStencil || e.tgt.c0Smp || e.tgt.depthSmp ||
			e.tgt.sdVS || e.tgt.sdGS || e.tgt.sdPS || e.tgt.sdShadow)
			a.potDep++;
		else
			a.potQual++;
	}
	e.pending = false;
}

void WyFboSwAssocStartEvent(const WyFboSwDesc& src, const WyFboSwDesc& dst)
{
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	a.qual++;
	if (a.ev.pending)
	{
		a.evOvf++;
		WyFboSwFinalizeTargetEvent(a, false);
	}
	memset(&a.ev, 0, sizeof(a.ev));
	a.ev.pending = true;
	a.ev.targetFull = dst.fboFull;
	a.ev.srcFbo = src.fbo;
	a.ev.srcAttachCount = src.attachCount < 9 ? src.attachCount : 9;
	for (uint32 i = 0; i < a.ev.srcAttachCount; ++i)
		a.ev.srcAtt[i] = src.att[i];
	const WyFboSwAttach* l_dep = WyFboSwFindSlot(src, 8);
	if (l_dep && l_dep->baseTex != 0)
	{
		a.ev.srcDepthValid = true;
		a.ev.srcDepthBase = l_dep->baseTex;
		a.ev.srcDepthImage = l_dep->imageObj;
		a.ev.srcDepthFirstMip = l_dep->firstMip;
		a.ev.srcDepthNumMip = l_dep->numMip;
		a.ev.srcDepthFirstSlice = l_dep->firstSlice;
		a.ev.srcDepthNumSlice = l_dep->numSlice;
		a.ev.srcDepthFormat = l_dep->format;
	}
	if (a.lastFull == src.fboFull && a.lastSrcLike)
		a.ev.src = a.pass;
	else if (a.activePass && a.activeFull == src.fboFull && a.activeSrcLike)
		a.ev.src = a.pass;
	else
		a.srcMiss++;
}

void WyFboSwAssocObserveDraw(WyFboSwAssocState& a, uint64_t fboFull, const WyFboSwDrawObs& o)
{
	if (!a.activePass || a.activeFull != fboFull)
		return;
	const bool l_tgt = a.ev.pending && a.ev.targetFull == fboFull;
	if (!a.activeSrcLike && !l_tgt)
		return;
	if (a.activeSrcLike)
		WyFboSwStatAddObs(a.pass, o);
	if (l_tgt)
	{
		a.ev.targetStarted = true;
		WyFboSwStatAddObs(a.ev.tgt, o);
	}
}

void WyFboSwTriggerInputBarrier(WyFboSwAssocState& a, uint64_t baseTex, uint64_t imageObj, uint32_t stage)
{
	if (!a.syncCounting || !a.ev.pending)
		return;
	if (stage == 0) a.ev.trigVS++;
	else if (stage == 1) a.ev.trigGS++;
	else if (stage == 2) a.ev.trigPS++;
	if (baseTex == 0 && imageObj == 0)
	{
		a.ev.trigUnknown++;
		return;
	}
	for (uint32 i = 0; i < a.ev.srcAttachCount; ++i)
	{
		const WyFboSwAttach& att = a.ev.srcAtt[i];
		const bool l_match = (att.baseTex != 0 && att.baseTex == baseTex) ||
			(imageObj != 0 && att.imageObj != 0 && att.imageObj == imageObj);
		if (!l_match)
			continue;
		if (att.slot == 8)
			a.ev.trigSrcDepth++;
		else
			a.ev.trigColor++;
		return;
	}
	if (baseTex == 0 || imageObj == 0)
		a.ev.trigUnknown++;
	else
		a.ev.trigOther++;
}

void WyFboSwAssocPrintAndReset(FILE* f, const char* tbuf, uint32 srcSw)
{
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	if (a.ev.pending)
		WyFboSwFinalizeTargetEvent(a, false);
	const uint32 l_potSum = a.potQual + a.potUnk;
	WyTracePrintf(f, "[ST3] %s srcSw=%u qual=%u fin=%u potQual=%u potDep=%u potUnk=%u potSum=%u trunc=%u evOvf=%u tgtZero=%u srcMiss=%u "
		"src[d=%u,t=%u,w=%u,s=%u,c0=%u,dp=%u,u=%u,clr=%u] "
		"tgt[d=%u,t=%u,w=%u,s=%u,c0=%u,tdp=%u,sd=%u/%u/%u,alias=%u,shSrcD=%u,shOther=%u,mir=%u,u=%u] "
		"syncEv[in=%u,load=%u,both=%u,none=%u,noTrig=%u] syncN[%u,%u] "
		"syncTrig[color=%u,srcDepth=%u,other=%u,u=%u] syncStages[vs=%u,gs=%u,ps=%u]\n",
		tbuf, srcSw, a.qual, a.fin, a.potQual, a.potDep, a.potUnk, l_potSum, a.trunc, a.evOvf, a.tgtZero, a.srcMiss,
		a.srcSum.draws, a.srcSum.dTest, a.srcSum.dWrite, a.srcSum.dStencil, a.srcSum.c0Smp, a.srcSum.depthSmp, a.srcSum.smpUnk, a.srcSum.depthClr,
		a.tgtSum.draws, a.tgtSum.dTest, a.tgtSum.dWrite, a.tgtSum.dStencil, a.tgtSum.c0Smp, a.tgtSum.depthSmp,
		a.tgtSum.sdVS, a.tgtSum.sdGS, a.tgtSum.sdPS, a.tgtSum.sdAlias, a.tgtSum.sdShadow, a.tgtSum.shadowOther,
		a.tgtSum.psMirror, a.tgtSum.smpUnk,
		a.syncEvInput, a.syncEvLoad, a.syncEvBoth, a.syncEvNone, a.syncNoTrig, a.syncInputN, a.syncLoadN,
		a.syncTrigColor, a.syncTrigSrcDepth, a.syncTrigOther, a.syncTrigUnknown, a.syncTrigVS, a.syncTrigGS, a.syncTrigPS);
	// Keep activePass/pass so a pass spanning the reset boundary still resolves its next switch.
	// Drop any unfinished event (already counted as trunc+unknown above) and reset window counters.
	memset(&a.ev, 0, sizeof(a.ev));
	a.qual = a.fin = a.potQual = a.potDep = a.potUnk = a.trunc = a.evOvf = a.tgtZero = a.srcMiss = 0;
	memset(&a.srcSum, 0, sizeof(a.srcSum));
	memset(&a.tgtSum, 0, sizeof(a.tgtSum));
	a.syncEvInput = a.syncEvLoad = a.syncEvBoth = a.syncEvNone = a.syncNoTrig = 0;
	a.syncInputN = a.syncLoadN = 0;
	a.syncTrigColor = a.syncTrigSrcDepth = a.syncTrigOther = a.syncTrigUnknown = 0;
	a.syncTrigVS = a.syncTrigGS = a.syncTrigPS = 0;
}

bool WyFboSwIsSrcTarget(const WyFboSwDesc& d)
{
	return d.ext == ((1280u << 16) | 720u) && d.colorMask == 1u &&
		(d.cf & 0xFFu) == 0x7Au && (d.df & 0xFFu) == 0x7Eu &&
		WyFboSwFindSlot(d, 0) != nullptr && WyFboSwFindSlot(d, 8) != nullptr;
}

bool WyFboSwIsDstTarget(const WyFboSwDesc& d)
{
	return d.ext == ((1280u << 16) | 720u) && d.colorMask == 1u &&
		(d.cf & 0xFFu) == 0x7Au && (d.df & 0xFFu) == 0x00u &&
		WyFboSwFindSlot(d, 0) != nullptr && WyFboSwFindSlot(d, 8) == nullptr;
}

// 1 = same image/subresource, 0 = different, 2 = unknown metadata
uint8 WyFboSwCompareSubresource(const WyFboSwAttach& a, const WyFboSwAttach& b, bool& unknown)
{
	if (a.baseTex == 0 || b.baseTex == 0 || a.imageObj == 0 || b.imageObj == 0)
	{
		unknown = true;
		return 2;
	}
	if (a.baseTex == b.baseTex && a.imageObj == b.imageObj &&
		a.firstMip == b.firstMip && a.numMip == b.numMip &&
		a.firstSlice == b.firstSlice && a.numSlice == b.numSlice &&
		a.format == b.format)
		return 1;
	return 0;
}

uint8 WyFboSwCompareOtherAttachments(const WyFboSwDesc& src, const WyFboSwDesc& dst)
{
	bool l_any = false, l_unk = false;
	for (uint32 slot = 1; slot < 8; ++slot)
	{
		const WyFboSwAttach* a = WyFboSwFindSlot(src, slot);
		const WyFboSwAttach* b = WyFboSwFindSlot(dst, slot);
		if (!a && !b)
			continue;
		l_any = true;
		if (!a || !b)
			return 0; // different attachment layout
		bool l_u = false;
		const uint8 l_r = WyFboSwCompareSubresource(*a, *b, l_u);
		if (l_r == 0)
			return 0;
		if (l_r == 2)
			l_unk = true;
	}
	if (l_unk)
		return 2;
	return l_any ? 1 : 1; // 1 means "present and identical or both absent"
}

WyFboSwTopoSrc* WyFboSwFindOrAddTopoSrc(uint32 fbo, const WyFboSwDesc& d)
{
	for (uint32 i = 0; i < s_wyFboSwTopo.srcN; ++i)
		if (s_wyFboSwTopo.srcs[i].fbo == fbo)
			return &s_wyFboSwTopo.srcs[i];
	if (s_wyFboSwTopo.srcN >= kWyFboSwTopoMaxSrc)
	{
		s_wyFboSwTopo.srcOvf++;
		return nullptr;
	}
	WyFboSwTopoSrc& s = s_wyFboSwTopo.srcs[s_wyFboSwTopo.srcN++];
	memset(&s, 0, sizeof(s));
	s.fbo = fbo;
	(void)d;
	return &s;
}

void WyFboSwTopoRecordSwitch(const WyFboSwDesc& src, const WyFboSwDesc& dst)
{
	if (!WyFboSwIsSrcTarget(src))
		return;
	s_wyFboSwTopo.srcSw++;
	WyFboSwTopoSrc* l_src = WyFboSwFindOrAddTopoSrc(src.fbo, src);
	if (l_src)
		l_src->sw++;
	if (!WyFboSwIsDstTarget(dst))
		return;
	s_wyFboSwTopo.pair++;
	if (l_src) l_src->pair++;
	const WyFboSwAttach* a0 = WyFboSwFindSlot(src, 0);
	const WyFboSwAttach* b0 = WyFboSwFindSlot(dst, 0);
	bool l_u0 = false;
	const uint8 l_c0 = (a0 && b0) ? WyFboSwCompareSubresource(*a0, *b0, l_u0) : 2;
	const bool l_extSame = src.ext == dst.ext;
	const uint8 l_other = WyFboSwCompareOtherAttachments(src, dst);
	const bool l_depthSrcOnly = WyFboSwFindSlot(src, 8) != nullptr && WyFboSwFindSlot(dst, 8) == nullptr;
	if (l_c0 == 1) { s_wyFboSwTopo.c0Same++; if (l_src) l_src->c0Same++; }
	else if (l_c0 == 0) { s_wyFboSwTopo.c0Diff++; if (l_src) l_src->c0Diff++; }
	else { s_wyFboSwTopo.c0Unk++; if (l_src) l_src->c0Unk++; }
	if (l_other == 1) { s_wyFboSwTopo.otherSame++; if (l_src) l_src->otherSame++; }
	else if (l_other == 0) { s_wyFboSwTopo.otherDiff++; if (l_src) l_src->otherDiff++; }
	else { s_wyFboSwTopo.otherUnk++; if (l_src) l_src->otherUnk++; }
	if (l_extSame) { s_wyFboSwTopo.extSame++; if (l_src) l_src->extSame++; }
	if (l_depthSrcOnly) { s_wyFboSwTopo.depthSrcOnly++; if (l_src) l_src->depthSrcOnly++; }
	const bool l_qual = l_c0 == 1 && l_other == 1 && l_extSame && l_depthSrcOnly;
	if (l_qual)
	{
		s_wyFboSwTopo.qual++;
		if (l_src) l_src->qual++;
		WyFboSwAssocStartEvent(src, dst);
	}
}

void WyFboSwTopoPrintAndReset(FILE* f, const char* tbuf)
{
	WyFboSwTopoState& t = s_wyFboSwTopo;
	WyTracePrintf(f, "[ST] %s srcSw=%u pair=%u qual=%u c0Same=%u c0Diff=%u c0Unk=%u otherSame=%u otherDiff=%u otherUnk=%u extSame=%u depthSrcOnly=%u srcOvf=%u\n",
		tbuf, t.srcSw, t.pair, t.qual, t.c0Same, t.c0Diff, t.c0Unk,
		t.otherSame, t.otherDiff, t.otherUnk, t.extSame, t.depthSrcOnly, t.srcOvf);
	char buf[2048];
	buf[0] = 0;
	int pos = 0;
	for (uint32 i = 0; i < t.srcN && i < kWyFboSwTopoMaxSrc; ++i)
	{
		const WyFboSwTopoSrc& s = t.srcs[i];
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%08x:%u/%u/%u[c0=%u/%u/%u,oth=%u/%u/%u]",
			(i ? "," : ""), s.fbo, s.sw, s.pair, s.qual,
			s.c0Same, s.c0Diff, s.c0Unk, s.otherSame, s.otherDiff, s.otherUnk);
		if (pos >= (int)sizeof(buf) - 1)
			break;
	}
	WyTracePrintf(f, "[ST2] %s %s\n", tbuf, (buf[0] ? buf : "none"));
	WyFboSwAssocPrintAndReset(f, tbuf, t.srcSw);
	memset(&t, 0, sizeof(t));
}

void WyFboSwPrintAndReset(FILE* f, const char* tbuf)
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwState& st = s_wyFboSw;
	// fmtSame means extent/colorMask/color/depth format equality, not Vulkan image layout or sync compatibility.
	WyTracePrintf(f, "[SW] %s sw=%u exact=%u exactBack=%u sameAtt=%u fmtSame=%u shareOv=%u shareDis=%u noShare=%u unk=%u back=%u pairOvf=%u srcOvf=%u\n",
		tbuf, st.total, st.cand, st.candBack, st.sameAtt, st.layout, st.shareOv, st.shareDis, st.noShare, st.unk,
		st.back, st.pairOvf, st.srcOvf);
	// Top source FBOs by switch count.
	uint32 l_ord[kWyFboSwMaxSrc];
	uint32 l_n = st.srcN;
	for (uint32 i = 0; i < l_n; ++i) l_ord[i] = i;
	for (uint32 i = 0; i < l_n; ++i)
		for (uint32 j = i + 1; j < l_n; ++j)
			if (st.srcs[l_ord[j]].sw > st.srcs[l_ord[i]].sw)
			{
				uint32 t = l_ord[i]; l_ord[i] = l_ord[j]; l_ord[j] = t;
			}
	char sbuf[4096];
	sbuf[0] = 0;
	int pos = 0;
	for (uint32 k = 0; k < l_n && k < 12; ++k)
	{
		const WyFboSwSrc& s = st.srcs[l_ord[k]];
		pos += snprintf(sbuf + pos, sizeof(sbuf) - pos, "%s%08x:%ux%u/f%02x%02x:%u/%u[ex=%u,exb=%u,same=%u,fmt=%u,ov=%u,dis=%u,no=%u,unk=%u]",
			(k ? "," : ""), s.fbo, s.ext >> 16, s.ext & 0xFFFF, s.cf & 0xFF, s.df & 0xFF, s.sw, s.back,
			s.cand, s.candBack, s.sameAtt, s.layout, s.shareOv, s.shareDis, s.noShare, s.unk);
		if (pos >= (int)sizeof(sbuf) - 1) break;
	}
	WyTracePrintf(f, "[SF] %s %s\n", tbuf, (sbuf[0] ? sbuf : "none"));
	// Top ordered pairs by switch count.
	l_n = st.pairN;
	uint32 pord[kWyFboSwMaxPairs];
	for (uint32 i = 0; i < l_n; ++i) pord[i] = i;
	for (uint32 i = 0; i < l_n; ++i)
		for (uint32 j = i + 1; j < l_n; ++j)
			if (st.pairs[pord[j]].count > st.pairs[pord[i]].count)
			{
				uint32 t = pord[i]; pord[i] = pord[j]; pord[j] = t;
			}
	sbuf[0] = 0;
	pos = 0;
	for (uint32 k = 0; k < l_n && k < 16; ++k)
	{
		const WyFboSwPair& p = st.pairs[pord[k]];
		pos += snprintf(sbuf + pos, sizeof(sbuf) - pos, "%s%08x:%ux%u/f%02x%02x>%08x:%ux%u/f%02x%02x:%u/%u/%u[same=%u,fmt=%u,ov=%u,dis=%u,no=%u,ex=%u,unk=%u]",
			(k ? "," : ""), p.src, p.srcExt >> 16, p.srcExt & 0xFFFF, p.srcCf & 0xFF, p.srcDf & 0xFF,
			p.dst, p.dstExt >> 16, p.dstExt & 0xFFFF, p.dstCf & 0xFF, p.dstDf & 0xFF,
			p.count, p.back, p.candBack, p.sameAtt, p.layout, p.shareOv, p.shareDis, p.noShare, p.cand, p.unk);
		if (pos >= (int)sizeof(sbuf) - 1) break;
	}
	WyTracePrintf(f, "[SP] %s %s\n", tbuf, (sbuf[0] ? sbuf : "none"));
	WyFboSwTopoPrintAndReset(f, tbuf);
	memset(&st, 0, sizeof(st));
}
}

bool WyPerf_FboSwDiagEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		const bool l_enabled = __system_property_get("debug.andwellu.fboswdiag", p) > 0 && p[0] == '1';
		if (l_enabled)
		{
			const bool l_ok = WyPerf_FboSwTopoRunSourceDepthSelfTest();
			cemuLog_log(LogType::Force, "AndWellU: fboswdiag source-depth selftest {}", l_ok ? "PASS" : "FAIL");
		}
		return l_enabled;
	}();
	return s_enabled;
#else
	return false;
#endif
}

bool WyPerf_FboSwTopoRunSourceDepthSelfTest()
{
	WyFboSwAssocState l_saved = s_wyFboSwAssoc;
	bool l_ok = true;
	WyFboSwDesc l_src{}, l_dst{};
	l_src.fboFull = 0x11110000ULL;
	l_src.fbo = 0x11110000u;
	l_src.ext = (1280u << 16) | 720u;
	l_src.colorMask = 1u;
	l_src.cf = 0x7Au;
	l_src.df = 0x7Eu;
	l_src.attachCount = 2;
	l_src.att[0].baseTex = 0x2000ULL; l_src.att[0].imageObj = 0x2001ULL;
	l_src.att[0].firstMip = 0; l_src.att[0].numMip = 1; l_src.att[0].firstSlice = 0; l_src.att[0].numSlice = 1;
	l_src.att[0].format = 0x1A; l_src.att[0].slot = 0;
	l_src.att[1].baseTex = 0x5000ULL; l_src.att[1].imageObj = 0x5001ULL;
	l_src.att[1].firstMip = 0; l_src.att[1].numMip = 1; l_src.att[1].firstSlice = 0; l_src.att[1].numSlice = 1;
	l_src.att[1].format = 0x1A; l_src.att[1].slot = 8;
	l_dst = l_src;
	l_dst.fboFull = 0x22220000ULL; l_dst.fbo = 0x22220000u; l_dst.df = 0x00u; l_dst.attachCount = 1;
	auto runCase = [&](const WyFboSwDrawObs& obs, uint32 expectQ, uint32 expectD, uint32 expectU) -> WyFboSwEvent
	{
		memset(&s_wyFboSwAssoc, 0, sizeof(s_wyFboSwAssoc));
		WyFboSwAssocState& a = s_wyFboSwAssoc;
		a.activePass = true; a.activeFull = l_src.fboFull; a.activeSrcLike = true;
		a.pass.draws = 1; a.pass.dTest = 1; a.pass.depthSmp = 1;
		a.lastFull = l_src.fboFull; a.lastSrcLike = true;
		WyFboSwAssocStartEvent(l_src, l_dst);
		a.activePass = true; a.activeFull = l_dst.fboFull; a.activeSrcLike = false;
		memset(&a.pass, 0, sizeof(a.pass));
		WyFboSwAssocObserveDraw(a, l_dst.fboFull, obs);
		WyFboSwFinalizeTargetEvent(a, true);
		if (a.fin != 1 || a.potQual != expectQ || a.potDep != expectD || a.potUnk != expectU)
			l_ok = false;
		return a.ev;
	};
	WyFboSwDrawObs l_obs{};
	runCase(l_obs, 1, 0, 0);
	l_obs = {};
	l_obs.sampledSrcDepthPS = true;
	WyFboSwEvent l_ev = runCase(l_obs, 0, 1, 0);
	if (l_ev.tgt.sdPS != 1) l_ok = false;
	l_obs = {};
	l_obs.sampledSrcDepthGS = true;
	l_ev = runCase(l_obs, 0, 1, 0);
	if (l_ev.tgt.sdGS != 1) l_ok = false;
	l_obs = {};
	l_obs.sampledSrcDepthVS = true;
	l_ev = runCase(l_obs, 0, 1, 0);
	if (l_ev.tgt.sdVS != 1) l_ok = false;
	l_obs = {};
	l_obs.shadowSrcDepth = true;
	l_ev = runCase(l_obs, 0, 1, 0);
	if (l_ev.tgt.sdShadow != 1) l_ok = false;
	l_obs = {};
	l_obs.sampledSrcDepthAlias = true;
	l_ev = runCase(l_obs, 0, 0, 1);
	if (l_ev.tgt.sdAlias != 1) l_ok = false;
	l_obs = {};
	l_obs.sampleUnknown = true;
	runCase(l_obs, 0, 0, 1);
	// Input barrier trigger categorization test (source depth / source color / other / unknown + stages).
	memset(&s_wyFboSwAssoc, 0, sizeof(s_wyFboSwAssoc));
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	WyFboSwAssocStartEvent(l_src, l_dst);
	a.syncCounting = true;
	WyFboSwTriggerInputBarrier(a, l_src.att[1].baseTex, l_src.att[1].imageObj, 2);
	WyFboSwTriggerInputBarrier(a, l_src.att[0].baseTex, l_src.att[0].imageObj, 0);
	WyFboSwTriggerInputBarrier(a, 0x9000ULL, 0x9001ULL, 1);
	WyFboSwTriggerInputBarrier(a, 0, 0, 2);
	if (a.ev.trigSrcDepth != 1 || a.ev.trigColor != 1 || a.ev.trigOther != 1 || a.ev.trigUnknown != 1 ||
		a.ev.trigVS != 1 || a.ev.trigGS != 1 || a.ev.trigPS != 2)
		l_ok = false;
	s_wyFboSwAssoc = l_saved;
	return l_ok;
}

void WyPerf_FboSwTopoPassBegin(uint64_t fboFull, bool isSrcLike)
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	a.activePass = true;
	a.activeFull = fboFull;
	a.activeSrcLike = isSrcLike;
	memset(&a.pass, 0, sizeof(a.pass));
}

void WyPerf_FboSwTopoPassEnd(uint64_t fboFull)
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	if (!a.activePass || a.activeFull != fboFull)
		return;
	if (a.ev.pending && a.ev.targetFull == fboFull)
		WyFboSwFinalizeTargetEvent(a, true);
	a.lastFull = a.activeFull;
	a.lastSrcLike = a.activeSrcLike;
	a.activePass = false;
}

bool WyPerf_FboSwTopoNeedsDraw()
{
	if (!WyPerf_FboSwDiagEnabled())
		return false;
	const WyFboSwAssocState& a = s_wyFboSwAssoc;
	if (!a.activePass)
		return false;
	return a.activeSrcLike || (a.ev.pending && a.ev.targetFull == a.activeFull);
}

void WyPerf_FboSwTopoNoteDraw(uint64_t fboFull, const WyFboSwDrawObs& obs)
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwAssocObserveDraw(s_wyFboSwAssoc, fboFull, obs);
}

bool WyPerf_FboSwTopoGetSrcDepth(uint64_t& baseTex, uint64_t& imageObj, uint32_t& firstMip, uint32_t& numMip,
	uint32_t& firstSlice, uint32_t& numSlice, uint32_t& format)
{
	if (!WyPerf_FboSwDiagEnabled())
		return false;
	const WyFboSwAssocState& a = s_wyFboSwAssoc;
	if (!a.activePass || !a.ev.pending || a.activeFull != a.ev.targetFull || !a.ev.srcDepthValid)
		return false;
	baseTex = a.ev.srcDepthBase;
	imageObj = a.ev.srcDepthImage;
	firstMip = a.ev.srcDepthFirstMip;
	numMip = a.ev.srcDepthNumMip;
	firstSlice = a.ev.srcDepthFirstSlice;
	numSlice = a.ev.srcDepthNumSlice;
	format = a.ev.srcDepthFormat;
	return true;
}

void WyPerf_FboSwTopoInputBarrierTrigger(uint64_t baseTex, uint64_t imageObj, uint32_t stage)
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwTriggerInputBarrier(s_wyFboSwAssoc, baseTex, imageObj, stage);
}

void WyPerf_FboSwTopoPassDepthClear()
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	if (a.activePass)
		a.pass.depthClr++;
}

void WyPerf_FboSwTopoSyncBegin()
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	a.syncCounting = true;
	a.syncInput = 0;
	a.syncLoad = 0;
}

void WyPerf_FboSwTopoBarrierHit(bool loadSync)
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	if (!a.syncCounting)
		return;
	if (loadSync)
		a.syncLoad++;
	else
		a.syncInput++;
}

void WyPerf_FboSwTopoSyncEnd()
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwAssocState& a = s_wyFboSwAssoc;
	if (!a.syncCounting)
		return;
	a.syncCounting = false;
	if (a.ev.pending && !a.ev.syncAssigned)
	{
		a.ev.syncInput = a.syncInput;
		a.ev.syncLoad = a.syncLoad;
		a.ev.syncAssigned = true;
	}
}

void WyPerf_FboSwRecordSwitch(const WyFboSwDesc& src, const WyFboSwDesc& dst)
{
	if (!WyPerf_FboSwDiagEnabled())
		return;
	WyFboSwState& st = s_wyFboSw;
	WyFboSwTopoRecordSwitch(src, dst);
	const uint32 l_flags = WyFboSwCompare(src, dst);
	const bool l_cand = (l_flags & WYFBO_SW_LAYOUT) && (l_flags & WYFBO_SW_SAME_ATT);
	st.total++;
	if (l_flags & WYFBO_SW_LAYOUT) st.layout++;
	if (l_flags & WYFBO_SW_SAME_ATT) st.sameAtt++;
	if (l_flags & WYFBO_SW_OVERLAP) st.shareOv++;
	if (l_flags & WYFBO_SW_DISJOINT) st.shareDis++;
	if (!(l_flags & WYFBO_SW_SHARE)) st.noShare++;
	if (l_flags & WYFBO_SW_UNKNOWN) st.unk++;
	if (l_cand) st.cand++;

	// True consecutive return A->B->A: the previous switch was exactly the reverse edge.
	const bool l_back = st.haveLast && st.lastSrc == dst.fbo && st.lastDst == src.fbo;
	if (l_back)
	{
		st.back++;
		WyFboSwPair* l_prev = nullptr;
		for (uint32 i = 0; i < st.pairN; ++i)
			if (st.pairs[i].src == dst.fbo && st.pairs[i].dst == src.fbo && st.pairs[i].count != 0)
			{
				l_prev = &st.pairs[i];
				break;
			}
		const bool l_candBack = l_cand && st.lastCand != 0;
		if (l_candBack)
			st.candBack++;
		if (l_prev)
		{
			l_prev->back++;
			if (l_candBack)
				l_prev->candBack++;
		}
		// The source FBO we returned to is the source of the previous A->B edge.
		for (uint32 i = 0; i < st.srcN; ++i)
			if (st.srcs[i].fbo == dst.fbo)
			{
				st.srcs[i].back++;
				if (l_candBack)
					st.srcs[i].candBack++;
				break;
			}
	}

	WyFboSwPair* l_pair = nullptr;
	for (uint32 i = 0; i < st.pairN; ++i)
		if (st.pairs[i].src == src.fbo && st.pairs[i].dst == dst.fbo)
		{
			l_pair = &st.pairs[i];
			break;
		}
	if (!l_pair)
	{
		if (st.pairN < kWyFboSwMaxPairs)
		{
			l_pair = &st.pairs[st.pairN++];
			memset(l_pair, 0, sizeof(*l_pair));
			l_pair->src = src.fbo; l_pair->dst = dst.fbo;
			l_pair->srcExt = src.ext; l_pair->dstExt = dst.ext;
			l_pair->srcCf = src.cf; l_pair->srcDf = src.df;
			l_pair->dstCf = dst.cf; l_pair->dstDf = dst.df;
		}
		else
			st.pairOvf++;
	}
	if (l_pair)
	{
		l_pair->count++;
		if (l_flags & WYFBO_SW_LAYOUT) l_pair->layout++;
		if (l_flags & WYFBO_SW_SAME_ATT) l_pair->sameAtt++;
		if (l_flags & WYFBO_SW_OVERLAP) l_pair->shareOv++;
		if (l_flags & WYFBO_SW_DISJOINT) l_pair->shareDis++;
		if (!(l_flags & WYFBO_SW_SHARE)) l_pair->noShare++;
		if (l_flags & WYFBO_SW_UNKNOWN) l_pair->unk++;
		if (l_cand) l_pair->cand++;
	}
	WyFboSwSrc* l_src = WyFboSwFindOrAddSrc(src);
	if (l_src)
	{
		l_src->sw++;
		if (l_flags & WYFBO_SW_LAYOUT) l_src->layout++;
		if (l_flags & WYFBO_SW_SAME_ATT) l_src->sameAtt++;
		if (l_flags & WYFBO_SW_OVERLAP) l_src->shareOv++;
		if (l_flags & WYFBO_SW_DISJOINT) l_src->shareDis++;
		if (!(l_flags & WYFBO_SW_SHARE)) l_src->noShare++;
		if (l_flags & WYFBO_SW_UNKNOWN) l_src->unk++;
		if (l_cand) l_src->cand++;
	}
	st.haveLast = true;
	st.lastSrc = src.fbo;
	st.lastDst = dst.fbo;
	st.lastCand = l_cand ? 1 : 0;
}

void WyPerf_RecordFboBreak(uint8 reason, const void* fbo, uint32 ext, uint32 fmt)
{
	if (!WyPerf_FboBreakProfEnabled())
		return;
	if (reason >= WyFboBrkReasonCount)
		reason = WyFboBrkOther;
	performanceMonitor.wyFboBrkTot++;
	performanceMonitor.wyFboBrkCat[reason]++;
	const uint32 l_fbo = (uint32)((uintptr_t)fbo & 0xFFFFFFFFu);
	sint32 l_slot = -1;
	for (uint32 i = 0; i < performanceMonitor.wyFboBrkN; ++i)
	{
		if (performanceMonitor.wyFboBrkFbo[i] == l_fbo &&
			performanceMonitor.wyFboBrkExt[i] == ext &&
			performanceMonitor.wyFboBrkFmt[i] == fmt)
		{
			l_slot = (sint32)i;
			break;
		}
	}
	if (l_slot < 0)
	{
		if (performanceMonitor.wyFboBrkN >= kWyFboBrkMax)
		{
			performanceMonitor.wyFboBrkOverflow++;
			return;
		}
		l_slot = (sint32)performanceMonitor.wyFboBrkN++;
		performanceMonitor.wyFboBrkFbo[l_slot] = l_fbo;
		performanceMonitor.wyFboBrkExt[l_slot] = ext;
		performanceMonitor.wyFboBrkFmt[l_slot] = fmt;
		performanceMonitor.wyFboBrkTotE[l_slot] = 0;
		for (uint32 k = 0; k < WyFboBrkReasonCount; ++k)
			performanceMonitor.wyFboBrkCatE[l_slot][k] = 0;
	}
	performanceMonitor.wyFboBrkTotE[l_slot]++;
	performanceMonitor.wyFboBrkCatE[l_slot][reason]++;
}

// OE383g: copy-break entry/resource attribution. Called only when draw_endRenderPass() actually
// closes an active pass with WyFboBrkCopy (same point as WyPerf_RecordFboBreak), so it aligns
// event-for-event with [N] cat[cpy]. Diagnostic only: never changes copy or pass behavior.
static const char* WyCopyEntryName(uint8 entry)
{
	switch (entry)
	{
	case WyCopyEntryImgCopy: return "ImgCopy";
	case WyCopyEntrySurfDraw: return "SurfDraw";
	case WyCopyEntryDcTransfer: return "DcTransfer";
	case WyCopyEntryBufferCopy: return "BufferCopy";
	case WyCopyEntryStreamout: return "Streamout";
	default: return "Unknown";
	}
}

static void WyCopyRelToStr(uint8 rel, char* out, size_t outSize)
{
	if (!out || outSize == 0)
		return;
	if (rel == 0)
	{
		snprintf(out, outSize, "N");
		return;
	}
	size_t pos = 0;
	if (rel & WYCOPY_REL_SAME_IMAGE) out[pos++] = 'I';
	if (rel & WYCOPY_REL_SAME_SUBRES) out[pos++] = 'S';
	if (rel & WYCOPY_REL_PHYS_OVERLAP) out[pos++] = 'P';
	if (rel & WYCOPY_REL_UNKNOWN) out[pos++] = '?';
	if (pos == 0) out[pos++] = 'N';
	out[pos < outSize ? pos : outSize - 1] = 0;
}

void WyPerf_RecordFboCopyBreak(const void* fbo, const WyCopyBreakAttr* attr)
{
	if (!WyPerf_CopyAttrEnabled())
		return;
	WyCopyBreakAttr l_attr{};
	if (attr)
		l_attr = *attr;
	else
		l_attr.entry = WyCopyEntryUnknown;
	if (l_attr.entry >= WyCopyEntryCount)
		l_attr.entry = WyCopyEntryUnknown;
	const uint64 l_fboFull = (uint64)(uintptr_t)fbo;
	performanceMonitor.wyCopyAttrTot++;
	performanceMonitor.wyCopyAttrEnt[l_attr.entry]++;
	if (l_attr.isImage && l_attr.entry != WyCopyEntryUnknown)
	{
		if (l_attr.srcRel & WYCOPY_REL_UNKNOWN) performanceMonitor.wyCopyAttrRelUnkSrc++;
		if (l_attr.dstRel & WYCOPY_REL_UNKNOWN) performanceMonitor.wyCopyAttrRelUnkDst++;
		if ((l_attr.srcRel | l_attr.dstRel) & WYCOPY_REL_UNKNOWN) performanceMonitor.wyCopyAttrRelUnkAny++;
		performanceMonitor.wyCopyAttrUnkSlicesSrc += l_attr.srcUnkSlices;
		performanceMonitor.wyCopyAttrUnkSlicesDst += l_attr.dstUnkSlices;
	}
	// per-FBO entry accounting (full pointer as key)
	sint32 l_fslot = -1;
	for (uint32 i = 0; i < performanceMonitor.wyCopyAttrFboN; ++i)
	{
		if (performanceMonitor.wyCopyAttrFboFull[i] == l_fboFull) { l_fslot = (sint32)i; break; }
	}
	if (l_fslot < 0)
	{
		if (performanceMonitor.wyCopyAttrFboN >= kWyCopyAttrMaxFbo)
		{
			performanceMonitor.wyCopyAttrFboOvf++;
		}
		else
		{
			l_fslot = (sint32)performanceMonitor.wyCopyAttrFboN++;
			performanceMonitor.wyCopyAttrFboFull[l_fslot] = l_fboFull;
			performanceMonitor.wyCopyAttrFboTot[l_fslot] = 0;
			for (uint32 k = 0; k < WyCopyEntryCount; ++k)
				performanceMonitor.wyCopyAttrFboEnt[l_fslot][k] = 0;
		}
	}
	if (l_fslot >= 0)
	{
		performanceMonitor.wyCopyAttrFboTot[l_fslot]++;
		performanceMonitor.wyCopyAttrFboEnt[l_fslot][l_attr.entry]++;
	}
	// resource combination accounting (FBO full pointer + exact entry/resource descriptor)
	sint32 l_cslot = -1;
	for (uint32 i = 0; i < performanceMonitor.wyCopyAttrCmpN; ++i)
	{
		if (performanceMonitor.wyCopyAttrCmpFbo[i] == l_fboFull &&
			memcmp(&performanceMonitor.wyCopyAttrCmp[i], &l_attr, sizeof(WyCopyBreakAttr)) == 0)
		{
			l_cslot = (sint32)i;
			break;
		}
	}
	if (l_cslot < 0)
	{
		if (performanceMonitor.wyCopyAttrCmpN >= kWyCopyAttrMaxCmp)
		{
			performanceMonitor.wyCopyAttrCmpOvf++;
			return;
		}
		l_cslot = (sint32)performanceMonitor.wyCopyAttrCmpN++;
		performanceMonitor.wyCopyAttrCmpFbo[l_cslot] = l_fboFull;
		performanceMonitor.wyCopyAttrCmp[l_cslot] = l_attr;
		performanceMonitor.wyCopyAttrCmpCnt[l_cslot] = 0;
	}
	performanceMonitor.wyCopyAttrCmpCnt[l_cslot]++;
}

// OE344: per-frame FPS trace - persist per-frame timing breakdown to
// fps_trace.txt (same dir as log.txt) to diagnose startup stutter.
// [F] lines: one per frame; [S] lines: one-per-second aggregate.
static void FPSTrace_GetWallclock(char* buf, size_t bufSize)
{
	auto now = std::chrono::system_clock::now();
	std::time_t tt = std::chrono::system_clock::to_time_t(now);
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
	std::tm tmv{};
	localtime_r(&tt, &tmv);
	snprintf(buf, bufSize, "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)ms);
}

bool WyPerf_FPSTraceEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.fpstrace", p) > 0)
			return p[0] == '1';
		const char* env = std::getenv("ANDWELLU_FPSTRACE");
		return env && env[0] == '1';
	}();
	return s_enabled;
#else
	static const bool s_enabled = []() {
		const char* env = std::getenv("ANDWELLU_FPSTRACE");
		return env && env[0] == '1';
	}();
	return s_enabled;
#endif
}

bool WyPerf_FPSTraceSleepEnabled()
{
	if (!WyPerf_FPSTraceEnabled())
		return false;
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.fpstrace_sleep", p) > 0)
			return p[0] == '1';
		const char* env = std::getenv("ANDWELLU_FPSTRACE_SLEEP");
		return env && env[0] == '1';
	}();
	return s_enabled;
#else
	static const bool s_enabled = []() {
		const char* env = std::getenv("ANDWELLU_FPSTRACE_SLEEP");
		return env && env[0] == '1';
	}();
	return s_enabled;
#endif
}

static constexpr uint64 kWyFpsTraceMaxBytes = 16ull * 1024ull * 1024ull;
static constexpr size_t kWyFpsTracePendingLimit = 64 * 1024;

using WyFpsTraceState = wy_trace::State;

static WyFpsTraceState& FPSTrace_State()
{
	static WyFpsTraceState s_state;
	return s_state;
}

static std::atomic<bool> g_wyFpsTraceStopped{false};

static FILE* FPSTrace_Open()
{
	if (!WyPerf_FPSTraceEnabled() || g_wyFpsTraceStopped.load(std::memory_order_relaxed))
		return nullptr;
	auto& st = FPSTrace_State();
	std::lock_guard<std::mutex> lk(st.mutex);
	if (st.file)
		return st.file;
	if (st.openFailed)
		return nullptr;
	auto path = ActiveSettings::GetUserDataPath("fps_trace.txt");
	st.file = fopen(path.string().c_str(), "wb"); // per-run file, overwrite, binary so byte budget matches disk
	if (!st.file)
	{
		st.openFailed = true;
		g_wyFpsTraceStopped.store(true, std::memory_order_relaxed);
		cemuLog_log(LogType::Force, "[FPSTrace] open FAILED path={}", path.string());
		return nullptr;
	}
	st.bytes = 0;
	return st.file;
}

static void FPSTrace_ReportStop(bool capped, uint64 bytes, const char* detail)
{
	if (capped)
		cemuLog_log(LogType::Force, "[FPSTrace] capped at {} bytes (limit {})", bytes, kWyFpsTraceMaxBytes);
	else
		cemuLog_log(LogType::Force, "[FPSTrace] I/O error ({}); trace stopped (committed complete bytes {})", detail ? detail : "unknown", bytes);
}

// F16 P0: serialize trace output across threads, keep only whole lines, enforce a hard 8 MiB cap,
// and distinguish budget cap from real I/O failure.
static void WyTraceEmitLine(const std::string& line)
{
	auto& st = FPSTrace_State();
	wy_trace::RealFileOps ops;
	const wy_trace::StopReport report = wy_trace::EmitLine(st, line, kWyFpsTraceMaxBytes, g_wyFpsTraceStopped, ops);
	if (report.report)
		FPSTrace_ReportStop(report.capped, report.bytes, report.detail.c_str());
}

static void WyTraceFlush()
{
	if (!WyPerf_FPSTraceEnabled() || g_wyFpsTraceStopped.load(std::memory_order_relaxed))
		return;
	auto& st = FPSTrace_State();
	wy_trace::RealFileOps ops;
	const wy_trace::StopReport report = wy_trace::Flush(st, g_wyFpsTraceStopped, ops);
	if (report.report)
		FPSTrace_ReportStop(false, report.bytes, "flush failed");
}

static void WyTraceAppend(const char* text, size_t len)
{
	if (!text || len == 0 || g_wyFpsTraceStopped.load(std::memory_order_relaxed))
		return;
	thread_local std::string s_pending;
	thread_local bool s_pendingDropped = false;
	size_t offset = 0;
	while (offset < len)
	{
		const char* nl = (const char*)memchr(text + offset, '\n', len - offset);
		if (!nl)
		{
			if (!s_pendingDropped)
			{
				const size_t chunk = len - offset;
				if (chunk > kWyFpsTracePendingLimit || s_pending.size() + chunk > kWyFpsTracePendingLimit)
				{
					s_pending.clear();
					s_pendingDropped = true;
				}
				else
				{
					s_pending.append(text + offset, chunk);
				}
			}
			return;
		}
		const size_t chunk = (size_t)(nl - (text + offset)) + 1;
		if (!s_pendingDropped)
		{
			if (chunk > kWyFpsTracePendingLimit || s_pending.size() + chunk > kWyFpsTracePendingLimit)
			{
				s_pending.clear();
				s_pendingDropped = true;
			}
			else
			{
				s_pending.append(text + offset, chunk);
			}
		}
		if (s_pendingDropped)
		{
			s_pending.clear();
			s_pendingDropped = false;
			WyTraceEmitLine("[TRUNC] dropped oversize partial record\n");
		}
		else
		{
			WyTraceEmitLine(s_pending);
			s_pending.clear();
		}
		offset += chunk;
	}
}

static void WyTraceVPrintf(const char* fmt, va_list args)
{
	if (!WyPerf_FPSTraceEnabled() || !fmt || g_wyFpsTraceStopped.load(std::memory_order_relaxed))
		return;
	va_list args2;
	va_copy(args2, args);
	const int need = vsnprintf(nullptr, 0, fmt, args);
	if (need <= 0)
	{
		va_end(args2);
		return;
	}
	std::string chunk;
	chunk.resize((size_t)need + 1);
	vsnprintf(chunk.data(), chunk.size(), fmt, args2);
	va_end(args2);
	WyTraceAppend(chunk.data(), (size_t)need);
}

static void WyTracePrintf(FILE* f, const char* fmt, ...)
{
	(void)f;
	if (!WyPerf_FPSTraceEnabled() || !fmt || g_wyFpsTraceStopped.load(std::memory_order_relaxed))
		return;
	va_list args;
	va_start(args, fmt);
	WyTraceVPrintf(fmt, args);
	va_end(args);
}

void WyPerf_FPSTracePrintf(const char* fmt, ...)
{
	if (!WyPerf_FPSTraceEnabled() || !fmt || g_wyFpsTraceStopped.load(std::memory_order_relaxed))
		return;
	va_list args;
	va_start(args, fmt);
	WyTraceVPrintf(fmt, args);
	va_end(args);
}

static void WyTracePuts(FILE* f, const char* text)
{
	(void)f;
	if (!WyPerf_FPSTraceEnabled() || !text || g_wyFpsTraceStopped.load(std::memory_order_relaxed))
		return;
	WyTraceAppend(text, strlen(text));
}

// OE349o86: video decode delivery probe. Called from the H264 decode backend on
// every codec output frame (tag 1) and every guest delivery (tag 2/3). The
// intervals between tag-2 lines are the true cadence of the CG movie texture
// updates; seconds-scale gaps there mean the decode/delivery layer stalled
// while the renderer kept presenting.
// OE354: the trace file lives on /sdcard (FUSE), and these probes are called from
// inside guest execution. A blocking write therefore looks exactly like the guest
// itself stalling, which is what the CG start hitch has been blamed on for days.
// Measure the I/O cost so the two can be told apart.
std::atomic<uint64> g_traceIoNames{0};
std::atomic<uint32> g_traceIoCalls{0};
std::atomic<uint32> g_traceIoMaxMs{0};

static inline void FPSTrace_AccountIo(std::chrono::steady_clock::time_point t0)
{
	uint64 ns = (uint64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
	g_traceIoNames.fetch_add(ns, std::memory_order_relaxed);
	g_traceIoCalls.fetch_add(1, std::memory_order_relaxed);
	uint32 ms = (uint32)(ns / 1000000);
	uint32 prev = g_traceIoMaxMs.load(std::memory_order_relaxed);
	while (ms > prev && !g_traceIoMaxMs.compare_exchange_weak(prev, ms, std::memory_order_relaxed)) {}
}

void FPSTrace_VideoEvent(uint32 tag, uint32 a, uint32 b, uint32 c)
{
	if (!WyPerf_FPSTraceEnabled())
		return;
	FILE* f = FPSTrace_Open();
	if (!f)
		return;
	char tbuf[32];
	FPSTrace_GetWallclock(tbuf, sizeof(tbuf));
	auto t0 = std::chrono::steady_clock::now();
	WyTracePrintf(f, "[V] %s tag=%u a=%u b=%u c=%u\n", tbuf, tag, a, b, c);
	FPSTrace_AccountIo(t0);
}

// F16 P0: tag-9 guest-sleep probe is separately gated and bounded to 64 lines/s when explicitly enabled.
void FPSTrace_SleepEvent(uint32 ticks, uint32 lr, uint32 threadPtr)
{
	if (!WyPerf_FPSTraceSleepEnabled())
		return;
	static std::mutex s_rateMutex;
	static uint64 s_rateSec = ~0ull;
	static uint32 s_rateCount = 0;
	static uint32 s_rateDropped = 0;
	bool l_emit = false;
	uint32 l_summaryDrop = 0;
	{
		std::lock_guard<std::mutex> lk(s_rateMutex);
		const uint64 nowSec = (uint64)std::chrono::duration_cast<std::chrono::seconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		if (nowSec != s_rateSec)
		{
			l_summaryDrop = s_rateDropped;
			s_rateSec = nowSec;
			s_rateCount = 0;
			s_rateDropped = 0;
		}
		if (s_rateCount < 64)
		{
			s_rateCount++;
			l_emit = true;
		}
		else
		{
			s_rateDropped++;
		}
	}
	if (l_summaryDrop != 0)
		FPSTrace_VideoEvent(40, l_summaryDrop, 0, 0);
	if (l_emit)
		FPSTrace_VideoEvent(9, ticks, lr, threadPtr);
}

// OE397: S1(b) opt-in GX2DrawDone read-only attribution (debug.andwellu.ddprof=1, default off).
// Main thread records absolute raw TSC at entry/emit/flush/wait; CP thread records absolute TSC at
// IT_HLE_SYNC_ASYNC_OPERATIONS arrival/leave; TCL records the CP-side EOP retirement-marker TSC.
// All fields are written only when the opt-in property is enabled; default path is untouched.
static constexpr uint32 kWyDdProfRing = 64;
struct WyDdProfRec
{
	std::atomic<uint64> entryTsc{0};
	std::atomic<uint64> emitTsc{0};
	std::atomic<uint64> flushStartTsc{0};
	std::atomic<uint64> flushEndTsc{0};
	std::atomic<uint64> waitStartTsc{0};
	std::atomic<uint64> syncTsc{0};
	std::atomic<uint64> syncDoneTsc{0};
	std::atomic<uint64> rdTsc{0};
	std::atomic<uint64> qTsc{0};
	std::atomic<uint32> rdPending{0};
	std::atomic<uint32> qPending{0};
	std::atomic<uint32> caller{0};
	std::atomic<uint32> core{0};
	std::atomic<uint32> cpSeq{0xFFFFFFFFu};
	std::atomic<uint32> cpSeen{0};
	std::atomic<uint32> frameId{0};
};
static WyDdProfRec s_wyDdRecs[kWyDdProfRing];
static std::atomic<uint32> s_wyDdEmitSeq{0};
static std::atomic<uint32> s_wyDdCpSeq{0};
// Buffer [DDC] lines in memory and emit once per frame from FPSTrace_RecordFrame to avoid
// per-call FUSE/trace I/O inside GX2DrawDone (keeps probe perturbation in the noise band).
static constexpr uint32 kWyDdPendingMax = 32;
static char s_wyDdPending[kWyDdPendingMax][1024];
static uint32 s_wyDdPendingN = 0;
static inline uint64 WyDdDelta(uint64 a, uint64 b) { return a >= b ? (a - b) : 0; }

uint32 WyPerf_DrawDoneProfOnEmit(uint64 entryTsc, uint64 emitTsc, uint32 caller, uint32 core)
{
	const uint32 seq = s_wyDdEmitSeq.fetch_add(1, std::memory_order_relaxed);
	WyDdProfRec& r = s_wyDdRecs[seq & (kWyDdProfRing - 1)];
	r.entryTsc.store(entryTsc, std::memory_order_relaxed);
	r.emitTsc.store(emitTsc, std::memory_order_relaxed);
	r.caller.store(caller, std::memory_order_relaxed);
	r.core.store(core, std::memory_order_relaxed);
	r.frameId.store(WyPerf_FrameCorrCurrentFrameId(), std::memory_order_relaxed);
	r.flushStartTsc.store(0, std::memory_order_relaxed);
	r.flushEndTsc.store(0, std::memory_order_relaxed);
	r.waitStartTsc.store(0, std::memory_order_relaxed);
	r.syncTsc.store(0, std::memory_order_relaxed);
	r.syncDoneTsc.store(0, std::memory_order_relaxed);
	r.rdTsc.store(0, std::memory_order_relaxed);
	r.qTsc.store(0, std::memory_order_relaxed);
	r.rdPending.store(0, std::memory_order_relaxed);
	r.qPending.store(0, std::memory_order_relaxed);
	r.cpSeq.store(0xFFFFFFFFu, std::memory_order_relaxed);
	r.cpSeen.store(0, std::memory_order_release);
	return seq;
}

void WyPerf_DrawDoneProfMarkFlushStart(uint32 seq, uint64 tsc)
{
	s_wyDdRecs[seq & (kWyDdProfRing - 1)].flushStartTsc.store(tsc, std::memory_order_relaxed);
}

void WyPerf_DrawDoneProfMarkFlushEnd(uint32 seq, uint64 tsc)
{
	s_wyDdRecs[seq & (kWyDdProfRing - 1)].flushEndTsc.store(tsc, std::memory_order_relaxed);
}

void WyPerf_DrawDoneProfMarkWaitStart(uint32 seq, uint64 tsc)
{
	s_wyDdRecs[seq & (kWyDdProfRing - 1)].waitStartTsc.store(tsc, std::memory_order_relaxed);
}

uint32 WyPerf_DrawDoneProfCpSyncBegin(uint32 rdPending, uint32 qPending)
{
	const uint32 seq = s_wyDdCpSeq.fetch_add(1, std::memory_order_relaxed);
	WyDdProfRec& r = s_wyDdRecs[seq & (kWyDdProfRing - 1)];
	r.rdPending.store(rdPending, std::memory_order_relaxed);
	r.qPending.store(qPending, std::memory_order_relaxed);
	r.cpSeq.store(seq, std::memory_order_relaxed);
	r.syncTsc.store(PPCTimer_getRawTsc(), std::memory_order_relaxed);
	r.cpSeen.store(1, std::memory_order_release);
	return seq;
}

void WyPerf_DrawDoneProfCpSyncEnd(uint32 cpSeq, uint64 rdTsc, uint64 qTsc)
{
	WyDdProfRec& r = s_wyDdRecs[cpSeq & (kWyDdProfRing - 1)];
	r.rdTsc.store(rdTsc, std::memory_order_relaxed);
	r.qTsc.store(qTsc, std::memory_order_relaxed);
	r.syncDoneTsc.store(PPCTimer_getRawTsc(), std::memory_order_release);
}

void WyPerf_DrawDoneProfFinish(uint32 seq, uint64 waitEndTsc, uint64 tsWait, uint64 eopTsc)
{
	WyDdProfRec& r = s_wyDdRecs[seq & (kWyDdProfRing - 1)];
	const uint64 entryTsc = r.entryTsc.load(std::memory_order_relaxed);
	const uint64 emitTsc = r.emitTsc.load(std::memory_order_relaxed);
	const uint64 flushStartTsc = r.flushStartTsc.load(std::memory_order_relaxed);
	const uint64 flushEndTsc = r.flushEndTsc.load(std::memory_order_relaxed);
	const uint64 waitStartTsc = r.waitStartTsc.load(std::memory_order_relaxed);
	const uint32 cpSeen = r.cpSeen.load(std::memory_order_acquire);
	const uint32 cpSeq = r.cpSeq.load(std::memory_order_acquire);
	const uint64 syncTsc = r.syncTsc.load(std::memory_order_acquire);
	const uint64 syncDoneTsc = r.syncDoneTsc.load(std::memory_order_acquire);
	const uint64 rdTsc = r.rdTsc.load(std::memory_order_acquire);
	const uint64 qTsc = r.qTsc.load(std::memory_order_acquire);
	const uint32 rdPending = r.rdPending.load(std::memory_order_acquire);
	const uint32 qPending = r.qPending.load(std::memory_order_acquire);
	const uint32 caller = r.caller.load(std::memory_order_relaxed);
	const uint32 core = r.core.load(std::memory_order_relaxed);
	const uint32 ddFrameId = r.frameId.load(std::memory_order_relaxed);
	const bool linked = (cpSeen != 0) && (cpSeq == seq) && (syncTsc != 0) && (syncDoneTsc != 0) && (eopTsc != 0) && (waitStartTsc != 0) && (waitEndTsc != 0);
	const uint64 preTsc = WyDdDelta(waitStartTsc, entryTsc);
	const uint64 flushTsc = WyDdDelta(flushEndTsc, flushStartTsc);
	const uint64 waitTsc = WyDdDelta(waitEndTsc, waitStartTsc);
	const uint64 catchTsc = linked ? WyDdDelta(syncTsc, waitStartTsc) : 0;
	const uint64 gpuFenceTsc = linked ? (rdTsc + qTsc) : 0;
	const uint64 tailTsc = linked ? WyDdDelta(waitEndTsc, syncDoneTsc) : 0;
	const char* cls = "unk";
	uint32 clsId = 3; // 0=cp 1=gpu 2=other 3=unknown
	if (linked)
	{
		if (gpuFenceTsc > 0 && gpuFenceTsc > catchTsc && gpuFenceTsc >= tailTsc)
		{
			cls = "gpu"; clsId = 1;
		}
		else if (catchTsc >= tailTsc)
		{
			cls = "cp"; clsId = 0;
		}
		else
		{
			cls = "oth"; clsId = 2;
		}
	}
	performanceMonitor.wyDdCalls.fetch_add(1, std::memory_order_relaxed);
	if (rdPending != 0 || qPending != 0)
		performanceMonitor.wyDdFullActive.fetch_add(1, std::memory_order_relaxed);
	else
		performanceMonitor.wyDdFullEmpty.fetch_add(1, std::memory_order_relaxed);
	if (clsId == 0) performanceMonitor.wyDdClassCp.fetch_add(1, std::memory_order_relaxed);
	else if (clsId == 1) performanceMonitor.wyDdClassGpu.fetch_add(1, std::memory_order_relaxed);
	else if (clsId == 2) performanceMonitor.wyDdClassOther.fetch_add(1, std::memory_order_relaxed);
	else performanceMonitor.wyDdUnknown.fetch_add(1, std::memory_order_relaxed);
	performanceMonitor.wyDdPreTsc.fetch_add(preTsc, std::memory_order_relaxed);
	performanceMonitor.wyDdFlushTsc.fetch_add(flushTsc, std::memory_order_relaxed);
	performanceMonitor.wyDdWaitTsc.fetch_add(waitTsc, std::memory_order_relaxed);
	performanceMonitor.wyDdCatchTsc.fetch_add(catchTsc, std::memory_order_relaxed);
	performanceMonitor.wyDdGpuFenceTsc.fetch_add(gpuFenceTsc, std::memory_order_relaxed);
	performanceMonitor.wyDdRdTsc.fetch_add(rdTsc, std::memory_order_relaxed);
	performanceMonitor.wyDdQTsc.fetch_add(qTsc, std::memory_order_relaxed);
	performanceMonitor.wyDdTailTsc.fetch_add(tailTsc, std::memory_order_relaxed);
	char tbuf[32];
	FPSTrace_GetWallclock(tbuf, sizeof(tbuf));
	const auto toUs = [](uint64 tsc) { return (double)PPCTimer_tscToMicroseconds(tsc); };
	if (s_wyDdPendingN < kWyDdPendingMax)
	{
		char* dst = s_wyDdPending[s_wyDdPendingN];
		const int n = snprintf(dst, sizeof(s_wyDdPending[0]), "[DDC] %s frame=%u seq=%u caller=%u core=%u entry=%llu emit=%llu flushSt=%llu flushEn=%llu waitSt=%llu waitEn=%llu sync=%llu syncDone=%llu eop=%llu tsWait=%llu rdP=%u qP=%u preUs=%.1f flushUs=%.1f waitUs=%.1f catchUs=%.1f gpuFenceUs=%.1f rdUs=%.1f qUs=%.1f tailUs=%.1f cls=%s\n",
			tbuf, ddFrameId, seq, caller, core,
			(unsigned long long)entryTsc, (unsigned long long)emitTsc,
			(unsigned long long)flushStartTsc, (unsigned long long)flushEndTsc,
			(unsigned long long)waitStartTsc, (unsigned long long)waitEndTsc,
			(unsigned long long)syncTsc, (unsigned long long)syncDoneTsc,
			(unsigned long long)eopTsc, (unsigned long long)tsWait,
			rdPending, qPending,
			toUs(preTsc), toUs(flushTsc), toUs(waitTsc), toUs(catchTsc), toUs(gpuFenceTsc),
			toUs(rdTsc), toUs(qTsc), toUs(tailTsc), cls);
		if (n > 0 && (size_t)n < sizeof(s_wyDdPending[0]) && dst[n - 1] == '\n')
			s_wyDdPendingN++;
	}
}

// OE398: S1(a) same-frame correlation probe (debug.andwellu.framecorr=1, default off).
// All CPU-side stamps are raw TSC in one clock domain; Vulkan GPU timestamps are raw GPU ticks with
// timestampPeriod (a separate clock domain, only duration is comparable; absolute GPU-present offset is unknown).
static constexpr uint32 kWyFcRing = 32;
struct WyFcSlot
{
	uint32 id = 0;
	uint64 buildStartTsc = 0; // previous swap exit (post cleanup/frameBegin)
	uint64 entryTsc = 0;      // this frame's LatteRenderTarget swap entry
	uint64 exitTsc = 0;       // this frame's swap exit (after post cleanup)
	uint32 submitCnt = 0;
	uint32 submitCmd = 0;
	uint64 submitTsc = 0;
	uint32 presCnt = 0;
	uint32 presId = 0;
	uint64 presTsc = 0;
	uint32 gpuSeen = 0;
	uint32 gpuCmd = 0;
	uint64 gpuStartTick = 0;
	uint64 gpuEndTick = 0;
	double gpuPeriodNs = 0.0;
	uint64 gpuObservedTsc = 0;
	uint64 gpuAllNs = 0;
	uint32 gpuAllCnt = 0;
	uint64 vsyncSt = 0, vsyncEn = 0;
	uint32 vsyncCnt = 0;
	uint64 flipSt = 0, flipEn = 0;
	uint32 flipCnt = 0;
	uint64 drawWaitTsc = 0;
	uint32 drawWaitCnt = 0;
	uint64 cpIdleTsc = 0;
	uint32 cpIdleCnt = 0;
	uint64 coreWaitTsc[3] = { 0, 0, 0 };
	uint32 coreWaitCnt[3] = { 0, 0, 0 };
	uint64 coreLastEnd[3] = { 0, 0, 0 };
	uint32 coreLastCat[3] = { 0, 0, 0 };
	uint32 presWaitCnt = 0;
	uint64 presWaitSt = 0, presWaitEn = 0;
	sint32 presWaitResult = 0;
};
static WyFcSlot s_wyFcSlots[kWyFcRing];
static std::atomic<uint32> s_wyFcActiveId{0};
static std::mutex s_wyFcMutex;
static uint32 s_wyFcCmdFrame[64]{};
static uint32 s_wyFcPresentFrame[64]{};
static constexpr uint32 kWyFcPendingMax = 16;
static char s_wyFcPending[kWyFcPendingMax][256];
static uint32 s_wyFcPendingN = 0;

uint32 WyPerf_FrameCorrCurrentFrameId()
{
	if (!WyPerf_FrameCorrEnabled())
		return 0;
	return s_wyFcActiveId.load(std::memory_order_relaxed);
}

void WyPerf_FrameCorrOnSwapEntry(uint64 entryTsc)
{
	if (!WyPerf_FrameCorrEnabled())
		return;
	std::lock_guard<std::mutex> lk(s_wyFcMutex);
	const uint32 id = s_wyFcActiveId.load(std::memory_order_relaxed);
	WyFcSlot& s = s_wyFcSlots[id & (kWyFcRing - 1)];
	if (s.id != id)
	{
		s = WyFcSlot();
		s.id = id;
	}
	s.entryTsc = entryTsc;
}

void WyPerf_FrameCorrOnSwapExit(uint64 exitTsc)
{
	if (!WyPerf_FrameCorrEnabled())
		return;
	std::lock_guard<std::mutex> lk(s_wyFcMutex);
	const uint32 id = s_wyFcActiveId.load(std::memory_order_relaxed);
	WyFcSlot& s = s_wyFcSlots[id & (kWyFcRing - 1)];
	if (s.id == id)
		s.exitTsc = exitTsc;
	const uint32 nextId = id + 1;
	s_wyFcActiveId.store(nextId, std::memory_order_relaxed);
	WyFcSlot& ns = s_wyFcSlots[nextId & (kWyFcRing - 1)];
	ns = WyFcSlot();
	ns.id = nextId;
	ns.buildStartTsc = exitTsc;
}

void WyPerf_FrameCorrNoteWait(uint32 cat, uint64 startTsc, uint64 endTsc, uint32 core)
{
	if (!WyPerf_FrameCorrEnabled() || endTsc <= startTsc)
		return;
	std::lock_guard<std::mutex> lk(s_wyFcMutex);
	const uint32 id = s_wyFcActiveId.load(std::memory_order_relaxed);
	WyFcSlot& s = s_wyFcSlots[id & (kWyFcRing - 1)];
	if (s.id != id)
		return;
	const uint64 d = endTsc - startTsc;
	if (cat == 8)
	{
		s.cpIdleTsc += d; s.cpIdleCnt++;
	}
	else if (core < 3)
	{
		s.coreWaitTsc[core] += d; s.coreWaitCnt[core]++;
		s.coreLastEnd[core] = endTsc; s.coreLastCat[core] = cat;
	}
	if (cat == 1) { s.vsyncSt = startTsc; s.vsyncEn = endTsc; s.vsyncCnt++; }
	else if (cat == 0) { s.flipSt = startTsc; s.flipEn = endTsc; s.flipCnt++; }
	else if (cat == 2) { s.drawWaitTsc += d; s.drawWaitCnt++; }
}

void WyPerf_FrameCorrOnVulkanSubmit(uint32 cmdBufIndex, uint64 tsc)
{
	if (!WyPerf_FrameCorrEnabled())
		return;
	std::lock_guard<std::mutex> lk(s_wyFcMutex);
	const uint32 id = s_wyFcActiveId.load(std::memory_order_relaxed);
	s_wyFcCmdFrame[cmdBufIndex & 63] = id;
	WyFcSlot& s = s_wyFcSlots[id & (kWyFcRing - 1)];
	if (s.id != id)
		return;
	s.submitCnt++;
	s.submitCmd = cmdBufIndex;
	s.submitTsc = tsc;
}

void WyPerf_FrameCorrOnGpuFinished(uint32 cmdBufIndex, uint64 startTick, uint64 endTick, double periodNs, uint64 observedTsc)
{
	if (!WyPerf_FrameCorrEnabled())
		return;
	std::lock_guard<std::mutex> lk(s_wyFcMutex);
	const uint32 fid = s_wyFcCmdFrame[cmdBufIndex & 63];
	WyFcSlot& s = s_wyFcSlots[fid & (kWyFcRing - 1)];
	if (s.id != fid)
		return;
	if (endTick > startTick && periodNs > 0.0)
	{
		// Sum GPU execution time of every command buffer recorded for this frame (the final
		// present submit is usually only a small copy/blit; heavy draws are in earlier submits).
		s.gpuAllNs += (uint64)((double)(endTick - startTick) * periodNs + 0.5);
		s.gpuAllCnt++;
	}
	if (s.submitCmd != cmdBufIndex)
		return; // only the frame's latest submit (present command buffer) is the present-chain anchor
	s.gpuSeen = 1;
	s.gpuCmd = cmdBufIndex;
	s.gpuStartTick = startTick;
	s.gpuEndTick = endTick;
	s.gpuPeriodNs = periodNs;
	s.gpuObservedTsc = observedTsc;
}

void WyPerf_FrameCorrNotePresentWait(uint32 targetPresentId, uint64 startTsc, uint64 endTsc, sint32 result)
{
	if (!WyPerf_FrameCorrEnabled())
		return;
	std::lock_guard<std::mutex> lk(s_wyFcMutex);
	const uint32 fid = s_wyFcPresentFrame[targetPresentId & 63];
	WyFcSlot& s = s_wyFcSlots[fid & (kWyFcRing - 1)];
	if (s.id == fid)
	{
		s.presWaitCnt++;
		s.presWaitSt = startTsc;
		s.presWaitEn = endTsc;
		s.presWaitResult = result;
	}
	if (s_wyFcPendingN < kWyFcPendingMax)
	{
		char* dst = s_wyFcPending[s_wyFcPendingN];
		const int n = snprintf(dst, sizeof(s_wyFcPending[0]), "[PW] targetPresId=%u targetFrame=%u st=%llu en=%llu durUs=%.1f result=%d actualPresent=unknown\n",
			targetPresentId, fid, (unsigned long long)startTsc, (unsigned long long)endTsc,
			(double)PPCTimer_tscToMicroseconds(endTsc >= startTsc ? endTsc - startTsc : 0), (int)result);
		if (n > 0 && (size_t)n < sizeof(s_wyFcPending[0]) && dst[n - 1] == '\n')
			s_wyFcPendingN++;
	}
}

void WyPerf_FrameCorrNotePresent(uint64 tsc, uint32 presentId)
{
	if (!WyPerf_FrameCorrEnabled())
		return;
	std::lock_guard<std::mutex> lk(s_wyFcMutex);
	const uint32 id = s_wyFcActiveId.load(std::memory_order_relaxed);
	s_wyFcPresentFrame[presentId & 63] = id;
	WyFcSlot& s = s_wyFcSlots[id & (kWyFcRing - 1)];
	if (s.id != id)
		return;
	s.presCnt++;
	s.presId = presentId;
	s.presTsc = tsc;
}

#if defined(ANDWELLU_ENABLE_JITMAP_DIAG) && ANDWELLU_ENABLE_JITMAP_DIAG && defined(__ANDROID__)
// OE399: one-shot jitmap diagnostic, triggered at a frame boundary when debug.andwellu.jitmap=1.
// Compiled out entirely unless the diagnostic build flag is enabled; default builds have zero overhead.
static void WyPerf_JitMapDiagOnFrameBoundary(FILE* f, uint64_t frameId, const char* tbuf)
{
	static bool s_done = false;
	if (s_done)
		return;
	char p[PROP_VALUE_MAX] = { 0 };
	if (__system_property_get("debug.andwellu.jitmap", p) <= 0 || p[0] != '1')
		return;
	s_done = true;
	auto mapPath = ActiveSettings::GetUserDataPath("jit_map.txt");
	auto codePath = ActiveSettings::GetUserDataPath("jit_code.bin");
	const auto t0 = std::chrono::steady_clock::now();
	PPCRecompilerJitMapStats st{};
	const bool ok = PPCRecompiler_debugDumpJitMap(mapPath.string().c_str(), codePath.string().c_str(), &st);
	const double dumpMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	WyTracePrintf(f, "[JITMAP] %s frame=%llu ok=%u funcs=%u jumps=%u codeBytes=%llu writeErr=%u dumpMs=%.1f\n",
		tbuf, (unsigned long long)frameId, ok ? 1u : 0u, st.functionCount, st.jumpCount,
		(unsigned long long)st.codeBytes, st.writeErrors, dumpMs);
}
#endif

static void FPSTrace_RecordFrame()
{
	WyPerf_B1ShadowNoteFrame();
	FILE* f = FPSTrace_Open();
	static uint64 s_frameId = 0;
	char tbuf[32];
	FPSTrace_GetWallclock(tbuf, sizeof(tbuf));
	double ftMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_frameTime.getPreviousFrameValue()) / 1000.0;
	double idleMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_idleTime.getPreviousFrameValue()) / 1000.0;
	double fenceMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_fenceTime.getPreviousFrameValue()) / 1000.0;
	double shdMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_shaderCreate.getPreviousFrameValue()) / 1000.0;
	double asyncMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_waitForAsync.getPreviousFrameValue()) / 1000.0;
	double dcCpuMs = PPCTimer_tscToMicroseconds(performanceMonitor.gpuTime_dcSubmitCpu.getPreviousFrameValue()) / 1000.0;
	// OE349o79: per-frame dropped drawcalls, split by reason
	const uint32 skTot = performanceMonitor.wySkTot; performanceMonitor.wySkTot = 0;
	const uint32 skPipe = performanceMonitor.wySkPipe; performanceMonitor.wySkPipe = 0;
	const uint32 skRast = performanceMonitor.wySkRast; performanceMonitor.wySkRast = 0;
	const uint32 skNoRT = performanceMonitor.wySkNoRT; performanceMonitor.wySkNoRT = 0;
	performanceMonitor.wySkSecTot += skTot; performanceMonitor.wySkSecPipe += skPipe;
	performanceMonitor.wySkSecRast += skRast; performanceMonitor.wySkSecNoRT += skNoRT;
	// OE349o80: per-frame precise split; anomaly = any channel changed vs previous frame
	uint32 kN = performanceMonitor.wyK0N; performanceMonitor.wyK0N = 0;
	uint64 kV = performanceMonitor.wyK0V; performanceMonitor.wyK0V = 0;
	uint32 k1 = performanceMonitor.wyK1N; performanceMonitor.wyK1N = 0;
	uint32 k2 = performanceMonitor.wyK2N; performanceMonitor.wyK2N = 0;
	uint32 sp5 = performanceMonitor.wySp5; performanceMonitor.wySp5 = 0;
	uint32 sp8 = performanceMonitor.wySp8; performanceMonitor.wySp8 = 0;
	uint32 frs = performanceMonitor.wyFrSame; performanceMonitor.wyFrSame = 0;
	uint32 frf = performanceMonitor.wyFrForced; performanceMonitor.wyFrForced = 0;
	// OE349o81: pull the positive accounting
	const uint32 pfDc = performanceMonitor.wyPfDc; performanceMonitor.wyPfDc = 0;
	const uint64 pfVx = performanceMonitor.wyPfVtx; performanceMonitor.wyPfVtx = 0;
	const uint32 pfN = performanceMonitor.wyPfFN;
	const uint32 pfO = performanceMonitor.wyPfFOvf; performanceMonitor.wyPfFOvf = 0;
	static uint64 pfSum = 0; pfSum += pfDc;
	static uint32 pKN=0xFFFFFFFF, pK1=0xFFFFFFFF, pK2=0xFFFFFFFF, pS5=0xFFFFFFFF, pS8=0xFFFFFFFF, pFS=0xFFFFFFFF, pFF=0xFFFFFFFF;
	static uint64 pKV=0xFFFFFFFFFFFFFFFFull;
	const bool wyAnom = (kN!=pKN)||(kV!=pKV)||(k1!=pK1)||(k2!=pK2)||(sp5!=pS5)||(sp8!=pS8)||(frs!=pFS)||(frf!=pFF);
	WyTracePrintf(f, "[F] %s frame=%llu ft=%.2f idle=%.2f fence=%.2f shd=%.2f async=%.2f dcCpu=%.2f sk=%u skPipe=%u skRast=%u skNoRT=%u kN=%u kV=%llu k1=%u k2=%u sp5=%u sp8=%u frS=%u frF=%u dc=%u vtx=%llu nF=%u ovf=%u\n",
		tbuf, (unsigned long long)s_frameId, ftMs, idleMs, fenceMs, shdMs, asyncMs, dcCpuMs, skTot, skPipe, skRast, skNoRT,
		kN, (unsigned long long)kV, k1, k2, sp5, sp8, frs, frf, pfDc, (unsigned long long)pfVx, pfN, pfO);
	// OE378: full wall-clock frame + swap stage breakdown (gated by debug.andwellu.wallprof=1)
	if (WyPerf_WallProfEnabled())
	{
		const auto wyMs = [](uint64 tsc) { return PPCTimer_tscToMicroseconds(tsc) / 1000.0; };
		const auto wyCpuMs = [](uint64 ns) -> double { return (ns == kWyCpuNsInvalid) ? -1.0 : (ns / 1000000.0); };
		WyTracePrintf(f, "[W] %s frame=%llu wall=%.2f log=%.2f swp=%.2f sAcq=%.2f sSub=%.2f sFnc=%.2f sWAv=%.2f sPrs=%.2f sPW=%.2f post=%.2f tCpu=%.2f cpCpu=%.2f swpCnt=%u\n",
			tbuf, (unsigned long long)s_frameId, wyMs(performanceMonitor.wyFramePeriodTsc),
			wyMs(performanceMonitor.wyFrameLogTsc), wyMs(performanceMonitor.wySwapTotalTsc),
			wyMs(performanceMonitor.wySwapAcquireTsc), wyMs(performanceMonitor.wySwapSubmitTsc),
			wyMs(performanceMonitor.wySwapFenceTsc), wyMs(performanceMonitor.wySwapWaitAvailTsc),
			wyMs(performanceMonitor.wySwapPresentTsc), wyMs(performanceMonitor.wySwapPresentWaitTsc),
			wyMs(performanceMonitor.wyFramePostTsc),
			wyCpuMs(performanceMonitor.wyFrameCpuNs), wyCpuMs(performanceMonitor.wyFrameCpCpuNs),
			performanceMonitor.wySwapCnt);
	}
	// C1: per-frame actual CP thread CPU time from CLOCK_THREAD_CPUTIME_ID (cmdstats only)
	if (WyCmdStatsEnabled())
	{
		static uint64 s_lastCpCpuTotal = 0;
		const uint64 l_cur = performanceMonitor.c1CpThrCpuTotalNs.load(std::memory_order_relaxed);
		const double l_dMs = (s_lastCpCpuTotal != 0 && l_cur >= s_lastCpCpuTotal) ? (double)(l_cur - s_lastCpCpuTotal) / 1000000.0 : 0.0;
		s_lastCpCpuTotal = l_cur;
		WyTracePrintf(f, "[C1] %s frame=%llu cpThrCpuMs=%.3f\n", tbuf, (unsigned long long)s_frameId, l_dMs);
	}
	// OE395: opt-in per-frame wait attribution + first 10 frames of coarse interval trace
	if (WyPerf_WaitProfEnabled())
	{
		static uint64 s_lastWaitTsc[9]{};
		static uint32 s_lastWaitCnt[9]{};
		static uint64 s_lastIdleTsc[3]{};
		static uint32 s_lastIdleCnt[3]{};
		static uint32 s_waitFrame = 0;
		const auto toMs = [](uint64 tsc) { return (double)PPCTimer_tscToMicroseconds(tsc) / 1000.0; };
		WyTracePrintf(f, "[WP] %s frame=%u", tbuf, s_waitFrame);
		for (uint32 c = 0; c < 9; ++c)
		{
			const uint64 curT = performanceMonitor.wyWaitTsc[c].load(std::memory_order_relaxed);
			const uint32 curN = performanceMonitor.wyWaitCnt[c].load(std::memory_order_relaxed);
			const uint64 dT = curT - s_lastWaitTsc[c];
			const uint32 dN = curN - s_lastWaitCnt[c];
			WyTracePrintf(f, " c%u=%u/%.2f", c, dN, toMs(dT));
			s_lastWaitTsc[c] = curT; s_lastWaitCnt[c] = curN;
		}
		WyTracePrintf(f, " idle=");
		for (uint32 c = 0; c < 3; ++c)
		{
			const uint64 curT = performanceMonitor.wyWaitCoreIdleTsc[c].load(std::memory_order_relaxed);
			const uint32 curN = performanceMonitor.wyWaitCoreIdleCnt[c].load(std::memory_order_relaxed);
			WyTracePrintf(f, "C%u:%u/%.2f ", c, curN - s_lastIdleCnt[c], toMs(curT - s_lastIdleTsc[c]));
			s_lastIdleTsc[c] = curT; s_lastIdleCnt[c] = curN;
		}
		WyTracePrintf(f, "drop=%llu\n", (unsigned long long)performanceMonitor.wyWaitDropped.load(std::memory_order_relaxed));
		{
			static uint64 s_prevC1CpuNs = 0, s_prevC1WallNs = 0;
			const uint32 n8 = std::min<uint32>(s_wyC8DurIdx.exchange(0, std::memory_order_relaxed), 4);
			const uint32 n2 = std::min<uint32>(s_wyC2DurIdx.exchange(0, std::memory_order_relaxed), 4);
			const uint64 curC1Cpu = s_wyC1CpuNs.load(std::memory_order_relaxed);
			const uint64 curC1Wall = s_wyC1WallNs.load(std::memory_order_relaxed);
			const double c1CpuMs = (s_prevC1CpuNs && curC1Cpu >= s_prevC1CpuNs) ? (double)(curC1Cpu - s_prevC1CpuNs) / 1e6 : 0.0;
			const double c1WallMs = (s_prevC1WallNs && curC1Wall >= s_prevC1WallNs) ? (double)(curC1Wall - s_prevC1WallNs) / 1e6 : 0.0;
			s_prevC1CpuNs = curC1Cpu; s_prevC1WallNs = curC1Wall;
			const double c6MaxMs = toMs(s_wyC6MaxTsc.exchange(0, std::memory_order_relaxed));
			WyTracePrintf(f, "[C1D] %s frame=%u c1Cpu=%.2f c1Wall=%.2f c1Core=%d cpCore=%d c6Max=%.2f c8=[",
				tbuf, s_waitFrame, c1CpuMs, c1WallMs,
				s_wyC1LastCpu.load(std::memory_order_relaxed),
				s_wyCpLastCpu.load(std::memory_order_relaxed),
				c6MaxMs);
			for (uint32 i = 0; i < n8; ++i)
				WyTracePrintf(f, "%s%.2f", i ? "," : "", toMs(s_wyC8DursTsc[i].exchange(0, std::memory_order_relaxed)));
			WyTracePrintf(f, "] c2=[");
			for (uint32 i = 0; i < n2; ++i)
				WyTracePrintf(f, "%s%.2f", i ? "," : "", toMs(s_wyC2DursTsc[i].exchange(0, std::memory_order_relaxed)));
			WyTracePrintf(f, "]\n");
		}
		{
			static uint64 s_lastC1Tsc[9]{};
			static uint32 s_lastC1Cnt[9]{};
			WyTracePrintf(f, "[WPC] %s frame=%u core1", tbuf, s_waitFrame);
			for (uint32 c = 0; c < 9; ++c)
			{
				const uint64 curT = performanceMonitor.wyWaitCoreTsc[1][c].load(std::memory_order_relaxed);
				const uint32 curN = performanceMonitor.wyWaitCoreCnt[1][c].load(std::memory_order_relaxed);
				WyTracePrintf(f, " c%u=%u/%.2f", c, curN - s_lastC1Cnt[c], toMs(curT - s_lastC1Tsc[c]));
				s_lastC1Tsc[c] = curT; s_lastC1Cnt[c] = curN;
			}
			WyTracePrintf(f, "\n");
		}
		if (s_waitFrame < 10)
		{
			uint32 written = s_wyWaitEventWritten.load(std::memory_order_relaxed);
			if (written > kWyWaitEventMax) written = kWyWaitEventMax;
			for (uint32 i = s_wyWaitPrintedEvents; i < written; ++i)
			{
				const WyWaitEventRec& e = s_wyWaitEvents[i];
				WyTracePrintf(f, "[WG] f=%u cat=%u core=%u st=%llu en=%llu durUs=%.1f\n",
					s_waitFrame, e.cat, e.core, (unsigned long long)e.startTsc, (unsigned long long)e.endTsc,
					toMs(e.endTsc - e.startTsc) * 1000.0);
			}
			if (written > s_wyWaitPrintedEvents) s_wyWaitPrintedEvents = written;
			if (s_waitFrame == 9) s_wyWaitEventClosed.store(true, std::memory_order_relaxed);
		}
		s_waitFrame++;
	}
	// OE398: S1(a) same-frame correlation probe dump (debug.andwellu.framecorr=1, default off)
	if (WyPerf_FrameCorrEnabled())
	{
		WyFcSlot pv;
		bool hasPv = false;
		{
			std::lock_guard<std::mutex> lk(s_wyFcMutex);
			for (uint32 wyI = 0; wyI < s_wyFcPendingN; ++wyI)
				WyTracePuts(f, s_wyFcPending[wyI]);
			s_wyFcPendingN = 0;
			const uint32 curId = s_wyFcActiveId.load(std::memory_order_relaxed);
			if (curId > 0)
			{
				const uint32 prevId = curId - 1;
				const WyFcSlot& s = s_wyFcSlots[prevId & (kWyFcRing - 1)];
				if (s.id == prevId) { pv = s; hasPv = true; }
			}
		}
		if (hasPv)
		{
			const auto us = [](uint64 tsc) { return (double)PPCTimer_tscToMicroseconds(tsc); };
			const double buildMs = (pv.buildStartTsc != 0 && pv.entryTsc >= pv.buildStartTsc) ? us(pv.entryTsc - pv.buildStartTsc) / 1000.0 : -1.0;
			const double rsSubPresUs = (pv.presTsc != 0 && pv.submitTsc != 0 && pv.presTsc >= pv.submitTsc) ? us(pv.presTsc - pv.submitTsc) : -1.0;
			const double gpuMs = (pv.gpuSeen && pv.gpuEndTick > pv.gpuStartTick) ? (double)(pv.gpuEndTick - pv.gpuStartTick) * pv.gpuPeriodNs / 1000000.0 : -1.0;
			const double gpuObsLagMs = (pv.gpuSeen && pv.gpuObservedTsc != 0 && pv.submitTsc != 0 && pv.gpuObservedTsc >= pv.submitTsc) ? us(pv.gpuObservedTsc - pv.submitTsc) / 1000.0 : -1.0;
			const double vsyncMs = (pv.vsyncCnt && pv.vsyncEn >= pv.vsyncSt) ? us(pv.vsyncEn - pv.vsyncSt) / 1000.0 : 0.0;
			const double flipMs = (pv.flipCnt && pv.flipEn >= pv.flipSt) ? us(pv.flipEn - pv.flipSt) / 1000.0 : 0.0;
			WyTracePrintf(f, "[FC] %s frame=%u entry=%llu buildSt=%llu buildMs=%.2f exit=%llu submitCnt=%u submitCmd=%u submitTsc=%llu presCnt=%u presId=%u presTsc=%llu rsSubPresUs=%.1f gpuSeen=%u gpuCmd=%u gpuStart=%llu gpuEnd=%llu gpuPeriodNs=%.6f gpuMs=%.2f gpuObsTsc=%llu gpuObsLagMs=%.2f vsyncCnt=%u vsyncMs=%.2f vsyncSt=%llu vsyncEn=%llu flipCnt=%u flipMs=%.2f drawWaitCnt=%u drawWaitMs=%.2f cpIdleCnt=%u cpIdleMs=%.2f c0Cnt=%u c0Ms=%.2f c0Last=%llu c0Cat=%u c1Cnt=%u c1Ms=%.2f c1Last=%llu c1Cat=%u c2Cnt=%u c2Ms=%.2f c2Last=%llu c2Cat=%u gpuAllCnt=%u gpuAllMs=%.2f presWaitCnt=%u presWaitSt=%llu presWaitEn=%llu presWaitRes=%d\n",
				tbuf, pv.id, (unsigned long long)pv.entryTsc, (unsigned long long)pv.buildStartTsc, buildMs,
				(unsigned long long)pv.exitTsc, pv.submitCnt, pv.submitCmd, (unsigned long long)pv.submitTsc,
				pv.presCnt, pv.presId, (unsigned long long)pv.presTsc, rsSubPresUs,
				pv.gpuSeen, pv.gpuCmd, (unsigned long long)pv.gpuStartTick, (unsigned long long)pv.gpuEndTick, pv.gpuPeriodNs, gpuMs,
				(unsigned long long)pv.gpuObservedTsc, gpuObsLagMs,
				pv.vsyncCnt, vsyncMs, (unsigned long long)pv.vsyncSt, (unsigned long long)pv.vsyncEn,
				pv.flipCnt, flipMs,
				pv.drawWaitCnt, us(pv.drawWaitTsc) / 1000.0, pv.cpIdleCnt, us(pv.cpIdleTsc) / 1000.0,
				pv.coreWaitCnt[0], us(pv.coreWaitTsc[0]) / 1000.0, (unsigned long long)pv.coreLastEnd[0], pv.coreLastCat[0],
				pv.coreWaitCnt[1], us(pv.coreWaitTsc[1]) / 1000.0, (unsigned long long)pv.coreLastEnd[1], pv.coreLastCat[1],
				pv.coreWaitCnt[2], us(pv.coreWaitTsc[2]) / 1000.0, (unsigned long long)pv.coreLastEnd[2], pv.coreLastCat[2],
				pv.gpuAllCnt, (double)pv.gpuAllNs / 1000000.0,
				pv.presWaitCnt, (unsigned long long)pv.presWaitSt, (unsigned long long)pv.presWaitEn, pv.presWaitResult);
		}
	}
	// OE397: S1(b) per-frame GX2DrawDone attribution summary (debug.andwellu.ddprof=1, default off)
	if (WyPerf_DrawDoneProfEnabled())
	{
		for (uint32 wyI = 0; wyI < s_wyDdPendingN; ++wyI)
			WyTracePuts(f, s_wyDdPending[wyI]);
		s_wyDdPendingN = 0;
		const uint32 calls = performanceMonitor.wyDdCalls.exchange(0, std::memory_order_relaxed);
		const uint32 active = performanceMonitor.wyDdFullActive.exchange(0, std::memory_order_relaxed);
		const uint32 empty = performanceMonitor.wyDdFullEmpty.exchange(0, std::memory_order_relaxed);
		const uint32 unk = performanceMonitor.wyDdUnknown.exchange(0, std::memory_order_relaxed);
		const uint32 ccCp = performanceMonitor.wyDdClassCp.exchange(0, std::memory_order_relaxed);
		const uint32 ccGpu = performanceMonitor.wyDdClassGpu.exchange(0, std::memory_order_relaxed);
		const uint32 ccOth = performanceMonitor.wyDdClassOther.exchange(0, std::memory_order_relaxed);
		const uint64 preTsc = performanceMonitor.wyDdPreTsc.exchange(0, std::memory_order_relaxed);
		const uint64 flushTsc = performanceMonitor.wyDdFlushTsc.exchange(0, std::memory_order_relaxed);
		const uint64 waitTsc = performanceMonitor.wyDdWaitTsc.exchange(0, std::memory_order_relaxed);
		const uint64 catchTsc = performanceMonitor.wyDdCatchTsc.exchange(0, std::memory_order_relaxed);
		const uint64 gpuFTsc = performanceMonitor.wyDdGpuFenceTsc.exchange(0, std::memory_order_relaxed);
		const uint64 rdTsc = performanceMonitor.wyDdRdTsc.exchange(0, std::memory_order_relaxed);
		const uint64 qTsc = performanceMonitor.wyDdQTsc.exchange(0, std::memory_order_relaxed);
		const uint64 tailTsc = performanceMonitor.wyDdTailTsc.exchange(0, std::memory_order_relaxed);
		const auto toMs = [](uint64 tsc) { return (double)PPCTimer_tscToMicroseconds(tsc) / 1000.0; };
		static uint64 s_wyDdLastMainCpuNs = 0;
		static bool s_wyDdMainCpuInit = false;
		double mCpuMs = -1.0;
		const uint64 curCpuNs = WyPerf_GetThreadCpuNs();
		if (curCpuNs != kWyCpuNsInvalid)
		{
			if (s_wyDdMainCpuInit && curCpuNs >= s_wyDdLastMainCpuNs)
				mCpuMs = (double)(curCpuNs - s_wyDdLastMainCpuNs) / 1000000.0;
			s_wyDdLastMainCpuNs = curCpuNs;
			s_wyDdMainCpuInit = true;
		}
		WyTracePrintf(f, "[DD] %s frame=%llu calls=%u active=%u empty=%u unk=%u cp=%u gpu=%u oth=%u pre=%.2f flush=%.2f wait=%.2f catch=%.2f gpuF=%.2f rd=%.2f q=%.2f tail=%.2f mCpu=%.2f fc=%u\n",
			tbuf, (unsigned long long)s_frameId, calls, active, empty, unk, ccCp, ccGpu, ccOth,
			toMs(preTsc), toMs(flushTsc), toMs(waitTsc), toMs(catchTsc), toMs(gpuFTsc), toMs(rdTsc), toMs(qTsc), toMs(tailTsc), mCpuMs, WyPerf_FrameCorrCurrentFrameId());
	}
	// OE349o81: per-FBO histogram of the draws that actually executed this frame
	WyTracePrintf(f, "[H] %s frame=%llu n=%u", tbuf, (unsigned long long)s_frameId, pfN);
	for (uint32 wyI = 0; wyI < pfN; wyI++)
		WyTracePrintf(f, " %p:%u/%llu", performanceMonitor.wyPfFbo[wyI], performanceMonitor.wyPfFboN[wyI],
			(unsigned long long)performanceMonitor.wyPfFboV[wyI]);
	WyTracePrintf(f, "\n");
	for (uint32 wyI = 0; wyI < pfN; wyI++) { performanceMonitor.wyPfFboN[wyI] = 0; performanceMonitor.wyPfFboV[wyI] = 0; }
	performanceMonitor.wyPfFN = 0;
	if (wyAnom)
		WyTracePrintf(f, "[X] %s frame=%llu kN=%u->%u kV=%llu->%llu k1=%u k2=%u sp5=%u sp8=%u frS=%u frF=%u big(n=%u prim=%u vs=%016llx ps=%016llx rsn=%u fbo=%p)\n",
			tbuf, (unsigned long long)s_frameId, (pKN==0xFFFFFFFF?0:pKN), kN,
			(pKV==0xFFFFFFFFFFFFFFFFull?0ull:(unsigned long long)pKV), (unsigned long long)kV, k1, k2, sp5, sp8, frs, frf,
			performanceMonitor.wySkMaxN, performanceMonitor.wySkMaxPrim,
			(unsigned long long)performanceMonitor.wySkMaxVs, (unsigned long long)performanceMonitor.wySkMaxPs,
			performanceMonitor.wySkMaxReason, performanceMonitor.wySkMaxFbo);
	pKN=kN; pKV=kV; pK1=k1; pK2=k2; pS5=sp5; pS8=sp8; pFS=frs; pFF=frf;
	performanceMonitor.wySkMaxN=0; performanceMonitor.wySkMaxPrim=0; performanceMonitor.wySkMaxReason=0;
	performanceMonitor.wySkMaxVs=0; performanceMonitor.wySkMaxPs=0; performanceMonitor.wySkMaxFbo=nullptr;
#if defined(ANDWELLU_ENABLE_JITMAP_DIAG) && ANDWELLU_ENABLE_JITMAP_DIAG && defined(__ANDROID__)
	WyPerf_JitMapDiagOnFrameBoundary(f, s_frameId, tbuf);
#endif
	s_frameId++;
	WyTraceFlush();
}

uint32_t g_wyRingOn = 0; // OE349o66: ring active
// OE349o62: set once by VulkanRenderer after the logical device exists
uint32_t g_wyDynRender = 0;

static void WyCopyAttrFormatCombo(char* buf, size_t bufSize, uint64 fboFull, const WyCopyBreakAttr& a, uint32 count)
{
	char l_srcRel[8] = { 0 };
	char l_dstRel[8] = { 0 };
	if (a.isImage)
	{
		WyCopyRelToStr(a.srcRel, l_srcRel, sizeof(l_srcRel));
		WyCopyRelToStr(a.dstRel, l_dstRel, sizeof(l_dstRel));
		snprintf(buf, bufSize,
			"f=0x%016llx,e=%s,n=%u,src=id0x%llx/%ux%ux%u%s/f%04x/m%ds%d/cd%d/us%d/r%d,%d,%d,%d/rel=%s,dst=id0x%llx/%ux%ux%u%s/f%04x/m%ds%d/cd%d/us%d/r%d,%d,%d,%d/rel=%s",
			(unsigned long long)fboFull, WyCopyEntryName(a.entry), count,
			(unsigned long long)a.srcTexId, a.srcW, a.srcH, a.srcTexLayers, (a.srcIs3D ? "3D" : "2D"),
			a.srcFmt, a.srcMip, a.srcSlice, a.srcCopyDepth, a.srcUnkSlices, a.srcX, a.srcY, a.srcCopyW, a.srcCopyH, l_srcRel,
			(unsigned long long)a.dstTexId, a.dstW, a.dstH, a.dstTexLayers, (a.dstIs3D ? "3D" : "2D"),
			a.dstFmt, a.dstMip, a.dstSlice, a.dstCopyDepth, a.dstUnkSlices, a.dstX, a.dstY, a.dstCopyW, a.dstCopyH, l_dstRel);
	}
	else if (a.entry == WyCopyEntryStreamout)
	{
		snprintf(buf, bufSize,
			"f=0x%016llx,e=%s,n=%u,buf0=0x%016llx,buf1=0x%016llx,srcOff=%llu,dstOff=%llu,size=%llu",
			(unsigned long long)fboFull, WyCopyEntryName(a.entry), count,
			(unsigned long long)a.buffer0, (unsigned long long)a.buffer1,
			(unsigned long long)a.srcOffset, (unsigned long long)a.dstOffset, (unsigned long long)a.size);
	}
	else if (a.entry == WyCopyEntryBufferCopy)
	{
		snprintf(buf, bufSize,
			"f=0x%016llx,e=%s,n=%u,buf=0x%016llx,srcOff=%llu,dstOff=%llu,size=%llu",
			(unsigned long long)fboFull, WyCopyEntryName(a.entry), count,
			(unsigned long long)a.buffer0,
			(unsigned long long)a.srcOffset, (unsigned long long)a.dstOffset, (unsigned long long)a.size);
	}
	else
	{
		snprintf(buf, bufSize, "f=0x%016llx,e=%s,n=%u,u=1",
			(unsigned long long)fboFull, WyCopyEntryName(a.entry), count);
	}
}

static void WyCopyAttrPrintAndReset(FILE* f, const char* tbuf)
{
	if (!WyPerf_CopyAttrEnabled())
		return;
	performanceMonitor_t& pm = performanceMonitor;
	WyTracePrintf(f, "[CA] %s tot=%u ent[img=%u,surf=%u,dc=%u,buf=%u,strm=%u,unk=%u] relUnk[src=%u,dst=%u,any=%u] unkSlc[src=%u,dst=%u] ovf[cmp=%u,fbo=%u] fboN=%u cmpN=%u\n",
		tbuf, pm.wyCopyAttrTot,
		pm.wyCopyAttrEnt[0], pm.wyCopyAttrEnt[1], pm.wyCopyAttrEnt[2],
		pm.wyCopyAttrEnt[3], pm.wyCopyAttrEnt[4], pm.wyCopyAttrEnt[5],
		pm.wyCopyAttrRelUnkSrc, pm.wyCopyAttrRelUnkDst, pm.wyCopyAttrRelUnkAny,
		pm.wyCopyAttrUnkSlicesSrc, pm.wyCopyAttrUnkSlicesDst,
		pm.wyCopyAttrCmpOvf, pm.wyCopyAttrFboOvf, pm.wyCopyAttrFboN, pm.wyCopyAttrCmpN);
	// per-FBO entry breakdown, top kWyCopyAttrTopFbo by copy total
	{
		uint32 order[kWyCopyAttrMaxFbo];
		uint32 orderN = 0;
		for (uint32 i = 0; i < pm.wyCopyAttrFboN && i < kWyCopyAttrMaxFbo; ++i)
		{
			const uint32 l_tot = pm.wyCopyAttrFboTot[i];
			if (orderN < kWyCopyAttrTopFbo)
			{
				uint32 pos = orderN;
				while (pos > 0 && l_tot > pm.wyCopyAttrFboTot[order[pos - 1]])
				{
					order[pos] = order[pos - 1];
					--pos;
				}
				order[pos] = i;
				orderN++;
			}
			else if (l_tot > pm.wyCopyAttrFboTot[order[kWyCopyAttrTopFbo - 1]])
			{
				uint32 pos = kWyCopyAttrTopFbo - 1;
				while (pos > 0 && l_tot > pm.wyCopyAttrFboTot[order[pos - 1]])
				{
					order[pos] = order[pos - 1];
					--pos;
				}
				order[pos] = i;
			}
		}
		char l_fbBuf[1536];
		l_fbBuf[0] = 0;
		int l_fbPos = 0;
		for (uint32 j = 0; j < orderN; ++j)
		{
			const uint32 i = order[j];
			l_fbPos += snprintf(l_fbBuf + l_fbPos, sizeof(l_fbBuf) - l_fbPos,
				"%sf=0x%016llx:cpy=%u[%u,%u,%u,%u,%u,%u]",
				(j ? "," : ""), (unsigned long long)pm.wyCopyAttrFboFull[i],
				pm.wyCopyAttrFboTot[i],
				pm.wyCopyAttrFboEnt[i][0], pm.wyCopyAttrFboEnt[i][1], pm.wyCopyAttrFboEnt[i][2],
				pm.wyCopyAttrFboEnt[i][3], pm.wyCopyAttrFboEnt[i][4], pm.wyCopyAttrFboEnt[i][5]);
			if (l_fbPos >= (int)sizeof(l_fbBuf) - 1)
				break;
		}
		WyTracePrintf(f, "[CF] %s top=%s\n", tbuf, (l_fbBuf[0] ? l_fbBuf : "none"));
	}
	// top resource combinations, sorted by count
	{
		uint32 order[kWyCopyAttrTopCmp];
		uint32 orderN = 0;
		for (uint32 i = 0; i < pm.wyCopyAttrCmpN && i < kWyCopyAttrMaxCmp; ++i)
		{
			const uint32 l_cnt = pm.wyCopyAttrCmpCnt[i];
			if (orderN < kWyCopyAttrTopCmp)
			{
				uint32 pos = orderN;
				while (pos > 0 && l_cnt > pm.wyCopyAttrCmpCnt[order[pos - 1]])
				{
					order[pos] = order[pos - 1];
					--pos;
				}
				order[pos] = i;
				orderN++;
			}
			else if (l_cnt > pm.wyCopyAttrCmpCnt[order[kWyCopyAttrTopCmp - 1]])
			{
				uint32 pos = kWyCopyAttrTopCmp - 1;
				while (pos > 0 && l_cnt > pm.wyCopyAttrCmpCnt[order[pos - 1]])
				{
					order[pos] = order[pos - 1];
					--pos;
				}
				order[pos] = i;
			}
		}
		char l_cBuf[768];
		for (uint32 rank = 0; rank < orderN; ++rank)
		{
			const uint32 i = order[rank];
			WyCopyAttrFormatCombo(l_cBuf, sizeof(l_cBuf), pm.wyCopyAttrCmpFbo[i], pm.wyCopyAttrCmp[i], pm.wyCopyAttrCmpCnt[i]);
			WyTracePrintf(f, "[CT] %s rank=%u %s\n", tbuf, rank, l_cBuf);
		}
	}
	pm.wyCopyAttrTot = 0;
	for (uint32 i = 0; i < WyCopyEntryCount; ++i)
		pm.wyCopyAttrEnt[i] = 0;
	pm.wyCopyAttrRelUnkSrc = 0;
	pm.wyCopyAttrRelUnkDst = 0;
	pm.wyCopyAttrRelUnkAny = 0;
	pm.wyCopyAttrUnkSlicesSrc = 0;
	pm.wyCopyAttrUnkSlicesDst = 0;
	pm.wyCopyAttrCmpOvf = 0;
	pm.wyCopyAttrFboOvf = 0;
	pm.wyCopyAttrFboN = 0;
	pm.wyCopyAttrCmpN = 0;
}

static void FPSTrace_RecordSecond(double fps, uint32 dcFrame, uint32 rlps, uint32 tlps, uint32 shdBindsPerFrame)
{
	FILE* f = FPSTrace_Open();
	char tbuf[32];
	FPSTrace_GetWallclock(tbuf, sizeof(tbuf));
	const bool l_wyFirstT = WyPerf_DrawFirstTimerEnabled() || WyPerf_DrawProfEnabled();
	double su = l_wyFirstT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[0]) / 1000.0 : -1.0;
	double si = l_wyFirstT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[1]) / 1000.0 : -1.0;
	double sb = l_wyFirstT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[2]) / 1000.0 : -1.0;
	double sp = l_wyFirstT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[3]) / 1000.0 : -1.0;
	double sd = l_wyFirstT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[4]) / 1000.0 : -1.0;
	double sq = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[5]) / 1000.0;
	double gpuMs = performanceMonitor.gpuExecuteNsLastCycle / 1e6; // OE345b
	double sh_ = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[6]) / 1000.0;
	double su_ = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[7]) / 1000.0;
	double sa = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[8]) / 1000.0; // OE346
	double sn = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[9]) / 1000.0; // OE346
	const bool l_wyFpT = WyPerf_FastPassTimerEnabled() || WyPerf_DrawProfEnabled();
	double fSet = l_wyFpT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[21]) / 1000.0 : -1.0; // OE349a fast-pass SET-type commands6 (OE381q: -1 = timer disabled)
	double fIdx = l_wyFpT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[22]) / 1000.0 : -1.0; // OE349a fast-pass INDEX_TYPE/NUM_INSTANCES6
	double fInd = l_wyFpT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[23]) / 1000.0 : -1.0; // OE349a fast-pass INDIRECT/exit6
	double fFast = l_wyFpT ? PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[24]) / 1000.0 : -1.0; // OE349a fast-pass total6
	double cmdMs = PPCTimer_tscToMicroseconds(performanceMonitor.cmdParseNsAccum) / 1000.0; // OE346
	double upMB = performanceMonitor.wySnapUploadBytes / (1024.0 * 1024.0); // OE346
	double upEnd = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[10]) / 1000.0; // OE347
	double upAlc = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[11]) / 1000.0; // OE347
	double upMcp = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[12]) / 1000.0; // OE347
	double upFls = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[13]) / 1000.0; // OE347
	double upBr1 = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[14]) / 1000.0; // OE347
	double upCpy = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[15]) / 1000.0; // OE347
	double upBr2 = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[16]) / 1000.0; // OE347
	double wB = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[17]) / 1000.0; // OE347
	double wR = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[18]) / 1000.0; // OE347
	double wV = PPCTimer_tscToMicroseconds(performanceMonitor.dcSubStageNs[20]) / 1000.0; // OE347
	// OE349o57: the four RT extents that account for the most attachment volume this cycle
	// OE349o60: top callers that break a render pass
	char erBuf[128];
	erBuf[0] = 0;
	{
		uint32 eIdx[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		uint32 eCnt[3] = { 0, 0, 0 };
		for (uint32 i = 0; i < performanceMonitor.wyEndN; ++i)
		{
			const uint32 c = performanceMonitor.wyEndCnt[i];
			for (int j = 0; j < 3; ++j)
			{
				if (c > eCnt[j])
				{
					for (int k = 2; k > j; --k) { eCnt[k] = eCnt[k - 1]; eIdx[k] = eIdx[k - 1]; }
					eCnt[j] = c; eIdx[j] = i;
					break;
				}
			}
		}
		int pos = 0;
		for (int j = 0; j < 3; ++j)
		{
			if (eIdx[j] == 0xFFFFFFFFu) break;
			const int64_t d = performanceMonitor.wyEndRa[eIdx[j]];
			pos += snprintf(erBuf + pos, sizeof(erBuf) - pos, "%s%+llX:%u", (j ? "," : ""), (unsigned long long)d, performanceMonitor.wyEndCnt[eIdx[j]]);
			if (pos >= (int)sizeof(erBuf) - 1) break;
		}
		performanceMonitor.wyEndN = 0;
		for (uint32 i = 0; i < 24; ++i) performanceMonitor.wyEndCnt[i] = 0;
	}
	char upSBuf[96], upBBuf[96];
	{
		// OE349o65: 7 upload sites, calls and pass-breaking calls this cycle
		int pos = 0;
		for (uint32 i = 0; i < 8; ++i)
			pos += snprintf(upSBuf + pos, sizeof(upSBuf) - pos, (i < 7) ? "%u," : "%u", performanceMonitor.wyUpSite[i]);
		pos = 0;
		for (uint32 i = 0; i < 8; ++i)
			pos += snprintf(upBBuf + pos, sizeof(upBBuf) - pos, (i < 7) ? "%u," : "%u", performanceMonitor.wyUpBreak[i]);
		for (uint32 i = 0; i < 8; ++i) { performanceMonitor.wyUpSite[i] = 0; performanceMonitor.wyUpBreak[i] = 0; }
	}
	char rtBuf[128];
	rtBuf[0] = 0;
	{
		uint32 topIdx[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		uint64 topBytes[4] = { 0, 0, 0, 0 };
		for (int i = 0; i < (int)performanceMonitor.wyExtN; ++i)
		{
			const uint64 b = performanceMonitor.wyExtBytes[i];
			for (int j = 0; j < 4; ++j)
			{
				if (b > topBytes[j])
				{
					for (int k = 3; k > j; --k) { topBytes[k] = topBytes[k - 1]; topIdx[k] = topIdx[k - 1]; }
					topBytes[j] = b; topIdx[j] = (uint32)i;
					break;
				}
			}
		}
		int pos = 0;
		for (int j = 0; j < 4; ++j)
		{
			if (topIdx[j] == 0xFFFFFFFFu) break;
			const uint32 k = performanceMonitor.wyExtKey[topIdx[j]];
			pos += snprintf(rtBuf + pos, sizeof(rtBuf) - pos, "%s%ux%u:%.0fMB/%u", (j ? "," : ""), k >> 16, k & 0xFFFF,
				(double)(performanceMonitor.wyExtBytes[topIdx[j]] / (1024.0 * 1024.0)), performanceMonitor.wyExtCnt[topIdx[j]]);
			if (pos >= (int)sizeof(rtBuf) - 1) break;
		}
		// OE366b: 每个 RT 尺寸的 pass 数/恢复次数/字节
		{
			uint32 oIdx[10]; uint32 oCnt[10];
			for (int j = 0; j < 10; ++j) { oIdx[j] = 0xFFFFFFFFu; oCnt[j] = 0; }
			for (int i = 0; i < (int)performanceMonitor.wyExtN; ++i)
			{
				const uint32 c = performanceMonitor.wyExtCnt[i];
				for (int j = 0; j < 10; ++j)
				{
					if (c > oCnt[j])
					{
						for (int k = 9; k > j; --k) { oCnt[k] = oCnt[k - 1]; oIdx[k] = oIdx[k - 1]; }
						oCnt[j] = c; oIdx[j] = (uint32)i;
						break;
					}
				}
			}
			char xBuf[512]; xBuf[0] = 0; int xpos = 0;
			for (int j = 0; j < 10; ++j)
			{
				if (oIdx[j] == 0xFFFFFFFFu || oCnt[j] == 0) break;
				const uint32 id = oIdx[j];
				const uint32 k = performanceMonitor.wyExtKey[id];
				xpos += snprintf(xBuf + xpos, sizeof(xBuf) - xpos, "%s%ux%u:%.0fMB/%u/fr%u",
					(j ? "," : ""), k >> 16, k & 0xFFFF,
					(double)(performanceMonitor.wyExtBytes[id] / (1024.0 * 1024.0)),
					performanceMonitor.wyExtCnt[id], performanceMonitor.wyExtFr[id]);
				if (xpos >= (int)sizeof(xBuf) - 1) break;
			}
			WyTracePrintf(f, "[X] %s extTop=%s\n", tbuf, (xBuf[0] ? xBuf : "none"));
		}
		for (int i = 0; i < (int)performanceMonitor.wyExtN; ++i) { performanceMonitor.wyExtBytes[i] = 0; performanceMonitor.wyExtCnt[i] = 0; performanceMonitor.wyExtFr[i] = 0; }
		performanceMonitor.wyExtN = 0;
	}
	// OE349o56: cumulative-counter snapshots for per-second diffs
	static uint64 s_lastBc = 0;
	static uint32 s_lastBcN = 0;
	static uint64 s_lastAttL = 0, s_lastAttS = 0, s_lastCpL = 0, s_lastAttLE = 0, s_lastAttSE = 0;
	static uint32 s_lastPass = 0, s_lastCp = 0, s_lastClrC = 0, s_lastClrD = 0;
	const uint64 curAttL = performanceMonitor.wyAttLoadBytes, curAttS = performanceMonitor.wyAttStoreBytes, curCpL = performanceMonitor.wyCopyAttLoadBytes;
	const uint64 curAttLE = performanceMonitor.wyAttLoadEstBytes, curAttSE = performanceMonitor.wyAttStoreEstBytes;
	const uint32 curPass = performanceMonitor.wyPassCnt, curCp = performanceMonitor.wyCopyCnt, curClrC = performanceMonitor.wyClearColorCnt, curClrD = performanceMonitor.wyClearDepthCnt;
	WyTracePrintf(f, "[S] %s fps=%.1f dcFrame=%u rlps=%u tlps=%u shdBinds=%u dcFirst=%u dcCont=%u dcU=%.2f dcI=%.2f dcB=%.2f dcP=%.2f dcD=%.2f dcQ=%.2f dcH=%.2f dcUp=%.2f dcA=%.2f dcN=%.2f cmd=%.2f cmdN=%u cmdSet=%.2f cmdIdx=%.2f cmdInd=%.2f cmdFast=%.2f upMB=%.2f upCnt=%u upFull=%u upReuse=%u upRam=%u upEnd=%.2f upAlc=%.2f upMcp=%.2f upFls=%.2f upBr1=%.2f upCpy=%.2f upBr2=%.2f wB=%.2f wR=%.2f wV=%.2f wBM=%u wBC=%u wRC=%u gpu=%.2f pass=%u attL=%.1f attS=%.1f cpN=%u cpL=%.1f clrC=%u clrD=%u rt=%s bcMB=%.1f bcN=%u dyn=%u rz=%u sc=%.3f fpc=%u fpd=%.1f nb=%u fr=%u sw=%u un=%u er=%s upS=%s upB=%s bcOn=%u bcU=%u bcS=%u bcF=%u bcP=%u bcX=%u bcFi=%u bcW=%u sk=%u skP=%u skR=%u skN=%u uMir=%u scEx=%u bcH=%u bcD=%u bcZ=%u bcY=%u clrR=%u clrX=%u fpT=%u dfT=%u clrLc=%u clrLd=%u clrLf=%u clrCRe=%u clrCSkp=%u clrDef=%u clrDefFl=%u clrDefGd=%u clrHit=%u clrHitMB=%.2f attLE=%.1f attSE=%.1f\n",
		tbuf, fps, dcFrame, rlps, tlps, shdBindsPerFrame, performanceMonitor.dcFirstCount, performanceMonitor.dcContinuedCount, su, si, sb, sp, sd, sq, sh_, su_, sa, sn, cmdMs, performanceMonitor.cmdParseCount, fSet, fIdx, fInd, fFast, upMB, performanceMonitor.wySnapUploadCnt, performanceMonitor.wySnapUploadFullCnt, performanceMonitor.wySnapReuseCnt, performanceMonitor.wySnapRamCnt, upEnd, upAlc, upMcp, upFls, upBr1, upCpy, upBr2, wB, wR, wV, performanceMonitor.wySnapMissCnt, performanceMonitor.wyBindCnt, performanceMonitor.wyRetCnt, gpuMs,
		// OE349o56: per-second attachment bandwidth account
		performanceMonitor.wyPassCnt - s_lastPass, (double)((performanceMonitor.wyAttLoadBytes - s_lastAttL) / (1024.0 * 1024.0)),
		(double)((performanceMonitor.wyAttStoreBytes - s_lastAttS) / (1024.0 * 1024.0)),
		performanceMonitor.wyCopyCnt - s_lastCp, (double)((performanceMonitor.wyCopyAttLoadBytes - s_lastCpL) / (1024.0 * 1024.0)),
		performanceMonitor.wyClearColorCnt - s_lastClrC, performanceMonitor.wyClearDepthCnt - s_lastClrD, rtBuf,
			(double)((performanceMonitor.wyBcBytes - s_lastBc) / (1024.0 * 1024.0)), performanceMonitor.wyBcCnt - s_lastBcN, g_wyDynRender, performanceMonitor.wyResizedPassCnt, (double)performanceMonitor.wyScaleMax, performanceMonitor.wyFsPassCnt,
			(performanceMonitor.wyFsPassCnt ? (double)performanceMonitor.wyFsCmdSum / (double)performanceMonitor.wyFsPassCnt : 0.0),
			performanceMonitor.wyNbSameFbo, performanceMonitor.wyNbForced, performanceMonitor.wyNbSwitch, performanceMonitor.wyFboN, erBuf, upSBuf, upBBuf, g_wyRingOn, performanceMonitor.wyRingUp, performanceMonitor.wyRingSpill, performanceMonitor.wyRingFall, performanceMonitor.wyRingPendHi, performanceMonitor.wyRingFlush, performanceMonitor.wyRingFill, performanceMonitor.wyRingWrap, performanceMonitor.wyRingHop, performanceMonitor.wyRingDecline, performanceMonitor.wyBchInflight, performanceMonitor.wyBchSame,
		performanceMonitor.wySkSecTot, performanceMonitor.wySkSecPipe, performanceMonitor.wySkSecRast, performanceMonitor.wySkSecNoRT, performanceMonitor.wyUniMirror, performanceMonitor.wyRingScratchEx, performanceMonitor.wyClrDRe, performanceMonitor.wyClrDSkip, l_wyFpT ? 1u : 0u, l_wyFirstT ? 1u : 0u,
			performanceMonitor.wyClrLoadColor, performanceMonitor.wyClrLoadDepth, performanceMonitor.wyClrLoadFlushed, performanceMonitor.wyClrCRe, performanceMonitor.wyClrCSkip, performanceMonitor.wyClrDef, performanceMonitor.wyClrDefFl, performanceMonitor.wyClrDefGd,
		performanceMonitor.wyClrDefHit, (double)(performanceMonitor.wyClrDefHitBytes / (1024.0 * 1024.0)),
		(double)((curAttLE - s_lastAttLE) / (1024.0 * 1024.0)), (double)((curAttSE - s_lastAttSE) / (1024.0 * 1024.0)));
	// C1: per-second submit/reset/vertex diagnostics (debug.andwellu.cmdstats=1 only)
	if (WyCmdStatsEnabled())
	{
		static uint32 s_lSubTotal = 0, s_lSubThr = 0, s_lSubRb = 0, s_lSubPres = 0, s_lSubPpres = 0, s_lSubFlush = 0, s_lSubIdle = 0, s_lSubAcq = 0, s_lRst = 0;
		static uint64 s_lSubCpuNs = 0, s_lRstCpuNs = 0, s_lQCpuNs = 0, s_lFenceNs = 0, s_lCpCpuNs = 0;
		static uint32 s_lVbCalls = 0, s_lVbBinds = 0, s_lAsmCalls = 0, s_lDropCalls = 0, s_lTryRec = 0, s_lInvGpu = 0;
		static uint64 s_lVbBytes = 0, s_lDropSnap = 0, s_lDropRec = 0;
		static uint32 s_lVtxCmdCand = 0, s_lVtxCmdHits = 0, s_lVtxCand = 0, s_lVtxHits = 0, s_lVtxTailMiss = 0, s_lVtxRingRej = 0, s_lVtxSpanRej = 0, s_lVtxDrawFail = 0, s_lVtxUnsafe = 0;
		static uint64 s_lVtxSpanBytes = 0, s_lVtxOwnerUnits = 0;
		const uint32 l_subTotal = performanceMonitor.c1SubTotal.load(std::memory_order_relaxed);
		const uint32 l_subThr = performanceMonitor.c1SubThr.load(std::memory_order_relaxed);
		const uint32 l_subRb = performanceMonitor.c1SubRb.load(std::memory_order_relaxed);
		const uint32 l_subPres = performanceMonitor.c1SubPresent.load(std::memory_order_relaxed);
		const uint32 l_subPpres = performanceMonitor.c1SubPrePresent.load(std::memory_order_relaxed);
		const uint32 l_subFlush = performanceMonitor.c1SubFlush.load(std::memory_order_relaxed);
		const uint32 l_subIdle = performanceMonitor.c1SubIdle.load(std::memory_order_relaxed);
		const uint32 l_subAcq = performanceMonitor.c1SubAcq.load(std::memory_order_relaxed);
		const uint32 l_rst = performanceMonitor.c1ResetCnt.load(std::memory_order_relaxed);
		const uint64 l_subCpuNs = performanceMonitor.c1SubCpuNs.load(std::memory_order_relaxed);
		const uint64 l_rstCpuNs = performanceMonitor.c1ResetCpuNs.load(std::memory_order_relaxed);
		const uint64 l_qCpuNs = performanceMonitor.c1QueueCpuNs.load(std::memory_order_relaxed);
		const uint64 l_fenceNs = performanceMonitor.c1FenceWaitNs.load(std::memory_order_relaxed);
		const uint64 l_cpCpuNs = performanceMonitor.c1CpThrCpuTotalNs.load(std::memory_order_relaxed);
		const uint32 l_vbCalls = performanceMonitor.c1VbBindCalls.load(std::memory_order_relaxed);
		const uint32 l_vbBinds = performanceMonitor.c1VbBindings.load(std::memory_order_relaxed);
		const uint64 l_vbBytes = performanceMonitor.c1VbBindBytes.load(std::memory_order_relaxed);
		const uint32 l_asmCalls = performanceMonitor.c1AsmCalls.load(std::memory_order_relaxed);
		const uint32 l_dropCalls = performanceMonitor.c1DropCalls.load(std::memory_order_relaxed);
		const uint64 l_dropSnap = performanceMonitor.c1DropSnapScan.load(std::memory_order_relaxed);
		const uint64 l_dropRec = performanceMonitor.c1DropRecScan.load(std::memory_order_relaxed);
		const uint32 l_tryRec = performanceMonitor.c1TryRecCalls.load(std::memory_order_relaxed);
		const uint32 l_invGpu = performanceMonitor.c1InvGpuCalls.load(std::memory_order_relaxed);
		const uint32 l_vtxCmdCand = performanceMonitor.vtxFastCmdCand.load(std::memory_order_relaxed);
		const uint32 l_vtxCmdHits = performanceMonitor.vtxFastCmdHits.load(std::memory_order_relaxed);
		const uint32 l_vtxCand = performanceMonitor.vtxFastCand.load(std::memory_order_relaxed);
		const uint32 l_vtxHits = performanceMonitor.vtxFastHits.load(std::memory_order_relaxed);
		const uint32 l_vtxTailMiss = performanceMonitor.vtxFastTailMiss.load(std::memory_order_relaxed);
		const uint32 l_vtxRingRej = performanceMonitor.vtxFastRingReject.load(std::memory_order_relaxed);
		const uint32 l_vtxSpanRej = performanceMonitor.vtxFastOwnerSpanReject.load(std::memory_order_relaxed);
		const uint32 l_vtxDrawFail = performanceMonitor.vtxFastDrawFail.load(std::memory_order_relaxed);
		const uint32 l_vtxUnsafe = performanceMonitor.vtxFastUnsafe.load(std::memory_order_relaxed);
		const uint64 l_vtxSpanBytes = performanceMonitor.vtxFastOwnerSpanRejectBytes.load(std::memory_order_relaxed);
		const uint64 l_vtxOwnerUnits = performanceMonitor.vtxFastOwnerUnits.load(std::memory_order_relaxed);
		const uint32 dSub = l_subTotal - s_lSubTotal;
		const uint32 dThr = l_subThr - s_lSubThr, dRb = l_subRb - s_lSubRb, dPres = l_subPres - s_lSubPres;
		const uint32 dPpres = l_subPpres - s_lSubPpres, dFlush = l_subFlush - s_lSubFlush, dIdle = l_subIdle - s_lSubIdle;
		const uint32 dAcq = l_subAcq - s_lSubAcq;
		const uint32 dOther = (dSub > (dThr + dRb + dPres + dPpres + dFlush + dIdle + dAcq)) ? (dSub - (dThr + dRb + dPres + dPpres + dFlush + dIdle + dAcq)) : 0;
		const double fDiv = (fps > 1.0) ? fps : 1.0;
		const double dSubMs = (double)(l_subCpuNs - s_lSubCpuNs) / 1000000.0;
		const double dRstMs = (double)(l_rstCpuNs - s_lRstCpuNs) / 1000000.0;
		const double dQMs = (double)(l_qCpuNs - s_lQCpuNs) / 1000000.0;
		const double dFenceMs = (double)(l_fenceNs - s_lFenceNs) / 1000000.0;
		const double dCpMs = (double)(l_cpCpuNs - s_lCpCpuNs) / 1000000.0;
		const uint32 dVtxCmdCand = l_vtxCmdCand - s_lVtxCmdCand;
		const uint32 dVtxCmdHits = l_vtxCmdHits - s_lVtxCmdHits;
		const uint32 dVtxCand = l_vtxCand - s_lVtxCand;
		const uint32 dVtxHits = l_vtxHits - s_lVtxHits;
		const uint32 dVtxTailMiss = l_vtxTailMiss - s_lVtxTailMiss;
		const uint32 dVtxRingRej = l_vtxRingRej - s_lVtxRingRej;
		const uint32 dVtxSpanRej = l_vtxSpanRej - s_lVtxSpanRej;
		const uint32 dVtxDrawFail = l_vtxDrawFail - s_lVtxDrawFail;
		const uint32 dVtxUnsafe = l_vtxUnsafe - s_lVtxUnsafe;
		const double dVtxSpanKB = (double)(l_vtxSpanBytes - s_lVtxSpanBytes) / 1024.0;
		const uint64 dVtxOwnerUnits = l_vtxOwnerUnits - s_lVtxOwnerUnits;
		WyTracePrintf(f, "[CST] %s sub=%u/%u thr=%u rb=%u pres=%u ppres=%u flush=%u idle=%u acq=%u oth=%u rst=%u subMs=%.2f rstMs=%.2f qMs=%.2f fenceMs=%.2f cpMs=%.2f perF=%.2f/%.2f/%.2f/%.2f/%.2f vbN=%u vbBind=%u vbKB=%.1f asmN=%u dropN=%u dropSnap=%llu dropRec=%llu tryRec=%u invGpu=%u vtxCmdCand=%u vtxCmdHit=%u vtxCand=%u vtxHit=%u vtxHitF=%.2f vtxTailMiss=%u vtxRingRej=%u vtxSpanRej=%u vtxSpanRejF=%.2f vtxSpanKB=%.1f vtxDrawFail=%u vtxUnsafe=%u ownerUnits=%llu ownerUnitsF=%.2f\n",
			tbuf, dSub, l_subTotal, dThr, dRb, dPres, dPpres, dFlush, dIdle, dAcq, dOther, l_rst - s_lRst,
			dSubMs, dRstMs, dQMs, dFenceMs, dCpMs,
			dSubMs / fDiv, dRstMs / fDiv, dQMs / fDiv, dFenceMs / fDiv, dCpMs / fDiv,
			l_vbCalls - s_lVbCalls, l_vbBinds - s_lVbBinds, (double)(l_vbBytes - s_lVbBytes) / 1024.0,
			l_asmCalls - s_lAsmCalls, l_dropCalls - s_lDropCalls,
			(unsigned long long)(l_dropSnap - s_lDropSnap), (unsigned long long)(l_dropRec - s_lDropRec),
			l_tryRec - s_lTryRec, l_invGpu - s_lInvGpu,
			dVtxCmdCand, dVtxCmdHits, dVtxCand, dVtxHits, (double)dVtxHits / fDiv, dVtxTailMiss, dVtxRingRej,
			dVtxSpanRej, (double)dVtxSpanRej / fDiv, dVtxSpanKB, dVtxDrawFail, dVtxUnsafe,
			(unsigned long long)dVtxOwnerUnits, (double)dVtxOwnerUnits / fDiv);
		s_lSubTotal = l_subTotal; s_lSubThr = l_subThr; s_lSubRb = l_subRb; s_lSubPres = l_subPres;
		s_lSubPpres = l_subPpres; s_lSubFlush = l_subFlush; s_lSubIdle = l_subIdle; s_lSubAcq = l_subAcq; s_lRst = l_rst;
		s_lSubCpuNs = l_subCpuNs; s_lRstCpuNs = l_rstCpuNs; s_lQCpuNs = l_qCpuNs; s_lFenceNs = l_fenceNs; s_lCpCpuNs = l_cpCpuNs;
		s_lVbCalls = l_vbCalls; s_lVbBinds = l_vbBinds; s_lVbBytes = l_vbBytes; s_lAsmCalls = l_asmCalls;
		s_lDropCalls = l_dropCalls; s_lDropSnap = l_dropSnap; s_lDropRec = l_dropRec; s_lTryRec = l_tryRec; s_lInvGpu = l_invGpu;
		s_lVtxCmdCand = l_vtxCmdCand; s_lVtxCmdHits = l_vtxCmdHits; s_lVtxCand = l_vtxCand; s_lVtxHits = l_vtxHits;
		s_lVtxTailMiss = l_vtxTailMiss; s_lVtxRingRej = l_vtxRingRej; s_lVtxSpanRej = l_vtxSpanRej;
		s_lVtxDrawFail = l_vtxDrawFail; s_lVtxUnsafe = l_vtxUnsafe; s_lVtxSpanBytes = l_vtxSpanBytes; s_lVtxOwnerUnits = l_vtxOwnerUnits;
	}
	// C2: read-only buffer-cache hash comparison and ring drop scan stats (debug.andwellu.cmdstats=1 only)
	if (WyCmdStatsEnabled())
	{
		static uint64 s_lHashPages = 0, s_lHashSame = 0, s_lHashChanged = 0, s_lHashBytes = 0;
		static uint64 s_lHashStreamPages = 0, s_lHashStreamSame = 0, s_lDropRecs = 0, s_lDropIndChk = 0;
		const uint64 l_hashPages = performanceMonitor.c2HashPages.load(std::memory_order_relaxed);
		const uint64 l_hashSame = performanceMonitor.c2HashSame.load(std::memory_order_relaxed);
		const uint64 l_hashChanged = performanceMonitor.c2HashChanged.load(std::memory_order_relaxed);
		const uint64 l_hashBytes = performanceMonitor.c2HashBytes.load(std::memory_order_relaxed);
		const uint64 l_hashStreamPages = performanceMonitor.c2HashStreamPages.load(std::memory_order_relaxed);
		const uint64 l_hashStreamSame = performanceMonitor.c2HashStreamSame.load(std::memory_order_relaxed);
		const uint64 l_dropRecs = performanceMonitor.c2DropOverlapRecs.load(std::memory_order_relaxed);
		const uint64 l_dropIndChk = performanceMonitor.c2DropIndirectChecks.load(std::memory_order_relaxed);
		const uint64 dHashPages = l_hashPages - s_lHashPages;
		const uint64 dHashSame = l_hashSame - s_lHashSame;
		const uint64 dHashChanged = l_hashChanged - s_lHashChanged;
		const uint64 dHashBytes = l_hashBytes - s_lHashBytes;
		const uint64 dHashStreamPages = l_hashStreamPages - s_lHashStreamPages;
		const uint64 dHashStreamSame = l_hashStreamSame - s_lHashStreamSame;
		const uint64 dDropRecs = l_dropRecs - s_lDropRecs;
		const uint64 dDropIndChk = l_dropIndChk - s_lDropIndChk;
		const double l_samePct = dHashPages ? (100.0 * (double)dHashSame / (double)dHashPages) : 0.0;
		WyTracePrintf(f, "[C2] %s bcPages=%llu bcSame=%llu bcChg=%llu bcSamePct=%.2f bcMB=%.2f bcStreamPages=%llu bcStreamSame=%llu dropRecs=%llu dropIndChk=%llu\n",
			tbuf, (unsigned long long)dHashPages, (unsigned long long)dHashSame, (unsigned long long)dHashChanged, l_samePct,
			(double)dHashBytes / (1024.0 * 1024.0), (unsigned long long)dHashStreamPages, (unsigned long long)dHashStreamSame,
			(unsigned long long)dDropRecs, (unsigned long long)dDropIndChk);
		s_lHashPages = l_hashPages; s_lHashSame = l_hashSame; s_lHashChanged = l_hashChanged; s_lHashBytes = l_hashBytes;
		s_lHashStreamPages = l_hashStreamPages; s_lHashStreamSame = l_hashStreamSame;
		s_lDropRecs = l_dropRecs; s_lDropIndChk = l_dropIndChk;
	}
	// OE377: per-second depth->color copy path mix (transfer vs copy-shader)
	{
		static uint32 s_lastDcX = 0, s_lastDcFall = 0;
		const uint32 curDcX = performanceMonitor.wyDcCopyCnt;
		const uint32 curDcFall = performanceMonitor.wyDcFallCnt;
		if (curDcX != s_lastDcX || curDcFall != s_lastDcFall || curCp != s_lastCp)
			WyTracePrintf(f, "[C] %s dcxN=%u dcxTot=%u dcxFall=%u dcxFallTot=%u cpN=%u\n",
				tbuf, curDcX - s_lastDcX, curDcX, curDcFall - s_lastDcFall, curDcFall, curCp - s_lastCp);
		s_lastDcX = curDcX; s_lastDcFall = curDcFall;
	}
	// OE381m: D16 640x368 depth -> R16 640x360 color alias sync source-update attribution
	if (performanceMonitor.wyAliasSyncN != 0 || performanceMonitor.wyAliasSkipN != 0 || performanceMonitor.wyAliasEvReadOnly != 0 ||
		performanceMonitor.wyAliasEvWrite != 0 || performanceMonitor.wyAliasEvOther != 0 ||
		performanceMonitor.wyAliasEvUnknown != 0)
	{
		WyTracePrintf(f, "[H] %s sync=%u skipN=%u evRO/WR/OT/UN=%u/%u/%u/%u bktAllRO/WR/OT/None=%u/%u/%u/%u lastRO/WR/OT/UN/None=%u/%u/%u/%u/%u\n",
			tbuf, performanceMonitor.wyAliasSyncN, performanceMonitor.wyAliasSkipN,
			performanceMonitor.wyAliasEvReadOnly, performanceMonitor.wyAliasEvWrite,
			performanceMonitor.wyAliasEvOther, performanceMonitor.wyAliasEvUnknown,
			performanceMonitor.wyAliasBktAllReadOnly, performanceMonitor.wyAliasBktWrite,
			performanceMonitor.wyAliasBktOther, performanceMonitor.wyAliasBktNone,
			performanceMonitor.wyAliasLastReadOnly, performanceMonitor.wyAliasLastWrite,
			performanceMonitor.wyAliasLastOther, performanceMonitor.wyAliasLastUnknown,
			performanceMonitor.wyAliasLastNone);
	}
	// OE381s: WyTryRecordedSnapshot memcmp diagnostics (opt-in via debug.andwellu.snapcmpdiag=1)
	if (performanceMonitor.wySnapCmpCall != 0 || performanceMonitor.wySnapCmpNoSnap != 0 ||
		performanceMonitor.wySnapCmpMeta != 0 || performanceMonitor.wySnapCmpInacc != 0 ||
		performanceMonitor.wySnapCmpMatch != 0 || performanceMonitor.wySnapCmpMismatch != 0 ||
		WyPerf_VtxLazyRecEnabled())
	{
			uint64_t l_lazyClean = 0, l_lazyDirty = 0, l_safeDirty = 0, l_unsafeMiss = 0;
			uint32_t l_wpOk = 0, l_wpFail = 0, l_wpFault = 0;
				WyAttribSnapshot::GetLazyWatchDiagCounts(l_lazyClean, l_lazyDirty, l_safeDirty, l_unsafeMiss);
#if defined(__ANDROID__)
				WyLazyWatch_GetStats(&l_wpOk, &l_wpFail, &l_wpFault);
#endif
			WyTracePrintf(f, "[L] %s lazyClean=%llu lazyDirty=%llu diagSafeDirty=%llu diagUnsafeMiss=%llu watchProt=%u watchFail=%u watchFault=%u\n", tbuf,
				(unsigned long long)l_lazyClean, (unsigned long long)l_lazyDirty,
				(unsigned long long)l_safeDirty, (unsigned long long)l_unsafeMiss, l_wpOk, l_wpFail, l_wpFault);
		WyTracePrintf(f, "[Z] %s call=%u noSnap=%u meta=%u inacc=%u match=%u mis=%u pages=%u bytes=%llu firstP0/1/2/3/4+=%u/%u/%u/%u/%u firstSum=%llu mPages=%u mRuns=%u rcUnk=%u szMatch=%u/%u/%u/%u/%u szMis=%u/%u/%u/%u/%u\n",
			tbuf, performanceMonitor.wySnapCmpCall, performanceMonitor.wySnapCmpNoSnap,
			performanceMonitor.wySnapCmpMeta, performanceMonitor.wySnapCmpInacc,
			performanceMonitor.wySnapCmpMatch, performanceMonitor.wySnapCmpMismatch,
			performanceMonitor.wySnapCmpPages, (unsigned long long)performanceMonitor.wySnapCmpBytes,
			performanceMonitor.wySnapCmpFirstBkt[0], performanceMonitor.wySnapCmpFirstBkt[1],
			performanceMonitor.wySnapCmpFirstBkt[2], performanceMonitor.wySnapCmpFirstBkt[3],
			performanceMonitor.wySnapCmpFirstBkt[4], (unsigned long long)performanceMonitor.wySnapCmpFirstPageSum,
			performanceMonitor.wySnapCmpMatchPages, performanceMonitor.wySnapCmpMatchRuns,
			performanceMonitor.wySnapCmpRecheckUnknown,
			performanceMonitor.wySnapCmpSzBkt[0][0], performanceMonitor.wySnapCmpSzBkt[1][0],
			performanceMonitor.wySnapCmpSzBkt[2][0], performanceMonitor.wySnapCmpSzBkt[3][0],
			performanceMonitor.wySnapCmpSzBkt[4][0],
			performanceMonitor.wySnapCmpSzBkt[0][1], performanceMonitor.wySnapCmpSzBkt[1][1],
			performanceMonitor.wySnapCmpSzBkt[2][1], performanceMonitor.wySnapCmpSzBkt[3][1],
			performanceMonitor.wySnapCmpSzBkt[4][1]);
	}
	// OE389: WyInvalidateGpuSnapshotWrites read-only scan diagnostics (opt-in via debug.andwellu.snapscanprof=1)
	if (performanceMonitor.wySnapScanCall != 0)
	{
		uint32 bcSum = 0;
		uint64 bsSum = 0;
		for (uint32 i = 0; i < kWySnapScanBktN; ++i)
		{
			bcSum += performanceMonitor.wySnapScanBktCalls[i];
			bsSum += performanceMonitor.wySnapScanBktScans[i];
		}
		WyTracePrintf(f, "[SI] %s call=%u size0=%u nz=%u scans=%llu ex=%u end=%u inv=%u bcSum=%u bsSum=%llu bc=%u/%u/%u/%u/%u/%u/%u/%u/%u bs=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
			tbuf, performanceMonitor.wySnapScanCall, performanceMonitor.wySnapScanSize0,
			performanceMonitor.wySnapScanCall - performanceMonitor.wySnapScanSize0,
			(unsigned long long)performanceMonitor.wySnapScanScans,
			performanceMonitor.wySnapScanExcept, performanceMonitor.wySnapScanEndedBefore, performanceMonitor.wySnapScanInv,
			bcSum, (unsigned long long)bsSum,
			performanceMonitor.wySnapScanBktCalls[0], performanceMonitor.wySnapScanBktCalls[1],
			performanceMonitor.wySnapScanBktCalls[2], performanceMonitor.wySnapScanBktCalls[3],
			performanceMonitor.wySnapScanBktCalls[4], performanceMonitor.wySnapScanBktCalls[5],
			performanceMonitor.wySnapScanBktCalls[6], performanceMonitor.wySnapScanBktCalls[7],
			performanceMonitor.wySnapScanBktCalls[8],
			(unsigned long long)performanceMonitor.wySnapScanBktScans[0], (unsigned long long)performanceMonitor.wySnapScanBktScans[1],
			(unsigned long long)performanceMonitor.wySnapScanBktScans[2], (unsigned long long)performanceMonitor.wySnapScanBktScans[3],
			(unsigned long long)performanceMonitor.wySnapScanBktScans[4], (unsigned long long)performanceMonitor.wySnapScanBktScans[5],
			(unsigned long long)performanceMonitor.wySnapScanBktScans[6], (unsigned long long)performanceMonitor.wySnapScanBktScans[7],
			(unsigned long long)performanceMonitor.wySnapScanBktScans[8]);
		// OE390: shadow upper-bound diagnostic (read-only, same snapscanprof prop)
		WyTracePrintf(f, "[SB] %s origScans=%llu skip=%llu keep=%llu err=%llu skipPct=%.2f boundMax=%u\n",
			tbuf, (unsigned long long)performanceMonitor.wySnapScanScans,
			(unsigned long long)performanceMonitor.wySnapShadowSkipped,
			(unsigned long long)performanceMonitor.wySnapShadowKept,
			(unsigned long long)performanceMonitor.wySnapShadowErr,
			performanceMonitor.wySnapScanScans ? (100.0 * (double)performanceMonitor.wySnapShadowSkipped / (double)performanceMonitor.wySnapScanScans) : 0.0,
			performanceMonitor.wySnapShadowBoundMax);
	}
	// OE375b: ring spill caller attribution.  Each slot is call/hit/open-pass-break.
	// site0=vertex bind, site1=orphan rebind, site2=uniform fill, site3=uniform scratch,
	// site4=bufferCache_copy, site6=uniform mirror, site7=other.
	{
		char spBuf[256];
		int pos = 0;
		for (uint32 i = 0; i < 8; ++i)
			pos += snprintf(spBuf + pos, sizeof(spBuf) - pos, "%ss%u=%u/%u/%u", (i ? " " : ""), i,
				performanceMonitor.wySpillCall[i], performanceMonitor.wySpillHit[i], performanceMonitor.wySpillBreak[i]);
		WyTracePrintf(f, "[B] %s %s vtx=%u/%u/%u/%u/%u/%lluKB sp=%u bf=%u bm=%u bs=%u mm=%u ma=%u ms=%u mo=%u mx=%u gc=%u pb=%u ck=%lluKB mz=%u sd=%u\n", tbuf, spBuf,
			performanceMonitor.wyVtxSnapTry, performanceMonitor.wyVtxSnapCover,
			performanceMonitor.wyVtxSnapOk, performanceMonitor.wyVtxSnapHit,
			performanceMonitor.wyVtxSnapFail, (unsigned long long)(performanceMonitor.wyVtxSnapBytes / 1024),
			performanceMonitor.wyVtxSnapPromoted, performanceMonitor.wyVtxSnapBaseFast,
			performanceMonitor.wyVtxSnapBaseCpuMap, performanceMonitor.wyVtxSnapBaseScan,
			performanceMonitor.wyVtxSnapMapMiss, performanceMonitor.wyVtxSnapMapAbsent,
			performanceMonitor.wyVtxSnapMapStale, performanceMonitor.wyVtxSnapMirrorOnly,
			performanceMonitor.wyVtxSnapMixedGap, performanceMonitor.wyVtxSnapGapCopy,
			performanceMonitor.wyVtxSnapPassBreak, (unsigned long long)(performanceMonitor.wyVtxSnapCopyBytes / 1024),
			performanceMonitor.wyVtxSnapMirrorSkip, performanceMonitor.wyVtxSnapSingleDirect);
	}
	// OE383: vertex-base reuse shadow diagnostic (opt-in via debug.andwellu.vtxbasediag=1)
	if (performanceMonitor.wyVtxBaseDiagTry != 0 || performanceMonitor.wyVtxBaseDiagAllCopyBytes != 0)
	{
		WyTracePrintf(f, "[BR] %s try=%u smp=%u eq=%u mis=%u pcs=%u eqPcs=%u cmpB=%llu needB=%llu saveB=%llu allCopyB=%llu\n",
			tbuf, performanceMonitor.wyVtxBaseDiagTry, performanceMonitor.wyVtxBaseDiagSampled,
			performanceMonitor.wyVtxBaseDiagEq, performanceMonitor.wyVtxBaseDiagMis,
			performanceMonitor.wyVtxBaseDiagPieces, performanceMonitor.wyVtxBaseDiagEqPieces,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagCmpBytes,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagCmpNeedBytes,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagSavedBytes,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagAllCopyBytes);
	}
	// OE383f: multi-piece contiguous ring direct-bind shadow diagnostic (opt-in via debug.andwellu.vtxmultidiag=1)
	if (WyPerf_VtxMultiDiagEnabled())
	{
		WyTracePrintf(f, "[MD] %s asmCalls=%u asmBytes=%llu singleReq=%u singleBytes=%llu candReq=%u candCalls=%u candBytes=%llu cand2=%u cand3=%u cand4=%u candBaseReq=%u candBaseBytes=%llu failRec=%u failCov=%u failDelta=%u failAlign=%u failLife=%u\n",
			tbuf, performanceMonitor.wyVtxMultiDiagAsmCalls,
			(unsigned long long)performanceMonitor.wyVtxMultiDiagAsmBytes,
			performanceMonitor.wyVtxMultiDiagSingleReq,
			(unsigned long long)performanceMonitor.wyVtxMultiDiagSingleBytes,
			performanceMonitor.wyVtxMultiDiagCandReq, performanceMonitor.wyVtxMultiDiagCandCalls,
			(unsigned long long)performanceMonitor.wyVtxMultiDiagCandBytes,
			performanceMonitor.wyVtxMultiDiagCand2, performanceMonitor.wyVtxMultiDiagCand3, performanceMonitor.wyVtxMultiDiagCand4,
			performanceMonitor.wyVtxMultiDiagCandBaseReq,
			(unsigned long long)performanceMonitor.wyVtxMultiDiagCandBaseBytes,
			performanceMonitor.wyVtxMultiDiagFailRec, performanceMonitor.wyVtxMultiDiagFailCov,
			performanceMonitor.wyVtxMultiDiagFailDelta, performanceMonitor.wyVtxMultiDiagFailAlign,
			performanceMonitor.wyVtxMultiDiagFailLife);
	}
	// OE384: read-only vertex assembler outcome buckets (opt-in via debug.andwellu.vtxasmprof=1)
	if (WyPerf_VtxAsmProfEnabled())
	{
		char asSrc[3][384];
		char asMix[3][1024];
		char asPub[3][1024];
		for (uint32 s = 0; s < 3; ++s)
		{
			uint32 l_eqRdy = performanceMonitor.wyAsmProfPubBucket[s][1][0][0] + performanceMonitor.wyAsmProfPubBucket[s][1][0][1] +
				performanceMonitor.wyAsmProfPubBucket[s][1][0][2] + performanceMonitor.wyAsmProfPubBucket[s][1][0][3];
			uint32 l_eqGpu = performanceMonitor.wyAsmProfPubBucket[s][1][1][0] + performanceMonitor.wyAsmProfPubBucket[s][1][1][1] +
				performanceMonitor.wyAsmProfPubBucket[s][1][1][2] + performanceMonitor.wyAsmProfPubBucket[s][1][1][3];
			uint32 l_neRdy = performanceMonitor.wyAsmProfPubBucket[s][0][0][0] + performanceMonitor.wyAsmProfPubBucket[s][0][0][1] +
				performanceMonitor.wyAsmProfPubBucket[s][0][0][2] + performanceMonitor.wyAsmProfPubBucket[s][0][0][3];
			uint32 l_neGpu = performanceMonitor.wyAsmProfPubBucket[s][0][1][0] + performanceMonitor.wyAsmProfPubBucket[s][0][1][1] +
				performanceMonitor.wyAsmProfPubBucket[s][0][1][2] + performanceMonitor.wyAsmProfPubBucket[s][0][1][3];
			snprintf(asPub[s], sizeof(asPub[s]),
				"pub=%u/emptyRdy=%u/emptyGpu=%u/nf=%u/eqRdy=%u/eqGpu=%u/neRdy=%u/neGpu=%u/eqRdyPtr=%u/%u/%u/%u/eqGpuPtr=%u/%u/%u/%u/neRdyPtr=%u/%u/%u/%u/neGpuPtr=%u/%u/%u/%u/genDiff=%u/invDiff=%u/sameGenInv=%u/genDiffPtr=%u/%u/%u/%u/invDiffPtr=%u/%u/%u/%u/sameGenInvPtr=%u/%u/%u/%u",
				performanceMonitor.wyAsmProfPubSrc[s],
				performanceMonitor.wyAsmProfPubOldEmpty[s][0], performanceMonitor.wyAsmProfPubOldEmpty[s][1],
				performanceMonitor.wyAsmProfPubNoFast[s], l_eqRdy, l_eqGpu, l_neRdy, l_neGpu,
				performanceMonitor.wyAsmProfPubBucket[s][1][0][0], performanceMonitor.wyAsmProfPubBucket[s][1][0][1],
				performanceMonitor.wyAsmProfPubBucket[s][1][0][2], performanceMonitor.wyAsmProfPubBucket[s][1][0][3],
				performanceMonitor.wyAsmProfPubBucket[s][1][1][0], performanceMonitor.wyAsmProfPubBucket[s][1][1][1],
				performanceMonitor.wyAsmProfPubBucket[s][1][1][2], performanceMonitor.wyAsmProfPubBucket[s][1][1][3],
				performanceMonitor.wyAsmProfPubBucket[s][0][0][0], performanceMonitor.wyAsmProfPubBucket[s][0][0][1],
				performanceMonitor.wyAsmProfPubBucket[s][0][0][2], performanceMonitor.wyAsmProfPubBucket[s][0][0][3],
				performanceMonitor.wyAsmProfPubBucket[s][0][1][0], performanceMonitor.wyAsmProfPubBucket[s][0][1][1],
				performanceMonitor.wyAsmProfPubBucket[s][0][1][2], performanceMonitor.wyAsmProfPubBucket[s][0][1][3],
				performanceMonitor.wyAsmProfPubInvSrc[s][0], performanceMonitor.wyAsmProfPubInvSrc[s][1], performanceMonitor.wyAsmProfPubInvSrc[s][2],
				performanceMonitor.wyAsmProfPubInvPtr[s][0][0], performanceMonitor.wyAsmProfPubInvPtr[s][0][1],
				performanceMonitor.wyAsmProfPubInvPtr[s][0][2], performanceMonitor.wyAsmProfPubInvPtr[s][0][3],
				performanceMonitor.wyAsmProfPubInvPtr[s][1][0], performanceMonitor.wyAsmProfPubInvPtr[s][1][1],
				performanceMonitor.wyAsmProfPubInvPtr[s][1][2], performanceMonitor.wyAsmProfPubInvPtr[s][1][3],
				performanceMonitor.wyAsmProfPubInvPtr[s][2][0], performanceMonitor.wyAsmProfPubInvPtr[s][2][1],
				performanceMonitor.wyAsmProfPubInvPtr[s][2][2], performanceMonitor.wyAsmProfPubInvPtr[s][2][3]);
			asSrc[s][0] = 0;
			asMix[s][0] = 0;
			int p = 0;
			p += snprintf(asSrc[s] + p, sizeof(asSrc[s]) - p,
				"calls=%u/try=%u/hit=%u/dir=%u/bld=%u/msk=%u/fail=%u/cpN=%u/cpB=%llu/gpB=%llu/scan=%llu",
				performanceMonitor.wyAsmProfSrcCalls[s], performanceMonitor.wyAsmProfSrcTry[s],
				performanceMonitor.wyAsmProfOut[s][0], performanceMonitor.wyAsmProfOut[s][1],
				performanceMonitor.wyAsmProfOut[s][2], performanceMonitor.wyAsmProfOut[s][3],
				performanceMonitor.wyAsmProfOut[s][4],
				performanceMonitor.wyAsmProfCpuCopyCalls[s][0] + performanceMonitor.wyAsmProfCpuCopyCalls[s][1] +
					performanceMonitor.wyAsmProfCpuCopyCalls[s][2] + performanceMonitor.wyAsmProfCpuCopyCalls[s][3] +
					performanceMonitor.wyAsmProfCpuCopyCalls[s][4],
				(unsigned long long)(performanceMonitor.wyAsmProfCpuCopyBytes[s][0] + performanceMonitor.wyAsmProfCpuCopyBytes[s][1] +
					performanceMonitor.wyAsmProfCpuCopyBytes[s][2] + performanceMonitor.wyAsmProfCpuCopyBytes[s][3] +
					performanceMonitor.wyAsmProfCpuCopyBytes[s][4]),
				(unsigned long long)(performanceMonitor.wyAsmProfGpuCopyBytes[s][0] + performanceMonitor.wyAsmProfGpuCopyBytes[s][1] +
					performanceMonitor.wyAsmProfGpuCopyBytes[s][2] + performanceMonitor.wyAsmProfGpuCopyBytes[s][3] +
					performanceMonitor.wyAsmProfGpuCopyBytes[s][4]),
				(unsigned long long)(performanceMonitor.wyAsmProfRecScans[s][0] + performanceMonitor.wyAsmProfRecScans[s][1] +
					performanceMonitor.wyAsmProfRecScans[s][2] + performanceMonitor.wyAsmProfRecScans[s][3] +
					performanceMonitor.wyAsmProfRecScans[s][4]));
			int mp = 0;
			for (uint32 m = 1; m < 8; ++m)
			{
				if (performanceMonitor.wyAsmProfMixCalls[s][m] == 0 && performanceMonitor.wyAsmProfMixBytes[s][m] == 0)
					continue;
				mp += snprintf(asMix[s] + mp, sizeof(asMix[s]) - mp, "%s%u:%u/%llu/%u/%llu/%llu",
					(mp ? "," : ""), m, performanceMonitor.wyAsmProfMixCalls[s][m],
					(unsigned long long)performanceMonitor.wyAsmProfMixBytes[s][m],
					performanceMonitor.wyAsmProfMixCpuCopyCalls[s][m],
					(unsigned long long)performanceMonitor.wyAsmProfMixCpuCopyBytes[s][m],
					(unsigned long long)performanceMonitor.wyAsmProfMixGpuCopyBytes[s][m]);
				if (mp >= (int)sizeof(asMix[s]) - 1)
					break;
			}
			if (mp == 0)
				snprintf(asMix[s], sizeof(asMix[s]), "-");
		}
		const uint32 l_trySum = performanceMonitor.wyAsmProfSrcTry[0] + performanceMonitor.wyAsmProfSrcTry[1] + performanceMonitor.wyAsmProfSrcTry[2];
		WyTracePrintf(f, "[A] %s try=%u inv=%u v:%s o:%s u:%s\n", tbuf, l_trySum, performanceMonitor.wyAsmProfInvalid,
			asSrc[0], asSrc[1], asSrc[2]);
		WyTracePrintf(f, "[AM] %s v:%s o:%s u:%s\n", tbuf, asMix[0], asMix[1], asMix[2]);
			WyTracePrintf(f, "[AP] %s v:%s o:%s u:%s\n", tbuf, asPub[0], asPub[1], asPub[2]);
		WyTracePrintf(f, "[AG] %s skip=%u/%u/%u err=%u/%u/%u\n", tbuf,
			performanceMonitor.wyAsmGuardSkip[0], performanceMonitor.wyAsmGuardSkip[1], performanceMonitor.wyAsmGuardSkip[2],
			performanceMonitor.wyAsmGuardErr[0], performanceMonitor.wyAsmGuardErr[1], performanceMonitor.wyAsmGuardErr[2]);
	}
	// OE383b: targeted clear-break attribution + alias + post-clear event order + shadow pass (opt-in clrprof=1)
	if (WyPerf_ClrBreakProfEnabled())
	{
		static const char* kWyEvNames[WYCLR_EV_COUNT] = { "smp", "att", "cps", "cpd", "up", "rb", "des", "sub", "oth" };
		uint32 l_anyPend = 0;
		uint32 l_pendCalls = 0;
		uint32 l_trackUnk = 0;
		for (uint32 i = 0; i < kWyClrTrackN; ++i)
		{
			const WyClrShadow::TrackSlot& l_meta = s_wyClrTrackTable.slots[i];
			if (l_meta.used && l_meta.pending)
			{
				l_anyPend++;
				l_pendCalls += l_meta.pendingCalls;
			}
			if (l_meta.used)
				l_trackUnk += s_wyClrTracks[i].unkConfl;
		}
		if (s_wyClrProfSlotN != 0 || s_wyClrActive.active || l_anyPend != 0 || s_wyShadow.open)
		{
			if (s_wyClrProfSlotN != 0)
			{
				for (uint32 si = 0; si < s_wyClrProfSlotN; ++si)
				{
					const WyClrProfFboSlot& l_slot = s_wyClrProfSlots[si];
					char cbBuf[2048];
					int cbPos = 0;
					cbBuf[0] = 0;
					for (uint32 i = 0; i < kWyClrProfTopN; ++i)
					{
						if (l_slot.topCalls[i] == 0)
							continue;
						const uint32 l_ext = l_slot.topExt[i];
						const uint32 l_flags = l_slot.topFlags[i];
						cbPos += snprintf(cbBuf + cbPos, sizeof(cbBuf) - cbPos, "%s%08x:%ux%u/f%04x:%c:%u:%u/%u/%u/%u:A%u/%u/%u",
							(cbPos ? "," : ""), l_slot.topPhys[i], l_ext >> 16, l_ext & 0xFFFF,
							l_slot.topFmt[i], (l_flags & 2) ? 'D' : 'C', l_flags & 1,
							l_slot.topCalls[i], l_slot.topMatch[i], l_slot.topNoBrk[i], l_slot.topUnknown[i],
							l_slot.topAliasOv[i], l_slot.topAliasNo[i], l_slot.topAliasUnk[i]);
						if (cbPos >= (int)sizeof(cbBuf) - 1)
							break;
					}
					char evBuf[512];
					int evPos = 0;
					evBuf[0] = 0;
					for (uint32 ei = 0; ei < WYCLR_EV_COUNT; ++ei)
					{
						if (l_slot.evRes[ei] == 0 && l_slot.evBrk[ei] == 0)
							continue;
						evPos += snprintf(evBuf + evPos, sizeof(evBuf) - evPos, "%s%s:%u/%u",
							(evPos ? "," : ""), kWyEvNames[ei], l_slot.evRes[ei], l_slot.evBrk[ei]);
						if (evPos >= (int)sizeof(evBuf) - 1)
							break;
					}
					const uint32 l_pendCallSlot = (s_wyClrActive.active && s_wyClrActive.fbo == l_slot.fbo) ? 1u : 0u;
					const uint32 l_shFixed = l_slot.shNormal + l_slot.shFlush + l_slot.shNoopForce + l_slot.shNoopClearForce + l_slot.shNoopRaw;
					const uint32 l_shBrk = l_shFixed + l_slot.shNoopUnk;
					const uint32 l_shUpper = l_slot.actualBreaks > l_shFixed ? (l_slot.actualBreaks - l_shFixed) : 0u;
					WyTracePrintf(f, "[CB] %s fbo=%08x calls=%u col=%u dep=%u self=%u other=%u nzMip=%u nzSl=%u match=%u unmat=%u noBrk=%u unk=%u ovf=%u actualBrk=%u defer=%u alias=%u/%u/%u ev=%s shBrk=%u shNorm=%u shFlush=%u shNF=%u shNCF=%u shNU=%u shNRaw=%u shCont=%u shDup=%u shSame=%u shSNO=%u shUp=%u top=%s\n",
						tbuf, l_slot.fbo, l_slot.calls, l_slot.colCalls, l_slot.depCalls,
						l_slot.selfCalls, l_slot.otherCalls, l_slot.nzMip, l_slot.nzSlice,
						l_slot.matchedClr, l_slot.unmatchedClr, l_slot.noBrk, l_slot.unknown,
						l_slot.topOvf, l_slot.actualBreaks, l_slot.deferredClr,
						l_slot.aliasOv, l_slot.aliasNo, l_slot.aliasUnk,
						evBuf[0] ? evBuf : "none", l_shBrk, l_slot.shNormal, l_slot.shFlush,
						l_slot.shNoopForce, l_slot.shNoopClearForce, l_slot.shNoopUnk, l_slot.shNoopRaw,
						l_slot.shContClr, l_slot.shDup, l_slot.shSameSkip, l_slot.shSkipNoOpen, l_shUpper, cbBuf);
					if (l_pendCallSlot && s_wyClrActive.state == 0)
					{
						// active call is intentionally not included until it exits; preserved across intervals
					}
				}
				if (s_wyClrProfFboOvf != 0)
					WyTracePrintf(f, "[CB] %s fboOvf=%u\n", tbuf, s_wyClrProfFboOvf);
			}
			WyTracePrintf(f, "[CS] %s shadowOpen=%u shadowFbo=%08x actualOpen=%u needReop=%u shadowBrk=%u normal=%u flush=%u noop=%u noopForce=%u noopClearForce=%u noopRaw=%u noopUnk=%u noopDup=%u contClr=%u fifo=%u noopCalls=%u noopSame=%u noopTot=%u skipClr=%u skipNoOpen=%u pendTrack=%u pendCalls=%u trackOvf=%u trkRec=%u trkEv=%u trkEvCalls=%u trkEvUnk=%u activeCall=%u activeState=%u lastCmd=%llu\n",
				tbuf, s_wyShadow.open ? 1u : 0u, s_wyShadow.fbo, s_wyShadow.actualTargetOpen ? 1u : 0u,
				s_wyShadow.needsReopen ? 1u : 0u, s_wyShadowBreaks, s_wyShadowNormal, s_wyShadowFlush,
				s_wyShadowNoop, s_wyShadowNoopForce, s_wyShadowNoopClearForce, s_wyShadowNoopRaw,
				s_wyShadowNoopUnk, s_wyShadowNoopDup, s_wyShadowContClr, s_wyShadow.fifoPending,
				s_wyShadowNoopCalls, s_wyShadowNoopSame, s_wyShadowNoopCallsTotal,
				s_wyShadowSkippedClr, s_wyShadowSkipNoOpen,
				l_anyPend, l_pendCalls, s_wyClrTrackTable.overflow, s_wyClrTrackTable.recycled,
				s_wyClrEvictedTracks, s_wyClrEvictedCalls, s_wyClrEvictedUnk,
				s_wyClrActive.active ? 1u : 0u, s_wyClrActive.state,
				(unsigned long long)s_wyClrLastCmd);
			for (uint32 ti = 0; ti < kWyClrTrackN; ++ti)
			{
				const WyClrShadow::TrackSlot& tMeta = s_wyClrTrackTable.slots[ti];
				if (!tMeta.used)
					continue;
				const WyClrTrack& t = s_wyClrTracks[ti];
				char evBuf[512];
				int evPos = 0;
				evBuf[0] = 0;
				for (uint32 ei = 0; ei < WYCLR_EV_COUNT; ++ei)
				{
					if (t.evRes[ei] == 0 && t.evBrk[ei] == 0)
						continue;
					evPos += snprintf(evBuf + evPos, sizeof(evBuf) - evPos, "%s%s:%u/%u",
						(evPos ? "," : ""), kWyEvNames[ei], t.evRes[ei], t.evBrk[ei]);
					if (evPos >= (int)sizeof(evBuf) - 1)
						break;
				}
				WyTracePrintf(f, "[CT] %s fbo=%08x key=%08x:%ux%u/f%04x:s%d/m%d range=%08x-%08x calls=%u resolved=%u pend=%u/%u alias=%u/%u/%u ev=%s first=%s@%llu last=%s@%llu unk=%u\n",
					tbuf, t.fbo, t.texPhys, t.texExt >> 16, t.texExt & 0xFFFF, t.texFmt,
					(int)t.slice, (int)t.mip, t.rangeStart, t.rangeEnd, t.clearCalls, t.resolvedCalls,
					tMeta.pending ? 1u : 0u, tMeta.pendingCalls, t.aliasOv, t.aliasNo, t.aliasUnk,
					evBuf[0] ? evBuf : "none",
					t.firstEv < WYCLR_EV_COUNT ? kWyEvNames[t.firstEv] : "none", (unsigned long long)t.firstCmd,
					t.lastEv < WYCLR_EV_COUNT ? kWyEvNames[t.lastEv] : "none", (unsigned long long)t.lastCmd,
					t.unkConfl);
			}
		}
		(void)l_trackUnk;
	}
	// OE381j: snapshot pass-break attribution by FBO (ext/fmt, mixed/pure, vertex/uniform, mixed-vertex/pure-uniform, reopen)
	if (performanceMonitor.wyVtxSnapPassBreak != 0 || performanceMonitor.wyVtxSnapBrkReopenSame != 0 ||
		performanceMonitor.wyVtxSnapBrkReopenDiff != 0 || performanceMonitor.wyVtxSnapBrkOther != 0 ||
		performanceMonitor.wyVtxSnapUniPureEvents != 0 || performanceMonitor.wyUniMirrorDirect != 0 ||
		performanceMonitor.wyUniMirrorFailAlign != 0 || performanceMonitor.wyUniMirrorFailRange != 0 ||
		performanceMonitor.wyUniMirrorFailRec != 0 || performanceMonitor.wyUniMirrorFailDs != 0 ||
		performanceMonitor.wyCpuShadowGapHit != 0 || performanceMonitor.wyCpuShadowGapMiss != 0 ||
		performanceMonitor.wyCpuShadowFillHit != 0 || performanceMonitor.wyCpuShadowFillScratch != 0)
	{
		char bkBuf[768];
		bkBuf[0] = 0;
		int bkPos = 0;
		for (uint32 i = 0; i < 8; ++i)
		{
			if (performanceMonitor.wyVtxSnapBrkCnt[i] == 0)
				continue;
			const uint32 l_ext = performanceMonitor.wyVtxSnapBrkExt[i];
			const uint32 l_fmt = performanceMonitor.wyVtxSnapBrkFmt[i];
			bkPos += snprintf(bkBuf + bkPos, sizeof(bkBuf) - bkPos, "%s%08x:%ux%u/f%02x%02x:%u/%u/%u/%u/%u/%u/%u",
				(bkPos ? "," : ""), performanceMonitor.wyVtxSnapBrkFbo[i], l_ext >> 16, l_ext & 0xFFFF,
				(l_fmt >> 8) & 0xFF, l_fmt & 0xFF,
				performanceMonitor.wyVtxSnapBrkCnt[i], performanceMonitor.wyVtxSnapBrkMixed[i],
				performanceMonitor.wyVtxSnapBrkPure[i], performanceMonitor.wyVtxSnapBrkVert[i],
				performanceMonitor.wyVtxSnapBrkUni[i], performanceMonitor.wyVtxSnapBrkMV[i],
				performanceMonitor.wyVtxSnapBrkPU[i]);
			if (bkPos >= (int)sizeof(bkBuf) - 1) break;
		}
		WyTracePrintf(f, "[B2] %s brk=%s ovf=%u reopen=%u/%u/%u unipure=%u ual=%u urg=%u uno=%u ucand=%u udir=%u/%u uf=%u/%u/%u/%u csh=%u/%u/%llu/%u osf=%u/%u/%llu o3=%u/%u/%u/%u/%llu/%llu\n", tbuf,
			(bkBuf[0] ? bkBuf : "none"), performanceMonitor.wyVtxSnapBrkOverflow,
			performanceMonitor.wyVtxSnapBrkReopenSame, performanceMonitor.wyVtxSnapBrkReopenDiff,
			performanceMonitor.wyVtxSnapBrkOther, performanceMonitor.wyVtxSnapUniPureEvents,
			performanceMonitor.wyVtxSnapUniStageAligned, performanceMonitor.wyVtxSnapUniStageRange,
			performanceMonitor.wyVtxSnapUniStageNoRec, performanceMonitor.wyVtxSnapUniStageCand,
			performanceMonitor.wyUniMirrorDirect, performanceMonitor.wyUniMirrorDirectOpen,
			performanceMonitor.wyUniMirrorFailAlign, performanceMonitor.wyUniMirrorFailRange,
			performanceMonitor.wyUniMirrorFailRec, performanceMonitor.wyUniMirrorFailDs,
			performanceMonitor.wyCpuShadowGapHit, performanceMonitor.wyCpuShadowGapMiss,
			(unsigned long long)performanceMonitor.wyCpuShadowBytes, performanceMonitor.wyCpuShadowBreakSaved,
			performanceMonitor.wyCpuShadowFillHit, performanceMonitor.wyCpuShadowFillScratch,
			(unsigned long long)performanceMonitor.wyCpuShadowFillBytes,
			performanceMonitor.wyOptLayoutTex, performanceMonitor.wyOptMutableDropped,
			performanceMonitor.wyOptMutableCrossFmt, performanceMonitor.wyOptSelfDepUnsafe,
			(unsigned long long)performanceMonitor.wyOptAttachTrans, (unsigned long long)performanceMonitor.wyOptSampleTrans);
	}
	if (performanceMonitor.wyVtxShadowSrcHit != 0 || performanceMonitor.wyVtxShadowSrcFallback != 0 ||
		performanceMonitor.wyVtxShadowSrcBytes != 0 || performanceMonitor.wyVtxShadowSrcCoalesce != 0 ||
		performanceMonitor.wyVtxShadowDiagCmp != 0 || performanceMonitor.wyVtxShadowDiagUnsafe != 0 ||
		performanceMonitor.wyRingShadowGpuWrites != 0 || performanceMonitor.wyRingShadowGpuUnits != 0 ||
		performanceMonitor.wyRingShadowGpuBad != 0 || performanceMonitor.wyRingShadowWrapClears != 0 ||
		performanceMonitor.wyRingShadowWrapBad != 0 || performanceMonitor.wyRingShadowRebuilds != 0 ||
		performanceMonitor.wyRingShadowRebuildPieces != 0 || performanceMonitor.wyRingShadowRebuildBad != 0 ||
		performanceMonitor.wyRingShadowRecordInvalid != 0 || performanceMonitor.wyRingShadowBitmapFallback != 0 ||
		performanceMonitor.wyRingShadowCpuBytes != 0)
	{
		WyTracePrintf(f, "[US] %s hit=%u fallback=%u bytes=%llu coalesce=%u cmp=%u unsafe=%u gpuWr=%u gpuUnits=%llu gpuBad=%u wrapClr=%u wrapBad=%u rebuild=%u rbPieces=%llu rbBad=%u recInv=%u bmFb=%u cpuBytes=%llu\n", tbuf,
			performanceMonitor.wyVtxShadowSrcHit, performanceMonitor.wyVtxShadowSrcFallback,
			(unsigned long long)performanceMonitor.wyVtxShadowSrcBytes, performanceMonitor.wyVtxShadowSrcCoalesce,
			performanceMonitor.wyVtxShadowDiagCmp, performanceMonitor.wyVtxShadowDiagUnsafe,
			performanceMonitor.wyRingShadowGpuWrites, (unsigned long long)performanceMonitor.wyRingShadowGpuUnits,
			performanceMonitor.wyRingShadowGpuBad, performanceMonitor.wyRingShadowWrapClears,
			performanceMonitor.wyRingShadowWrapBad, performanceMonitor.wyRingShadowRebuilds,
			(unsigned long long)performanceMonitor.wyRingShadowRebuildPieces, performanceMonitor.wyRingShadowRebuildBad,
			performanceMonitor.wyRingShadowRecordInvalid, performanceMonitor.wyRingShadowBitmapFallback,
			(unsigned long long)performanceMonitor.wyRingShadowCpuBytes);
	}
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
	// Inject-build only: read-only counters for the sampling memcmp overhead (calls / bytes / CPU ns).
	if (performanceMonitor.wyRingShadowSampleMemcmpCalls != 0 || performanceMonitor.wyRingShadowSampleMemcmpBytes != 0 ||
		performanceMonitor.wyRingShadowSampleMemcmpNs != 0)
	{
		WyTracePrintf(f, "[UQ] %s sampCalls=%llu sampBytes=%llu sampNs=%llu\n", tbuf,
			(unsigned long long)performanceMonitor.wyRingShadowSampleMemcmpCalls,
			(unsigned long long)performanceMonitor.wyRingShadowSampleMemcmpBytes,
			(unsigned long long)performanceMonitor.wyRingShadowSampleMemcmpNs);
	}
#endif
	// OE381v: per-FBO render-pass break attribution by caller category (opt-in debug.andwellu.fbobreakprof=1)
	if (performanceMonitor.wyFboBrkTot != 0)
	{
		// Print the 10 FBO entries with the most breaks (sorted by total), keeping overflow visible in the header.
		uint32 topIdx[10];
		for (uint32 j = 0; j < 10; ++j) topIdx[j] = 0xFFFFFFFFu;
		for (uint32 i = 0; i < performanceMonitor.wyFboBrkN; ++i)
		{
			const uint32 l_tot = performanceMonitor.wyFboBrkTotE[i];
			for (uint32 j = 0; j < 10; ++j)
			{
				if (topIdx[j] == 0xFFFFFFFFu || l_tot > performanceMonitor.wyFboBrkTotE[topIdx[j]])
				{
					for (int k = 9; k > (int)j; --k) topIdx[k] = topIdx[k - 1];
					topIdx[j] = i;
					break;
				}
			}
		}
		char kbBuf[1792];
		kbBuf[0] = 0;
		int kbPos = 0;
		for (uint32 j = 0; j < 10; ++j)
		{
			if (topIdx[j] == 0xFFFFFFFFu) break;
			const uint32 i = topIdx[j];
			const uint32 l_ext = performanceMonitor.wyFboBrkExt[i];
			const uint32 l_fmt = performanceMonitor.wyFboBrkFmt[i];
			kbPos += snprintf(kbBuf + kbPos, sizeof(kbBuf) - kbPos, "%s%08x:%ux%u/f%02x%02x:%u[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u]",
				(j ? "," : ""), performanceMonitor.wyFboBrkFbo[i], l_ext >> 16, l_ext & 0xFFFF,
				l_fmt & 0xFF, (l_fmt >> 8) & 0xFF, performanceMonitor.wyFboBrkTotE[i],
				performanceMonitor.wyFboBrkCatE[i][0], performanceMonitor.wyFboBrkCatE[i][1],
				performanceMonitor.wyFboBrkCatE[i][2], performanceMonitor.wyFboBrkCatE[i][3],
				performanceMonitor.wyFboBrkCatE[i][4], performanceMonitor.wyFboBrkCatE[i][5],
				performanceMonitor.wyFboBrkCatE[i][6], performanceMonitor.wyFboBrkCatE[i][7],
				performanceMonitor.wyFboBrkCatE[i][8], performanceMonitor.wyFboBrkCatE[i][9],
				performanceMonitor.wyFboBrkCatE[i][10]);
			if (kbPos >= (int)sizeof(kbBuf) - 1) break;
		}
		WyTracePrintf(f, "[N] %s tot=%u ovf=%u cat[oth,same,sw,clr,cpy,rb,qry,vtxv,vtxu,snapBrk,sub]=%u/%u/%u/%u/%u/%u/%u/%u/%u/%u/%u top=%s\n",
			tbuf, performanceMonitor.wyFboBrkTot, performanceMonitor.wyFboBrkOverflow,
			performanceMonitor.wyFboBrkCat[0], performanceMonitor.wyFboBrkCat[1],
			performanceMonitor.wyFboBrkCat[2], performanceMonitor.wyFboBrkCat[3],
			performanceMonitor.wyFboBrkCat[4], performanceMonitor.wyFboBrkCat[5],
			performanceMonitor.wyFboBrkCat[6], performanceMonitor.wyFboBrkCat[7],
			performanceMonitor.wyFboBrkCat[8], performanceMonitor.wyFboBrkCat[9],
			performanceMonitor.wyFboBrkCat[10], (kbBuf[0] ? kbBuf : "none"));
		// OE381w: same-FBO split condition diagnostics (same event predicates; independent of deprelax switch)
		if (performanceMonitor.wySameSplitTot != 0)
		{
			WyTracePrintf(f, "[M] %s tot=%u depthOnly=%u readOnly=%u touched=%u noNonPixel=%u wouldHit=%u selfDep=%u forceWrite=%u barrierAvoid=%u nonPixel=%u vertexDepthDep=%u colorOrMixed=%u actualRelax=%u\n",
				tbuf, performanceMonitor.wySameSplitTot,
				performanceMonitor.wySameSplitDepthOnly, performanceMonitor.wySameSplitReadOnly,
				performanceMonitor.wySameSplitPassTouched, performanceMonitor.wySameSplitNoNonPixelDep,
				performanceMonitor.wySameSplitRelaxWouldHit, performanceMonitor.wySameSplitSelfDep,
				performanceMonitor.wySameSplitForceWrite, performanceMonitor.wySameSplitBarrierAvoid,
				performanceMonitor.wySameSplitNonPixelDep, performanceMonitor.wySameSplitVertexDep,
				performanceMonitor.wySameSplitColorOrMixed, performanceMonitor.wySameSplitActualRelax);
		}
	}
	// OE382: 720p depth split / content-change feasibility counters (opt-in depth720diag=1)
	if (performanceMonitor.wyD720SameDepth != 0 || performanceMonitor.wyD720WouldRelax != 0 ||
		performanceMonitor.wyD720Split != 0 || performanceMonitor.wyD720WriteOnset != 0 ||
		performanceMonitor.wyD720Clear != 0 || performanceMonitor.wyD720InPassClear != 0 ||
		performanceMonitor.wyD720Copy != 0 || performanceMonitor.wyD720SampleOnset != 0 || performanceMonitor.wyD720Refresh != 0 ||
		performanceMonitor.wyD720CandDepth != 0 || performanceMonitor.wyD720CandOtherFbo != 0 || performanceMonitor.wyD720CandNonFbo != 0 ||
		performanceMonitor.wyD720WrAttach != 0 || performanceMonitor.wyD720WrClear != 0 || performanceMonitor.wyD720WrLoad != 0 ||
		performanceMonitor.wyD720WrCopy != 0 || performanceMonitor.wyD720WrSurfDraw != 0 ||
		performanceMonitor.wyD720RefreshUnknown != 0 || performanceMonitor.wyD720UnknownChange != 0 ||
		performanceMonitor.wyD720SampleUnmatched != 0 || performanceMonitor.wyD720SampleLive != 0 || performanceMonitor.wyD720UnknownLive != 0 ||
		performanceMonitor.wyD720ShadowTry != 0 || performanceMonitor.wyD720ShadowCopy != 0 || performanceMonitor.wyD720ShadowReuse != 0 || performanceMonitor.wyD720ShadowFail != 0)
	{
		WyTracePrintf(f, "[D720] %s sameDepth=%u wouldRelax=%u barrierBlock=%u split=%u relaxHit=%u writeOn=%u clear=%u inPassClear=%u copy=%u sample=%u refresh=%u candDep=%u candFbo=%u candNon=%u barOther=%u wrAtt=%u wrClr=%u wrLoad=%u wrCpy=%u wrSD=%u unk=%u unkChg=%u unmatched=%u smpLive=%u unkLive=%u shTry=%u shCpy=%u shReuse=%u shFail=%u\n",
			tbuf, performanceMonitor.wyD720SameDepth, performanceMonitor.wyD720WouldRelax,
			performanceMonitor.wyD720BarrierBlock, performanceMonitor.wyD720Split, performanceMonitor.wyD720RelaxHit,
			performanceMonitor.wyD720WriteOnset, performanceMonitor.wyD720Clear, performanceMonitor.wyD720InPassClear,
			performanceMonitor.wyD720Copy, performanceMonitor.wyD720SampleOnset, performanceMonitor.wyD720Refresh,
			performanceMonitor.wyD720CandDepth, performanceMonitor.wyD720CandOtherFbo,
			performanceMonitor.wyD720CandNonFbo, performanceMonitor.wyD720BarrierOther,
			performanceMonitor.wyD720WrAttach, performanceMonitor.wyD720WrClear, performanceMonitor.wyD720WrLoad,
			performanceMonitor.wyD720WrCopy, performanceMonitor.wyD720WrSurfDraw, performanceMonitor.wyD720RefreshUnknown,
			performanceMonitor.wyD720UnknownChange, performanceMonitor.wyD720SampleUnmatched,
			performanceMonitor.wyD720SampleLive, performanceMonitor.wyD720UnknownLive,
			performanceMonitor.wyD720ShadowTry, performanceMonitor.wyD720ShadowCopy,
			performanceMonitor.wyD720ShadowReuse, performanceMonitor.wyD720ShadowFail);
	}
	// OE381x: opt-in mixed-gap vertex snapshot diagnostics (debug.andwellu.vtxmixdiag=1)
	if (performanceMonitor.wyVtxMixTot != 0)
	{
		uint32 mxOrder[kWyVtxMixMax];
		uint32 mxOrderN = 0;
		for (uint32 i = 0; i < performanceMonitor.wyVtxMixN; ++i)
		{
			uint32 l_pos = mxOrderN;
			for (uint32 j = 0; j < mxOrderN; ++j)
			{
				if (performanceMonitor.wyVtxMixCnt[i] > performanceMonitor.wyVtxMixCnt[mxOrder[j]])
				{
					l_pos = j;
					break;
				}
			}
			if (l_pos >= kWyVtxMixMax) continue;
			const uint32 l_newN = std::min<uint32>(mxOrderN + 1, kWyVtxMixMax);
			for (uint32 j = l_newN; j > l_pos + 1; --j) mxOrder[j - 1] = mxOrder[j - 2];
			mxOrder[l_pos] = i;
			mxOrderN = l_newN;
		}
		char mxBuf[1200];
		mxBuf[0] = 0;
		int mxPos = 0;
		for (uint32 j = 0; j < mxOrderN; ++j)
		{
			const uint32 i = mxOrder[j];
			const uint32 l_cnt = performanceMonitor.wyVtxMixCnt[i];
			if (l_cnt == 0) continue;
			const uint32 l_ext = performanceMonitor.wyVtxMixFboExt[i];
			const uint32 l_fmt = performanceMonitor.wyVtxMixFboFmt[i];
			mxPos += snprintf(mxBuf + mxPos, sizeof(mxBuf) - mxPos, "%s%08x+%x:cnt%u/p%.1f/g%.1f/gB%llu/base%u/open%u/rec%.0f/f%08x:%ux%u/f%02x%02x",
				(j ? "," : ""), performanceMonitor.wyVtxMixOff[i], performanceMonitor.wyVtxMixSize[i], l_cnt,
				(double)performanceMonitor.wyVtxMixPieces[i] / l_cnt,
				(double)performanceMonitor.wyVtxMixGaps[i] / l_cnt,
				(unsigned long long)(performanceMonitor.wyVtxMixGapBytes[i] / l_cnt),
				performanceMonitor.wyVtxMixBaseCnt[i], performanceMonitor.wyVtxMixOpenCnt[i],
				(double)performanceMonitor.wyVtxMixRecSum[i] / l_cnt,
				performanceMonitor.wyVtxMixFbo[i], l_ext >> 16, l_ext & 0xFFFF, l_fmt & 0xFF, (l_fmt >> 8) & 0xFF);
			if (mxPos >= (int)sizeof(mxBuf) - 1) break;
		}
		WyTracePrintf(f, "[T] %s vtx=%u uni=%u open=%u noBase=%u topFirst=%s\n", tbuf,
			performanceMonitor.wyVtxMixTot, performanceMonitor.wyVtxMixUni, performanceMonitor.wyVtxMixOpen,
			performanceMonitor.wyVtxMixNoBase, (mxBuf[0] ? mxBuf : "none"));
	}
		// OE381y2: vertex-only window-cache shadow stats, only real mixed GPU-copy requests
				{
					bool l_vwAny = false;
					for (uint32 c = 0; c < kWyVtxWinCfgN; ++c)
						l_vwAny = l_vwAny || performanceMonitor.wyVtxWinReq[c] != 0;
					if (l_vwAny)
					{
						char vwBuf[3072];
						int vwPos = 0;
						static const char* kWyVwName[kWyVtxWinCfgN] = { "1K/2K", "2K/4K" };
						for (uint32 c = 0; c < kWyVtxWinCfgN; ++c)
						{
							vwPos += snprintf(vwBuf + vwPos, sizeof(vwBuf) - vwPos,
								"%s[%s]req=%u,bf=%u(A%u/M%u/C%u/E%u),ac=%u,build=%u(o%u),conf=%u(o%u),hit=%u(o%u),bKB=%llu,gapKB=%llu,reqKB=%llu,fbo=",
								(c ? " " : ""), kWyVwName[c],
								performanceMonitor.wyVtxWinReq[c], performanceMonitor.wyVtxWinBf[c],
								performanceMonitor.wyVtxWinBfAlloc[c], performanceMonitor.wyVtxWinBfMax[c],
								performanceMonitor.wyVtxWinBfCap[c], performanceMonitor.wyVtxWinBfExpand[c],
								performanceMonitor.wyVtxWinAllocChg[c],
								performanceMonitor.wyVtxWinBuild[c], performanceMonitor.wyVtxWinBuildOpen[c],
								performanceMonitor.wyVtxWinConf[c], performanceMonitor.wyVtxWinConfOpen[c],
								performanceMonitor.wyVtxWinHit[c], performanceMonitor.wyVtxWinHitOpen[c],
								(unsigned long long)(performanceMonitor.wyVtxWinBuildWinBytes[c] / 1024ull),
								(unsigned long long)(performanceMonitor.wyVtxWinHitGapBytes[c] / 1024ull),
								(unsigned long long)(performanceMonitor.wyVtxWinHitReqBytes[c] / 1024ull));
							if (vwPos >= (int)sizeof(vwBuf) - 1) break;
							bool l_fboAny = false;
							bool l_used[kWyVtxWinFboTopN] = {};
							for (uint32 rank = 0; rank < 4; ++rank)
							{
								sint32 l_best = -1;
								for (uint32 i = 0; i < kWyVtxWinFboTopN; ++i)
								{
									if (l_used[i] || performanceMonitor.wyVtxWinFboKey[c][i] == 0)
										continue;
									if (l_best < 0 ||
										performanceMonitor.wyVtxWinFboOpenHit[c][i] > performanceMonitor.wyVtxWinFboOpenHit[c][l_best] ||
										(performanceMonitor.wyVtxWinFboOpenHit[c][i] == performanceMonitor.wyVtxWinFboOpenHit[c][l_best] &&
										 performanceMonitor.wyVtxWinFboOpenBuild[c][i] > performanceMonitor.wyVtxWinFboOpenBuild[c][l_best]))
										l_best = (sint32)i;
								}
								if (l_best < 0) break;
								l_used[l_best] = true;
								const uint32 l_ext = performanceMonitor.wyVtxWinFboExt[c][l_best];
								const uint32 l_fmt = performanceMonitor.wyVtxWinFboFmt[c][l_best];
								vwPos += snprintf(vwBuf + vwPos, sizeof(vwBuf) - vwPos,
									"%s%08x:%ux%u/f%02x%02x/h%u/b%u",
									(l_fboAny ? "," : ""), performanceMonitor.wyVtxWinFboKey[c][l_best],
									l_ext >> 16, l_ext & 0xFFFFu, l_fmt & 0xFFu, (l_fmt >> 8) & 0xFFu,
									performanceMonitor.wyVtxWinFboOpenHit[c][l_best],
									performanceMonitor.wyVtxWinFboOpenBuild[c][l_best]);
								l_fboAny = true;
								if (vwPos >= (int)sizeof(vwBuf) - 1) break;
							}
							if (!l_fboAny)
							{
								vwPos += snprintf(vwBuf + vwPos, sizeof(vwBuf) - vwPos, "none");
								if (vwPos >= (int)sizeof(vwBuf) - 1) break;
							}
						}
						WyTracePrintf(f, "[VW] %s %s\n", tbuf, vwBuf);
					}
				}
	// OE365: 拷贝/快照/same-FBO 切分归因
	{
		char cpBuf[128];
		cpBuf[0] = 0;
		int pos = 0;
		for (int i = 0; i < 4; ++i)
		{
			if (performanceMonitor.wyCpTopCnt[i] == 0) break;
			const uint32 k = performanceMonitor.wyCpTopKey[i];
			pos += snprintf(cpBuf + pos, sizeof(cpBuf) - pos, "%s%ux%u:%u/%.1fMB", (i ? "," : ""),
				k >> 16, k & 0xFFFF, performanceMonitor.wyCpTopCnt[i],
				(double)(performanceMonitor.wyCpTopPix[i] * 4ULL) / (1024.0 * 1024.0));
			if (pos >= (int)sizeof(cpBuf) - 1) break;
		}
		WyTracePrintf(f, "[Y] %s snapN=%u snapPix=%.1fMp cpK=%u/%u/%u/%u cpPix=%.1f/%.1f/%.1f/%.1fMp top=%s spC=%u spD=%u spV=%u spO=%u dRel=%u spDF=%u/%u/%u/%u spDT=%u\n",
			tbuf, performanceMonitor.wySelfSnapN, (double)performanceMonitor.wySelfSnapPix / 1e6,
			performanceMonitor.wyCpKindN[0], performanceMonitor.wyCpKindN[1], performanceMonitor.wyCpKindN[2], performanceMonitor.wyCpKindN[3],
			(double)performanceMonitor.wyCpKindPix[0] / 1e6, (double)performanceMonitor.wyCpKindPix[1] / 1e6,
			(double)performanceMonitor.wyCpKindPix[2] / 1e6, (double)performanceMonitor.wyCpKindPix[3] / 1e6,
			(cpBuf[0] ? cpBuf : "none"), performanceMonitor.wySplitCol, performanceMonitor.wySplitDep, performanceMonitor.wySplitVtx, performanceMonitor.wySplitOth, performanceMonitor.wyDepRelaxN,
			performanceMonitor.wySplitDepFlags[0], performanceMonitor.wySplitDepFlags[1], performanceMonitor.wySplitDepFlags[2], performanceMonitor.wySplitDepFlags[3], performanceMonitor.wySplitDepTouched);
		for (int i = 0; i < 4; ++i)
		{
			performanceMonitor.wyCpKindN[i] = 0; performanceMonitor.wyCpKindPix[i] = 0;
			performanceMonitor.wyCpTopKey[i] = 0; performanceMonitor.wyCpTopCnt[i] = 0; performanceMonitor.wyCpTopPix[i] = 0;
		}
		performanceMonitor.wySelfSnapN = 0; performanceMonitor.wySelfSnapPix = 0;
		performanceMonitor.wySplitCol = 0; performanceMonitor.wySplitDep = 0; performanceMonitor.wySplitVtx = 0; performanceMonitor.wySplitOth = 0;
		performanceMonitor.wyDepRelaxN = 0;
		for (int i = 0; i < 4; ++i) performanceMonitor.wySplitDepFlags[i] = 0;
		performanceMonitor.wySplitDepTouched = 0;
	}
	// OE350b: HLE op-level breakdown this cycle
	{
		static const char* wyHleNames[16] = { "clr", "cpySurf", "scanCpy", "swapScan", "waitFlip", "reqSwap", "surfSync", "texUp", "quad", "imgui", "h10", "h11", "h12", "h13", "h14", "h15" };
		WyTracePrintf(f, "[P] %s", tbuf);
		for (uint32 i = 0; i < 16; ++i)
		{
			if (performanceMonitor.wyHleN[i] == 0) continue;
			WyTracePrintf(f, " %s=%.1fms/%u", wyHleNames[i],
				(double)(PPCTimer_tscToMicroseconds(performanceMonitor.wyHleNs[i]) / 1000.0),
				performanceMonitor.wyHleN[i]);
		}
		WyTracePrintf(f, "\n");
		for (uint32 i = 0; i < 16; ++i) { performanceMonitor.wyHleNs[i] = 0; performanceMonitor.wyHleN[i] = 0; }
	}
	// OE350: top-6 opcodes by parse+execute time this cycle
	{
		uint32 tIdx[6] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		uint64 tNs[6] = { 0, 0, 0, 0, 0, 0 };
		for (uint32 i = 0; i < 256; ++i)
		{
			const uint64 ns = performanceMonitor.cmdParseOpNs[i];
			if (ns == 0) continue;
			for (int j = 0; j < 6; ++j)
			{
				if (ns > tNs[j])
				{
					for (int k = 5; k > j; --k) { tNs[k] = tNs[k - 1]; tIdx[k] = tIdx[k - 1]; }
					tNs[j] = ns; tIdx[j] = i;
					break;
				}
			}
		}
		char opBuf[160];
		opBuf[0] = 0;
		int pos = 0;
		for (int j = 0; j < 6; ++j)
		{
			if (tIdx[j] == 0xFFFFFFFFu) break;
			const uint32 idx = tIdx[j];
			pos += snprintf(opBuf + pos, sizeof(opBuf) - pos, "%s%02X:%.1fms/%u",
				(j ? "," : ""), idx,
				(double)(PPCTimer_tscToMicroseconds(performanceMonitor.cmdParseOpNs[idx]) / 1000.0),
				performanceMonitor.cmdParseOpN[idx]);
		}
		WyTracePrintf(f, "[O] %s opTop=%s\n", tbuf, (pos ? opBuf : "none"));
		for (uint32 i = 0; i < 256; ++i) { performanceMonitor.cmdParseOpNs[i] = 0; performanceMonitor.cmdParseOpN[i] = 0; }
	}
	// OE360: texture readback attribution
	{
		char rbTop[256];
		rbTop[0] = 0;
		int pos = 0;
		uint32 bIdx[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		uint64 bVal[4] = { 0, 0, 0, 0 };
		for (uint32 i = 0; i < performanceMonitor.wyRbTopN; ++i)
		{
			const uint64 b = performanceMonitor.wyRbTop[i].bytes;
			for (int j = 0; j < 4; ++j)
			{
				if (b > bVal[j])
				{
					for (int k = 3; k > j; --k) { bVal[k] = bVal[k - 1]; bIdx[k] = bIdx[k - 1]; }
					bVal[j] = b; bIdx[j] = i;
					break;
				}
			}
		}
		for (int j = 0; j < 4; ++j)
		{
			if (bIdx[j] == 0xFFFFFFFFu || bVal[j] == 0) break;
			const auto& e = performanceMonitor.wyRbTop[bIdx[j]];
			pos += snprintf(rbTop + pos, sizeof(rbTop) - pos, "%s%08x:%ux%u/f%x/o%u:%u/%.2fMB",
				(j ? "," : ""), e.phys, (uint32)e.w, (uint32)e.h, (uint32)e.fmt, (uint32)e.origin, e.cnt, (double)(e.bytes / (1024.0 * 1024.0)));
			if (pos >= (int)sizeof(rbTop) - 1) break;
		}
		WyTracePrintf(f, "[R] %s rbInit=%u rbRe=%u rbSkipRes=%u rbO=%u/%u/%u/%u rbStart=%u rbFail=%u rbDone=%u rbForce=%u rbMB=%.2f rbBlk=%u rbBlkMB=%.2f rbSkipTest=%u top=%s\n",
			tbuf, performanceMonitor.wyRbInit, performanceMonitor.wyRbRequeue, performanceMonitor.wyRbSkipRes,
			performanceMonitor.wyRbOrig[0], performanceMonitor.wyRbOrig[1], performanceMonitor.wyRbOrig[2], performanceMonitor.wyRbOrig[3],
			performanceMonitor.wyRbStart, performanceMonitor.wyRbFail, performanceMonitor.wyRbDone, performanceMonitor.wyRbForce,
			(double)(performanceMonitor.wyRbDoneBytes / (1024.0 * 1024.0)),
			performanceMonitor.wyRbBlk, (double)(performanceMonitor.wyRbBlkBytes / (1024.0 * 1024.0)),
			performanceMonitor.wyRbSkipTest,
			(rbTop[0] ? rbTop : "none"));
		performanceMonitor.wyRbInit = 0; performanceMonitor.wyRbRequeue = 0; performanceMonitor.wyRbSkipRes = 0;
		performanceMonitor.wyRbStart = 0; performanceMonitor.wyRbFail = 0; performanceMonitor.wyRbDone = 0; performanceMonitor.wyRbForce = 0;
		performanceMonitor.wyRbDoneBytes = 0; performanceMonitor.wyRbBlk = 0; performanceMonitor.wyRbBlkBytes = 0;
		performanceMonitor.wyRbSkipTest = 0;
		for (int i = 0; i < 4; ++i) performanceMonitor.wyRbOrig[i] = 0;
		for (uint32 i = 0; i < performanceMonitor.wyRbTopN; ++i) { auto& e = performanceMonitor.wyRbTop[i]; e.cnt = 0; e.done = 0; e.bytes = 0; }
		performanceMonitor.wyRbTopN = 0;
	}
	// OE361: 每个 render pass 的 GPU 时间（按 RT 尺寸分桶，来自 vkCmdWriteTimestamp 对）
	{
		uint32 tIdx[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		uint64 tNs[4] = { 0, 0, 0, 0 };
		uint64 sumNs = 0;
		for (uint32 i = 0; i < performanceMonitor.wyGpuPassN; ++i)
		{
			const uint64 ns = performanceMonitor.wyGpuPassNs[i];
			sumNs += ns;
			for (int j = 0; j < 4; ++j)
			{
				if (ns > tNs[j])
				{
					for (int k = 3; k > j; --k) { tNs[k] = tNs[k - 1]; tIdx[k] = tIdx[k - 1]; }
					tNs[j] = ns; tIdx[j] = i;
					break;
				}
			}
		}
		char gpBuf[160];
		int pos = 0;
		gpBuf[0] = 0;
		for (int j = 0; j < 4; ++j)
		{
			if (tIdx[j] == 0xFFFFFFFFu || tNs[j] == 0) break;
			const uint32 id = tIdx[j];
			const uint32 k = performanceMonitor.wyGpuPassKey[id];
			pos += snprintf(gpBuf + pos, sizeof(gpBuf) - pos, "%s%ux%u:%.1fms/%u",
				(j ? "," : ""), k >> 16, k & 0xFFFF,
				(double)(performanceMonitor.wyGpuPassNs[id] / 1e6), performanceMonitor.wyGpuPassCnt[id]);
		}
		WyTracePrintf(f, "[G] %s gpuPassSum=%.2fms gpuN=%u top=%s\n", tbuf, (double)(sumNs / 1e6),
			performanceMonitor.wyGpuPassTotal, (gpBuf[0] ? gpBuf : "none"));
		performanceMonitor.wyGpuPassN = 0;
		performanceMonitor.wyGpuPassTotal = 0;
		// OE366b: 按 FBO 归因 GPU pass 时间 top8
		{
			uint32 tIdx[8]; uint64 tNs[8];
			for (int j = 0; j < 8; ++j) { tIdx[j] = 0xFFFFFFFFu; tNs[j] = 0; }
			for (uint32 i = 0; i < performanceMonitor.wyGpuFboN; ++i)
			{
				const uint64 ns = performanceMonitor.wyGpuFboNs[i];
				for (int j = 0; j < 8; ++j)
				{
					if (ns > tNs[j])
					{
						for (int k = 7; k > j; --k) { tNs[k] = tNs[k - 1]; tIdx[k] = tIdx[k - 1]; }
						tNs[j] = ns; tIdx[j] = i;
						break;
					}
				}
			}
			char qBuf[384]; qBuf[0] = 0; int qpos = 0;
			for (int j = 0; j < 8; ++j)
			{
				if (tIdx[j] == 0xFFFFFFFFu || tNs[j] == 0) break;
				const uint32 id = tIdx[j];
				const uint64 key = performanceMonitor.wyGpuFboKey[id];
				const uint32 ext = performanceMonitor.wyGpuFboExt[id];
				qpos += snprintf(qBuf + qpos, sizeof(qBuf) - qpos, "%s%08x:%ux%u/f%02x%02x:%.1fms/%u",
					(j ? "," : ""), (uint32)(key & 0xFFFFFFFFu), ext >> 16, ext & 0xFFFF,
					(uint32)((key >> 32) & 0xFF), (uint32)((key >> 40) & 0xFF),
					(double)(performanceMonitor.wyGpuFboNs[id] / 1e6), performanceMonitor.wyGpuFboCnt[id]);
				if (qpos >= (int)sizeof(qBuf) - 1) break;
			}
			WyTracePrintf(f, "[Q] %s fboTop=%s\n", tbuf, (qBuf[0] ? qBuf : "none"));
			performanceMonitor.wyGpuFboN = 0;
			performanceMonitor.wyGpuFboTotal = 0;
		}
		// OE386: opt-in f7a7e pass-bucket breakdown (debug.andwellu.passdetail=1, requires gpuprobe=1)
		if (WyPerf_GpuPassDetailEnabled())
		{
			auto& pm = performanceMonitor;
			WyTracePrintf(f, "[PD] %s tgt=%u ok=%u inv=%u noMeta=%u qfail=%u ovfT=%u ovfAll=%u sum=%.3fms min=%.3fus max=%.3fus draws=%llu verts=%llu area=%llu scissor=%llu loadMB=%.3f storeMB=%.3f fbo=%u/%u/%u/%u/%u\n",
				tbuf, pm.wyPdTargetPass, pm.wyPdTargetOk, pm.wyPdTargetInv, pm.wyPdTargetNoMeta,
				pm.wyPdTargetQFail, pm.wyPdTargetOvf, pm.wyPdAllOvf, (double)(pm.wyPdNs / 1e6),
				(double)(pm.wyPdMinNs / 1e3), (double)(pm.wyPdMaxNs / 1e3),
				(unsigned long long)pm.wyPdDraws, (unsigned long long)pm.wyPdVerts,
				(unsigned long long)pm.wyPdArea, (unsigned long long)pm.wyPdScissorArea,
				(double)(pm.wyPdLoadBytes / (1024.0 * 1024.0)), (double)(pm.wyPdStoreBytes / (1024.0 * 1024.0)),
				pm.wyPdFboPasses, pm.wyPdFboFullN, pm.wyPdFboLowN, pm.wyPdFboFullOvf, pm.wyPdFboLowOvf);
			char hBuf[512]; hBuf[0] = 0; int hPos = 0;
			for (uint32 i = 0; i < kWyPassDetailDurBuckets; ++i)
			{
				hPos += snprintf(hBuf + hPos, sizeof(hBuf) - hPos, "%s%u/%.3f",
					(i ? "," : ""), pm.wyPdDurCnt[i], (double)(pm.wyPdDurNs[i] / 1e6));
				if (hPos >= (int)sizeof(hBuf) - 1) break;
			}
			WyTracePrintf(f, "[PDH] %s dur=%s\n", tbuf, hBuf);
			char dBuf[256]; dBuf[0] = 0; int dPos = 0;
			for (uint32 i = 0; i < kWyPassDetailDrawBuckets; ++i)
			{
				dPos += snprintf(dBuf + dPos, sizeof(dBuf) - dPos, "%s%u/%.3f",
					(i ? "," : ""), pm.wyPdDrawCnt[i], (double)(pm.wyPdDrawNs[i] / 1e6));
				if (dPos >= (int)sizeof(dBuf) - 1) break;
			}
			WyTracePrintf(f, "[PDD] %s draw=%s\n", tbuf, dBuf);
			{
				bool used[kWyPassDetailPipeGroups] = {};
				char pBuf[1400]; pBuf[0] = 0; int pPos = 0;
				for (int j = 0; j < 4; ++j)
				{
					sint32 best = -1;
					for (uint32 i = 0; i < pm.wyPdPipeN; ++i)
					{
						if (used[i]) continue;
						if (best < 0 || pm.wyPdPipe[i].ns > pm.wyPdPipe[best].ns)
							best = (sint32)i;
					}
					if (best < 0 || pm.wyPdPipe[best].ns == 0) break;
					used[best] = true;
					const auto& g = pm.wyPdPipe[best];
					pPos += snprintf(pBuf + pPos, sizeof(pBuf) - pPos,
						"%s%016llx/%016llx/%016llx:%u/%.3f:%u", (j ? ";" : ""),
						(unsigned long long)g.vsHash, (unsigned long long)g.psHash, (unsigned long long)g.pipeHash,
						g.cnt, (double)(g.ns / 1e6), g.draws);
					if (pPos >= (int)sizeof(pBuf) - 1) break;
				}
				WyTracePrintf(f, "[PDP] %s single=%u/%.3f/%llu multi=%u/%.3f/%llu oth=%u/%.3f/%llu top=%s\n",
					tbuf, pm.wyPdSinglePipeCnt, (double)(pm.wyPdSinglePipeNs / 1e6), (unsigned long long)pm.wyPdSinglePipeDraws,
					pm.wyPdMultiPipeCnt, (double)(pm.wyPdMultiPipeNs / 1e6), (unsigned long long)pm.wyPdMultiPipeDraws,
					pm.wyPdPipeOthCnt, (double)(pm.wyPdPipeOthNs / 1e6), (unsigned long long)pm.wyPdPipeOthDraws,
					(pBuf[0] ? pBuf : "none"));
			}
			{
				bool used[kWyPassDetailAttGroups] = {};
				char aBuf[1200]; aBuf[0] = 0; int aPos = 0;
				for (int j = 0; j < 4; ++j)
				{
					sint32 best = -1;
					for (uint32 i = 0; i < pm.wyPdAttN; ++i)
					{
						if (used[i]) continue;
						if (best < 0 || pm.wyPdAtt[i].ns > pm.wyPdAtt[best].ns)
							best = (sint32)i;
					}
					if (best < 0 || pm.wyPdAtt[best].ns == 0) break;
					used[best] = true;
					const auto& g = pm.wyPdAtt[best];
					aPos += snprintf(aBuf + aPos, sizeof(aBuf) - aPos,
						"%s%u/%u/%u/%x/%x:%u/%.3f:%u/%.3f/%.3f", (j ? ";" : ""),
						g.area, g.colorCount, g.depthPresent, g.loadMask, g.storeMask,
						g.cnt, (double)(g.ns / 1e6), g.draws,
						(double)(g.loadBytes / (1024.0 * 1024.0)), (double)(g.storeBytes / (1024.0 * 1024.0)));
					if (aPos >= (int)sizeof(aBuf) - 1) break;
				}
				WyTracePrintf(f, "[PDA] %s loadMB=%.3f storeMB=%.3f oth=%u/%.3f/%llu/%.3f/%.3f top=%s\n",
					tbuf, (double)(pm.wyPdLoadBytes / (1024.0 * 1024.0)), (double)(pm.wyPdStoreBytes / (1024.0 * 1024.0)),
					pm.wyPdAttOthCnt, (double)(pm.wyPdAttOthNs / 1e6), (unsigned long long)pm.wyPdAttOthDraws,
					(double)(pm.wyPdAttOthLoad / (1024.0 * 1024.0)), (double)(pm.wyPdAttOthStore / (1024.0 * 1024.0)),
					(aBuf[0] ? aBuf : "none"));
			}
			// OE387: 64+ draw f7a7e passes grouped by dominant (VS,PS) pair
			{
				bool used[kWyP64PairMax] = {};
				char sBuf[4608]; sBuf[0] = 0; int sPos = 0;
				for (uint32 j = 0; j < pm.wyP64PairN; ++j)
				{
					sint32 best = -1;
					for (uint32 i = 0; i < pm.wyP64PairN; ++i)
					{
						if (used[i]) continue;
						if (best < 0 || pm.wyP64Pair[i].ns > pm.wyP64Pair[best].ns)
							best = (sint32)i;
					}
					if (best < 0 || pm.wyP64Pair[best].ns == 0) break;
					used[best] = true;
					const auto& g = pm.wyP64Pair[best];
					sPos += snprintf(sBuf + sPos, sizeof(sBuf) - sPos,
						"%s%016llx/%016llx:%u/%.3f:%llu/%llu", (j ? ";" : ""),
						(unsigned long long)g.vsHash, (unsigned long long)g.psHash,
						g.cnt, (double)(g.ns / 1e6), (unsigned long long)g.draws, (unsigned long long)g.domDraws);
					if (sPos >= (int)sizeof(sBuf) - 1) break;
				}
				WyTracePrintf(f, "[PDS] %s n64=%u ms64=%.3f draws64=%llu unk=%u/%.3f/%llu/%llu ovfC=%u/%.3f/%llu ovfG=%u/%.3f/%llu/%llu top=%s\n",
					tbuf, pm.wyP64Passes, (double)(pm.wyP64Ns / 1e6), (unsigned long long)pm.wyP64Draws,
					pm.wyP64UnkCnt, (double)(pm.wyP64UnkNs / 1e6), (unsigned long long)pm.wyP64UnkDraws, (unsigned long long)pm.wyP64UnkDom,
					pm.wyP64ComboOvfCnt, (double)(pm.wyP64ComboOvfNs / 1e6), (unsigned long long)pm.wyP64ComboOvfDraws,
					pm.wyP64GrpOvfCnt, (double)(pm.wyP64GrpOvfNs / 1e6), (unsigned long long)pm.wyP64GrpOvfDraws, (unsigned long long)pm.wyP64GrpOvfDom,
					(sBuf[0] ? sBuf : "none"));
				pm.wyP64Passes = 0; pm.wyP64Ns = 0; pm.wyP64Draws = 0;
				pm.wyP64UnkCnt = 0; pm.wyP64UnkNs = 0; pm.wyP64UnkDraws = 0; pm.wyP64UnkDom = 0;
				pm.wyP64ComboOvfCnt = 0; pm.wyP64ComboOvfNs = 0; pm.wyP64ComboOvfDraws = 0;
				pm.wyP64GrpOvfCnt = 0; pm.wyP64GrpOvfNs = 0; pm.wyP64GrpOvfDraws = 0; pm.wyP64GrpOvfDom = 0;
				for (uint32 i = 0; i < kWyP64PairMax; ++i) pm.wyP64Pair[i] = WyPass64PairGroup{};
				pm.wyP64PairN = 0;
			}
			// OE394: f7a7e 8-15 draw joint grouping (opt-in pass815prof=1; requires gpuprobe+passdetail)
			if (WyPerf_Pass815ProfEnabled())
			{
				const uint32 l_tgt815 = pm.wyP815OkCnt + pm.wyP815InvCnt + pm.wyP815QFailCnt;
				char hdr[640];
				snprintf(hdr, sizeof(hdr),
					"[P815] %s tgt815=%u ok=%u/%llu/%.4fms inv=%u/%llu qfail=%u/%llu unk=%u/%llu/%.4fms ovf=%u/%llu/%.4fms b4=%u/%.4fms pdNoMeta=%u pdInv=%u pdQFail=%u pdOvfSlot=%u pdOvfAll=%u grp=%u groups=",
					tbuf, l_tgt815, pm.wyP815OkCnt, (unsigned long long)pm.wyP815OkDraws, (double)(pm.wyP815OkNs / 1e6),
					pm.wyP815InvCnt, (unsigned long long)pm.wyP815InvDraws,
					pm.wyP815QFailCnt, (unsigned long long)pm.wyP815QFailDraws,
					pm.wyP815UnkCnt, (unsigned long long)pm.wyP815UnkDraws, (double)(pm.wyP815UnkNs / 1e6),
					pm.wyP815GrpOvfCnt, (unsigned long long)pm.wyP815GrpOvfDraws, (double)(pm.wyP815GrpOvfNs / 1e6),
					pm.wyPdDrawCnt[4], (double)(pm.wyPdDrawNs[4] / 1e6),
					pm.wyPdTargetNoMeta, pm.wyPdTargetInv, pm.wyPdTargetQFail, pm.wyPdTargetOvf, pm.wyPdAllOvf,
					pm.wyP815GrpN);
				std::string l_line(hdr);
				if (pm.wyP815GrpN == 0)
					l_line += "none";
				for (uint32 i = 0; i < pm.wyP815GrpN; ++i)
				{
					const auto& g = pm.wyP815Grp[i];
					const char l_mode = (g.pipeMode == kWyPass815PipeSingle) ? 'S' :
						((g.pipeMode == kWyPass815PipeMulti) ? 'M' : 'U');
					char l_g[320];
					snprintf(l_g, sizeof(l_g),
						"%s%u/%u/%u/%u/%x/%x/%u/%c/%016llx/%016llx/%016llx/%u/%u:%u/%llu/%.4f",
						(i ? ";" : ""), g.area, (uint32)g.colorCount, (uint32)g.depthPresent, (uint32)g.stencilPresent,
						g.loadMask, g.storeMask, (uint32)g.attKnown, l_mode,
						(unsigned long long)g.pipeHash, (unsigned long long)g.vsHash, (unsigned long long)g.psHash,
						g.domDraws, (uint32)g.reason, g.cnt, (unsigned long long)g.draws, (double)(g.ns / 1e6));
					l_line += l_g;
				}
				WyTracePrintf(f, "%s\n", l_line.c_str());
				pm.wyP815OkCnt = 0; pm.wyP815OkDraws = 0; pm.wyP815OkNs = 0;
				pm.wyP815InvCnt = 0; pm.wyP815InvDraws = 0;
				pm.wyP815QFailCnt = 0; pm.wyP815QFailDraws = 0;
				pm.wyP815UnkCnt = 0; pm.wyP815UnkDraws = 0; pm.wyP815UnkNs = 0;
				pm.wyP815GrpOvfCnt = 0; pm.wyP815GrpOvfDraws = 0; pm.wyP815GrpOvfNs = 0;
				for (uint32 i = 0; i < kWyPass815MaxGroups; ++i) pm.wyP815Grp[i] = WyPass815Group{};
				pm.wyP815GrpN = 0;
			}
			pm.wyPdTargetPass = 0; pm.wyPdTargetOk = 0; pm.wyPdTargetInv = 0;
			pm.wyPdTargetNoMeta = 0; pm.wyPdTargetQFail = 0; pm.wyPdTargetOvf = 0; pm.wyPdAllOvf = 0;
			pm.wyPdNs = 0; pm.wyPdMinNs = 0; pm.wyPdMaxNs = 0;
			pm.wyPdDraws = 0; pm.wyPdVerts = 0; pm.wyPdArea = 0; pm.wyPdScissorArea = 0;
			pm.wyPdLoadBytes = 0; pm.wyPdStoreBytes = 0;
			for (uint32 i = 0; i < kWyPassDetailDurBuckets; ++i) { pm.wyPdDurCnt[i] = 0; pm.wyPdDurNs[i] = 0; }
			for (uint32 i = 0; i < kWyPassDetailDrawBuckets; ++i) { pm.wyPdDrawCnt[i] = 0; pm.wyPdDrawNs[i] = 0; }
			pm.wyPdSinglePipeCnt = 0; pm.wyPdSinglePipeNs = 0; pm.wyPdSinglePipeDraws = 0;
			pm.wyPdMultiPipeCnt = 0; pm.wyPdMultiPipeNs = 0; pm.wyPdMultiPipeDraws = 0;
			for (uint32 i = 0; i < kWyPassDetailPipeGroups; ++i) pm.wyPdPipe[i] = WyPassDetailPipeGroup{};
			pm.wyPdPipeN = 0; pm.wyPdPipeOthCnt = 0; pm.wyPdPipeOthNs = 0; pm.wyPdPipeOthDraws = 0;
			for (uint32 i = 0; i < kWyPassDetailAttGroups; ++i) pm.wyPdAtt[i] = WyPassDetailAttGroup{};
			pm.wyPdAttN = 0; pm.wyPdAttOthCnt = 0; pm.wyPdAttOthNs = 0; pm.wyPdAttOthLoad = 0; pm.wyPdAttOthStore = 0; pm.wyPdAttOthDraws = 0;
			pm.wyPdFboPasses = 0; pm.wyPdFboFullN = 0; pm.wyPdFboFullOvf = 0;
			pm.wyPdFboLowN = 0; pm.wyPdFboLowOvf = 0;
		}
		// OE395: S2 B1 shadow stats (read-only; requires passdetail=1 and gpuprobe=1)
		WyPerf_B1ShadowPrintSecond(f, tbuf);
		// OE367b: vkCmdCopyImage 尺寸/格式构成 top8
		if (performanceMonitor.wyImgCopyN > 0)
		{
			char kBuf[512]; kBuf[0] = 0; int kpos = 0;
			bool used[24] = {};
			for (int j = 0; j < 8; ++j)
			{
				sint32 best = -1; uint64 bestPix = 0;
				for (uint32 i = 0; i < performanceMonitor.wyImgCopyN; ++i)
				{
					if (!used[i] && performanceMonitor.wyImgCopyPix[i] > bestPix)
					{
						bestPix = performanceMonitor.wyImgCopyPix[i];
						best = (sint32)i;
					}
				}
				if (best < 0) break;
				used[best] = true;
				const uint64 k = performanceMonitor.wyImgCopyKey[best];
				const uint32 sw = (uint32)((k >> 52) & 0xFFF), sh = (uint32)((k >> 40) & 0xFFF);
				const uint32 dw = (uint32)((k >> 28) & 0xFFF), dh = (uint32)((k >> 16) & 0xFFF);
				const uint32 sf = (uint32)((k >> 8) & 0xFF), df = (uint32)(k & 0xFF);
				kpos += snprintf(kBuf + kpos, sizeof(kBuf) - kpos, "%s%ux%u/%02x>%ux%u/%02x:%u",
					(j ? "," : ""), sw, sh, sf, dw, dh, df, performanceMonitor.wyImgCopyCnt[best]);
				if (kpos >= (int)sizeof(kBuf) - 1) break;
			}
			WyTracePrintf(f, "[K] %s imgCopy=%s\n", tbuf, (kBuf[0] ? kBuf : "none"));
			performanceMonitor.wyImgCopyN = 0;
			for (uint32 i = 0; i < 24; ++i) { performanceMonitor.wyImgCopyCnt[i] = 0; performanceMonitor.wyImgCopyPix[i] = 0; }
		}
	}
	// OE363: [I] Latte 命令处理线程 idle 空等构成（debug.andwellu.cpuprof=1）
	if (PPCCpuProf_IsEnabled())
	{
		const double idleFrame = PPCTimer_tscToMicroseconds(performanceMonitor.wyIdleFrameNs) / 1000.0;
		double idlePart[6];
		double idleSum = 0.0;
		for (int i = 0; i < 6; ++i)
		{
			idlePart[i] = PPCTimer_tscToMicroseconds(performanceMonitor.wyIdleNs[i]) / 1000.0;
			idleSum += idlePart[i];
		}
		WyTracePrintf(f, "[I] %s idleFrameMs=%.2f idleSumMs=%.2f loops=%u spin=%.2f osScreen=%.2f vsync=%.2f async=%.2f wait=%.2f ret=%.2f\n",
			tbuf, idleFrame, idleSum, performanceMonitor.wyIdleLoops,
			idlePart[0], idlePart[1], idlePart[2], idlePart[3], idlePart[4], idlePart[5]);
	}
	for (int i = 0; i < 6; ++i)
		performanceMonitor.wyIdleNs[i] = 0;
	performanceMonitor.wyIdleLoops = 0;
	performanceMonitor.wyIdleFrameNs = 0;
	// OE363: [C] guest CPU 相位归因 + HLE Top（debug.andwellu.cpuprof=1）
	PPCCpuProf_PrintSecond(tbuf);
	// OE379: draw/stage CPU breakdown (gated by debug.andwellu.drawprof=1)
	if (WyPerf_DrawProfEnabled())
	{
		const auto wyMs = [](uint64 tsc) { return PPCTimer_tscToMicroseconds(tsc) / 1000.0; };
		const auto wyCpu = [](uint64 ns, uint32 fail, uint32 cnt) -> double { return (fail != 0 || cnt == 0 || ns == 0) ? -1.0 : (ns / 1000000.0); };
		const uint32 fN = performanceMonitor.wyDpFirstCnt;
		const uint32 cN = performanceMonitor.wyDpContCnt;
		const uint32 bN = performanceMonitor.wyDpBeginCnt;
		const uint32 eN = performanceMonitor.wyDpEndCnt;
		WyTracePrintf(f, "[D] %s bgn=%.2f/%u bCpu=%.2f b0=%.2f b1=%.2f b2=%.2f b3=%.2f end=%.2f/%u eCpu=%.2f f=%.2f/%u fCpu=%.2f fAvg=%.3f fSkip=%u f0=%.2f f1=%.2f f2=%.2f f3=%.2f f4=%.2f f5=%.2f f6=%.2f f7=%.2f f8=%.2f f9=%.2f c=%.2f/%u cCpu=%.2f cAvg=%.3f cSkip=%u c0=%.2f c1=%.2f c2=%.2f c3=%.2f c4=%.2f c5=%.2f c6=%.2f c7=%.2f c8=%.2f c9=%.2f desc=%.2f/%u hit=%u miss=%u alloc=%u cpuFail=%u/%u/%u/%u\n",
			tbuf, wyMs(performanceMonitor.wyDpBeginNs), bN, wyCpu(performanceMonitor.wyDpBeginCpuNs, performanceMonitor.wyDpBeginCpuFail, bN),
			wyMs(performanceMonitor.wyDpBeginStageNs[0]), wyMs(performanceMonitor.wyDpBeginStageNs[1]),
			wyMs(performanceMonitor.wyDpBeginStageNs[2]), wyMs(performanceMonitor.wyDpBeginStageNs[3]),
			wyMs(performanceMonitor.wyDpEndNs), eN, wyCpu(performanceMonitor.wyDpEndCpuNs, performanceMonitor.wyDpEndCpuFail, eN),
			wyMs(performanceMonitor.wyDpFirstNs), fN, wyCpu(performanceMonitor.wyDpFirstCpuNs, performanceMonitor.wyDpFirstCpuFail, fN),
			fN ? (wyMs(performanceMonitor.wyDpFirstNs) / fN) : 0.0, performanceMonitor.wyDpFirstSkip,
			wyMs(performanceMonitor.wyDpFirstStageNs[0]), wyMs(performanceMonitor.wyDpFirstStageNs[1]),
			wyMs(performanceMonitor.wyDpFirstStageNs[2]), wyMs(performanceMonitor.wyDpFirstStageNs[3]),
			wyMs(performanceMonitor.wyDpFirstStageNs[4]), wyMs(performanceMonitor.wyDpFirstStageNs[5]),
			wyMs(performanceMonitor.wyDpFirstStageNs[6]), wyMs(performanceMonitor.wyDpFirstStageNs[7]),
			wyMs(performanceMonitor.wyDpFirstStageNs[8]), wyMs(performanceMonitor.wyDpFirstStageNs[9]),
			wyMs(performanceMonitor.wyDpContNs), cN, wyCpu(performanceMonitor.wyDpContCpuNs, performanceMonitor.wyDpContCpuFail, cN),
			cN ? (wyMs(performanceMonitor.wyDpContNs) / cN) : 0.0, performanceMonitor.wyDpContSkip,
			wyMs(performanceMonitor.wyDpContStageNs[0]), wyMs(performanceMonitor.wyDpContStageNs[1]),
			wyMs(performanceMonitor.wyDpContStageNs[2]), wyMs(performanceMonitor.wyDpContStageNs[3]),
			wyMs(performanceMonitor.wyDpContStageNs[4]), wyMs(performanceMonitor.wyDpContStageNs[5]),
			wyMs(performanceMonitor.wyDpContStageNs[6]), wyMs(performanceMonitor.wyDpContStageNs[7]),
			wyMs(performanceMonitor.wyDpContStageNs[8]), wyMs(performanceMonitor.wyDpContStageNs[9]),
			wyMs(performanceMonitor.wyDpDescPrepNs), performanceMonitor.wyDpDescPrepN,
			performanceMonitor.wyDpDescHit, performanceMonitor.wyDpDescMiss, performanceMonitor.wyDpDescAlloc,
			performanceMonitor.wyDpBeginCpuFail, performanceMonitor.wyDpFirstCpuFail,
			performanceMonitor.wyDpContCpuFail, performanceMonitor.wyDpEndCpuFail);
		performanceMonitor.wyDpBeginNs = performanceMonitor.wyDpBeginCpuNs = 0; performanceMonitor.wyDpBeginCnt = 0; performanceMonitor.wyDpBeginCpuFail = 0;
		performanceMonitor.wyDpEndNs = performanceMonitor.wyDpEndCpuNs = 0; performanceMonitor.wyDpEndCnt = 0; performanceMonitor.wyDpEndCpuFail = 0;
		performanceMonitor.wyDpFirstNs = performanceMonitor.wyDpFirstCpuNs = 0; performanceMonitor.wyDpFirstCnt = 0; performanceMonitor.wyDpFirstSkip = 0; performanceMonitor.wyDpFirstCpuFail = 0;
		performanceMonitor.wyDpContNs = performanceMonitor.wyDpContCpuNs = 0; performanceMonitor.wyDpContCnt = 0; performanceMonitor.wyDpContSkip = 0; performanceMonitor.wyDpContCpuFail = 0;
		for (int i = 0; i < 4; ++i) performanceMonitor.wyDpBeginStageNs[i] = 0;
		for (int i = 0; i < 10; ++i) { performanceMonitor.wyDpFirstStageNs[i] = 0; performanceMonitor.wyDpContStageNs[i] = 0; }
		performanceMonitor.wyDpDescPrepNs = 0; performanceMonitor.wyDpDescPrepN = 0;
		performanceMonitor.wyDpDescHit = 0; performanceMonitor.wyDpDescMiss = 0; performanceMonitor.wyDpDescAlloc = 0;
		// OE380: vertex bind sub-breakdown
		WyTracePrintf(f, "[V] %s call=%.2f/%u avgUs=%.2f bindN=%u hist=%u/%u/%u/%u/%u chg=%u dedup=%u runs=%u noRing=%u resOk=%u resMiss=%u asmOk=%u asmMiss=%u spill=%u tRes=%.2f tAsm=%.2f tSpill=%.2f tVk=%.2f tShadow=%.2f ownHit=%u exaHit=%u ownUnits=%llu exaScan=%llu snapScan=%llu recScan=%llu\n",
			tbuf, wyMs(performanceMonitor.wyVbCallNs), performanceMonitor.wyVbCallN,
			performanceMonitor.wyVbCallN ? (wyMs(performanceMonitor.wyVbCallNs) * 1000.0 / performanceMonitor.wyVbCallN) : 0.0,
			performanceMonitor.wyVbBindN,
			performanceMonitor.wyVbHist[0], performanceMonitor.wyVbHist[1], performanceMonitor.wyVbHist[2],
			performanceMonitor.wyVbHist[3], performanceMonitor.wyVbHist[4],
			performanceMonitor.wyVbChangedN, performanceMonitor.wyVbDedupN, performanceMonitor.wyVbRunsN,
			performanceMonitor.wyVbNoRingN, performanceMonitor.wyVbResolveOkN, performanceMonitor.wyVbResolveMissN,
			performanceMonitor.wyVbAssembleOkN, performanceMonitor.wyVbAssembleMissN, performanceMonitor.wyVbSpillN,
			wyMs(performanceMonitor.wyVbResolveNs), wyMs(performanceMonitor.wyVbAssembleNs),
			wyMs(performanceMonitor.wyVbSpillNs), wyMs(performanceMonitor.wyVbVkBindNs), wyMs(performanceMonitor.wyVbShadowNs),
			performanceMonitor.wyVbResOwnerHit, performanceMonitor.wyVbResExactHit,
			(unsigned long long)performanceMonitor.wyVbResOwnerUnits, (unsigned long long)performanceMonitor.wyVbResRecScan,
			(unsigned long long)performanceMonitor.wyVbAsmSnapScan, (unsigned long long)performanceMonitor.wyVbAsmRecScan);
		performanceMonitor.wyVbCallNs = 0; performanceMonitor.wyVbCallN = 0; performanceMonitor.wyVbBindN = 0;
		for (int i = 0; i < 5; ++i) performanceMonitor.wyVbHist[i] = 0;
		performanceMonitor.wyVbChangedN = 0; performanceMonitor.wyVbDedupN = 0; performanceMonitor.wyVbRunsN = 0;
		performanceMonitor.wyVbNoRingN = 0; performanceMonitor.wyVbResolveOkN = 0; performanceMonitor.wyVbResolveMissN = 0;
		performanceMonitor.wyVbAssembleOkN = 0; performanceMonitor.wyVbAssembleMissN = 0; performanceMonitor.wyVbSpillN = 0;
		performanceMonitor.wyVbResolveNs = 0; performanceMonitor.wyVbAssembleNs = 0; performanceMonitor.wyVbSpillNs = 0;
		performanceMonitor.wyVbShadowNs = 0; performanceMonitor.wyVbVkBindNs = 0;
		performanceMonitor.wyVbResOwnerHit = 0; performanceMonitor.wyVbResExactHit = 0;
		performanceMonitor.wyVbResOwnerUnits = 0; performanceMonitor.wyVbResRecScan = 0;
		performanceMonitor.wyVbAsmSnapScan = 0; performanceMonitor.wyVbAsmRecScan = 0;
	}
	performanceMonitor.wySkSecTot = 0; performanceMonitor.wySkSecPipe = 0; performanceMonitor.wySkSecRast = 0; performanceMonitor.wySkSecNoRT = 0;
	performanceMonitor.wyRingUp = 0; performanceMonitor.wyRingFlush = 0; performanceMonitor.wyRingFlushItems = 0; performanceMonitor.wyRingPendHi = 0; performanceMonitor.wyRingSpill = 0; performanceMonitor.wyRingFall = 0; performanceMonitor.wyRingFill = 0; performanceMonitor.wyRingWrap = 0; performanceMonitor.wyRingHop = 0; performanceMonitor.wyRingDecline = 0; performanceMonitor.wyUniMirror = 0; performanceMonitor.wyRingScratchEx = 0; performanceMonitor.wyBchInflight = 0; performanceMonitor.wyBchSame = 0; performanceMonitor.wyClrDRe = 0; performanceMonitor.wyClrDSkip = 0; performanceMonitor.wyClrCRe = 0; performanceMonitor.wyClrCSkip = 0; performanceMonitor.wyClrDef = 0; performanceMonitor.wyClrDefFl = 0; performanceMonitor.wyClrDefGd = 0;
	performanceMonitor.wyClrDefHit = 0; performanceMonitor.wyClrDefHitBytes = 0;
	for (int i = 0; i < 8; ++i) { performanceMonitor.wySpillCall[i] = 0; performanceMonitor.wySpillHit[i] = 0; performanceMonitor.wySpillBreak[i] = 0; }
	performanceMonitor.wyVtxSnapTry = 0; performanceMonitor.wyVtxSnapCover = 0; performanceMonitor.wyVtxSnapOk = 0; performanceMonitor.wyVtxSnapHit = 0; performanceMonitor.wyVtxSnapFail = 0; performanceMonitor.wyVtxSnapBytes = 0;
	performanceMonitor.wyVtxSnapPromoted = 0; performanceMonitor.wyVtxSnapBaseFast = 0; performanceMonitor.wyVtxSnapBaseCpuMap = 0; performanceMonitor.wyVtxSnapBaseScan = 0; performanceMonitor.wyVtxSnapMapMiss = 0;
	performanceMonitor.wyVtxSnapMapAbsent = 0; performanceMonitor.wyVtxSnapMapStale = 0; performanceMonitor.wyVtxSnapMirrorOnly = 0; performanceMonitor.wyVtxSnapMixedGap = 0;
	performanceMonitor.wyVtxSnapGapCopy = 0; performanceMonitor.wyVtxSnapPassBreak = 0; performanceMonitor.wyVtxSnapCopyBytes = 0; performanceMonitor.wyVtxSnapMirrorSkip = 0; performanceMonitor.wyVtxSnapSingleDirect = 0;
	performanceMonitor.wyVtxBaseDiagTry = 0; performanceMonitor.wyVtxBaseDiagSampled = 0; performanceMonitor.wyVtxBaseDiagEq = 0; performanceMonitor.wyVtxBaseDiagMis = 0;
	performanceMonitor.wyVtxBaseDiagPieces = 0; performanceMonitor.wyVtxBaseDiagEqPieces = 0; performanceMonitor.wyVtxBaseDiagCmpBytes = 0; performanceMonitor.wyVtxBaseDiagCmpNeedBytes = 0;
	performanceMonitor.wyVtxBaseDiagSavedBytes = 0; performanceMonitor.wyVtxBaseDiagAllCopyBytes = 0;
	performanceMonitor.wyVtxMultiDiagAsmCalls = 0; performanceMonitor.wyVtxMultiDiagAsmBytes = 0;
	performanceMonitor.wyVtxMultiDiagSingleReq = 0; performanceMonitor.wyVtxMultiDiagSingleBytes = 0;
	performanceMonitor.wyVtxMultiDiagCandReq = 0; performanceMonitor.wyVtxMultiDiagCandCalls = 0; performanceMonitor.wyVtxMultiDiagCandBytes = 0;
	performanceMonitor.wyVtxMultiDiagCand2 = 0; performanceMonitor.wyVtxMultiDiagCand3 = 0; performanceMonitor.wyVtxMultiDiagCand4 = 0;
	performanceMonitor.wyVtxMultiDiagCandBaseReq = 0; performanceMonitor.wyVtxMultiDiagCandBaseBytes = 0;
	performanceMonitor.wyVtxMultiDiagFailRec = 0; performanceMonitor.wyVtxMultiDiagFailCov = 0;
	performanceMonitor.wyVtxMultiDiagFailDelta = 0; performanceMonitor.wyVtxMultiDiagFailAlign = 0; performanceMonitor.wyVtxMultiDiagFailLife = 0;
	performanceMonitor.wyAsmProfTry = 0; performanceMonitor.wyAsmProfInvalid = 0;
	for (uint32 s = 0; s < 3; ++s)
	{
		performanceMonitor.wyAsmProfSrcTry[s] = 0;
		performanceMonitor.wyAsmProfSrcCalls[s] = 0;
		performanceMonitor.wyAsmProfPubSrc[s] = 0;
		performanceMonitor.wyAsmProfPubOldEmpty[s][0] = 0;
		performanceMonitor.wyAsmProfPubOldEmpty[s][1] = 0;
		performanceMonitor.wyAsmProfPubNoFast[s] = 0;
		for (uint32 o = 0; o < 5; ++o)
		{
			performanceMonitor.wyAsmProfOut[s][o] = 0;
			performanceMonitor.wyAsmProfCpuCopyCalls[s][o] = 0;
			performanceMonitor.wyAsmProfCpuCopyBytes[s][o] = 0;
			performanceMonitor.wyAsmProfGpuCopyBytes[s][o] = 0;
			performanceMonitor.wyAsmProfRecScans[s][o] = 0;
		}
		for (uint32 m = 0; m < 8; ++m)
		{
			performanceMonitor.wyAsmProfMixCalls[s][m] = 0;
			performanceMonitor.wyAsmProfMixBytes[s][m] = 0;
			performanceMonitor.wyAsmProfMixCpuCopyCalls[s][m] = 0;
			performanceMonitor.wyAsmProfMixCpuCopyBytes[s][m] = 0;
			performanceMonitor.wyAsmProfMixGpuCopyBytes[s][m] = 0;
		}
		for (uint32 k = 0; k < 2; ++k)
			for (uint32 g = 0; g < 2; ++g)
				for (uint32 m = 0; m < 4; ++m)
					performanceMonitor.wyAsmProfPubBucket[s][k][g][m] = 0;
		for (uint32 inv = 0; inv < 3; ++inv)
		{
			performanceMonitor.wyAsmProfPubInvSrc[s][inv] = 0;
			for (uint32 m = 0; m < 4; ++m)
				performanceMonitor.wyAsmProfPubInvPtr[s][inv][m] = 0;
		}
		performanceMonitor.wyAsmGuardSkip[s] = 0;
		performanceMonitor.wyAsmGuardErr[s] = 0;
	}
	WyCopyAttrPrintAndReset(f, tbuf);
	WyPerf_CopyShadowPrintAndResetInterval(f, tbuf);
	WyFboSwPrintAndReset(f, tbuf);
	WyClrProfResetInterval();
	for (int i = 0; i < 8; ++i) { performanceMonitor.wyVtxSnapBrkFbo[i] = 0; performanceMonitor.wyVtxSnapBrkExt[i] = 0; performanceMonitor.wyVtxSnapBrkFmt[i] = 0; performanceMonitor.wyVtxSnapBrkCnt[i] = 0; performanceMonitor.wyVtxSnapBrkMixed[i] = 0; performanceMonitor.wyVtxSnapBrkPure[i] = 0; performanceMonitor.wyVtxSnapBrkVert[i] = 0; performanceMonitor.wyVtxSnapBrkUni[i] = 0; performanceMonitor.wyVtxSnapBrkMV[i] = 0; performanceMonitor.wyVtxSnapBrkPU[i] = 0; }
	performanceMonitor.wyVtxSnapBrkOverflow = 0; performanceMonitor.wyVtxSnapUniPureEvents = 0;
	performanceMonitor.wyVtxSnapUniStageAligned = 0; performanceMonitor.wyVtxSnapUniStageRange = 0;
	performanceMonitor.wyVtxSnapUniStageNoRec = 0; performanceMonitor.wyVtxSnapUniStageCand = 0;
	performanceMonitor.wyUniMirrorDirect = 0; performanceMonitor.wyUniMirrorDirectOpen = 0;
	performanceMonitor.wyUniMirrorFailAlign = 0; performanceMonitor.wyUniMirrorFailRange = 0;
	performanceMonitor.wyUniMirrorFailRec = 0; performanceMonitor.wyUniMirrorFailDs = 0;
	performanceMonitor.wyCpuShadowGapHit = 0; performanceMonitor.wyCpuShadowGapMiss = 0;
	performanceMonitor.wyCpuShadowBytes = 0; performanceMonitor.wyCpuShadowBreakSaved = 0;
	performanceMonitor.wyCpuShadowFillHit = 0; performanceMonitor.wyCpuShadowFillScratch = 0; performanceMonitor.wyCpuShadowFillBytes = 0;
performanceMonitor.wyVtxShadowSrcHit = 0; performanceMonitor.wyVtxShadowSrcFallback = 0; performanceMonitor.wyVtxShadowSrcBytes = 0;
performanceMonitor.wyVtxShadowSrcCoalesce = 0; performanceMonitor.wyVtxShadowDiagCmp = 0; performanceMonitor.wyVtxShadowDiagUnsafe = 0;
performanceMonitor.wyRingShadowGpuWrites = 0; performanceMonitor.wyRingShadowGpuUnits = 0;
performanceMonitor.wyRingShadowGpuBad = 0; performanceMonitor.wyRingShadowWrapClears = 0; performanceMonitor.wyRingShadowWrapBad = 0;
performanceMonitor.wyRingShadowRebuilds = 0; performanceMonitor.wyRingShadowRebuildPieces = 0; performanceMonitor.wyRingShadowRebuildBad = 0;
performanceMonitor.wyRingShadowRecordInvalid = 0; performanceMonitor.wyRingShadowBitmapFallback = 0;
performanceMonitor.wyRingShadowCpuBytes = 0;
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
	performanceMonitor.wyRingShadowSampleMemcmpCalls = 0; performanceMonitor.wyRingShadowSampleMemcmpBytes = 0; performanceMonitor.wyRingShadowSampleMemcmpNs = 0;
#endif
	performanceMonitor.wyOptAttachTrans = 0; performanceMonitor.wyOptSampleTrans = 0; performanceMonitor.wyOptMutableCrossFmt = 0; performanceMonitor.wyOptSelfDepUnsafe = 0;
	performanceMonitor.wyAliasSyncN = 0;
	performanceMonitor.wyAliasSkipN = 0;
	performanceMonitor.wyAliasEvReadOnly = 0; performanceMonitor.wyAliasEvWrite = 0;
	performanceMonitor.wyAliasEvOther = 0; performanceMonitor.wyAliasEvUnknown = 0;
	performanceMonitor.wyAliasBktAllReadOnly = 0; performanceMonitor.wyAliasBktWrite = 0;
	performanceMonitor.wyAliasBktOther = 0; performanceMonitor.wyAliasBktNone = 0;
	performanceMonitor.wyAliasLastReadOnly = 0; performanceMonitor.wyAliasLastWrite = 0;
	performanceMonitor.wyAliasLastOther = 0; performanceMonitor.wyAliasLastUnknown = 0;
	performanceMonitor.wyAliasLastNone = 0;
	performanceMonitor.wySnapCmpCall = 0; performanceMonitor.wySnapCmpNoSnap = 0;
	performanceMonitor.wySnapCmpMeta = 0; performanceMonitor.wySnapCmpInacc = 0;
	performanceMonitor.wySnapCmpMatch = 0; performanceMonitor.wySnapCmpMismatch = 0;
	performanceMonitor.wySnapCmpPages = 0; performanceMonitor.wySnapCmpBytes = 0;
	performanceMonitor.wySnapCmpMatchPages = 0; performanceMonitor.wySnapCmpMatchRuns = 0;
	performanceMonitor.wySnapCmpRecheckUnknown = 0;
	performanceMonitor.wySnapScanCall = 0; performanceMonitor.wySnapScanSize0 = 0;
	performanceMonitor.wySnapScanScans = 0; performanceMonitor.wySnapScanExcept = 0;
	performanceMonitor.wySnapScanEndedBefore = 0; performanceMonitor.wySnapScanInv = 0;
	for (uint32 i = 0; i < kWySnapScanBktN; ++i)
	{
		performanceMonitor.wySnapScanBktCalls[i] = 0;
		performanceMonitor.wySnapScanBktScans[i] = 0;
	}
	performanceMonitor.wySnapShadowSkipped = 0; performanceMonitor.wySnapShadowKept = 0;
	performanceMonitor.wySnapShadowErr = 0; performanceMonitor.wySnapShadowBoundMax = 0;
	performanceMonitor.wyFboBrkTot = 0; performanceMonitor.wyFboBrkOverflow = 0; performanceMonitor.wyFboBrkN = 0;
	for (int i = 0; i < WyFboBrkReasonCount; ++i) performanceMonitor.wyFboBrkCat[i] = 0;
	performanceMonitor.wySameSplitTot = 0; performanceMonitor.wySameSplitDepthOnly = 0; performanceMonitor.wySameSplitReadOnly = 0;
	performanceMonitor.wySameSplitPassTouched = 0; performanceMonitor.wySameSplitNoNonPixelDep = 0;
	performanceMonitor.wySameSplitRelaxWouldHit = 0; performanceMonitor.wySameSplitActualRelax = 0;
	performanceMonitor.wyD720SameDepth = 0; performanceMonitor.wyD720WouldRelax = 0;
	performanceMonitor.wyD720BarrierBlock = 0; performanceMonitor.wyD720Split = 0;
	performanceMonitor.wyD720RelaxHit = 0; performanceMonitor.wyD720WriteOnset = 0;
	performanceMonitor.wyD720Clear = 0; performanceMonitor.wyD720InPassClear = 0;
	performanceMonitor.wyD720Copy = 0; performanceMonitor.wyD720SampleOnset = 0; performanceMonitor.wyD720Refresh = 0;
	performanceMonitor.wyD720CandDepth = 0; performanceMonitor.wyD720CandOtherFbo = 0;
	performanceMonitor.wyD720CandNonFbo = 0; performanceMonitor.wyD720BarrierOther = 0;
	performanceMonitor.wyD720WrAttach = 0; performanceMonitor.wyD720WrClear = 0;
	performanceMonitor.wyD720WrLoad = 0; performanceMonitor.wyD720WrCopy = 0;
	performanceMonitor.wyD720WrSurfDraw = 0; performanceMonitor.wyD720SampleLive = 0; performanceMonitor.wyD720UnknownLive = 0;
	performanceMonitor.wyD720ShadowTry = 0; performanceMonitor.wyD720ShadowCopy = 0; performanceMonitor.wyD720ShadowReuse = 0; performanceMonitor.wyD720ShadowFail = 0;
	performanceMonitor.wyD720RefreshUnknown = 0; performanceMonitor.wyD720UnknownChange = 0; performanceMonitor.wyD720SampleUnmatched = 0;
	performanceMonitor.wySameSplitSelfDep = 0; performanceMonitor.wySameSplitForceWrite = 0; performanceMonitor.wySameSplitBarrierAvoid = 0;
	performanceMonitor.wySameSplitNonPixelDep = 0; performanceMonitor.wySameSplitVertexDep = 0; performanceMonitor.wySameSplitColorOrMixed = 0;
	performanceMonitor.wyVtxMixTot = 0; performanceMonitor.wyVtxMixOpen = 0; performanceMonitor.wyVtxMixNoBase = 0; performanceMonitor.wyVtxMixN = 0; performanceMonitor.wyVtxMixUni = 0;
	for (uint32 i = 0; i < kWyVtxMixMax; ++i)
	{
		performanceMonitor.wyVtxMixOff[i] = 0; performanceMonitor.wyVtxMixSize[i] = 0; performanceMonitor.wyVtxMixCnt[i] = 0;
		performanceMonitor.wyVtxMixPieces[i] = 0; performanceMonitor.wyVtxMixGaps[i] = 0; performanceMonitor.wyVtxMixGapBytes[i] = 0;
		performanceMonitor.wyVtxMixBaseCnt[i] = 0; performanceMonitor.wyVtxMixOpenCnt[i] = 0; performanceMonitor.wyVtxMixRecSum[i] = 0;
		performanceMonitor.wyVtxMixFbo[i] = 0; performanceMonitor.wyVtxMixFboExt[i] = 0; performanceMonitor.wyVtxMixFboFmt[i] = 0;
	}
	for (uint32 c = 0; c < kWyVtxWinCfgN; ++c)
	{
		performanceMonitor.wyVtxWinReq[c] = 0; performanceMonitor.wyVtxWinBf[c] = 0;
		performanceMonitor.wyVtxWinBfAlloc[c] = 0; performanceMonitor.wyVtxWinBfMax[c] = 0;
		performanceMonitor.wyVtxWinBfCap[c] = 0; performanceMonitor.wyVtxWinBfExpand[c] = 0;
		performanceMonitor.wyVtxWinAllocChg[c] = 0;
		performanceMonitor.wyVtxWinBuild[c] = 0; performanceMonitor.wyVtxWinBuildOpen[c] = 0;
		performanceMonitor.wyVtxWinConf[c] = 0; performanceMonitor.wyVtxWinConfOpen[c] = 0;
		performanceMonitor.wyVtxWinHit[c] = 0; performanceMonitor.wyVtxWinHitOpen[c] = 0;
		performanceMonitor.wyVtxWinBuildWinBytes[c] = 0;
		performanceMonitor.wyVtxWinHitGapBytes[c] = 0; performanceMonitor.wyVtxWinHitReqBytes[c] = 0;
		for (uint32 i = 0; i < kWyVtxWinFboTopN; ++i)
		{
			performanceMonitor.wyVtxWinFboKey[c][i] = 0; performanceMonitor.wyVtxWinFboExt[c][i] = 0;
			performanceMonitor.wyVtxWinFboFmt[c][i] = 0; performanceMonitor.wyVtxWinFboOpenHit[c][i] = 0;
			performanceMonitor.wyVtxWinFboOpenBuild[c][i] = 0;
		}
	}
	for (int i = 0; i < (int)kWyFboBrkMax; ++i)
	{
		performanceMonitor.wyFboBrkFbo[i] = 0; performanceMonitor.wyFboBrkExt[i] = 0; performanceMonitor.wyFboBrkFmt[i] = 0;
		performanceMonitor.wyFboBrkTotE[i] = 0;
		for (int k = 0; k < WyFboBrkReasonCount; ++k) performanceMonitor.wyFboBrkCatE[i][k] = 0;
	}
	for (int i = 0; i < 5; ++i)
	{
		performanceMonitor.wySnapCmpSzBkt[i][0] = 0; performanceMonitor.wySnapCmpSzBkt[i][1] = 0;
		performanceMonitor.wySnapCmpFirstBkt[i] = 0;
	}
	performanceMonitor.wySnapCmpFirstPageSum = 0;
	performanceMonitor.wyVtxSnapBrkReopenSame = 0; performanceMonitor.wyVtxSnapBrkReopenDiff = 0; performanceMonitor.wyVtxSnapBrkOther = 0;
	s_lastBc = performanceMonitor.wyBcBytes; s_lastBcN = performanceMonitor.wyBcCnt;
	s_lastAttL = curAttL; s_lastAttS = curAttS; s_lastCpL = curCpL; s_lastAttLE = curAttLE; s_lastAttSE = curAttSE;
	s_lastPass = curPass; s_lastCp = curCp; s_lastClrC = curClrC; s_lastClrD = curClrD;
	performanceMonitor.wyResizedPassCnt = 0; performanceMonitor.wyScaleMax = 0.0f;
	performanceMonitor.wyFsPassCnt = 0; performanceMonitor.wyFsCmdSum = 0;
	performanceMonitor.wyNbSameFbo = 0; performanceMonitor.wyNbForced = 0; performanceMonitor.wyNbSwitch = 0;
	performanceMonitor.wyFboN = 0;
	WyTraceFlush();
	// OE354: report trace-file I/O cost for the last second. If this is large the
	// probes themselves are blocking on /sdcard and any "guest stall" measured with
	// them is suspect.
	{
		uint64 ioNs = g_traceIoNames.exchange(0, std::memory_order_relaxed);
		uint32 ioCalls = g_traceIoCalls.exchange(0, std::memory_order_relaxed);
		uint32 ioMax = g_traceIoMaxMs.exchange(0, std::memory_order_relaxed);
		WyTracePrintf(f, "[T] %s tio=%.2f tioN=%u tioMax=%u\n", tbuf, ioNs / 1e6, ioCalls, ioMax);
		WyTraceFlush();
	}
	performanceMonitor.dcFirstCount = 0;
	performanceMonitor.dcContinuedCount = 0;
	for (int i = 0; i < 25; i++)
		performanceMonitor.dcSubStageNs[i] = 0;
	performanceMonitor.cmdParseNsAccum = 0;
	performanceMonitor.cmdParseCount = 0;
	// gpuExecuteNsAccum is snapshotted and zeroed by LattePerformanceMonitor_frameEnd() (it
	// used to be reset here only when the fps trace file could be opened)
	performanceMonitor.wySnapUploadBytes = 0;
	performanceMonitor.wySnapUploadCnt = 0;
	performanceMonitor.wySnapUploadFullCnt = 0;
	performanceMonitor.wySnapReuseCnt = 0;
	performanceMonitor.wySnapRamCnt = 0;
	performanceMonitor.wySnapMissCnt = 0;
	performanceMonitor.wyBindCnt = 0;
	performanceMonitor.wyRetCnt = 0;
}

void LattePerformanceMonitor_frameEnd()
{
	// per-frame stats
	performanceMonitor.gpuTime_shaderCreate.frameFinished();
	performanceMonitor.gpuTime_frameTime.frameFinished();
	performanceMonitor.gpuTime_idleTime.frameFinished();
	// OE363: 汇总每帧 idle（可在 FPSTrace_RecordSecond 的 [I] 行与 [F] idle 对照）
	performanceMonitor.wyIdleFrameNs += performanceMonitor.gpuTime_idleTime.getPreviousFrameValue();
	performanceMonitor.gpuTime_fenceTime.frameFinished();

	performanceMonitor.gpuTime_dcStageTextures.frameFinished();
	performanceMonitor.gpuTime_dcStageVertexMgr.frameFinished();
	performanceMonitor.gpuTime_dcStageShaderAndUniformMgr.frameFinished();
	performanceMonitor.gpuTime_dcStageIndexMgr.frameFinished();
	performanceMonitor.gpuTime_dcStageMRT.frameFinished();
	performanceMonitor.gpuTime_dcStageDrawcallAPI.frameFinished();
	performanceMonitor.gpuTime_waitForAsync.frameFinished();
	performanceMonitor.gpuTime_dcSubmitCpu.frameFinished();

	FPSTrace_RecordFrame();

	uint32 elapsedTime = GetTickCount() - performanceMonitor.cycle[performanceMonitor.cycleIndex].lastUpdate;
	if (elapsedTime >= 1000)
	{
		bool isFirstUpdate = performanceMonitor.cycle[performanceMonitor.cycleIndex].lastUpdate == 0;
		// sum up raw stats
		uint32 totalElapsedTime = GetTickCount() - performanceMonitor.cycle[(performanceMonitor.cycleIndex + 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].lastUpdate;
		uint32 totalElapsedTimeFPS = GetTickCount() - performanceMonitor.cycle[(performanceMonitor.cycleIndex + PERFORMANCE_MONITOR_TRACK_CYCLES - 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].lastUpdate;
		uint32 elapsedFrames = 0;
		uint32 elapsedFrames2S = 0; // elapsed frames for last two entries (seconds)
		uint64 skippedCycles = 0;
		uint64 vertexDataUploaded = 0;
		uint64 vertexDataCached = 0;
		uint64 uniformBankUploadedData = 0;
		uint64 uniformBankUploadedCount = 0;
		uint64 indexDataUploaded = 0;
		uint64 indexDataCached = 0;
		uint32 frameCounter = 0;
		uint32 drawCallCounter = 0;
		uint32 fastDrawCallCounter = 0;
		uint32 shaderBindCounter = 0;
		uint32 recompilerLeaveCount = 0;
		uint32 threadLeaveCount = 0;
		for (sint32 i = 0; i < PERFORMANCE_MONITOR_TRACK_CYCLES; i++)
		{
			elapsedFrames += performanceMonitor.cycle[i].frameCounter;
			skippedCycles += performanceMonitor.cycle[i].skippedCycles;
			vertexDataUploaded += performanceMonitor.cycle[i].vertexDataUploaded;
			vertexDataCached += performanceMonitor.cycle[i].vertexDataCached;
			uniformBankUploadedData += performanceMonitor.cycle[i].uniformBankUploadedData;
			uniformBankUploadedCount += performanceMonitor.cycle[i].uniformBankUploadedCount;
			indexDataUploaded += performanceMonitor.cycle[i].indexDataUploaded;
			indexDataCached += performanceMonitor.cycle[i].indexDataCached;
			frameCounter += performanceMonitor.cycle[i].frameCounter;
			drawCallCounter += performanceMonitor.cycle[i].drawCallCounter;
			fastDrawCallCounter += performanceMonitor.cycle[i].fastDrawCallCounter;
			shaderBindCounter += performanceMonitor.cycle[i].shaderBindCount;
			recompilerLeaveCount += performanceMonitor.cycle[i].recompilerLeaveCount;
			threadLeaveCount += performanceMonitor.cycle[i].threadLeaveCount;
		}
		elapsedFrames = std::max<uint32>(elapsedFrames, 1);
		elapsedFrames2S = performanceMonitor.cycle[(performanceMonitor.cycleIndex + PERFORMANCE_MONITOR_TRACK_CYCLES - 0) % PERFORMANCE_MONITOR_TRACK_CYCLES].frameCounter;
		elapsedFrames2S += performanceMonitor.cycle[(performanceMonitor.cycleIndex + PERFORMANCE_MONITOR_TRACK_CYCLES - 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].frameCounter;
		elapsedFrames2S = std::max<uint32>(elapsedFrames2S, 1);
		// calculate stats
		uint64 passedCycles = PPCInterpreter_getMainCoreCycleCounter() - performanceMonitor.cycle[(performanceMonitor.cycleIndex + 1) % PERFORMANCE_MONITOR_TRACK_CYCLES].lastCycleCount;
		passedCycles -= skippedCycles;
		uint64 vertexDataUploadPerFrame = (vertexDataUploaded / (uint64)elapsedFrames);
		vertexDataUploadPerFrame /= 1024ULL;
		uint64 vertexDataCachedPerFrame = (vertexDataCached / (uint64)elapsedFrames);
		vertexDataCachedPerFrame /= 1024ULL;
		uint64 uniformBankDataUploadedPerFrame = (uniformBankUploadedData / (uint64)elapsedFrames);
		uniformBankDataUploadedPerFrame /= 1024ULL;
		uint32 uniformBankCountUploadedPerFrame = (uint32)(uniformBankUploadedCount / (uint64)elapsedFrames);
		uint64 indexDataUploadPerFrame = (indexDataUploaded / (uint64)elapsedFrames);

		double fps = (double)elapsedFrames2S * 1000.0 / (double)totalElapsedTimeFPS;
		uint32 shaderBindsPerFrame = shaderBindCounter / elapsedFrames;
		passedCycles = passedCycles * 1000ULL / totalElapsedTime;
		uint32 rlps = (uint32)((uint64)recompilerLeaveCount * 1000ULL / (uint64)totalElapsedTime);
		uint32 tlps = (uint32)((uint64)threadLeaveCount * 1000ULL / (uint64)totalElapsedTime);
		// GPU busy snapshot: move the accumulated timestamp time of this cycle into the
		// last-cycle fields before anything reads them. Done here (not inside the trace
		// writer) so it also happens when fps_trace is disabled.
		{
			const uint32 now = GetTickCount();
			static uint32 s_lastGpuSnapshotTick = 0;
			performanceMonitor.gpuExecuteNsLastCycle = performanceMonitor.gpuExecuteNsAccum;
			performanceMonitor.gpuExecuteCycleMs = s_lastGpuSnapshotTick != 0 ? (now - s_lastGpuSnapshotTick) : 1000;
			performanceMonitor.gpuExecuteSamplesLastCycle = performanceMonitor.gpuExecuteSamples;
			performanceMonitor.gpuExecuteSamples = 0;
			performanceMonitor.gpuExecuteNsAccum = 0;
			s_lastGpuSnapshotTick = now;
		}
		// set stats
		performanceMonitor.stats.indexDataUploadPerFrame = indexDataUploadPerFrame;
		FPSTrace_RecordSecond(fps, drawCallCounter / elapsedFrames, rlps, tlps, shaderBindsPerFrame);
		// next counter cycle
		sint32 nextCycleIndex = (performanceMonitor.cycleIndex + 1) % PERFORMANCE_MONITOR_TRACK_CYCLES;
		performanceMonitor.cycle[nextCycleIndex].drawCallCounter = 0;
		performanceMonitor.cycle[nextCycleIndex].fastDrawCallCounter = 0;
		performanceMonitor.cycle[nextCycleIndex].frameCounter = 0;
		performanceMonitor.cycle[nextCycleIndex].shaderBindCount = 0;
		performanceMonitor.cycle[nextCycleIndex].lastCycleCount = PPCInterpreter_getMainCoreCycleCounter();
		performanceMonitor.cycle[nextCycleIndex].skippedCycles = 0;
		performanceMonitor.cycle[nextCycleIndex].vertexDataUploaded = 0;
		performanceMonitor.cycle[nextCycleIndex].vertexDataCached = 0;
		performanceMonitor.cycle[nextCycleIndex].uniformBankUploadedData = 0;
		performanceMonitor.cycle[nextCycleIndex].uniformBankUploadedCount = 0;
		performanceMonitor.cycle[nextCycleIndex].indexDataUploaded = 0;
		performanceMonitor.cycle[nextCycleIndex].indexDataCached = 0;
		performanceMonitor.cycle[nextCycleIndex].recompilerLeaveCount = 0;
		performanceMonitor.cycle[nextCycleIndex].threadLeaveCount = 0;
		performanceMonitor.cycleIndex = nextCycleIndex;

		// next update in 1 second
		performanceMonitor.cycle[performanceMonitor.cycleIndex].lastUpdate = GetTickCount();

		if (isFirstUpdate)
		{
			LatteOverlay_updateStats(0.0, 0, 0);
			WindowSystem::UpdateWindowTitles(false, false, 0.0);
		}
		else
		{
			LatteOverlay_updateStats(fps, drawCallCounter / elapsedFrames, fastDrawCallCounter / elapsedFrames);
			WindowSystem::UpdateWindowTitles(false, false, fps);
		}
	}
}

void LattePerformanceMonitor_frameBegin()
{
	performanceMonitor.vk.numDrawBarriersPerFrame.reset();
	performanceMonitor.vk.numBeginRenderpassPerFrame.reset();
}

// OE365: surface copy / self-feedback snapshot 归因记账
void WyPerf_AccountSurfaceCopy(uint32 kind, uint32 width, uint32 height)
{
	if (kind > 3) kind = 3;
	const uint64 pix = (uint64)width * (uint64)height;
	performanceMonitor.wyCpKindN[kind]++;
	performanceMonitor.wyCpKindPix[kind] += pix;
	const uint32 key = (width << 16) | (height & 0xFFFF);
	int slot = -1, smallest = 0;
	for (int i = 0; i < 4; ++i)
	{
		if (performanceMonitor.wyCpTopCnt[i] == 0) { slot = i; break; }
		if (performanceMonitor.wyCpTopKey[i] == key) { slot = i; break; }
		if (performanceMonitor.wyCpTopPix[i] < performanceMonitor.wyCpTopPix[smallest]) smallest = i;
	}
	if (slot < 0)
	{
		if (pix <= performanceMonitor.wyCpTopPix[smallest]) return;
		slot = smallest;
		performanceMonitor.wyCpTopKey[slot] = key; performanceMonitor.wyCpTopCnt[slot] = 0; performanceMonitor.wyCpTopPix[slot] = 0;
	}
	if (performanceMonitor.wyCpTopCnt[slot] == 0) performanceMonitor.wyCpTopKey[slot] = key;
	performanceMonitor.wyCpTopCnt[slot]++;
	performanceMonitor.wyCpTopPix[slot] += pix;
}

void WyPerf_AccountSelfSnap(uint32 width, uint32 height)
{
	performanceMonitor.wySelfSnapN++;
	performanceMonitor.wySelfSnapPix += (uint64)width * (uint64)height;
}
