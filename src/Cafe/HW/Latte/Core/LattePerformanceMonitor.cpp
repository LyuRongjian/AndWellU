#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Espresso/PPCCpuProf.h" // OE363: [C]/[I] 归因
#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "WindowSystem.h"
#include "config/ActiveSettings.h"
#include "Cemu/Logging/CemuLogging.h"
#include <cstdio>
#include <chrono>
#include <ctime>
#if defined(__linux__) || defined(__ANDROID__)
#include <time.h>
#endif
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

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
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.wallprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

bool WyPerf_DrawProfEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[16] = { 0 };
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
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.vtxsnapfast", p) > 0 && p[0] == '1';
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.vtxwindiag", p) > 0 && p[0] == '1';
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
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.vtxbasediag", p) > 0 && p[0] == '1';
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
		char p[16] = { 0 };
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
constexpr uint32 kWyClrTrackN = 16;

struct WyClrProfFboSlot
{
	uint32 fbo{};
	uint32 calls{}, colCalls{}, depCalls{}, selfCalls{}, otherCalls{};
	uint32 nzMip{}, nzSlice{};
	uint32 matchedClr{}, unmatchedClr{}, noBrk{}, unknown{};
	uint32 actualBreaks{}, deferredClr{};
	uint32 shNormal{}, shFlush{}, shNoopForce{}, shNoopClear{}, shNoopUnk{}, shSameSkip{}, shSkipNoOpen{};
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
	bool used{};
	bool pending{};
	uint32 fbo{};
	uint32 texPhys{}, texExt{}, texFmt{};
	sint32 slice{}, mip{};
	uint32 rangeStart{}, rangeEnd{};
	uint32 clearCalls{}, pendingCalls{}, resolvedCalls{};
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
uint32 s_wyClrTrackOvf = 0;
bool s_wyShadowOpen = false;
uint32 s_wyShadowFbo = 0;
uint32 s_wyLastTargetFbo = 0;
bool s_wyActualTargetOpen = false;
bool s_wyShadowNeedsReopen = false;
uint32 s_wyShadowBreaks = 0;
uint32 s_wyShadowNormal = 0;
uint32 s_wyShadowFlush = 0;
uint32 s_wyShadowNoop = 0;
uint32 s_wyShadowNoopForce = 0;
uint32 s_wyShadowNoopClear = 0;
uint32 s_wyShadowNoopUnk = 0;
uint32 s_wyShadowNoopCalls = 0;
uint32 s_wyShadowNoopSame = 0;
uint32 s_wyShadowSkippedClr = 0;
uint32 s_wyShadowNoopCallsTotal = 0;
uint32 s_wyShadowSkipNoOpen = 0;
uint32 s_wyPassReqFbo = 0;
uint64 s_wyClrLastCmd = 0;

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

WyClrTrack* WyClrProfFindTrack(const WyClrActiveCall& c)
{
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		WyClrTrack& t = s_wyClrTracks[i];
		if (!t.used)
			continue;
		if (t.fbo == c.fbo && t.texPhys == c.texPhys && t.texExt == c.texExt && t.texFmt == c.texFmt &&
			t.slice == c.slice && t.mip == c.mip)
			return &t;
	}
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		if (!s_wyClrTracks[i].used)
		{
			WyClrTrack& t = s_wyClrTracks[i];
			memset(&t, 0, sizeof(t));
			t.used = true;
			t.firstEv = 0xFF;
			t.lastEv = 0xFF;
			t.fbo = c.fbo;
			t.texPhys = c.texPhys;
			t.texExt = c.texExt;
			t.texFmt = c.texFmt;
			t.slice = c.slice;
			t.mip = c.mip;
			t.rangeStart = c.rangeStart;
			t.rangeEnd = c.rangeEnd;
			return &t;
		}
	}
	s_wyClrTrackOvf++;
	return nullptr;
}

bool WyClrProfQueueDeferred(const WyClrActiveCall& c)
{
	WyClrTrack* l_track = WyClrProfFindTrack(c);
	if (!l_track)
		return false;
	if (l_track->rangeEnd <= l_track->rangeStart && c.rangeEnd > c.rangeStart)
	{
		l_track->rangeStart = c.rangeStart;
		l_track->rangeEnd = c.rangeEnd;
	}
	l_track->clearCalls++;
	l_track->pending = true;
	l_track->pendingCalls++;
	if (c.aliasClass == 2) l_track->aliasOv++;
	else if (c.aliasClass == 1) l_track->aliasNo++;
	else l_track->aliasUnk++;
	return true;
}

static inline bool WyClrRangeOverlap(uint32 a0, uint32 a1, uint32 b0, uint32 b1)
{
	return a0 < b1 && b0 < a1;
}

void WyClrProfResolveTrack(WyClrTrack& t, uint8 event, uint64 cmdBufId, bool unknown)
{
	if (!t.pending)
		return;
	bool l_brk = false;
	if (s_wyShadowOpen)
	{
		const uint32 l_sf = s_wyShadowFbo;
		s_wyShadowOpen = false;
		s_wyShadowFbo = 0;
		s_wyShadowBreaks++;
		s_wyShadowFlush++;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
			l_ss->shFlush++;
		l_brk = true;
		if (s_wyActualTargetOpen)
			s_wyShadowNeedsReopen = true;
	}
	const uint32 l_n = t.pendingCalls ? t.pendingCalls : 1;
	t.pending = false;
	t.pendingCalls = 0;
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
		if (s_wyClrTracks[i].used && s_wyClrTracks[i].pending)
			WyClrProfResolveTrack(s_wyClrTracks[i], event, cmdBufId, false);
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
	s_wyShadowNoopClear = 0;
	s_wyShadowNoopUnk = 0;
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
	if (l_matched && isTarget && isClrReason)
	{
		if (WyClrProfQueueDeferred(s_wyClrActive))
		{
			l_deferred = true;
			if (l_slot)
				l_slot->deferredClr++;
			s_wyShadowSkippedClr++;
			if (!s_wyShadowOpen)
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
		if (s_wyShadowOpen)
		{
			const uint32 l_sf = s_wyShadowFbo;
			s_wyShadowOpen = false;
			s_wyShadowFbo = 0;
			s_wyShadowBreaks++;
			s_wyShadowNormal++;
			if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
				l_ss->shNormal++;
		}
	}
	s_wyActualTargetOpen = false;
	s_wyShadowNeedsReopen = false;
	(void)cmdBufId;
}

void WyPerf_ClrProfNoopDrawEnd(uint64 cmdBufId, uint8 wyReason)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	(void)cmdBufId;
	s_wyShadowNoopCallsTotal++;
	if (!s_wyShadowOpen)
		return;
	if (s_wyPassReqFbo != 0 && s_wyPassReqFbo == s_wyShadowFbo)
	{
		// This no-op end call came from draw_setRenderPass() for the same FBO that our shadow
		// target pass belongs to. Under deferred clears the pass would still be active and
		// draw_setRenderPass() would reuse it without calling draw_endRenderPass.
		s_wyShadowNoopSame++;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(s_wyShadowFbo))
			l_ss->shSameSkip++;
		return;
	}
	// OE383c: classify why a real no-op draw_endRenderPass() would become a required break.
	// 0=forced switch/copy/submit/readback/query/snapshot, 1=clear (may itself be deferrable),
	// 2=unknown/other. Unknown is counted as potential gain in the upper bound.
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
	case WyFboBrkClear:
		l_kind = 1;
		break;
	default:
		l_kind = 2;
		break;
	}
	const uint32 l_sf = s_wyShadowFbo;
	s_wyShadowNoopCalls++;
	s_wyShadowOpen = false;
	s_wyShadowFbo = 0;
	s_wyShadowBreaks++;
	s_wyShadowNoop++;
	if (l_kind == 0)
		s_wyShadowNoopForce++;
	else if (l_kind == 1)
		s_wyShadowNoopClear++;
	else
		s_wyShadowNoopUnk++;
	if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
	{
		if (l_kind == 0)
			l_ss->shNoopForce++;
		else if (l_kind == 1)
			l_ss->shNoopClear++;
		else
			l_ss->shNoopUnk++;
	}
	s_wyShadowNeedsReopen = false;
}

void WyPerf_ClrProfSetPassRequestFbo(uint32 fbo)
{
	s_wyPassReqFbo = fbo;
}

void WyPerf_ClrProfPassBegin(uint32 fbo, bool isTarget, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	(void)cmdBufId;
	if (isTarget)
	{
		s_wyActualTargetOpen = true;
		s_wyLastTargetFbo = fbo;
		if (!s_wyShadowOpen)
		{
			s_wyShadowOpen = true;
			s_wyShadowFbo = fbo;
		}
		else if (s_wyShadowFbo != fbo)
		{
			const uint32 l_sf = s_wyShadowFbo;
			s_wyShadowBreaks++;
			s_wyShadowNormal++;
			if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
				l_ss->shNormal++;
			s_wyShadowFbo = fbo;
		}
		s_wyShadowNeedsReopen = false;
	}
	else
	{
		s_wyActualTargetOpen = false;
		if (s_wyShadowOpen)
		{
			const uint32 l_sf = s_wyShadowFbo;
			s_wyShadowOpen = false;
			s_wyShadowFbo = 0;
			s_wyShadowBreaks++;
			s_wyShadowNormal++;
			if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
				l_ss->shNormal++;
		}
		s_wyShadowNeedsReopen = false;
	}
}

void WyPerf_ClrProfOnDrawBegin(uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	(void)cmdBufId;
	if (s_wyShadowNeedsReopen && s_wyActualTargetOpen && !s_wyShadowOpen)
	{
		s_wyShadowOpen = true;
		s_wyShadowFbo = s_wyLastTargetFbo;
		s_wyShadowNeedsReopen = false;
	}
}

void WyPerf_ClrProfOnSubmit(uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled())
		return;
	WyClrProfResolveAllPending(WYCLR_EV_SUBMIT, cmdBufId ? cmdBufId : s_wyClrLastCmd);
	if (s_wyShadowOpen)
	{
		const uint32 l_sf = s_wyShadowFbo;
		s_wyShadowOpen = false;
		s_wyShadowFbo = 0;
		s_wyShadowBreaks++;
		s_wyShadowFlush++;
		if (WyClrProfFboSlot* l_ss = WyClrProfFindOrAdd(l_sf))
			l_ss->shFlush++;
	}
	s_wyActualTargetOpen = false;
	s_wyShadowNeedsReopen = false;
}

void WyPerf_ClrProfTouchView(LatteTextureView* view, uint8 event, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled() || !view)
		return;
	if (event >= WYCLR_EV_COUNT)
		event = WYCLR_EV_OTHER;
	uint64 l_cmd = cmdBufId ? cmdBufId : s_wyClrLastCmd;
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		WyClrTrack& t = s_wyClrTracks[i];
		if (!t.used || !t.pending)
			continue;
		bool l_unknown = false;
		if (WyClrProfTrackOverlapsView(t, view, l_unknown))
			WyClrProfResolveTrack(t, event, l_cmd, l_unknown);
	}
}

void WyPerf_ClrProfTouchTexture(LatteTexture* tex, sint32 sliceIndex, sint32 mipIndex, uint8 event, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled() || !tex)
		return;
	if (event >= WYCLR_EV_COUNT)
		event = WYCLR_EV_OTHER;
	uint64 l_cmd = cmdBufId ? cmdBufId : s_wyClrLastCmd;
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		WyClrTrack& t = s_wyClrTracks[i];
		if (!t.used || !t.pending)
			continue;
		bool l_unknown = false;
		if (WyClrProfTrackOverlapsSliceMip(t, tex, sliceIndex, mipIndex, l_unknown))
			WyClrProfResolveTrack(t, event, l_cmd, l_unknown);
	}
}

void WyPerf_ClrProfTouchTextureAll(LatteTexture* tex, uint8 event, uint64 cmdBufId)
{
	if (!WyPerf_ClrBreakProfEnabled() || !tex)
		return;
	if (event >= WYCLR_EV_COUNT)
		event = WYCLR_EV_OTHER;
	uint64 l_cmd = cmdBufId ? cmdBufId : s_wyClrLastCmd;
	for (uint32 i = 0; i < kWyClrTrackN; ++i)
	{
		WyClrTrack& t = s_wyClrTracks[i];
		if (!t.used || !t.pending)
			continue;
		bool l_unknown = false;
		if (WyClrProfTrackOverlapsTextureAll(t, tex, l_unknown))
			WyClrProfResolveTrack(t, event, l_cmd, l_unknown);
	}
}

void WyPerf_ClrProfNoteCmdId(uint64 cmdBufId)
{
	s_wyClrLastCmd = cmdBufId;
}

bool WyPerf_VtxSnapMirrorSkipEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.vtxsnapmirror", p) > 0 && p[0] == '1';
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.depthwrskip", p) > 0 && p[0] == '1';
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.snaprun", p) > 0 && p[0] == '1';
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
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
		char p[16] = { 0 };
		return __system_property_get("debug.andwellu.fbobreakprof", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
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

static FILE* FPSTrace_Open()
{
	static FILE* s_file = nullptr;
	static bool s_failed = false;
	if (s_file)
		return s_file;
	if (s_failed)
		return nullptr;
	auto path = ActiveSettings::GetUserDataPath("fps_trace.txt");
	s_file = fopen(path.string().c_str(), "w"); // per-run file, overwrite
	if (!s_file)
	{
		s_failed = true;
		cemuLog_log(LogType::Force, "[FPSTrace] open FAILED path={}", path.string());
	}
	return s_file;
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
	FILE* f = FPSTrace_Open();
	if (!f)
		return;
	char tbuf[32];
	FPSTrace_GetWallclock(tbuf, sizeof(tbuf));
	auto t0 = std::chrono::steady_clock::now();
	fprintf(f, "[V] %s tag=%u a=%u b=%u c=%u\n", tbuf, tag, a, b, c);
	FPSTrace_AccountIo(t0);
}

static void FPSTrace_RecordFrame()
{
	FILE* f = FPSTrace_Open();
	if (!f)
		return;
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
	fprintf(f, "[F] %s frame=%llu ft=%.2f idle=%.2f fence=%.2f shd=%.2f async=%.2f dcCpu=%.2f sk=%u skPipe=%u skRast=%u skNoRT=%u kN=%u kV=%llu k1=%u k2=%u sp5=%u sp8=%u frS=%u frF=%u dc=%u vtx=%llu nF=%u ovf=%u\n",
		tbuf, (unsigned long long)s_frameId, ftMs, idleMs, fenceMs, shdMs, asyncMs, dcCpuMs, skTot, skPipe, skRast, skNoRT,
		kN, (unsigned long long)kV, k1, k2, sp5, sp8, frs, frf, pfDc, (unsigned long long)pfVx, pfN, pfO);
	// OE378: full wall-clock frame + swap stage breakdown (gated by debug.andwellu.wallprof=1)
	if (WyPerf_WallProfEnabled())
	{
		const auto wyMs = [](uint64 tsc) { return PPCTimer_tscToMicroseconds(tsc) / 1000.0; };
		const auto wyCpuMs = [](uint64 ns) -> double { return (ns == kWyCpuNsInvalid) ? -1.0 : (ns / 1000000.0); };
		fprintf(f, "[W] %s frame=%llu wall=%.2f log=%.2f swp=%.2f sAcq=%.2f sSub=%.2f sFnc=%.2f sWAv=%.2f sPrs=%.2f sPW=%.2f post=%.2f tCpu=%.2f cpCpu=%.2f swpCnt=%u\n",
			tbuf, (unsigned long long)s_frameId, wyMs(performanceMonitor.wyFramePeriodTsc),
			wyMs(performanceMonitor.wyFrameLogTsc), wyMs(performanceMonitor.wySwapTotalTsc),
			wyMs(performanceMonitor.wySwapAcquireTsc), wyMs(performanceMonitor.wySwapSubmitTsc),
			wyMs(performanceMonitor.wySwapFenceTsc), wyMs(performanceMonitor.wySwapWaitAvailTsc),
			wyMs(performanceMonitor.wySwapPresentTsc), wyMs(performanceMonitor.wySwapPresentWaitTsc),
			wyMs(performanceMonitor.wyFramePostTsc),
			wyCpuMs(performanceMonitor.wyFrameCpuNs), wyCpuMs(performanceMonitor.wyFrameCpCpuNs),
			performanceMonitor.wySwapCnt);
	}
	// OE349o81: per-FBO histogram of the draws that actually executed this frame
	fprintf(f, "[H] %s frame=%llu n=%u", tbuf, (unsigned long long)s_frameId, pfN);
	for (uint32 wyI = 0; wyI < pfN; wyI++)
		fprintf(f, " %p:%u/%llu", performanceMonitor.wyPfFbo[wyI], performanceMonitor.wyPfFboN[wyI],
			(unsigned long long)performanceMonitor.wyPfFboV[wyI]);
	fprintf(f, "\n");
	for (uint32 wyI = 0; wyI < pfN; wyI++) { performanceMonitor.wyPfFboN[wyI] = 0; performanceMonitor.wyPfFboV[wyI] = 0; }
	performanceMonitor.wyPfFN = 0;
	if (wyAnom)
		fprintf(f, "[X] %s frame=%llu kN=%u->%u kV=%llu->%llu k1=%u k2=%u sp5=%u sp8=%u frS=%u frF=%u big(n=%u prim=%u vs=%016llx ps=%016llx rsn=%u fbo=%p)\n",
			tbuf, (unsigned long long)s_frameId, (pKN==0xFFFFFFFF?0:pKN), kN,
			(pKV==0xFFFFFFFFFFFFFFFFull?0ull:(unsigned long long)pKV), (unsigned long long)kV, k1, k2, sp5, sp8, frs, frf,
			performanceMonitor.wySkMaxN, performanceMonitor.wySkMaxPrim,
			(unsigned long long)performanceMonitor.wySkMaxVs, (unsigned long long)performanceMonitor.wySkMaxPs,
			performanceMonitor.wySkMaxReason, performanceMonitor.wySkMaxFbo);
	pKN=kN; pKV=kV; pK1=k1; pK2=k2; pS5=sp5; pS8=sp8; pFS=frs; pFF=frf;
	performanceMonitor.wySkMaxN=0; performanceMonitor.wySkMaxPrim=0; performanceMonitor.wySkMaxReason=0;
	performanceMonitor.wySkMaxVs=0; performanceMonitor.wySkMaxPs=0; performanceMonitor.wySkMaxFbo=nullptr;
	s_frameId++;
	fflush(f);
}

uint32_t g_wyRingOn = 0; // OE349o66: ring active
// OE349o62: set once by VulkanRenderer after the logical device exists
uint32_t g_wyDynRender = 0;

static void FPSTrace_RecordSecond(double fps, uint32 dcFrame, uint32 rlps, uint32 tlps, uint32 shdBindsPerFrame)
{
	FILE* f = FPSTrace_Open();
	if (!f)
		return;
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
			fprintf(f, "[X] %s extTop=%s\n", tbuf, (xBuf[0] ? xBuf : "none"));
		}
		for (int i = 0; i < (int)performanceMonitor.wyExtN; ++i) { performanceMonitor.wyExtBytes[i] = 0; performanceMonitor.wyExtCnt[i] = 0; performanceMonitor.wyExtFr[i] = 0; }
		performanceMonitor.wyExtN = 0;
	}
	// OE349o56: cumulative-counter snapshots for per-second diffs
	static uint64 s_lastBc = 0;
	static uint32 s_lastBcN = 0;
	static uint64 s_lastAttL = 0, s_lastAttS = 0, s_lastCpL = 0;
	static uint32 s_lastPass = 0, s_lastCp = 0, s_lastClrC = 0, s_lastClrD = 0;
	const uint64 curAttL = performanceMonitor.wyAttLoadBytes, curAttS = performanceMonitor.wyAttStoreBytes, curCpL = performanceMonitor.wyCopyAttLoadBytes;
	const uint32 curPass = performanceMonitor.wyPassCnt, curCp = performanceMonitor.wyCopyCnt, curClrC = performanceMonitor.wyClearColorCnt, curClrD = performanceMonitor.wyClearDepthCnt;
	fprintf(f, "[S] %s fps=%.1f dcFrame=%u rlps=%u tlps=%u shdBinds=%u dcFirst=%u dcCont=%u dcU=%.2f dcI=%.2f dcB=%.2f dcP=%.2f dcD=%.2f dcQ=%.2f dcH=%.2f dcUp=%.2f dcA=%.2f dcN=%.2f cmd=%.2f cmdN=%u cmdSet=%.2f cmdIdx=%.2f cmdInd=%.2f cmdFast=%.2f upMB=%.2f upCnt=%u upFull=%u upReuse=%u upRam=%u upEnd=%.2f upAlc=%.2f upMcp=%.2f upFls=%.2f upBr1=%.2f upCpy=%.2f upBr2=%.2f wB=%.2f wR=%.2f wV=%.2f wBM=%u wBC=%u wRC=%u gpu=%.2f pass=%u attL=%.1f attS=%.1f cpN=%u cpL=%.1f clrC=%u clrD=%u rt=%s bcMB=%.1f bcN=%u dyn=%u rz=%u sc=%.3f fpc=%u fpd=%.1f nb=%u fr=%u sw=%u un=%u er=%s upS=%s upB=%s bcOn=%u bcU=%u bcS=%u bcF=%u bcP=%u bcX=%u bcFi=%u bcW=%u sk=%u skP=%u skR=%u skN=%u uMir=%u scEx=%u bcH=%u bcD=%u bcZ=%u bcY=%u clrR=%u clrX=%u fpT=%u dfT=%u\n",
		tbuf, fps, dcFrame, rlps, tlps, shdBindsPerFrame, performanceMonitor.dcFirstCount, performanceMonitor.dcContinuedCount, su, si, sb, sp, sd, sq, sh_, su_, sa, sn, cmdMs, performanceMonitor.cmdParseCount, fSet, fIdx, fInd, fFast, upMB, performanceMonitor.wySnapUploadCnt, performanceMonitor.wySnapUploadFullCnt, performanceMonitor.wySnapReuseCnt, performanceMonitor.wySnapRamCnt, upEnd, upAlc, upMcp, upFls, upBr1, upCpy, upBr2, wB, wR, wV, performanceMonitor.wySnapMissCnt, performanceMonitor.wyBindCnt, performanceMonitor.wyRetCnt, gpuMs,
		// OE349o56: per-second attachment bandwidth account
		performanceMonitor.wyPassCnt - s_lastPass, (double)((performanceMonitor.wyAttLoadBytes - s_lastAttL) / (1024.0 * 1024.0)),
		(double)((performanceMonitor.wyAttStoreBytes - s_lastAttS) / (1024.0 * 1024.0)),
		performanceMonitor.wyCopyCnt - s_lastCp, (double)((performanceMonitor.wyCopyAttLoadBytes - s_lastCpL) / (1024.0 * 1024.0)),
		performanceMonitor.wyClearColorCnt - s_lastClrC, performanceMonitor.wyClearDepthCnt - s_lastClrD, rtBuf,
			(double)((performanceMonitor.wyBcBytes - s_lastBc) / (1024.0 * 1024.0)), performanceMonitor.wyBcCnt - s_lastBcN, g_wyDynRender, performanceMonitor.wyResizedPassCnt, (double)performanceMonitor.wyScaleMax, performanceMonitor.wyFsPassCnt,
			(performanceMonitor.wyFsPassCnt ? (double)performanceMonitor.wyFsCmdSum / (double)performanceMonitor.wyFsPassCnt : 0.0),
			performanceMonitor.wyNbSameFbo, performanceMonitor.wyNbForced, performanceMonitor.wyNbSwitch, performanceMonitor.wyFboN, erBuf, upSBuf, upBBuf, g_wyRingOn, performanceMonitor.wyRingUp, performanceMonitor.wyRingSpill, performanceMonitor.wyRingFall, performanceMonitor.wyRingPendHi, performanceMonitor.wyRingFlush, performanceMonitor.wyRingFill, performanceMonitor.wyRingWrap, performanceMonitor.wyRingHop, performanceMonitor.wyRingDecline, performanceMonitor.wyBchInflight, performanceMonitor.wyBchSame,
		performanceMonitor.wySkSecTot, performanceMonitor.wySkSecPipe, performanceMonitor.wySkSecRast, performanceMonitor.wySkSecNoRT, performanceMonitor.wyUniMirror, performanceMonitor.wyRingScratchEx, performanceMonitor.wyClrDRe, performanceMonitor.wyClrDSkip, l_wyFpT ? 1u : 0u, l_wyFirstT ? 1u : 0u);
	// OE377: per-second depth->color copy path mix (transfer vs copy-shader)
	{
		static uint32 s_lastDcX = 0, s_lastDcFall = 0;
		const uint32 curDcX = performanceMonitor.wyDcCopyCnt;
		const uint32 curDcFall = performanceMonitor.wyDcFallCnt;
		if (curDcX != s_lastDcX || curDcFall != s_lastDcFall || curCp != s_lastCp)
			fprintf(f, "[C] %s dcxN=%u dcxTot=%u dcxFall=%u dcxFallTot=%u cpN=%u\n",
				tbuf, curDcX - s_lastDcX, curDcX, curDcFall - s_lastDcFall, curDcFall, curCp - s_lastCp);
		s_lastDcX = curDcX; s_lastDcFall = curDcFall;
	}
	// OE381m: D16 640x368 depth -> R16 640x360 color alias sync source-update attribution
	if (performanceMonitor.wyAliasSyncN != 0 || performanceMonitor.wyAliasSkipN != 0 || performanceMonitor.wyAliasEvReadOnly != 0 ||
		performanceMonitor.wyAliasEvWrite != 0 || performanceMonitor.wyAliasEvOther != 0 ||
		performanceMonitor.wyAliasEvUnknown != 0)
	{
		fprintf(f, "[H] %s sync=%u skipN=%u evRO/WR/OT/UN=%u/%u/%u/%u bktAllRO/WR/OT/None=%u/%u/%u/%u lastRO/WR/OT/UN/None=%u/%u/%u/%u/%u\n",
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
		performanceMonitor.wySnapCmpMatch != 0 || performanceMonitor.wySnapCmpMismatch != 0)
	{
		fprintf(f, "[Z] %s call=%u noSnap=%u meta=%u inacc=%u match=%u mis=%u pages=%u bytes=%llu firstP0/1/2/3/4+=%u/%u/%u/%u/%u firstSum=%llu mPages=%u mRuns=%u rcUnk=%u szMatch=%u/%u/%u/%u/%u szMis=%u/%u/%u/%u/%u\n",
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
	// OE375b: ring spill caller attribution.  Each slot is call/hit/open-pass-break.
	// site0=vertex bind, site1=orphan rebind, site2=uniform fill, site3=uniform scratch,
	// site4=bufferCache_copy, site6=uniform mirror, site7=other.
	{
		char spBuf[256];
		int pos = 0;
		for (uint32 i = 0; i < 8; ++i)
			pos += snprintf(spBuf + pos, sizeof(spBuf) - pos, "%ss%u=%u/%u/%u", (i ? " " : ""), i,
				performanceMonitor.wySpillCall[i], performanceMonitor.wySpillHit[i], performanceMonitor.wySpillBreak[i]);
		fprintf(f, "[B] %s %s vtx=%u/%u/%u/%u/%u/%lluKB sp=%u bf=%u bm=%u bs=%u mm=%u ma=%u ms=%u mo=%u mx=%u gc=%u pb=%u ck=%lluKB mz=%u sd=%u\n", tbuf, spBuf,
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
		fprintf(f, "[BR] %s try=%u smp=%u eq=%u mis=%u pcs=%u eqPcs=%u cmpB=%llu needB=%llu saveB=%llu allCopyB=%llu\n",
			tbuf, performanceMonitor.wyVtxBaseDiagTry, performanceMonitor.wyVtxBaseDiagSampled,
			performanceMonitor.wyVtxBaseDiagEq, performanceMonitor.wyVtxBaseDiagMis,
			performanceMonitor.wyVtxBaseDiagPieces, performanceMonitor.wyVtxBaseDiagEqPieces,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagCmpBytes,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagCmpNeedBytes,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagSavedBytes,
			(unsigned long long)performanceMonitor.wyVtxBaseDiagAllCopyBytes);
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
			if (s_wyClrTracks[i].used && s_wyClrTracks[i].pending)
			{
				l_anyPend++;
				l_pendCalls += s_wyClrTracks[i].pendingCalls;
			}
			l_trackUnk += s_wyClrTracks[i].unkConfl;
		}
		if (s_wyClrProfSlotN != 0 || s_wyClrActive.active || l_anyPend != 0 || s_wyShadowOpen)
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
					const uint32 l_shFixed = l_slot.shNormal + l_slot.shFlush + l_slot.shNoopForce;
					const uint32 l_shBrk = l_shFixed + l_slot.shNoopClear + l_slot.shNoopUnk;
					const uint32 l_shUpper = l_slot.actualBreaks > l_shFixed ? (l_slot.actualBreaks - l_shFixed) : 0u;
					fprintf(f, "[CB] %s fbo=%08x calls=%u col=%u dep=%u self=%u other=%u nzMip=%u nzSl=%u match=%u unmat=%u noBrk=%u unk=%u ovf=%u actualBrk=%u defer=%u alias=%u/%u/%u ev=%s shBrk=%u shNorm=%u shFlush=%u shNF=%u shNC=%u shNU=%u shSame=%u shSNO=%u shUp=%u top=%s\n",
						tbuf, l_slot.fbo, l_slot.calls, l_slot.colCalls, l_slot.depCalls,
						l_slot.selfCalls, l_slot.otherCalls, l_slot.nzMip, l_slot.nzSlice,
						l_slot.matchedClr, l_slot.unmatchedClr, l_slot.noBrk, l_slot.unknown,
						l_slot.topOvf, l_slot.actualBreaks, l_slot.deferredClr,
						l_slot.aliasOv, l_slot.aliasNo, l_slot.aliasUnk,
						evBuf[0] ? evBuf : "none", l_shBrk, l_slot.shNormal, l_slot.shFlush,
						l_slot.shNoopForce, l_slot.shNoopClear, l_slot.shNoopUnk,
						l_slot.shSameSkip, l_slot.shSkipNoOpen, l_shUpper, cbBuf);
					if (l_pendCallSlot && s_wyClrActive.state == 0)
					{
						// active call is intentionally not included until it exits; preserved across intervals
					}
				}
				if (s_wyClrProfFboOvf != 0)
					fprintf(f, "[CB] %s fboOvf=%u\n", tbuf, s_wyClrProfFboOvf);
			}
			fprintf(f, "[CS] %s shadowOpen=%u shadowFbo=%08x actualOpen=%u needReop=%u shadowBrk=%u normal=%u flush=%u noop=%u noopForce=%u noopClear=%u noopUnk=%u noopCalls=%u noopSame=%u noopTot=%u skipClr=%u skipNoOpen=%u pendTrack=%u pendCalls=%u trackOvf=%u activeCall=%u activeState=%u lastCmd=%llu\n",
				tbuf, s_wyShadowOpen ? 1u : 0u, s_wyShadowFbo, s_wyActualTargetOpen ? 1u : 0u,
				s_wyShadowNeedsReopen ? 1u : 0u, s_wyShadowBreaks, s_wyShadowNormal, s_wyShadowFlush,
				s_wyShadowNoop, s_wyShadowNoopForce, s_wyShadowNoopClear, s_wyShadowNoopUnk,
				s_wyShadowNoopCalls, s_wyShadowNoopSame, s_wyShadowNoopCallsTotal,
				s_wyShadowSkippedClr, s_wyShadowSkipNoOpen,
				l_anyPend, l_pendCalls, s_wyClrTrackOvf, s_wyClrActive.active ? 1u : 0u, s_wyClrActive.state,
				(unsigned long long)s_wyClrLastCmd);
			for (uint32 ti = 0; ti < kWyClrTrackN; ++ti)
			{
				const WyClrTrack& t = s_wyClrTracks[ti];
				if (!t.used)
					continue;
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
				fprintf(f, "[CT] %s fbo=%08x key=%08x:%ux%u/f%04x:s%d/m%d range=%08x-%08x calls=%u resolved=%u pend=%u/%u alias=%u/%u/%u ev=%s first=%s@%llu last=%s@%llu unk=%u\n",
					tbuf, t.fbo, t.texPhys, t.texExt >> 16, t.texExt & 0xFFFF, t.texFmt,
					(int)t.slice, (int)t.mip, t.rangeStart, t.rangeEnd, t.clearCalls, t.resolvedCalls,
					t.pending ? 1u : 0u, t.pendingCalls, t.aliasOv, t.aliasNo, t.aliasUnk,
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
		performanceMonitor.wyUniMirrorFailRec != 0 || performanceMonitor.wyUniMirrorFailDs != 0)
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
		fprintf(f, "[B2] %s brk=%s ovf=%u reopen=%u/%u/%u unipure=%u ual=%u urg=%u uno=%u ucand=%u udir=%u/%u uf=%u/%u/%u/%u\n", tbuf,
			(bkBuf[0] ? bkBuf : "none"), performanceMonitor.wyVtxSnapBrkOverflow,
			performanceMonitor.wyVtxSnapBrkReopenSame, performanceMonitor.wyVtxSnapBrkReopenDiff,
			performanceMonitor.wyVtxSnapBrkOther, performanceMonitor.wyVtxSnapUniPureEvents,
			performanceMonitor.wyVtxSnapUniStageAligned, performanceMonitor.wyVtxSnapUniStageRange,
			performanceMonitor.wyVtxSnapUniStageNoRec, performanceMonitor.wyVtxSnapUniStageCand,
			performanceMonitor.wyUniMirrorDirect, performanceMonitor.wyUniMirrorDirectOpen,
			performanceMonitor.wyUniMirrorFailAlign, performanceMonitor.wyUniMirrorFailRange,
			performanceMonitor.wyUniMirrorFailRec, performanceMonitor.wyUniMirrorFailDs);
	}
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
		fprintf(f, "[N] %s tot=%u ovf=%u cat[oth,same,sw,clr,cpy,rb,qry,vtxv,vtxu,self,sub]=%u/%u/%u/%u/%u/%u/%u/%u/%u/%u/%u top=%s\n",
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
			fprintf(f, "[M] %s tot=%u depthOnly=%u readOnly=%u touched=%u noNonPixel=%u wouldHit=%u selfDep=%u forceWrite=%u barrierAvoid=%u nonPixel=%u vertexDepthDep=%u colorOrMixed=%u actualRelax=%u\n",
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
		fprintf(f, "[D720] %s sameDepth=%u wouldRelax=%u barrierBlock=%u split=%u relaxHit=%u writeOn=%u clear=%u inPassClear=%u copy=%u sample=%u refresh=%u candDep=%u candFbo=%u candNon=%u barOther=%u wrAtt=%u wrClr=%u wrLoad=%u wrCpy=%u wrSD=%u unk=%u unkChg=%u unmatched=%u smpLive=%u unkLive=%u shTry=%u shCpy=%u shReuse=%u shFail=%u\n",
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
		fprintf(f, "[T] %s vtx=%u uni=%u open=%u noBase=%u topFirst=%s\n", tbuf,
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
						fprintf(f, "[VW] %s %s\n", tbuf, vwBuf);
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
		fprintf(f, "[Y] %s snapN=%u snapPix=%.1fMp cpK=%u/%u/%u/%u cpPix=%.1f/%.1f/%.1f/%.1fMp top=%s spC=%u spD=%u spV=%u spO=%u dRel=%u spDF=%u/%u/%u/%u spDT=%u\n",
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
		fprintf(f, "[P] %s", tbuf);
		for (uint32 i = 0; i < 16; ++i)
		{
			if (performanceMonitor.wyHleN[i] == 0) continue;
			fprintf(f, " %s=%.1fms/%u", wyHleNames[i],
				(double)(PPCTimer_tscToMicroseconds(performanceMonitor.wyHleNs[i]) / 1000.0),
				performanceMonitor.wyHleN[i]);
		}
		fprintf(f, "\n");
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
		fprintf(f, "[O] %s opTop=%s\n", tbuf, (pos ? opBuf : "none"));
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
		fprintf(f, "[R] %s rbInit=%u rbRe=%u rbSkipRes=%u rbO=%u/%u/%u/%u rbStart=%u rbFail=%u rbDone=%u rbForce=%u rbMB=%.2f rbBlk=%u rbBlkMB=%.2f rbSkipTest=%u top=%s\n",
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
		fprintf(f, "[G] %s gpuPassSum=%.2fms gpuN=%u top=%s\n", tbuf, (double)(sumNs / 1e6),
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
			fprintf(f, "[Q] %s fboTop=%s\n", tbuf, (qBuf[0] ? qBuf : "none"));
			performanceMonitor.wyGpuFboN = 0;
			performanceMonitor.wyGpuFboTotal = 0;
		}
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
			fprintf(f, "[K] %s imgCopy=%s\n", tbuf, (kBuf[0] ? kBuf : "none"));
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
		fprintf(f, "[I] %s idleFrameMs=%.2f idleSumMs=%.2f loops=%u spin=%.2f osScreen=%.2f vsync=%.2f async=%.2f wait=%.2f ret=%.2f\n",
			tbuf, idleFrame, idleSum, performanceMonitor.wyIdleLoops,
			idlePart[0], idlePart[1], idlePart[2], idlePart[3], idlePart[4], idlePart[5]);
	}
	for (int i = 0; i < 6; ++i)
		performanceMonitor.wyIdleNs[i] = 0;
	performanceMonitor.wyIdleLoops = 0;
	performanceMonitor.wyIdleFrameNs = 0;
	// OE363: [C] guest CPU 相位归因 + HLE Top（debug.andwellu.cpuprof=1）
	PPCCpuProf_PrintSecond(f, tbuf);
	// OE379: draw/stage CPU breakdown (gated by debug.andwellu.drawprof=1)
	if (WyPerf_DrawProfEnabled())
	{
		const auto wyMs = [](uint64 tsc) { return PPCTimer_tscToMicroseconds(tsc) / 1000.0; };
		const auto wyCpu = [](uint64 ns, uint32 fail, uint32 cnt) -> double { return (fail != 0 || cnt == 0 || ns == 0) ? -1.0 : (ns / 1000000.0); };
		const uint32 fN = performanceMonitor.wyDpFirstCnt;
		const uint32 cN = performanceMonitor.wyDpContCnt;
		const uint32 bN = performanceMonitor.wyDpBeginCnt;
		const uint32 eN = performanceMonitor.wyDpEndCnt;
		fprintf(f, "[D] %s bgn=%.2f/%u bCpu=%.2f b0=%.2f b1=%.2f b2=%.2f b3=%.2f end=%.2f/%u eCpu=%.2f f=%.2f/%u fCpu=%.2f fAvg=%.3f fSkip=%u f0=%.2f f1=%.2f f2=%.2f f3=%.2f f4=%.2f f5=%.2f f6=%.2f f7=%.2f f8=%.2f f9=%.2f c=%.2f/%u cCpu=%.2f cAvg=%.3f cSkip=%u c0=%.2f c1=%.2f c2=%.2f c3=%.2f c4=%.2f c5=%.2f c6=%.2f c7=%.2f c8=%.2f c9=%.2f desc=%.2f/%u hit=%u miss=%u alloc=%u cpuFail=%u/%u/%u/%u\n",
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
		fprintf(f, "[V] %s call=%.2f/%u avgUs=%.2f bindN=%u hist=%u/%u/%u/%u/%u chg=%u dedup=%u runs=%u noRing=%u resOk=%u resMiss=%u asmOk=%u asmMiss=%u spill=%u tRes=%.2f tAsm=%.2f tSpill=%.2f tVk=%.2f tShadow=%.2f ownHit=%u exaHit=%u ownUnits=%llu exaScan=%llu snapScan=%llu recScan=%llu\n",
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
	performanceMonitor.wyRingUp = 0; performanceMonitor.wyRingFlush = 0; performanceMonitor.wyRingFlushItems = 0; performanceMonitor.wyRingPendHi = 0; performanceMonitor.wyRingSpill = 0; performanceMonitor.wyRingFall = 0; performanceMonitor.wyRingFill = 0; performanceMonitor.wyRingWrap = 0; performanceMonitor.wyRingHop = 0; performanceMonitor.wyRingDecline = 0; performanceMonitor.wyUniMirror = 0; performanceMonitor.wyRingScratchEx = 0; performanceMonitor.wyBchInflight = 0; performanceMonitor.wyBchSame = 0; performanceMonitor.wyClrDRe = 0; performanceMonitor.wyClrDSkip = 0;
	for (int i = 0; i < 8; ++i) { performanceMonitor.wySpillCall[i] = 0; performanceMonitor.wySpillHit[i] = 0; performanceMonitor.wySpillBreak[i] = 0; }
	performanceMonitor.wyVtxSnapTry = 0; performanceMonitor.wyVtxSnapCover = 0; performanceMonitor.wyVtxSnapOk = 0; performanceMonitor.wyVtxSnapHit = 0; performanceMonitor.wyVtxSnapFail = 0; performanceMonitor.wyVtxSnapBytes = 0;
	performanceMonitor.wyVtxSnapPromoted = 0; performanceMonitor.wyVtxSnapBaseFast = 0; performanceMonitor.wyVtxSnapBaseCpuMap = 0; performanceMonitor.wyVtxSnapBaseScan = 0; performanceMonitor.wyVtxSnapMapMiss = 0;
	performanceMonitor.wyVtxSnapMapAbsent = 0; performanceMonitor.wyVtxSnapMapStale = 0; performanceMonitor.wyVtxSnapMirrorOnly = 0; performanceMonitor.wyVtxSnapMixedGap = 0;
	performanceMonitor.wyVtxSnapGapCopy = 0; performanceMonitor.wyVtxSnapPassBreak = 0; performanceMonitor.wyVtxSnapCopyBytes = 0; performanceMonitor.wyVtxSnapMirrorSkip = 0; performanceMonitor.wyVtxSnapSingleDirect = 0;
	performanceMonitor.wyVtxBaseDiagTry = 0; performanceMonitor.wyVtxBaseDiagSampled = 0; performanceMonitor.wyVtxBaseDiagEq = 0; performanceMonitor.wyVtxBaseDiagMis = 0;
	performanceMonitor.wyVtxBaseDiagPieces = 0; performanceMonitor.wyVtxBaseDiagEqPieces = 0; performanceMonitor.wyVtxBaseDiagCmpBytes = 0; performanceMonitor.wyVtxBaseDiagCmpNeedBytes = 0;
	performanceMonitor.wyVtxBaseDiagSavedBytes = 0; performanceMonitor.wyVtxBaseDiagAllCopyBytes = 0;
	WyClrProfResetInterval();
	for (int i = 0; i < 8; ++i) { performanceMonitor.wyVtxSnapBrkFbo[i] = 0; performanceMonitor.wyVtxSnapBrkExt[i] = 0; performanceMonitor.wyVtxSnapBrkFmt[i] = 0; performanceMonitor.wyVtxSnapBrkCnt[i] = 0; performanceMonitor.wyVtxSnapBrkMixed[i] = 0; performanceMonitor.wyVtxSnapBrkPure[i] = 0; performanceMonitor.wyVtxSnapBrkVert[i] = 0; performanceMonitor.wyVtxSnapBrkUni[i] = 0; performanceMonitor.wyVtxSnapBrkMV[i] = 0; performanceMonitor.wyVtxSnapBrkPU[i] = 0; }
	performanceMonitor.wyVtxSnapBrkOverflow = 0; performanceMonitor.wyVtxSnapUniPureEvents = 0;
	performanceMonitor.wyVtxSnapUniStageAligned = 0; performanceMonitor.wyVtxSnapUniStageRange = 0;
	performanceMonitor.wyVtxSnapUniStageNoRec = 0; performanceMonitor.wyVtxSnapUniStageCand = 0;
	performanceMonitor.wyUniMirrorDirect = 0; performanceMonitor.wyUniMirrorDirectOpen = 0;
	performanceMonitor.wyUniMirrorFailAlign = 0; performanceMonitor.wyUniMirrorFailRange = 0;
	performanceMonitor.wyUniMirrorFailRec = 0; performanceMonitor.wyUniMirrorFailDs = 0;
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
	s_lastAttL = curAttL; s_lastAttS = curAttS; s_lastCpL = curCpL;
	s_lastPass = curPass; s_lastCp = curCp; s_lastClrC = curClrC; s_lastClrD = curClrD;
	performanceMonitor.wyResizedPassCnt = 0; performanceMonitor.wyScaleMax = 0.0f;
	performanceMonitor.wyFsPassCnt = 0; performanceMonitor.wyFsCmdSum = 0;
	performanceMonitor.wyNbSameFbo = 0; performanceMonitor.wyNbForced = 0; performanceMonitor.wyNbSwitch = 0;
	performanceMonitor.wyFboN = 0;
	fflush(f);
	// OE354: report trace-file I/O cost for the last second. If this is large the
	// probes themselves are blocking on /sdcard and any "guest stall" measured with
	// them is suspect.
	{
		uint64 ioNs = g_traceIoNames.exchange(0, std::memory_order_relaxed);
		uint32 ioCalls = g_traceIoCalls.exchange(0, std::memory_order_relaxed);
		uint32 ioMax = g_traceIoMaxMs.exchange(0, std::memory_order_relaxed);
		fprintf(f, "[T] %s tio=%.2f tioN=%u tioMax=%u\n", tbuf, ioNs / 1e6, ioCalls, ioMax);
		fflush(f);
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
