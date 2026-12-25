#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

// Generic, fail-closed tracker for unpresented GamePad DRC scanbuffers.
// Never uses hardcoded game IDs, addresses, or resolutions.
// A physical address is eligible for render/copy skipping ONLY when:
//  - It has been presented strictly as RENDER_TARGET_DRC (not TV) for >= 3 frames,
//  - It is currently recent (presented within the last 4 frames),
//  - It has NOT been presented as RENDER_TARGET_TV in the last 600 frames,
//  - It has NOT been read (shader-sampled or copied to a non-DRC target) in the last 600 frames,
//  - Neither the Pad window nor DRC-primary mode nor alt-screen nor Pad probe nor screenshot is active.
// Any non-DRC read, TV present, readback, probe, or DRC view activation immediately cancels skipping.

struct WyDrcSkipEntry
{
	uint32_t phys = 0;
	uint32_t lastDrcFrame = 0;
	uint32_t drcStreak = 0;
	uint32_t lastTvFrame = 0;
	uint32_t lastNonDrcReadFrame = 0;
};

struct WyDrcSkipState
{
	static constexpr uint32_t kMaxEntries = 64;
	std::mutex mtx;
	WyDrcSkipEntry entries[kMaxEntries]{};
	std::atomic<uint32_t> activeTrackedCount{ 0 };
	std::atomic<uint64_t> drcPhysBloom{ 0 };
	std::atomic<bool> drcVisible{ false };
	std::atomic<bool> padProbePending{ false };
	std::atomic<bool> screenshotPending{ false };
	std::atomic<uint64_t> skipDraws{ 0 };
	std::atomic<uint64_t> skipCopies{ 0 };
	std::atomic<uint64_t> taints{ 0 };
};

inline WyDrcSkipState& WyDrcSkip_GetState()
{
	static WyDrcSkipState s_state;
	return s_state;
}

inline bool WyDrcSkip_Enabled()
{
#if defined(__ANDROID__)
	extern bool WyDrcSkip_ReadPropEnabled();
	static const bool s_enabled = WyDrcSkip_ReadPropEnabled();
	return s_enabled;
#else
	return false;
#endif
}

inline void WyDrcSkip_SetDrcVisible(bool visible)
{
	WyDrcSkip_GetState().drcVisible.store(visible, std::memory_order_relaxed);
}

inline void WyDrcSkip_SetPadProbePending(bool pending)
{
	WyDrcSkip_GetState().padProbePending.store(pending, std::memory_order_relaxed);
}

inline void WyDrcSkip_SetScreenshotPending(bool pending)
{
	WyDrcSkip_GetState().screenshotPending.store(pending, std::memory_order_relaxed);
}

inline bool WyDrcSkip_GlobalAllowed()
{
	if (!WyDrcSkip_Enabled())
		return false;
	auto& st = WyDrcSkip_GetState();
	if (st.activeTrackedCount.load(std::memory_order_relaxed) == 0)
		return false;
	return !st.drcVisible.load(std::memory_order_relaxed) &&
		!st.padProbePending.load(std::memory_order_relaxed) &&
		!st.screenshotPending.load(std::memory_order_relaxed);
}

inline WyDrcSkipEntry* WyDrcSkip_FindOrAlloc(WyDrcSkipState& st, uint32_t phys, uint32_t frame)
{
	if (phys == 0)
		return nullptr;
	WyDrcSkipEntry* freeSlot = nullptr;
	WyDrcSkipEntry* oldestSlot = &st.entries[0];
	for (uint32_t i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
	{
		auto& e = st.entries[i];
		if (e.phys == phys)
			return &e;
		if (e.phys == 0 && !freeSlot)
			freeSlot = &e;
		const uint32_t eRecent = std::max(e.lastDrcFrame, std::max(e.lastTvFrame, e.lastNonDrcReadFrame));
		const uint32_t oRecent = std::max(oldestSlot->lastDrcFrame, std::max(oldestSlot->lastTvFrame, oldestSlot->lastNonDrcReadFrame));
		if (eRecent < oRecent)
			oldestSlot = &e;
	}
	WyDrcSkipEntry* slot = freeSlot ? freeSlot : oldestSlot;
	if (freeSlot)
		st.activeTrackedCount.fetch_add(1, std::memory_order_relaxed);
	*slot = WyDrcSkipEntry{};
	slot->phys = phys;
	(void)frame;
	return slot;
}

inline WyDrcSkipEntry* WyDrcSkip_Find(WyDrcSkipState& st, uint32_t phys)
{
	if (phys == 0 || st.activeTrackedCount.load(std::memory_order_relaxed) == 0)
		return nullptr;
	for (uint32_t i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
	{
		if (st.entries[i].phys == phys)
			return &st.entries[i];
	}
	return nullptr;
}

inline void WyDrcSkip_NoteDrcPresent(uint32_t phys, uint32_t frame)
{
	if (phys == 0)
		return;
	auto& st = WyDrcSkip_GetState();
	std::lock_guard<std::mutex> lk(st.mtx);
	auto* e = WyDrcSkip_FindOrAlloc(st, phys, frame);
	if (!e)
		return;
	if (e->lastDrcFrame != frame)
	{
		if (e->lastDrcFrame != 0 && frame > e->lastDrcFrame && (frame - e->lastDrcFrame) <= 8)
			e->drcStreak = std::min<uint32_t>(e->drcStreak + 1, 1000000u);
		else if (e->lastDrcFrame == 0 || frame < e->lastDrcFrame || (frame - e->lastDrcFrame) > 8)
			e->drcStreak = 1;
		e->lastDrcFrame = frame;
	}
	st.drcPhysBloom.fetch_or(1ULL << ((phys >> 12) & 63u), std::memory_order_relaxed);
}

inline void WyDrcSkip_NoteTvPresent(uint32_t phys, uint32_t frame)
{
	if (phys == 0)
		return;
	auto& st = WyDrcSkip_GetState();
	std::lock_guard<std::mutex> lk(st.mtx);
	auto* e = WyDrcSkip_FindOrAlloc(st, phys, frame);
	if (!e)
		return;
	e->lastTvFrame = frame == 0 ? 1u : frame;
	e->drcStreak = 0;
}

inline bool WyDrcSkip_NoteNonDrcRead(uint32_t phys, uint32_t frame)
{
	if (phys == 0)
		return false;
	auto& st = WyDrcSkip_GetState();
	if ((st.drcPhysBloom.load(std::memory_order_relaxed) & (1ULL << ((phys >> 12) & 63u))) == 0ULL)
		return false;
	if (st.activeTrackedCount.load(std::memory_order_relaxed) == 0)
		return false;
	std::lock_guard<std::mutex> lk(st.mtx);
	auto* e = WyDrcSkip_Find(st, phys);
	if (!e)
		return false;
	const bool wasEligible = (e->drcStreak >= 3);
	e->lastNonDrcReadFrame = frame == 0 ? 1u : frame;
	e->drcStreak = 0;
	if (wasEligible)
		st.taints.fetch_add(1, std::memory_order_relaxed);
	return wasEligible;
}

inline bool WyDrcSkip_CanSkipPhys(uint32_t phys, uint32_t frame)
{
	if (phys == 0 || !WyDrcSkip_GlobalAllowed())
		return false;
	auto& st = WyDrcSkip_GetState();
	if ((st.drcPhysBloom.load(std::memory_order_relaxed) & (1ULL << ((phys >> 12) & 63u))) == 0ULL)
		return false;
	std::lock_guard<std::mutex> lk(st.mtx);
	auto* e = WyDrcSkip_Find(st, phys);
	if (!e)
		return false;
	if (e->drcStreak < 3)
		return false;
	if (frame < e->lastDrcFrame || (frame - e->lastDrcFrame) > 4)
		return false;
	if (e->lastTvFrame != 0 && frame >= e->lastTvFrame && (frame - e->lastTvFrame) <= 600)
		return false;
	if (e->lastNonDrcReadFrame != 0 && frame >= e->lastNonDrcReadFrame && (frame - e->lastNonDrcReadFrame) <= 600)
		return false;
	return true;
}
