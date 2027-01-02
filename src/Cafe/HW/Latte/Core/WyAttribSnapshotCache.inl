struct WyPendingAttribSnapshot
{
	MPTR address;
	WyAttribSnapshot::Ref data;
	uint32 index{};
	uint32 stride{};
	const void* command{};
	uint64 epoch{};
	std::shared_ptr<const WyAttribSnapshot::WatchEpochs> watch; // OE399 C1: optional page-write-watch proof
};

#include "Cafe/HW/Latte/Core/WyVtxDirtyPolicy.h"

#if defined(__ANDROID__)
extern "C" bool WyLazyWatch_ProtectPage(uint64_t hostPage, uint32_t* epochOut);
extern "C" bool WyLazyWatch_IsClean(uint64_t hostPage, uint32_t epoch);
extern "C" bool WyLazyWatch_ArePagesClean(uint64_t hostBase, uint32_t pageSize, const uint32_t* epochs, size_t count);
extern "C" bool WyLazyWatch_GetChunkSeqs(uint64_t hostBase, uint32_t size, uint32_t* seq0Out, uint32_t* seq1Out);
extern "C" uint32_t WyLazyWatch_GetHostPageShift();

// VtxDirty: full page-watch revalidation. The watch covers the whole recorded snapshot,
// so every watched page must still be clean (not only the fixedBufferSize prefix).
static bool WyFastWatchAllClean(const WyAttribSnapshot::WatchEpochs& watch, uintptr_t ramAddr, uint32 size)
{
	if (watch.hostPageSize == 0 || watch.epochs.empty() || ramAddr < watch.hostBase)
		return false;
	const uint64_t offset = (uint64_t)(ramAddr - watch.hostBase);
	const uint64_t covered = (uint64_t)watch.epochs.size() * watch.hostPageSize;
	if (offset + size > covered)
		return false;
	return WyLazyWatch_ArePagesClean(watch.hostBase, watch.hostPageSize, watch.epochs.data(), watch.epochs.size());
}
#endif

// VtxDirty diagnostics: exact byte comparison between a snapshot and current RAM.
static bool WyFastSnapshotEqualsRam(const WyAttribSnapshot::Data* data, const uint8* ram, uint32 size)
{
	if (!data || !ram || size > data->size)
		return false;
	size_t pageIndex = 0;
	uint32 offset = 0;
	while (offset < size)
	{
		const uint32 length = std::min<uint32>(WyAttribSnapshot::PageSize, size - offset);
		if (std::memcmp(data->page(pageIndex)->bytes.data(), ram + offset, length) != 0)
			return false;
		offset += length;
		++pageIndex;
	}
	return true;
}

// OE399 C1: arm page write-watch for a display-list recorded range before its bytes are captured.
// Returns null (caller keeps the exact memcmp path) when the range cannot be watched safely.
static std::shared_ptr<const WyAttribSnapshot::WatchEpochs> WyArmLazyRecordWatch(MPTR address, const void* data, uint32 size)
{
#if defined(__ANDROID__)
	if (!WyPerf_VtxLazyRecEnabled() || !data || !size || size > 0x100000)
		return nullptr;
	// MEM1 is mapped twice through a shared memfd; mprotect on one alias does not catch writes via the other.
	if (address < 0x02000000 || (address >= 0xF4000000 && address < 0xF6000000))
		return nullptr;
	const uint32_t shift = WyLazyWatch_GetHostPageShift();
	if (shift == 0)
		return nullptr;
	const uint64_t pageSize = 1ULL << shift;
	const uint64_t ptr = (uint64_t)(uintptr_t)data;
	const uint64_t guestBase = (uint64_t)(uintptr_t)memory_base;
	if (ptr < guestBase || ptr + size > guestBase + 0x100000000ULL)
		return nullptr;
	const uint64_t hostBase = ptr & ~(pageSize - 1);
	const uint64_t hostEnd = (ptr + size + pageSize - 1) & ~(pageSize - 1);
	const size_t pageCount = (size_t)((hostEnd - hostBase) / pageSize);
	if (pageCount == 0 || pageCount > 1024 * 256)
		return nullptr;
	auto info = std::make_shared<WyAttribSnapshot::WatchEpochs>();
	info->hostBase = (uintptr_t)hostBase;
	info->hostPageSize = (uint32_t)pageSize;
	info->epochs.resize(pageCount);
	for (size_t j = 0; j < pageCount; ++j)
	{
		if (!WyLazyWatch_ProtectPage(hostBase + j * pageSize, &info->epochs[j]))
			return nullptr;
	}
	return info;
#else
	(void)address; (void)data; (void)size;
	return nullptr;
#endif
}

extern uint32_t g_wyRingGenSerial; // OE374: ring 区域轮转后旧上传记录失效，快照需重新上传

struct WyGpuAttribSnapshot
{
	WyAttribSnapshot::Ref uploaded;
	uint32 offset{};
	uint32 uploadedGen{};
	bool valid{};
	std::multimap<uint32, MPTR>::iterator interval;
};

static FSpinlock s_wyAttribSnapshotLock;
static constexpr uint32 WyMaxAttribSnapshotSize = 0x100000;
static std::unordered_map<MPTR, WyAttribSnapshot::Ref> s_wyAttribSnapshots;
static std::unordered_map<uint64, WyPendingAttribSnapshot> s_wyPendingAttribSnapshots;
static std::unordered_map<const WyAttribSnapshot::Data*, uint32> s_wyPendingSnapshotRefs;
static std::deque<uint64> s_wyPendingAttribOrder;
static uint64 s_wyNextAttribToken = 1;
static uint64 s_wyPendingAttribBytes = 0;
static uint64 s_wyAttribEpoch = 0;
static std::array<WyPendingAttribSnapshot, 16> s_wyBoundAttribSnapshots{};
extern bool WyCpProfIsActive();
extern void WyCpProfAddTryRecNs(uint64 ns);
extern void WyCpProfAddTryRecStats(uint32 clean, uint32 match, uint32 mis, uint32 misFast, uint64 cmpBytes);
extern void WyCpProfAddTryRecPhases(uint64 drainTsc, uint64 lockTsc, uint64 cmpTsc, uint32 l1Miss);
static std::unordered_map<MPTR, WyGpuAttribSnapshot> s_wyGpuAttribSnapshots;
static std::multimap<uint32, MPTR> s_wyGpuAttribIntervals;
static uint64 s_wyGpuSnapL1Gen = 1;
static constexpr uint32 kWyGpuSnapL1Size = 1024;
struct WyGpuSnapL1Entry
{
	uint64 topoGen{ 0 };
	uint64 gpuGen{ 0 };
	MPTR address{ 0 };
	uint32 offset{ 0 };
	uint32 uploadedGen{ 0 };
	uint32 snapSize{ 0 };
	const WyAttribSnapshot::Data* uploadedRaw{ nullptr };
	BufferCacheNode* range{ nullptr };
};
static WyGpuSnapL1Entry s_wyGpuSnapL1[kWyGpuSnapL1Size]{};
// OE390: historical max snapshot size inserted since the interval table was last empty/cleared.
// Initialized to 0 because both statics start empty; only insertion site below updates it; deletes do not shrink.
static uint32 s_wyGpuAttribMaxInsertedSize = 0;
// G-2B Round 13 (G8): 64-sharded open-addressed flat hash maps for display-list recorded snapshots.
// Eliminates global s_wyAttribSnapshotLock contention between PPC threads (Record/Forget) and CP thread
// (TryRecorded ~1,500/f), eliminates std::map node allocations, and eliminates s_wyRecL1 + erase-ring churn.
static constexpr uint32 kWyRecShardBits = 6;
static constexpr uint32 kWyRecShardCount = 1u << kWyRecShardBits;
static constexpr uint32 kWyRecShardBlockShift = 14; // 16KB guest blocks -> Forget locks only overlapping shards
static inline uint32 WyRecShardIndex(uintptr_t cmd)
{
	return (uint32)((cmd >> kWyRecShardBlockShift) & (kWyRecShardCount - 1u));
}
struct WyRecFlatSlot
{
	uintptr_t key{ 0 }; // 0 = empty, 1 = tombstone
	uint8 accessibleValid{ 0 };
	WyPendingAttribSnapshot val{};
};
struct alignas(64) WyRecShard
{
	FSpinlock lock;
	std::vector<WyRecFlatSlot> slots;
	uint32 count{ 0 };
	uint32 tombstones{ 0 };
	std::map<uintptr_t, uint32> sortedKeys; // exact O(log N + K) WyForget index; never touched by WyTryRecordedSnapshot
	std::atomic<uintptr_t> minKey{ UINTPTR_MAX };
	std::atomic<uintptr_t> maxKey{ 0 };

	inline void syncBoundsLocked()
	{
		if (sortedKeys.empty())
		{
			minKey.store(UINTPTR_MAX, std::memory_order_release);
			maxKey.store(0, std::memory_order_release);
		}
		else
		{
			minKey.store(sortedKeys.begin()->first, std::memory_order_release);
			maxKey.store(sortedKeys.rbegin()->first, std::memory_order_release);
		}
	}

	static inline uint32 HashKey(uintptr_t k)
	{
		return (uint32)(((k >> 2) ^ (k >> 11) ^ (k >> 20)));
	}

	void rehash(uint32 newCap)
	{
		std::vector<WyRecFlatSlot> next(newCap);
		const uint32 mask = newCap - 1u;
		for (auto& s : slots)
		{
			if (s.key > 1u)
			{
				uint32 idx = HashKey(s.key) & mask;
				while (next[idx].key != 0)
					idx = (idx + 1u) & mask;
				next[idx].key = s.key;
				next[idx].accessibleValid = s.accessibleValid;
				next[idx].val = std::move(s.val);
			}
		}
		slots.swap(next);
		tombstones = 0;
		sortedKeys.clear();
		for (uint32 idx = 0; idx < newCap; ++idx)
		{
			if (slots[idx].key > 1u)
				sortedKeys.emplace(slots[idx].key, idx);
		}
	}

	WyRecFlatSlot* find(uintptr_t k)
	{
		const uint32 cap = (uint32)slots.size();
		if (cap == 0 || count == 0)
			return nullptr;
		const uint32 mask = cap - 1u;
		uint32 idx = HashKey(k) & mask;
		for (uint32 step = 0; step < cap; ++step)
		{
			const uintptr_t sk = slots[idx].key;
			if (sk == k)
				return &slots[idx];
			if (sk == 0)
				return nullptr;
			idx = (idx + 1u) & mask;
		}
		return nullptr;
	}

	// Returns true if an existing entry was replaced (sets oldDataOut and oldSizeOut).
	bool insertOrReplace(uintptr_t k, WyPendingAttribSnapshot&& val, WyAttribSnapshot::Ref& oldDataOut, uint64& oldSizeOut)
	{
		if (slots.empty())
			slots.resize(64);
		else if ((count + tombstones + 1u) * 4u >= (uint32)slots.size() * 3u)
		{
			const uint32 newCap = (count * 2u >= (uint32)slots.size()) ? ((uint32)slots.size() * 2u) : (uint32)slots.size();
			rehash(newCap);
		}
		const uint32 mask = (uint32)slots.size() - 1u;
		uint32 idx = HashKey(k) & mask;
		uint32 firstTomb = UINT32_MAX;
		for (;;)
		{
			const uintptr_t sk = slots[idx].key;
			if (sk == k)
			{
				oldSizeOut = slots[idx].val.data ? slots[idx].val.data->size : 0;
				oldDataOut = std::move(slots[idx].val.data);
				slots[idx].accessibleValid = 0;
				slots[idx].val = std::move(val);
				return true;
			}
			if (sk == 1u && firstTomb == UINT32_MAX)
				firstTomb = idx;
			else if (sk == 0)
			{
				const uint32 dst = (firstTomb != UINT32_MAX) ? firstTomb : idx;
				if (firstTomb != UINT32_MAX)
					--tombstones;
				slots[dst].key = k;
				slots[dst].accessibleValid = 0;
				slots[dst].val = std::move(val);
				++count;
				sortedKeys.emplace(k, dst);
				syncBoundsLocked();
				return false;
			}
			idx = (idx + 1u) & mask;
		}
	}

	uint32 eraseRange(uintptr_t begin, uintptr_t end, std::vector<WyAttribSnapshot::Ref>& oldDataOut, uint64& erasedBytesOut)
	{
		if (count == 0 || end <= minKey.load(std::memory_order_relaxed) || begin > maxKey.load(std::memory_order_relaxed))
			return 0;
		uint32 erased = 0;
		auto it = sortedKeys.lower_bound(begin);
		while (it != sortedKeys.end() && it->first < end)
		{
			WyRecFlatSlot& s = slots[it->second];
			if (s.val.data)
			{
				erasedBytesOut += s.val.data->size;
				oldDataOut.push_back(std::move(s.val.data));
			}
			s.val.watch.reset();
			s.key = 1u;
			--count;
			++tombstones;
			++erased;
			it = sortedKeys.erase(it);
		}
		if (count == 0 && tombstones > 0)
		{
			for (auto& s : slots)
				s.key = 0;
			tombstones = 0;
		}
		if (erased > 0)
			syncBoundsLocked();
		return erased;
	}
};
static WyRecShard s_wyRecShards[kWyRecShardCount]{};
static std::atomic<uint64> s_wyRecNonEmptyMask{ 0 };
static std::atomic<uint32> s_wyRecordedCount{ 0 };
static std::atomic<uint64> s_wyRecordedBytes{ 0 };
// Bumped whenever recorded entries are deleted/cleared so the thread-local existence cache below
// cannot keep reporting a removed command as already recorded.
static std::atomic<uint32> s_wyRecContentGen{ 1 };
struct WyRecKnownEntry
{
	uintptr_t key{ 0 };
	uint32 gen{ 0 };
};
static constexpr uint32 kWyRecKnownSlots = 64;
static inline uint32 WyRecKnownIndex(uintptr_t key)
{
	return (uint32)(((key >> 4) ^ (key >> 15) ^ (key >> 9)) & (kWyRecKnownSlots - 1u));
}
static thread_local WyRecKnownEntry tl_wyRecKnown[kWyRecKnownSlots];

static inline void WySubAtomicCount(std::atomic<uint32>& a, uint32 delta)
{
	uint32 cur = a.load(std::memory_order_relaxed);
	while (cur > 0)
	{
		const uint32 next = cur > delta ? (cur - delta) : 0u;
		if (a.compare_exchange_weak(cur, next, std::memory_order_relaxed))
			break;
	}
}

static inline void WySubAtomicBytes(std::atomic<uint64>& a, uint64 delta)
{
	uint64 cur = a.load(std::memory_order_relaxed);
	while (cur > 0)
	{
		const uint64 next = cur > delta ? (cur - delta) : 0ull;
		if (a.compare_exchange_weak(cur, next, std::memory_order_relaxed))
			break;
	}
}

static void WyClearAllRecordedShards(std::vector<std::vector<WyRecFlatSlot>>& oldOut)
{
	// Bump before clearing so thread-local caches stop trusting old entries while the shards are
	// being drained; bump again after the last shard so a concurrent Record that observed the
	// first bump and inserted before its shard was cleared cannot leave a matching stale cache.
	s_wyRecContentGen.fetch_add(1, std::memory_order_release);
	oldOut.resize(kWyRecShardCount);
	for (uint32 s = 0; s < kWyRecShardCount; ++s)
	{
		WyRecShard& shard = s_wyRecShards[s];
		shard.lock.lock();
		oldOut[s].swap(shard.slots);
		const uint32 removedCount = shard.count;
		uint64 removedBytes = 0;
		for (const auto& slot : oldOut[s])
		{
			if (slot.val.data)
				removedBytes += slot.val.data->size;
		}
		shard.count = 0;
		shard.tombstones = 0;
		shard.sortedKeys.clear();
		shard.minKey.store(UINTPTR_MAX, std::memory_order_relaxed);
		shard.maxKey.store(0, std::memory_order_relaxed);
		// Update the global mask/counters under the shard lock. The previous post-loop store(0)
		// could wipe entries concurrently inserted after their shard had already been cleared.
		s_wyRecNonEmptyMask.fetch_and(~(1ULL << s), std::memory_order_release);
		if (removedCount)
			WySubAtomicCount(s_wyRecordedCount, removedCount);
		if (removedBytes)
			WySubAtomicBytes(s_wyRecordedBytes, removedBytes);
		shard.lock.unlock();
	}
	s_wyRecContentGen.fetch_add(1, std::memory_order_release);
}

void LatteBufferCache_WyInvalidateGpuSnapshotWrites(uint32 offset, uint32 size, MPTR exceptAddress)
{
	if (WyPerf_AttribSnapOffEnabled())
		return; // OE396 S1(c): snapshot path disabled
	if (WyCmdStatsEnabled())
		performanceMonitor.c1InvGpuCalls.fetch_add(1, std::memory_order_relaxed);
	const bool l_wyScanDiag = WySnapScanDiagEnabled(); // OE389: opt-in read-only scan stats
	if (!size || s_wyGpuAttribIntervals.empty())
	{
		if (l_wyScanDiag)
		{
			performanceMonitor.wySnapScanCall++;
			if (!size)
				performanceMonitor.wySnapScanSize0++;
		}
		return;
	}
	const uint64 end = (uint64)offset + size;
	// G-2B Round 6: bound lower_bound by the exact historical max inserted snapshot size (reset when empty)
	// instead of always scanning a full 1MB window.
	const uint32 l_maxBound = std::min<uint32>(s_wyGpuAttribMaxInsertedSize, WyMaxAttribSnapshotSize);
	const uint32 first = offset > l_maxBound ? offset - l_maxBound : 0;
	uint32 l_wyShadowFirst = first;
	if (l_wyScanDiag && l_maxBound > performanceMonitor.wySnapShadowBoundMax)
		performanceMonitor.wySnapShadowBoundMax = l_maxBound;
	auto it = s_wyGpuAttribIntervals.lower_bound(first);
	uint64 l_wyScanCnt = 0;
	while (it != s_wyGpuAttribIntervals.end() && it->first < end)
	{
		auto& gpu = s_wyGpuAttribSnapshots.at(it->second);
		if (l_wyScanDiag)
		{
			++l_wyScanCnt;
			// Preserve the original short-circuit order: exceptAddress first, then
			// non-except interval-end check, otherwise actual invalidate.
			bool l_wyInvalidates = false;
			if (it->second == exceptAddress)
			{
				performanceMonitor.wySnapScanExcept++;
			}
			else
			{
				const uint64 l_wyIntervalEnd = (uint64)gpu.offset + gpu.uploaded->size;
				if (l_wyIntervalEnd <= offset)
					performanceMonitor.wySnapScanEndedBefore++;
				else
				{
					performanceMonitor.wySnapScanInv++;
					l_wyInvalidates = true;
				}
			}
			if (it->first < l_wyShadowFirst)
			{
				performanceMonitor.wySnapShadowSkipped++;
				if (l_wyInvalidates)
					performanceMonitor.wySnapShadowErr++;
			}
			else
				performanceMonitor.wySnapShadowKept++;
		}
		if (it->second != exceptAddress && offset < (uint64)gpu.offset + gpu.uploaded->size)
		{
			gpu.valid = false;
			++s_wyGpuSnapL1Gen;
			it = s_wyGpuAttribIntervals.erase(it);
		}
		else
			++it;
	}
	if (l_wyScanDiag)
	{
		performanceMonitor.wySnapScanCall++;
		performanceMonitor.wySnapScanScans += l_wyScanCnt;
		uint32 l_wyScanBkt;
		if (l_wyScanCnt == 0)
			l_wyScanBkt = 0;
		else if (l_wyScanCnt == 1)
			l_wyScanBkt = 1;
		else if (l_wyScanCnt <= 4)
			l_wyScanBkt = 2;
		else if (l_wyScanCnt <= 8)
			l_wyScanBkt = 3;
		else if (l_wyScanCnt <= 16)
			l_wyScanBkt = 4;
		else if (l_wyScanCnt <= 32)
			l_wyScanBkt = 5;
		else if (l_wyScanCnt <= 64)
			l_wyScanBkt = 6;
		else if (l_wyScanCnt <= 128)
			l_wyScanBkt = 7;
		else
			l_wyScanBkt = 8;
		performanceMonitor.wySnapScanBktCalls[l_wyScanBkt]++;
		performanceMonitor.wySnapScanBktScans[l_wyScanBkt] += l_wyScanCnt;
	}
}

static void WyResetAttribSnapshots()
{
	decltype(s_wyAttribSnapshots) oldSnapshots;
	decltype(s_wyPendingAttribSnapshots) oldPending;
	decltype(s_wyPendingSnapshotRefs) oldRefs;
	decltype(s_wyPendingAttribOrder) oldOrder;
	std::vector<std::vector<WyRecFlatSlot>> oldRecorded;
	s_wyAttribSnapshotLock.lock();
	oldSnapshots.swap(s_wyAttribSnapshots);
	oldPending.swap(s_wyPendingAttribSnapshots);
	oldRefs.swap(s_wyPendingSnapshotRefs);
	oldOrder.swap(s_wyPendingAttribOrder);
	s_wyPendingAttribBytes = 0;
	++s_wyAttribEpoch;
	s_wyAttribSnapshotLock.unlock();
	WyClearAllRecordedShards(oldRecorded);
	s_wyBoundAttribSnapshots = {};
	s_wyGpuAttribIntervals.clear();
	s_wyGpuAttribSnapshots.clear();
	++s_wyGpuSnapL1Gen;
	s_wyGpuAttribMaxInsertedSize = 0; // OE390: table is empty again; shadow bound restarts from 0
}

static bool WyAttribSnapshotInputValid(MPTR address, const void* data, uint32 size, uint32 index, const void* command)
{
	if (address == MPTR_NULL || data == nullptr || command == nullptr || index >= 16 || size == 0 || size > WyMaxAttribSnapshotSize)
	{
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: unsupported capture; falling back to RAM");
		return false;
	}
	return true;
}

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
static int WySnapMode()
{
#if defined(__ANDROID__)
	// G-2B Round 90: default 4 (adaptive per-page dirty tracking for DL snapshots).
	// Modes:
	//   0 = all DL + non-DL snapshots ON (baseline)
	//   1 = all snapshots OFF (wysnapoff equivalent)
	//   2 = skip all DL Record/TryRec (r85/r87: fast but had left-side stretched triangle)
	//   3 = skip MEM2 >4KB DL Record/TryRec (r88: also had left-side stretched triangle)
	//   4 = adaptive per-4KB-page dirty tracking: protect MEM1 + any MEM2 page observed modified
	//       by CPU (Capture/Record change or TryRec memcmp mismatch); skip Record/TryRec on
	//       verified-static MEM2 pages.
	static const int s_mode = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.wysnapmode", p) > 0 && p[0] != '\0')
			return std::atoi(p);
		return 4;
	}();
	return s_mode;
#else
	return 0;
#endif
}

// G-2B Round 90: Adaptive per-4KB-page dirty tracking for MEM2 display-list buffers.
static constexpr MPTR kWyMem2Base = 0x10000000u;
static constexpr uint32 kWyMem2Span = 0x80000000u; // 2GB: 0x10000000..0x8FFFFFFF
static constexpr uint32 kWyDirtyPageShift = 12;    // 4KB guest page
static constexpr uint32 kWyMem2PageCount = kWyMem2Span >> kWyDirtyPageShift;
static constexpr uint32 kWyMem2WordCount = kWyMem2PageCount >> 6; // 8192 x u64 = 64KB per bitset

static std::atomic<uint64> s_wyMem2DirtyBits[kWyMem2WordCount]{};
static std::atomic<uint64> s_wyMem2Seen1Bits[kWyMem2WordCount]{};
static std::atomic<uint64> s_wyMem2Seen2Bits[kWyMem2WordCount]{};
static std::atomic<uint64> s_wyMem2StaticBits[kWyMem2WordCount]{};

static std::atomic<uint32> s_wyAdaptDirtyPageCount{ 0 };
static std::atomic<uint64> s_wyAdaptRecSkip{ 0 };
static std::atomic<uint64> s_wyAdaptRecRun{ 0 };
static std::atomic<uint64> s_wyAdaptRecProbe{ 0 };
static std::atomic<uint64> s_wyAdaptTrySkip{ 0 };
static std::atomic<uint64> s_wyAdaptTryRun{ 0 };

static inline bool WyIsMem1Range(MPTR address)
{
	return address < 0x02000000u || (address >= 0xF4000000u && address < 0xF6000000u);
}

static inline bool WyGetMem2PageRange(MPTR address, uint32 size, uint32& firstPage, uint32& lastPage)
{
	if (size == 0 || address < kWyMem2Base)
		return false;
	const uint64 relStart = (uint64)address - kWyMem2Base;
	const uint64 relEnd = relStart + size;
	if (relEnd <= relStart || relEnd > kWyMem2Span)
		return false;
	firstPage = (uint32)(relStart >> kWyDirtyPageShift);
	lastPage = (uint32)((relEnd - 1u) >> kWyDirtyPageShift);
	return firstPage <= lastPage && lastPage < kWyMem2PageCount;
}

static void WyAdaptMarkDirty(MPTR address, uint32 size, const char* reason)
{
	uint32 firstPage = 0, lastPage = 0;
	if (!WyGetMem2PageRange(address, size, firstPage, lastPage))
		return;
	uint32 newlyDirty = 0;
	for (uint32 p = firstPage; p <= lastPage; ++p)
	{
		const uint32 word = p >> 6;
		const uint64 mask = 1ULL << (p & 63u);
		const uint64 prev = s_wyMem2DirtyBits[word].fetch_or(mask, std::memory_order_relaxed);
		if ((prev & mask) == 0)
		{
			++newlyDirty;
			s_wyMem2StaticBits[word].fetch_and(~mask, std::memory_order_relaxed);
		}
	}
	if (newlyDirty > 0)
	{
		const uint32 total = s_wyAdaptDirtyPageCount.fetch_add(newlyDirty, std::memory_order_relaxed) + newlyDirty;
		static std::atomic<uint32> s_logCount{ 0 };
		if (s_logCount.fetch_add(1, std::memory_order_relaxed) < 24)
		{
			cemuLog_log(LogType::Force, "WyAdapt: DIRTY addr={:08x} size={} reason={} +{}pg totalDirtyPg={}",
				address, size, reason, newlyDirty, total);
		}
	}
}

static void WyAdaptNoteClean(MPTR address, uint32 size)
{
	uint32 firstPage = 0, lastPage = 0;
	if (!WyGetMem2PageRange(address, size, firstPage, lastPage))
		return;
	for (uint32 p = firstPage; p <= lastPage; ++p)
	{
		const uint32 word = p >> 6;
		const uint64 mask = 1ULL << (p & 63u);
		if (s_wyMem2DirtyBits[word].load(std::memory_order_relaxed) & mask)
			continue;
		if (s_wyMem2StaticBits[word].load(std::memory_order_relaxed) & mask)
			continue;
		if ((s_wyMem2Seen1Bits[word].load(std::memory_order_relaxed) & mask) == 0)
			s_wyMem2Seen1Bits[word].fetch_or(mask, std::memory_order_relaxed);
		else if ((s_wyMem2Seen2Bits[word].load(std::memory_order_relaxed) & mask) == 0)
			s_wyMem2Seen2Bits[word].fetch_or(mask, std::memory_order_relaxed);
		else
			s_wyMem2StaticBits[word].fetch_or(mask, std::memory_order_relaxed);
	}
}

static inline bool WyAdaptIsRangeStaticAndClean(MPTR address, uint32 size)
{
	if (WyIsMem1Range(address))
		return false;
	uint32 firstPage = 0, lastPage = 0;
	if (!WyGetMem2PageRange(address, size, firstPage, lastPage))
		return false;
	for (uint32 p = firstPage; p <= lastPage; ++p)
	{
		const uint32 word = p >> 6;
		const uint64 mask = 1ULL << (p & 63u);
		if (s_wyMem2DirtyBits[word].load(std::memory_order_relaxed) & mask)
			return false;
		if ((s_wyMem2StaticBits[word].load(std::memory_order_relaxed) & mask) == 0)
			return false;
	}
	return true;
}

static inline void WyAdaptMaybeLogStats()
{
#if defined(__ANDROID__)
	static std::atomic<uint64> s_tick{ 0 };
	const uint64 t = s_tick.fetch_add(1, std::memory_order_relaxed);
	if ((t & 0xFFFFu) == 0xFFFFu && cemuLog_spam())
	{
		const uint64 recSkip = s_wyAdaptRecSkip.load(std::memory_order_relaxed);
		const uint64 recRun = s_wyAdaptRecRun.load(std::memory_order_relaxed);
		const uint64 recProbe = s_wyAdaptRecProbe.load(std::memory_order_relaxed);
		const uint64 trySkip = s_wyAdaptTrySkip.load(std::memory_order_relaxed);
		const uint64 tryRun = s_wyAdaptTryRun.load(std::memory_order_relaxed);
		const uint32 dirtyPg = s_wyAdaptDirtyPageCount.load(std::memory_order_relaxed);
		cemuLog_log(LogType::Force, "WyAdapt STATS: dirtyPg={} recRun={} recSkip={} recProbe={} tryRun={} trySkip={} skipPct={}",
			dirtyPg, recRun, recSkip, recProbe, tryRun, trySkip,
			(tryRun + trySkip) ? (uint32)((trySkip * 100ULL) / (tryRun + trySkip)) : 0u);
	}
#endif
}

static inline bool WySkipDlSnapshot(MPTR address, uint32 size)
{
	const int m = WySnapMode();
	if (m == 2)
		return true;
	if (m == 3)
		return !WyIsMem1Range(address) && size > 4096u;
	if (m == 4)
		return WyAdaptIsRangeStaticAndClean(address, size);
	return false;
}

uint64 LatteBufferCache_WyCaptureAttribSnapshot(MPTR address, const void* data, uint32 size, uint32 index, uint32 stride, const void* command)
{
	if (WyPerf_AttribSnapOffEnabled() || WySnapMode() == 1)
		return 0; // OE396 S1(c): snapshot path disabled
	if (!WyAttribSnapshotInputValid(address, data, size, index, command))
		return 0;
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyAttribSnapshots.find(address);
	auto previous = it == s_wyAttribSnapshots.end() ? WyAttribSnapshot::Ref{} : it->second;
	const uint64 epoch = s_wyAttribEpoch;
	s_wyAttribSnapshotLock.unlock();
	auto snapshot = WyAttribSnapshot::Capture(previous, data, size);
	if (WySnapMode() == 4 && previous && snapshot.get() != previous.get())
		WyAdaptMarkDirty(address, size, "cap_chg");
	decltype(s_wyAttribSnapshots) oldSnapshots;
	std::vector<WyAttribSnapshot::Ref> oldPending;
	s_wyAttribSnapshotLock.lock();
	if (epoch != s_wyAttribEpoch)
	{
		s_wyAttribSnapshotLock.unlock();
		cemuLog_log(LogType::Force, "WySnap: capture crossed cache reset; falling back to RAM");
		return 0;
	}
	if (s_wyAttribSnapshots.size() > 512)
		oldSnapshots.swap(s_wyAttribSnapshots);
	s_wyAttribSnapshots[address] = snapshot;
	while (!s_wyPendingAttribOrder.empty() &&
		s_wyPendingAttribSnapshots.find(s_wyPendingAttribOrder.front()) == s_wyPendingAttribSnapshots.end())
		s_wyPendingAttribOrder.pop_front();
	bool evicted = false;
	auto charge = [&] {
		return s_wyPendingSnapshotRefs.find(snapshot.get()) == s_wyPendingSnapshotRefs.end() ? size : 0;
	};
	while (!s_wyPendingAttribOrder.empty() &&
		(s_wyPendingAttribOrder.size() >= 65536 || s_wyPendingAttribBytes + charge() > 256 * 1024 * 1024))
	{
		auto oldest = s_wyPendingAttribSnapshots.find(s_wyPendingAttribOrder.front());
		if (oldest != s_wyPendingAttribSnapshots.end())
		{
			auto ref = s_wyPendingSnapshotRefs.find(oldest->second.data.get());
			if (--ref->second == 0)
			{
				s_wyPendingAttribBytes -= oldest->second.data->size;
				s_wyPendingSnapshotRefs.erase(ref);
			}
			oldPending.push_back(std::move(oldest->second.data));
			s_wyPendingAttribSnapshots.erase(oldest);
			evicted = true;
		}
		s_wyPendingAttribOrder.pop_front();
	}
	if (s_wyNextAttribToken == 0)
	{
		s_wyAttribSnapshotLock.unlock();
		cemuLog_log(LogType::Force, "WySnap: snapshot token exhausted");
		return 0;
	}
	const uint64 token = s_wyNextAttribToken++;
	s_wyPendingAttribBytes += charge();
	++s_wyPendingSnapshotRefs[snapshot.get()];
	s_wyPendingAttribSnapshots.emplace(token, WyPendingAttribSnapshot{address, snapshot, index, stride, command, epoch});
	s_wyPendingAttribOrder.push_back(token);
	s_wyAttribSnapshotLock.unlock();
	if (evicted)
	{
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: pending snapshot limit reached; falling back to RAM");
	}
	return token;
}

void LatteBufferCache_WyInvalidateAttribSnapshots(uint32 registerOffset, uint32 registerCount)
{
	if (WyPerf_AttribSnapOffEnabled())
		return; // OE396 S1(c): snapshot path disabled
	const uint64 begin = registerOffset;
	const uint64 end = begin + registerCount;
	if (end <= 0x8c0 || begin >= 0x8c0 + 16 * 7)
		return;
	const uint32 firstSlot = begin > 0x8c0 ? (uint32)((begin - 0x8c0) / 7) : 0u;
	const uint32 lastSlot = std::min<uint32>(15u, (uint32)((end - 1 - 0x8c0) / 7));
	for (uint32 i = firstSlot; i <= lastSlot; ++i)
		s_wyBoundAttribSnapshots[i] = {};
}

static WyPendingAttribSnapshot WyTakePendingAttribSnapshot(uint64 token)
{
	WyPendingAttribSnapshot pending{};
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyPendingAttribSnapshots.find(token);
	if (it != s_wyPendingAttribSnapshots.end())
	{
		auto ref = s_wyPendingSnapshotRefs.find(it->second.data.get());
		if (--ref->second == 0)
		{
			s_wyPendingAttribBytes -= it->second.data->size;
			s_wyPendingSnapshotRefs.erase(ref);
		}
		pending = std::move(it->second);
		s_wyPendingAttribSnapshots.erase(it);
	}
	s_wyAttribSnapshotLock.unlock();
	return pending;
}

void LatteBufferCache_WySetAttribSnapshot(uint32 index, uint64 token, const void* command, MPTR address, uint32 size, uint32 stride)
{
	if (WyPerf_AttribSnapOffEnabled())
		return; // OE396 S1(c): snapshot path disabled
	if (index >= s_wyBoundAttribSnapshots.size())
	{
		cemuLog_log(LogType::Force, "WySnap: invalid attribute index {}", index);
		return;
	}
	s_wyBoundAttribSnapshots[index] = {};
	if (!token)
		return;
	auto pending = WyTakePendingAttribSnapshot(token);
	if (pending.data && pending.command == command && pending.index == index && pending.address == address &&
		pending.data->size == size && pending.stride == stride)
		s_wyBoundAttribSnapshots[index] = std::move(pending);
	if (!s_wyBoundAttribSnapshots[index].data)
	{
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: snapshot version unavailable; falling back to RAM");
	}
}

void LatteBufferCache_WyRecordAttribSnapshot(MPTR address, const void* data, uint32 size, uint32 index, uint32 stride, const void* command)
{
	if (WyPerf_AttribSnapOffEnabled())
		return; // OE396 S1(c): snapshot path disabled
	const int l_mode = WySnapMode();
	if (l_mode == 2 || (l_mode == 3 && !WyIsMem1Range(address) && size > 4096u))
		return;
	bool l_isAdaptProbe = false;
	if (l_mode == 4)
	{
		if (WyAdaptIsRangeStaticAndClean(address, size))
		{
			bool l_hasExistingRecord = false;
			const uintptr_t l_probeCmdKey = (uintptr_t)command;
			const uint32 l_probeGen = s_wyRecContentGen.load(std::memory_order_acquire);
			WyRecKnownEntry& l_known = tl_wyRecKnown[WyRecKnownIndex(l_probeCmdKey)];
			if (l_known.gen == l_probeGen && l_known.key == l_probeCmdKey)
			{
				// Fast path: no shard lock/find when this thread already confirmed the command is recorded
				// and the recorded table has not deleted/cleared entries since then.
				l_hasExistingRecord = true;
			}
			else
			{
				WyRecShard& l_shard = s_wyRecShards[WyRecShardIndex(l_probeCmdKey)];
				l_shard.lock.lock();
				l_hasExistingRecord = l_shard.find(l_probeCmdKey) != nullptr;
				l_shard.lock.unlock();
				if (l_hasExistingRecord)
				{
					l_known.key = l_probeCmdKey;
					l_known.gen = l_probeGen;
				}
			}
			if (l_hasExistingRecord)
			{
				static thread_local uint32 tl_probeCtr = 0;
				if (((++tl_probeCtr) & 0xFFu) != 0)
				{
					s_wyAdaptRecSkip.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				l_isAdaptProbe = true;
				s_wyAdaptRecProbe.fetch_add(1, std::memory_order_relaxed);
			}
			else
			{
				// Never skip the first capture for a command: a rebuilt display list may reuse
				// or replace command pointers and must have its own recorded snapshot to bind.
				s_wyAdaptRecRun.fetch_add(1, std::memory_order_relaxed);
			}
		}
		else
		{
			s_wyAdaptRecRun.fetch_add(1, std::memory_order_relaxed);
		}
	}
	if (!WyAttribSnapshotInputValid(address, data, size, index, command))
		return;
	// OE399 C1: arm write-watch before reading bytes, so any concurrent write during capture bumps the epoch.
	auto lazyWatch = l_isAdaptProbe ? nullptr : WyArmLazyRecordWatch(address, data, size);
	// OE382: display-list recording used to enqueue a pending token only to consume it immediately.
	// Capture and record without leaving a pending token behind, keeping the same previous-snapshot
	// cache, epoch check and recorded-snapshot capacity accounting below. Reaching 4096 entries or
	// 256MB clears the recorded table (falling back to RAM), matching the existing capacity policy.
	// The transient pending-map eviction and 64-bit token-exhaustion checks only apply to tokens that
	// stay pending between capture and set; this synchronous path never leaves such a token behind.
	s_wyAttribSnapshotLock.lock();
	auto itPrev = s_wyAttribSnapshots.find(address);
	auto previous = itPrev == s_wyAttribSnapshots.end() ? WyAttribSnapshot::Ref{} : itPrev->second;
	const uint64 epoch = s_wyAttribEpoch;
	s_wyAttribSnapshotLock.unlock();
	auto snapshot = WyAttribSnapshot::Capture(previous, data, size);
	if (l_mode == 4 && previous && snapshot.get() != previous.get())
		WyAdaptMarkDirty(address, size, l_isAdaptProbe ? "rec_probe" : "rec_chg");
	if (l_isAdaptProbe && (!previous || snapshot.get() == previous.get()))
		return;
	decltype(s_wyAttribSnapshots) oldSnapshots;
	std::vector<std::vector<WyRecFlatSlot>> oldRecorded;
	WyAttribSnapshot::Ref oldData;
	s_wyAttribSnapshotLock.lock();
	if (epoch != s_wyAttribEpoch)
	{
		s_wyAttribSnapshotLock.unlock();
		cemuLog_log(LogType::Force, "WySnap: recording crossed cache reset; falling back to RAM");
		return;
	}
	if (s_wyAttribSnapshots.size() > 512)
		oldSnapshots.swap(s_wyAttribSnapshots);
	s_wyAttribSnapshots[address] = snapshot;
	s_wyAttribSnapshotLock.unlock();

	bool cleared = false;
	const uint64 l_preCount = s_wyRecordedCount.load(std::memory_order_relaxed);
	const uint64 l_preBytes = s_wyRecordedBytes.load(std::memory_order_relaxed);
	const bool l_hitCount = (l_preCount >= 4096);
	const bool l_hitBytes = (l_preBytes + size > 256 * 1024 * 1024);
	std::chrono::steady_clock::time_point l_clrT0{};
	if (l_hitCount || l_hitBytes)
	{
		l_clrT0 = std::chrono::steady_clock::now();
		WyClearAllRecordedShards(oldRecorded);
		cleared = true;
	}
	const uintptr_t cmdKey = (uintptr_t)command;
	const uint32 shardIdx = WyRecShardIndex(cmdKey);
	WyRecShard& shard = s_wyRecShards[shardIdx];
	WyPendingAttribSnapshot recorded{address, std::move(snapshot), index, stride, command, epoch};
	recorded.watch = std::move(lazyWatch);
	uint64 oldSize = 0;
	uint32 l_genAfterInsert = 0;
	shard.lock.lock();
	const bool replacedExisting = shard.insertOrReplace(cmdKey, std::move(recorded), oldData, oldSize);
	// Read the generation while holding the shard lock, after insertion, so a concurrent
	// erase/clear cannot leave the thread-local cache claiming a deleted entry still exists.
	l_genAfterInsert = s_wyRecContentGen.load(std::memory_order_acquire);
	// Keep the shard mask and global counters consistent with the shard contents while holding
	// the shard lock so a concurrent clear/forget cannot lose this insert's accounting.
	if (!replacedExisting)
		s_wyRecNonEmptyMask.fetch_or(1ULL << shardIdx, std::memory_order_release);
	if (replacedExisting)
	{
		if (oldSize > size)
			WySubAtomicBytes(s_wyRecordedBytes, oldSize - size);
		else if (size > oldSize)
			s_wyRecordedBytes.fetch_add(size - oldSize, std::memory_order_relaxed);
	}
	else
	{
		s_wyRecordedCount.fetch_add(1, std::memory_order_relaxed);
		s_wyRecordedBytes.fetch_add(size, std::memory_order_relaxed);
	}
	shard.lock.unlock();
	{
		WyRecKnownEntry& l_known = tl_wyRecKnown[WyRecKnownIndex(cmdKey)];
		l_known.key = cmdKey;
		l_known.gen = l_genAfterInsert;
	}
	if (cleared)
	{
		oldRecorded.clear();
		const double l_clrMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_clrT0).count();
		cemuLog_log(LogType::Force, "WySnap clear took={:.2f}ms count={} bytes={} size={} reason={} f={}",
			l_clrMs, (unsigned long long)l_preCount, (unsigned long long)l_preBytes, (unsigned long long)size,
			l_hitCount && l_hitBytes ? "count+byte_cap" : (l_hitCount ? "count_cap" : "byte_cap"),
			LatteGPUState.frameCounter);
	}
}

void LatteBufferCache_WyForgetRecordedSnapshots(const void* start, uint32 size)
{
	if (WyPerf_AttribSnapOffEnabled())
		return; // OE396 S1(c): snapshot path disabled
	const uintptr_t begin = (uintptr_t)start;
	const uintptr_t end = begin + size;
	if (!start || end < begin)
	{
		cemuLog_log(LogType::Force, "WySnap: invalid display list range");
		return;
	}
	if (size == 0 || s_wyRecordedCount.load(std::memory_order_relaxed) == 0)
		return;
	const uint64 nonEmpty = s_wyRecNonEmptyMask.load(std::memory_order_acquire);
	if (nonEmpty == 0)
		return;
	const uintptr_t firstBlock = begin >> kWyRecShardBlockShift;
	const uintptr_t lastBlock = (end - 1u) >> kWyRecShardBlockShift;
	uint64 candMask = 0;
	if (lastBlock - firstBlock + 1u >= kWyRecShardCount)
		candMask = nonEmpty;
	else
	{
		for (uintptr_t b = firstBlock; b <= lastBlock; ++b)
			candMask |= (1ULL << (b & (kWyRecShardCount - 1u)));
		candMask &= nonEmpty;
	}
	if (candMask == 0)
		return;
	std::vector<WyAttribSnapshot::Ref> oldData;
	while (candMask)
	{
		const uint32 s = (uint32)__builtin_ctzll(candMask);
		candMask &= (candMask - 1ULL);
		WyRecShard& shard = s_wyRecShards[s];
		// Lock-free bounds check skips non-overlapping shards in ~2ns without acquiring shard.lock or scanning slots.
		if (end <= shard.minKey.load(std::memory_order_relaxed) || begin > shard.maxKey.load(std::memory_order_relaxed))
			continue;
		shard.lock.lock();
		s_wyRecContentGen.fetch_add(1, std::memory_order_release);
		uint64 shardBytes = 0;
		const uint32 er = shard.eraseRange(begin, end, oldData, shardBytes);
		const bool becameEmpty = (shard.count == 0);
		// Clear the mask bit while still holding the shard lock so a concurrent Record cannot
		// insert into this shard and have its bit erased after the unlock.
		if (becameEmpty)
			s_wyRecNonEmptyMask.fetch_and(~(1ULL << s), std::memory_order_release);
		if (er > 0)
		{
			WySubAtomicCount(s_wyRecordedCount, er);
			if (shardBytes)
				WySubAtomicBytes(s_wyRecordedBytes, shardBytes);
		}
		shard.lock.unlock();
	}
}

void LatteBufferCache_WyCopyRecordedSnapshots(const void* source, const void* destination, uint32 size)
{
	if (WyPerf_AttribSnapOffEnabled())
		return; // OE396 S1(c): snapshot path disabled
	const uintptr_t begin = (uintptr_t)source, target = (uintptr_t)destination;
	const uintptr_t end = begin + size, targetEnd = target + size;
	if (!source || !destination || end < begin || targetEnd < target)
	{
		cemuLog_log(LogType::Force, "WySnap: invalid display list copy range");
		return;
	}
	if (size == 0)
		return;
	std::vector<std::pair<uintptr_t, WyPendingAttribSnapshot>> copies;
	std::vector<WyAttribSnapshot::Ref> oldData;
	std::vector<std::vector<WyRecFlatSlot>> oldRecorded;
	const uintptr_t srcFirst = begin >> kWyRecShardBlockShift;
	const uintptr_t srcLast = (end - 1u) >> kWyRecShardBlockShift;
	const auto collectFromShard = [&](uint32 s) {
		WyRecShard& shard = s_wyRecShards[s];
		shard.lock.lock();
		if (shard.count > 0)
		{
			for (const auto& sl : shard.slots)
			{
				if (sl.key > 1u && sl.key >= begin && sl.key < end)
				{
					auto snap = sl.val;
					snap.command = (const void*)(target + (sl.key - begin));
					copies.emplace_back((uintptr_t)snap.command, std::move(snap));
				}
			}
		}
		shard.lock.unlock();
	};
	if (srcLast - srcFirst + 1u >= kWyRecShardCount)
	{
		for (uint32 s = 0; s < kWyRecShardCount; ++s)
			collectFromShard(s);
	}
	else
	{
		for (uintptr_t b = srcFirst; b <= srcLast; ++b)
			collectFromShard((uint32)(b & (kWyRecShardCount - 1u)));
	}
	LatteBufferCache_WyForgetRecordedSnapshots(destination, size);
	if (copies.empty())
		return;
	uint64 extra = 0;
	for (const auto& copy : copies)
		extra += copy.second.data->size;
	bool cleared = false;
	const uint64 l_preCount2 = s_wyRecordedCount.load(std::memory_order_relaxed);
	const uint64 l_preBytes2 = s_wyRecordedBytes.load(std::memory_order_relaxed);
	const bool l_hitCount2 = (l_preCount2 + copies.size() > 4096);
	const bool l_hitBytes2 = (l_preBytes2 + extra > 256 * 1024 * 1024);
	std::chrono::steady_clock::time_point l_clrT0_2{};
	if (l_hitCount2 || l_hitBytes2)
	{
		l_clrT0_2 = std::chrono::steady_clock::now();
		WyClearAllRecordedShards(oldRecorded);
		cleared = true;
	}
	for (auto& copy : copies)
	{
		const uint32 shardIdx = WyRecShardIndex(copy.first);
		WyRecShard& shard = s_wyRecShards[shardIdx];
		const uint64 sz = copy.second.data->size;
		WyAttribSnapshot::Ref replacedRef;
		uint64 replacedSz = 0;
		shard.lock.lock();
		const bool rep = shard.insertOrReplace(copy.first, std::move(copy.second), replacedRef, replacedSz);
		if (!rep)
		{
			s_wyRecNonEmptyMask.fetch_or(1ULL << shardIdx, std::memory_order_release);
			s_wyRecordedCount.fetch_add(1, std::memory_order_relaxed);
			s_wyRecordedBytes.fetch_add(sz, std::memory_order_relaxed);
		}
		else if (sz > replacedSz)
			s_wyRecordedBytes.fetch_add(sz - replacedSz, std::memory_order_relaxed);
		else if (replacedSz > sz)
			WySubAtomicBytes(s_wyRecordedBytes, replacedSz - sz);
		shard.lock.unlock();
		if (replacedRef)
			oldData.push_back(std::move(replacedRef));
	}
	if (cleared)
	{
		oldRecorded.clear();
		const double l_clrMs2 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_clrT0_2).count();
		cemuLog_log(LogType::Force, "WySnap clear took={:.2f}ms count={} bytes={} extra={} reason={} f={}",
			l_clrMs2, (unsigned long long)l_preCount2, (unsigned long long)l_preBytes2, (unsigned long long)extra,
			l_hitCount2 && l_hitBytes2 ? "count+extra_cap" : (l_hitCount2 ? "count_cap" : "extra_cap"),
			LatteGPUState.frameCounter);
	}
}

static std::atomic<uint64> s_wyLazySeenClean{0}, s_wyLazySeenDirty{0}, s_wyLazyDiagSafeDirty{0}, s_wyLazyDiagUnsafe{0};
namespace WyAttribSnapshot
{
	void GetLazyWatchDiagCounts(uint64_t& lazyClean, uint64_t& lazyDirty, uint64_t& diagSafeDirty, uint64_t& diagUnsafeMiss)
	{
		lazyClean = s_wyLazySeenClean.load(std::memory_order_relaxed);
		lazyDirty = s_wyLazySeenDirty.load(std::memory_order_relaxed);
		diagSafeDirty = s_wyLazyDiagSafeDirty.load(std::memory_order_relaxed);
		diagUnsafeMiss = s_wyLazyDiagUnsafe.load(std::memory_order_relaxed);
	}
}

void LatteBufferCache_WyTryRecordedSnapshot(uint32 index, const void* command, MPTR address, uint32 size, uint32 stride)
{
	if (WyPerf_AttribSnapOffEnabled())
		return; // OE396 S1(c): snapshot path disabled
	const int l_mode = WySnapMode();
	if (l_mode == 2 || (l_mode == 3 && !WyIsMem1Range(address) && size > 4096u))
		return;
	if (l_mode == 4)
	{
		WyAdaptMaybeLogStats();
		// Always validate recorded snapshots through the watch/byte-check path below.
		// The static-page bitmap has no dedicated CPU write invalidation hook, so skipping
		// replay solely on it could reuse a stale snapshot after guest RAM changes.
		s_wyAdaptTryRun.fetch_add(1, std::memory_order_relaxed);
	}
	const bool l_wyProfOn = WyCpProfIsActive();
	const uint64 l_wyProfT0 = l_wyProfOn ? PPCTimer_getRawTsc() : 0;
	struct WyTryRecProfGuard
	{
		uint64 t0;
		bool on;
		~WyTryRecProfGuard()
		{
			if (!on) return;
			const uint64 t1 = PPCTimer_getRawTsc();
			if (t1 >= t0)
				WyCpProfAddTryRecNs(t1 - t0);
		}
	} l_wyProfGuard{ l_wyProfT0, l_wyProfOn };
	if (WyCmdStatsEnabled())
		performanceMonitor.c1TryRecCalls.fetch_add(1, std::memory_order_relaxed);
	const bool l_wyDiag = WySnapCmpDiagEnabled(); // OE381s: opt-in stats, no extra comparisons/timers
	if (l_wyDiag)
		performanceMonitor.wySnapCmpCall++;
	if (index >= s_wyBoundAttribSnapshots.size())
	{
		if (l_wyDiag)
			performanceMonitor.wySnapCmpNoSnap++;
		return;
	}
	// G-2B Round 13/15 (G8/G10) + ag_p46: lock-free minKey/maxKey shard bounds reject before spinlock,
	// and skip copying snapshot.watch when vtxlazyrec is off (default).
	const uintptr_t l_cmdKey = (uintptr_t)command;
	WyRecShard& shard = s_wyRecShards[WyRecShardIndex(l_cmdKey)];
	const uintptr_t l_minK = shard.minKey.load(std::memory_order_acquire);
	const uintptr_t l_maxK = shard.maxKey.load(std::memory_order_acquire);
	if (l_cmdKey < l_minK || l_cmdKey > l_maxK)
	{
		if (l_wyProfOn)
			WyCpProfAddTryRecPhases(0, 0, 0, 1u);
		if (l_wyDiag)
			performanceMonitor.wySnapCmpNoSnap++;
		return;
	}
	const uint64 l_lkT0 = l_wyProfOn ? PPCTimer_getRawTsc() : 0;
	WyPendingAttribSnapshot snapshot{};
	uint8 l_accValid = 0;
	{
		shard.lock.lock();
		if (WyRecFlatSlot* sl = shard.find(l_cmdKey))
		{
			l_accValid = sl->accessibleValid;
#if defined(__ANDROID__)
			if (!l_wyDiag && WyPerf_VtxLazyRecEnabled() && sl->val.data && sl->val.watch &&
				sl->val.index == index && sl->val.address == address &&
				sl->val.data->size == size && sl->val.stride == stride && l_accValid)
			{
				const auto& dst = s_wyBoundAttribSnapshots[index];
				if (dst.data.get() == sl->val.data.get() && dst.watch.get() == sl->val.watch.get() &&
					dst.address == address && dst.stride == stride && dst.index == index)
				{
					const auto* ramFast = memory_getPointerFromPhysicalOffset(address);
					const auto& lw = *sl->val.watch;
					const uintptr_t l_ramAddr = (uintptr_t)ramFast;
					if (lw.hostPageSize != 0 && l_ramAddr >= lw.hostBase &&
						(size_t)(l_ramAddr - lw.hostBase) + size <= (size_t)lw.epochs.size() * lw.hostPageSize &&
						WyLazyWatch_ArePagesClean(lw.hostBase, lw.hostPageSize, lw.epochs.data(), lw.epochs.size()))
					{
						shard.lock.unlock();
						s_wyLazySeenClean.fetch_add(1, std::memory_order_relaxed);
						if (l_wyProfOn)
						{
							const uint64 l_lkT1f = PPCTimer_getRawTsc();
							WyCpProfAddTryRecPhases(0, l_lkT1f >= l_lkT0 ? (l_lkT1f - l_lkT0) : 0, 0, 0);
							WyCpProfAddTryRecStats(1, 0, 0, 0, 0);
						}
						return;
					}
				}
			}
#endif
			if (sl->val.data && sl->val.index == index && sl->val.address == address &&
				sl->val.data->size == size && sl->val.stride == stride)
			{
				snapshot.address = sl->val.address;
				snapshot.data = sl->val.data;
				snapshot.index = sl->val.index;
				snapshot.stride = sl->val.stride;
				snapshot.command = sl->val.command;
				snapshot.epoch = sl->val.epoch;
				if (WyPerf_VtxLazyRecEnabled())
					snapshot.watch = sl->val.watch;
			}
			else if (sl->val.data)
			{
				// Preserve metadata mismatch logging path below
				snapshot.address = sl->val.address;
				snapshot.data = sl->val.data;
				snapshot.index = sl->val.index;
				snapshot.stride = sl->val.stride;
			}
		}
		shard.lock.unlock();
	}
	const uint64 l_lkT1 = l_wyProfOn ? PPCTimer_getRawTsc() : 0;
	if (l_wyProfOn)
		WyCpProfAddTryRecPhases(0, l_lkT1 >= l_lkT0 ? (l_lkT1 - l_lkT0) : 0, 0, snapshot.data ? 0u : 1u);
	auto l_bindSnapFast = [&]() {
		auto& dst = s_wyBoundAttribSnapshots[index];
		if (dst.data.get() == snapshot.data.get() && dst.address == snapshot.address &&
			dst.stride == snapshot.stride && dst.index == snapshot.index && dst.watch.get() == snapshot.watch.get())
			return;
		dst = std::move(snapshot);
	};
	if (!snapshot.data)
	{
		if (l_wyDiag)
			performanceMonitor.wySnapCmpNoSnap++;
		return;
	}
	if (snapshot.index != index || snapshot.address != address || snapshot.data->size != size || snapshot.stride != stride)
	{
		if (l_wyDiag)
			performanceMonitor.wySnapCmpMeta++;
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: recorded command changed; falling back to RAM");
		return;
	}
	if (!l_accValid)
	{
		if (!memory_isAddressRangeAccessible(memory_physicalToVirtual(address), size))
		{
			if (l_wyDiag)
				performanceMonitor.wySnapCmpInacc++;
			cemuLog_log(LogType::Force, "WySnap: recorded attribute memory is inaccessible");
			return;
		}
		WyRecShard& shard = s_wyRecShards[WyRecShardIndex(l_cmdKey)];
		shard.lock.lock();
		if (WyRecFlatSlot* sl = shard.find(l_cmdKey))
			sl->accessibleValid = 1;
		shard.lock.unlock();
	}
	const auto* ram = memory_getPointerFromPhysicalOffset(address);
	const int l_wySzBkt = (size <= 4096) ? 0 : (size <= 16384) ? 1 : (size <= 65536) ? 2 : (size <= 262144) ? 3 : 4;
	const size_t l_wyPageCount = snapshot.data->pageCount();
	const WyAttribSnapshot::Data* l_wyData = snapshot.data.get();
#if defined(__ANDROID__)
	// OE399 C1: page-write-watch fast validation (replaces per-replay memcmp; write -> epoch bump -> fall back to original byte compare)
	if (WyPerf_VtxLazyRecEnabled() && snapshot.watch)
	{
		const auto& l_watch = *snapshot.watch;
		const uintptr_t l_ramAddr = (uintptr_t)ram;
		const bool l_covered = l_watch.hostPageSize != 0 && l_ramAddr >= l_watch.hostBase &&
			(size_t)(l_ramAddr - l_watch.hostBase) + size <= (size_t)l_watch.epochs.size() * l_watch.hostPageSize;
		if (l_covered)
		{
			bool l_clean = WyLazyWatch_ArePagesClean(l_watch.hostBase, l_watch.hostPageSize, l_watch.epochs.data(), l_watch.epochs.size());
			if (!l_wyDiag)
			{
				(l_clean ? s_wyLazySeenClean : s_wyLazySeenDirty).fetch_add(1, std::memory_order_relaxed);
			}
			else
			{
				// Reconciliation against the original byte-compare truth (only when debug.andwellu.snapcmpdiag=1)
				bool l_wyMemcmpClean = true;
				size_t l_wyCheckPages = 0;
				for (size_t i = 0; i < l_wyPageCount; ++i)
				{
					const size_t offset = i * WyAttribSnapshot::PageSize;
					const size_t length = std::min(WyAttribSnapshot::PageSize, l_wyData->size - offset);
					l_wyCheckPages++;
					if (std::memcmp(l_wyData->page(i)->bytes.data(), ram + offset, length) != 0)
					{
						l_wyMemcmpClean = false;
						break;
					}
				}
				if (l_wyMemcmpClean != l_clean)
				{
					// watchClean=1 / memcmpClean=0 is an unsafe missed write; the reverse is only a conservative fallback.
					const bool l_unsafe = l_clean && !l_wyMemcmpClean;
					uint64 bad = l_unsafe ? s_wyLazyDiagUnsafe.fetch_add(1, std::memory_order_relaxed)
						: s_wyLazyDiagSafeDirty.fetch_add(1, std::memory_order_relaxed);
					if (bad < 6)
						cemuLog_log(LogType::Force, "WySnap C1: watch/memcmp disagree unsafe={} watchClean={} memcmpClean={} addr={:08x} size={} pages={} watchPages={}",
							l_unsafe ? 1 : 0, l_clean ? 1 : 0, l_wyMemcmpClean ? 1 : 0, address, size, l_wyPageCount, l_watch.epochs.size());
					// Validation mode must never render from an unproven watch verdict: follow byte truth.
					l_clean = l_wyMemcmpClean;
				}
				if (l_wyMemcmpClean)
				{
					performanceMonitor.wySnapCmpMatch++;
					performanceMonitor.wySnapCmpPages += (uint32)l_wyCheckPages;
					performanceMonitor.wySnapCmpSzBkt[l_wySzBkt][0]++;
				}
				else
				{
					performanceMonitor.wySnapCmpMismatch++;
					performanceMonitor.wySnapCmpSzBkt[l_wySzBkt][1]++;
				}
			}
			if (l_clean)
			{
				if (WySnapMode() == 4)
					WyAdaptNoteClean(address, size);
				if (l_wyProfOn) WyCpProfAddTryRecStats(1, 0, 0, 0, 0);
				l_bindSnapFast();
				return;
			}
			// Validation mode already reached the byte-compare verdict above (mismatch -> RAM fallback, same as original path).
			if (l_wyDiag)
				return;
			// Watch reported a write to the host page(s): cannot prove unchanged, so fall through to the original
			// byte-compare path below, which either re-binds the (still identical) snapshot or falls back to RAM.
		}
	}
#endif
	if (WySnapRunCompareEnabled()) // OE381t: opt-in merged contiguous-page exact compare
	{
		uint64 l_wyRunBytes = 0;
		const uint64 l_cmT0 = l_wyProfOn ? PPCTimer_getRawTsc() : 0;
		struct WyCmpProfGuard
		{
			uint64 t0;
			bool on;
			~WyCmpProfGuard()
			{
				if (!on) return;
				const uint64 t1 = PPCTimer_getRawTsc();
				if (t1 >= t0) WyCpProfAddTryRecPhases(0, 0, t1 - t0, 0);
			}
		} l_cmGuard{ l_cmT0, l_wyProfOn };
		uint32 l_wyRuns = 0;
		size_t i = 0;
		while (i < l_wyPageCount)
		{
			size_t runEnd = i + 1;
			if (l_wyData->singlePage == nullptr)
			{
				while (runEnd < l_wyPageCount)
				{
					const uintptr_t prevAddr = (uintptr_t)l_wyData->page(runEnd - 1);
					const uintptr_t curAddr = (uintptr_t)l_wyData->page(runEnd);
					if (curAddr != prevAddr + sizeof(WyAttribSnapshot::Page))
						break;
					const auto& spCur = l_wyData->pages[runEnd];
					const auto& spPrev = l_wyData->pages[runEnd - 1];
					if (spCur.owner_before(spPrev) || spPrev.owner_before(spCur))
						break;
					++runEnd;
				}
			}
			const size_t offset = i * WyAttribSnapshot::PageSize;
			const size_t length = std::min(runEnd * WyAttribSnapshot::PageSize, l_wyData->size) - offset;
			if (l_wyDiag)
			{
				performanceMonitor.wySnapCmpPages += (uint32)(runEnd - i);
				performanceMonitor.wySnapCmpBytes += length;
			}
			// OE381v: explicit byte view over the validated same-owner contiguous Page[] subrange; tail truncated to length
			const std::span<const WyAttribSnapshot::Page> l_wyPages(l_wyData->page(i), runEnd - i);
			const std::span<const std::byte> l_wyPageBytes = std::as_bytes(l_wyPages);
			l_wyRunBytes += length;
			if (std::memcmp(l_wyPageBytes.data(), ram + offset, length) != 0)
			{
				if (WySnapMode() == 4)
					WyAdaptMarkDirty(address, size, "try_mis_run");
				if (l_wyProfOn) WyCpProfAddTryRecStats(0, 0, 1, 0, l_wyRunBytes);
				if (l_wyDiag)
				{
					size_t firstMis = SIZE_MAX;
					for (size_t k = i; k < runEnd; ++k)
					{
						const size_t kOffset = k * WyAttribSnapshot::PageSize;
						const size_t kLength = std::min(WyAttribSnapshot::PageSize, l_wyData->size - kOffset);
						if (std::memcmp(l_wyData->page(k)->bytes.data(), ram + kOffset, kLength) != 0)
						{
							firstMis = k;
							break;
						}
					}
					performanceMonitor.wySnapCmpMismatch++;
					performanceMonitor.wySnapCmpSzBkt[l_wySzBkt][1]++;
					if (firstMis != SIZE_MAX)
					{
						performanceMonitor.wySnapCmpFirstBkt[firstMis < 4 ? firstMis : 4]++;
						performanceMonitor.wySnapCmpFirstPageSum += firstMis;
					}
					else
					{
						// OE381t: merged compare failed but per-page recheck did not reproduce; never accept as match, keep out of firstP buckets
						performanceMonitor.wySnapCmpRecheckUnknown++;
					}
				}
				static std::atomic<bool> logged{false};
				if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
					cemuLog_log(LogType::Force, "WySnap: recorded snapshot changed in RAM; falling back to RAM");
				return;
			}
			if (l_wyDiag)
				l_wyRuns++;
			i = runEnd;
		}
		if (l_wyDiag)
		{
			performanceMonitor.wySnapCmpMatch++;
			performanceMonitor.wySnapCmpMatchPages += (uint32)l_wyPageCount;
			performanceMonitor.wySnapCmpMatchRuns += l_wyRuns;
			performanceMonitor.wySnapCmpSzBkt[l_wySzBkt][0]++;
		}
		if (WySnapMode() == 4)
			WyAdaptNoteClean(address, size);
		if (l_wyProfOn) WyCpProfAddTryRecStats(0, 1, 0, 0, l_wyRunBytes);
		l_bindSnapFast();
		return;
	}
	uint32 l_wyRuns = 0;
	uintptr_t l_wyPrev = 0;
	for (size_t i = 0; i < l_wyPageCount; ++i)
	{
		const size_t offset = i * WyAttribSnapshot::PageSize;
		const size_t length = std::min(WyAttribSnapshot::PageSize, l_wyData->size - offset);
		const WyAttribSnapshot::Page* l_wyPage = l_wyData->page(i);
		if (l_wyDiag)
		{
			performanceMonitor.wySnapCmpPages++;
			performanceMonitor.wySnapCmpBytes += length;
			const uintptr_t l_wyPageAddr = (uintptr_t)l_wyPage;
			bool l_wySameOwner = false;
			if (i > 0 && l_wyData->singlePage == nullptr)
			{
				const auto& l_wySp = l_wyData->pages[i];
				const auto& l_wyPrevSp = l_wyData->pages[i - 1];
				l_wySameOwner = !l_wySp.owner_before(l_wyPrevSp) && !l_wyPrevSp.owner_before(l_wySp);
			}
			if (i == 0 || l_wyPageAddr != l_wyPrev + sizeof(WyAttribSnapshot::Page) || !l_wySameOwner)
				l_wyRuns++;
			l_wyPrev = l_wyPageAddr;
		}
		if (std::memcmp(l_wyPage->bytes.data(), ram + offset, length) != 0)
		{
			if (WySnapMode() == 4)
				WyAdaptMarkDirty(address, size, "try_mis");
			if (l_wyDiag)
			{
				performanceMonitor.wySnapCmpMismatch++;
				performanceMonitor.wySnapCmpSzBkt[l_wySzBkt][1]++;
				performanceMonitor.wySnapCmpFirstBkt[i < 4 ? i : 4]++;
				performanceMonitor.wySnapCmpFirstPageSum += i;
			}
			static std::atomic<bool> logged{false};
			if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
				cemuLog_log(LogType::Force, "WySnap: recorded snapshot changed in RAM; falling back to RAM");
			return;
		}
	}
	if (l_wyDiag)
	{
		performanceMonitor.wySnapCmpMatch++;
		performanceMonitor.wySnapCmpMatchPages += (uint32)l_wyPageCount;
		performanceMonitor.wySnapCmpMatchRuns += l_wyRuns;
		performanceMonitor.wySnapCmpSzBkt[l_wySzBkt][0]++;
	}
	if (WySnapMode() == 4)
		WyAdaptNoteClean(address, size);
	s_wyBoundAttribSnapshots[index] = snapshot;
}

// VtxDirty: command-side proof. The current display-list packet must point at the same recorded
// snapshot object that is already bound for this slot, with identical metadata and a clean watch.
bool LatteBufferCache_WyFastMatchRecordedSnapshot(uint32 index, const void* command, MPTR address, uint32 size, uint32 stride)
{
	if (!WyVtxDirtyEnabled() || WyPerf_AttribSnapOffEnabled())
		return false;
	if (index >= 16 || !command || size == 0)
		return false;
	WyPendingAttribSnapshot snapshot{};
	{
		WyRecShard& shard = s_wyRecShards[WyRecShardIndex((uintptr_t)command)];
		shard.lock.lock();
		if (WyRecFlatSlot* sl = shard.find((uintptr_t)command))
			snapshot = sl->val;
		shard.lock.unlock();
	}
	if (!snapshot.data)
		return false;
	if (snapshot.index != index || snapshot.address != address || (uint32)snapshot.data->size != size || snapshot.stride != stride)
		return false;
	const auto& bound = s_wyBoundAttribSnapshots[index];
	if (!bound.data || bound.index != index || bound.address != address || bound.stride != stride || bound.data != snapshot.data)
		return false;
	const uint32 snapshotSize = (uint32)snapshot.data->size;
	if (!memory_isAddressRangeAccessible(memory_physicalToVirtual(address), snapshotSize))
		return false;
	const uint8* ram = memory_getPointerFromPhysicalOffset(address);
	bool watchPresent = snapshot.watch != nullptr;
	bool watchClean = false;
#if defined(__ANDROID__)
	if (snapshot.watch)
		watchClean = WyFastWatchAllClean(*snapshot.watch, (uintptr_t)ram, snapshotSize);
#endif
	if (!watchPresent || !watchClean)
		return false;
	if (WyVtxDirtyDiagEnabled() && !WyFastSnapshotEqualsRam(snapshot.data.get(), ram, snapshotSize))
	{
		performanceMonitor.vtxFastUnsafe++;
		static std::atomic<uint32> logged{0};
		if (logged.fetch_add(1, std::memory_order_relaxed) < 6)
			cemuLog_log(LogType::Force, "WySnap VtxDirty: command fast watch/memcmp disagree addr={:08x} size={} slot={}",
				address, snapshotSize, index);
		// Force byte truth on the normal fallback path: drop this command's watch so the
		// recorded snapshot cannot be accepted again without the exact byte compare.
		{
			WyRecShard& shard = s_wyRecShards[WyRecShardIndex((uintptr_t)command)];
			shard.lock.lock();
			if (WyRecFlatSlot* sl = shard.find((uintptr_t)command))
				sl->val.watch.reset();
			shard.lock.unlock();
		}
		s_wyBoundAttribSnapshots[index].watch.reset();
		return false;
	}
	return true;
}

// VtxDirty: draw-side snapshot/watch proof. Does not upload or bind anything; the caller
// still requires the renderer-side ring owner proof before skipping the original binding path.
bool LatteBufferCache_WyFastBindFromSnapshot(uint32 index, MPTR address, uint32 fixedBufferSize, uint32 stride, uint32& cacheOffsetOut)
{
	if (!WyVtxDirtyEnabled() || WyPerf_AttribSnapOffEnabled())
		return false;
	if (index >= 16 || address == MPTR_NULL || fixedBufferSize == 0)
		return false;
	const auto& bound = s_wyBoundAttribSnapshots[index];
	if (!bound.data || bound.index != index || bound.address != address || bound.stride != stride)
		return false;
	const uint32 snapshotSize = (uint32)bound.data->size;
	if (snapshotSize < fixedBufferSize)
	{
		performanceMonitor.vtxFastTailMiss++;
		return false;
	}
	uint32 cacheOffset = 0;
	bool streamout = false;
	if (!LatteBufferCache_WyFastRangeInfo(address, fixedBufferSize, cacheOffset, streamout))
		return false;
	if (!memory_isAddressRangeAccessible(memory_physicalToVirtual(address), snapshotSize))
		return false;
	const uint8* ram = memory_getPointerFromPhysicalOffset(address);
	bool watchPresent = bound.watch != nullptr;
	bool watchCovered = false;
	bool watchClean = false;
#if defined(__ANDROID__)
	if (bound.watch)
	{
		const auto& watch = *bound.watch;
		if (watch.hostPageSize != 0 && (uintptr_t)ram >= watch.hostBase)
		{
			const uint64_t offset = (uint64_t)((uintptr_t)ram - watch.hostBase);
			const uint64_t covered = (uint64_t)watch.epochs.size() * watch.hostPageSize;
			watchCovered = (offset + snapshotSize <= covered);
			watchClean = watchCovered && WyFastWatchAllClean(watch, (uintptr_t)ram, snapshotSize);
		}
	}
#endif
	const auto check = WyVtxDirtyPolicy::CheckSnapshotRange(true, snapshotSize, fixedBufferSize,
		streamout, !streamout, watchPresent, watchCovered, watchClean);
	if (check != WyVtxDirtyPolicy::SnapshotCheck::Ok)
		return false;
	if (WyVtxDirtyDiagEnabled() && !WyFastSnapshotEqualsRam(bound.data.get(), ram, snapshotSize))
	{
		performanceMonitor.vtxFastUnsafe++;
		static std::atomic<uint32> logged{0};
		if (logged.fetch_add(1, std::memory_order_relaxed) < 6)
			cemuLog_log(LogType::Force, "WySnap VtxDirty: draw fast watch/memcmp disagree addr={:08x} size={} fixed={} slot={}",
				address, snapshotSize, fixedBufferSize, index);
		// Force byte truth: clear the unproven bound snapshot so the fallback path reads RAM.
		s_wyBoundAttribSnapshots[index] = {};
		return false;
	}
	cacheOffsetOut = cacheOffset;
	return true;
}

bool LatteBufferCache_WyBindFromSnapshot(uint32 index, MPTR address, uint32 lookupRangeSize, uint32* bindOffsetOut)
{
	if (WyPerf_AttribSnapOffEnabled())
		return false; // OE396 S1(c): snapshot path disabled, caller uses LatteBufferCache_retrieveDataInCache
	const bool l_wyStageTiming = WyPerf_StageTimingEnabled();
	const uint64 start = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;
	if (index >= s_wyBoundAttribSnapshots.size() || s_wyBoundAttribSnapshots[index].address != address ||
		!s_wyBoundAttribSnapshots[index].data)
	{
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: attribute has no matching command snapshot; falling back to RAM");
		performanceMonitor.wySnapMissCnt++;
		if (l_wyStageTiming)
			performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
		return false;
	}
	const auto& snapshot = s_wyBoundAttribSnapshots[index].data;
	const uint32 size = (uint32)snapshot->size;
	const uint32 l_reqSize = std::max(size, lookupRangeSize);
	// Validate the 32-bit address range before reserve/upload so an overflowing address+size
	// cannot wrap LatteBufferCache_reserveRange's aligned end calculation.
	if (l_reqSize == 0 || (uint64)address + (uint64)l_reqSize + (uint64)CACHE_PAGE_SIZE_M1 > 0xFFFFFFFFull)
		return false;
	// G-2B Round 6: O(1) direct-mapped L1 hit avoids s_wyGpuAttribSnapshots hash lookup on reuse (~1400/f).
	const uint32 l_gSlot = ((address >> 6) ^ (address >> 14)) & (kWyGpuSnapL1Size - 1u);
	WyGpuSnapL1Entry& l_ge = s_wyGpuSnapL1[l_gSlot];
	if (l_ge.topoGen == g_wyBufCacheTopoGen && l_ge.gpuGen == s_wyGpuSnapL1Gen &&
		l_ge.address == address && l_ge.uploadedRaw == snapshot.get() &&
		l_ge.uploadedGen == g_wyRingGenSerial && l_ge.snapSize >= l_reqSize && l_ge.range && l_ge.range->isRAMOnly())
	{
		l_ge.range->flagInUse();
		performanceMonitor.wySnapReuseCnt++;
		*bindOffsetOut = l_ge.offset;
		if (l_wyStageTiming)
			performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
		return true;
	}
	auto range = LatteBufferCache_reserveRange(address, l_reqSize);
	range->flagInUse();
	const uint32 offset = range->getBufferOffset(address);
	auto gpuIt = s_wyGpuAttribSnapshots.find(address);
	if (gpuIt == s_wyGpuAttribSnapshots.end())
	{
		if (s_wyGpuAttribSnapshots.size() >= 512)
		{
			auto victim = std::find_if(s_wyGpuAttribSnapshots.begin(), s_wyGpuAttribSnapshots.end(),
				[](const auto& entry) { return !entry.second.valid; });
			if (victim == s_wyGpuAttribSnapshots.end())
				victim = s_wyGpuAttribSnapshots.begin();
			if (victim->second.valid)
				s_wyGpuAttribIntervals.erase(victim->second.interval);
			s_wyGpuAttribSnapshots.erase(victim);
			++s_wyGpuSnapL1Gen;
		}
		gpuIt = s_wyGpuAttribSnapshots.try_emplace(address).first;
	}
	auto& gpu = gpuIt->second;
	if (!range->isRAMOnly())
	{
		performanceMonitor.wySnapRamCnt++;
		range->checkAndSyncModificationsIfChrononChanged(address, size);
		if (gpu.valid)
		{
			s_wyGpuAttribIntervals.erase(gpu.interval);
			++s_wyGpuSnapL1Gen;
		}
		gpu.valid = false;
		*bindOffsetOut = offset;
		if (l_wyStageTiming)
			performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
		return true;
	}

	if (gpu.valid && gpu.offset == offset && gpu.uploaded == snapshot && gpu.uploadedGen == g_wyRingGenSerial)
	{
		l_ge.topoGen = g_wyBufCacheTopoGen;
		l_ge.gpuGen = s_wyGpuSnapL1Gen;
		l_ge.address = address;
		l_ge.offset = offset;
		l_ge.uploadedGen = g_wyRingGenSerial;
		l_ge.snapSize = l_reqSize;
		l_ge.uploadedRaw = snapshot.get();
		l_ge.range = range;
		performanceMonitor.wySnapReuseCnt++;
		*bindOffsetOut = offset;
		if (l_wyStageTiming)
			performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
		return true;
	}

	// OE373: 始终把整张快照作为一条连续 ring 上传记录（不写快照之外的字节）。
	// 旧实现只在页变化时上传变化页，导致 binding 区间横跨“旧完整记录+新局部记录”无法解析，
	// wyRingResolve 失败进而 spill / 打断 render pass。快照本身已在 CPU 内存，整段重传成本很小。
	static thread_local std::vector<Renderer::BufferCacheUploadPart> parts;
	parts.clear();
	for (size_t i = 0; i < snapshot->pageCount(); ++i)
	{
		const size_t pageOffset = i * WyAttribSnapshot::PageSize;
		const uint32 length = (uint32)std::min(WyAttribSnapshot::PageSize, snapshot->size - pageOffset);
		parts.push_back({snapshot->page(i)->bytes.data(), length});
	}
	performanceMonitor.wySnapUploadCnt++;
	performanceMonitor.wySnapUploadBytes += size;
	performanceMonitor.wySnapUploadFullCnt++;
	performanceMonitor.wyUpSite[5]++;
	performanceMonitor.wyCurSite = 5;
	LatteBufferCache_WyInvalidateGpuSnapshotWrites(offset, size, address);
	g_renderer->bufferCache_uploadParts(parts, offset);
	// The range was validated to fit in 32-bit guest space before reserve/upload above.
	const MPTR l_snapshotEnd = (MPTR)(address + size);
	range->markSnapshotDirty(address, l_snapshotEnd);
	if (gpu.valid)
		s_wyGpuAttribIntervals.erase(gpu.interval);
	gpu.interval = s_wyGpuAttribIntervals.emplace(offset, address);
	if (size > s_wyGpuAttribMaxInsertedSize)
		s_wyGpuAttribMaxInsertedSize = size; // OE390 / G-2B R6: monotonic since clear; bounds invalidate lower_bound scan
	gpu.uploaded = snapshot;
	gpu.uploadedGen = g_wyRingGenSerial;
	gpu.offset = offset;
	gpu.valid = true;
	l_ge.topoGen = g_wyBufCacheTopoGen;
	l_ge.gpuGen = s_wyGpuSnapL1Gen;
	l_ge.address = address;
	l_ge.offset = offset;
	l_ge.uploadedGen = g_wyRingGenSerial;
	l_ge.snapSize = l_reqSize;
	l_ge.uploadedRaw = snapshot.get();
	l_ge.range = range;
	*bindOffsetOut = offset;
	if (l_wyStageTiming)
		performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
	return true;
}
