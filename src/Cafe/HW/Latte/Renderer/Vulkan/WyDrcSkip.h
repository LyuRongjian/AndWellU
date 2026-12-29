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
	uint32_t size = 0;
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
	// Conservative lock-free bounding box [trackedMinPhys, trackedMaxEnd) covering all
	// entries ever inserted; lets hot draw paths skip mutex/range scans for unrelated textures.
	std::atomic<uint32_t> trackedMinPhys{ UINT32_MAX };
	std::atomic<uint64_t> trackedMaxEnd{ 0 };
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

inline uint64_t WyDrcSkip_RangeEnd(uint32_t start, uint32_t size)
{
	return (uint64_t)start + (uint64_t)size;
}

inline bool WyDrcSkip_RangesOverlap(uint32_t aStart, uint32_t aSize, uint32_t bStart, uint32_t bSize)
{
	if (aSize == 0 || bSize == 0)
		return false;
	const uint64_t aEnd = WyDrcSkip_RangeEnd(aStart, aSize);
	const uint64_t bEnd = WyDrcSkip_RangeEnd(bStart, bSize);
	return (uint64_t)aStart < bEnd && (uint64_t)bStart < aEnd;
}

inline bool WyDrcSkip_PrefilterEnabled()
{
#if defined(__ANDROID__)
	extern bool WyFastSetRpEnabled();
	return WyFastSetRpEnabled();
#else
	return true;
#endif
}

inline bool WyDrcSkip_MayOverlapAnyTracked(uint32_t phys, uint32_t size)
{
	if (phys == 0 || size == 0)
		return false;
	if (!WyDrcSkip_PrefilterEnabled())
		return true; // rollback: force full mutex + isSameOnlyFboTarget + exact range scan
	auto& st = WyDrcSkip_GetState();
	if (st.activeTrackedCount.load(std::memory_order_relaxed) == 0)
		return false;
	const uint64_t maxEnd = st.trackedMaxEnd.load(std::memory_order_acquire);
	if ((uint64_t)phys >= maxEnd)
		return false;
	const uint32_t minPhys = st.trackedMinPhys.load(std::memory_order_acquire);
	return WyDrcSkip_RangeEnd(phys, size) > (uint64_t)minPhys;
}

inline void WyDrcSkip_WidenTrackedBoundsLocked(WyDrcSkipState& st, uint32_t phys, uint32_t size)
{
	const uint64_t end = WyDrcSkip_RangeEnd(phys, size);
	uint32_t curMin = st.trackedMinPhys.load(std::memory_order_relaxed);
	if (phys < curMin)
		st.trackedMinPhys.store(phys, std::memory_order_release);
	uint64_t curMax = st.trackedMaxEnd.load(std::memory_order_relaxed);
	if (end > curMax)
		st.trackedMaxEnd.store(end, std::memory_order_release);
}

inline WyDrcSkipEntry* WyDrcSkip_FindOrAlloc(WyDrcSkipState& st, uint32_t phys, uint32_t size, uint32_t frame)
{
	if (phys == 0 || size == 0)
		return nullptr;
	WyDrcSkipEntry* freeSlot = nullptr;
	WyDrcSkipEntry* oldestSlot = &st.entries[0];
	for (uint32_t i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
	{
		auto& e = st.entries[i];
		if (e.phys == phys)
		{
			// Same base address with a different byte span means aliases/subresources exist;
			// widen conservatively rather than forgetting either range.
			if (e.size == 0) e.size = size;
			else if (size > e.size) e.size = size;
			WyDrcSkip_WidenTrackedBoundsLocked(st, e.phys, e.size);
			return &e;
		}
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
	slot->size = size;
	WyDrcSkip_WidenTrackedBoundsLocked(st, phys, size);
	(void)frame;
	return slot;
}

inline WyDrcSkipEntry* WyDrcSkip_FindExact(WyDrcSkipState& st, uint32_t phys, uint32_t size)
{
	if (phys == 0 || size == 0 || st.activeTrackedCount.load(std::memory_order_relaxed) == 0)
		return nullptr;
	for (uint32_t i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
	{
		if (st.entries[i].phys == phys && st.entries[i].size == size)
			return &st.entries[i];
	}
	return nullptr;
}

inline void WyDrcSkip_NoteDrcPresent(uint32_t phys, uint32_t size, uint32_t frame)
{
	if (phys == 0 || size == 0)
		return;
	auto& st = WyDrcSkip_GetState();
	std::lock_guard<std::mutex> lk(st.mtx);
	auto* e = WyDrcSkip_FindOrAlloc(st, phys, size, frame);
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
	for (uint64_t off = 0; off < size; off += 64ull * 1024ull)
		st.drcPhysBloom.fetch_or(1ULL << ((((uint64_t)phys + off) >> 12) & 63u), std::memory_order_relaxed);
}

inline void WyDrcSkip_NoteTvPresent(uint32_t phys, uint32_t size, uint32_t frame)
{
	if (phys == 0 || size == 0)
		return;
	auto& st = WyDrcSkip_GetState();
	std::lock_guard<std::mutex> lk(st.mtx);
	const uint32_t safeFrame = frame == 0 ? 1u : frame;
	auto* exact = WyDrcSkip_FindOrAlloc(st, phys, size, frame);
	if (exact)
	{
		exact->lastTvFrame = safeFrame;
		exact->drcStreak = 0;
	}
	// Any alias/subresource overlapping a DRC entry is a TV present and cancels skipping.
	for (uint32_t i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
	{
		auto& e = st.entries[i];
		if (e.phys == 0 || (e.phys == phys && e.size == size)) continue;
		if (WyDrcSkip_RangesOverlap(e.phys, e.size, phys, size))
		{
			e.lastTvFrame = safeFrame;
			e.drcStreak = 0;
		}
	}
}

inline bool WyDrcSkip_NoteNonDrcRead(uint32_t phys, uint32_t size, uint32_t frame)
{
	if (!WyDrcSkip_MayOverlapAnyTracked(phys, size))
		return false;
	auto& st = WyDrcSkip_GetState();
	std::lock_guard<std::mutex> lk(st.mtx);
	bool anyEligible = false;
	for (uint32_t i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
	{
		auto& e = st.entries[i];
		if (e.phys == 0 || !WyDrcSkip_RangesOverlap(e.phys, e.size, phys, size))
			continue;
		const bool wasEligible = (e.drcStreak >= 3);
		e.lastNonDrcReadFrame = frame == 0 ? 1u : frame;
		e.drcStreak = 0;
		anyEligible |= wasEligible;
	}
	if (anyEligible)
		st.taints.fetch_add(1, std::memory_order_relaxed);
	return anyEligible;
}

inline bool WyDrcSkip_CanSkipPhys(uint32_t phys, uint32_t size, uint32_t frame)
{
	if (phys == 0 || size == 0 || !WyDrcSkip_GlobalAllowed())
		return false;
	auto& st = WyDrcSkip_GetState();
	std::lock_guard<std::mutex> lk(st.mtx);
	// Only skip when the checked span exactly matches a tracked DRC span. A subset/superset
	// or shifted alias must fail open (execute the draw/clear/copy) because skipping it would
	// drop writes that are visible through the other view.
	WyDrcSkipEntry* exact = nullptr;
	for (uint32_t i = 0; i < WyDrcSkipState::kMaxEntries; ++i)
	{
		auto& e = st.entries[i];
		if (e.phys == 0) continue;
		if (e.phys == phys && e.size == size)
		{
			exact = &e;
			continue;
		}
		if (WyDrcSkip_RangesOverlap(e.phys, e.size, phys, size))
			return false; // overlapping alias with a different span
	}
	if (!exact)
		return false;
	if (exact->drcStreak < 3)
		return false;
	if (frame < exact->lastDrcFrame || (frame - exact->lastDrcFrame) > 4)
		return false;
	if (exact->lastTvFrame != 0 && frame >= exact->lastTvFrame && (frame - exact->lastTvFrame) <= 600)
		return false;
	if (exact->lastNonDrcReadFrame != 0 && frame >= exact->lastNonDrcReadFrame && (frame - exact->lastNonDrcReadFrame) <= 600)
		return false;
	return true;
}
