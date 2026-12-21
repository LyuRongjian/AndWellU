struct WyPendingAttribSnapshot
{
	MPTR address;
	WyAttribSnapshot::Ref data;
	uint32 index{};
	uint32 stride{};
	const void* command{};
	uint64 epoch{};
};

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
static std::unordered_map<MPTR, WyGpuAttribSnapshot> s_wyGpuAttribSnapshots;
static std::multimap<uint32, MPTR> s_wyGpuAttribIntervals;
// OE390: historical max snapshot size inserted since the interval table was last empty/cleared.
// Initialized to 0 because both statics start empty; only insertion site below updates it; deletes do not shrink.
static uint32 s_wyGpuAttribMaxInsertedSize = 0;
static std::map<uintptr_t, WyPendingAttribSnapshot> s_wyRecordedAttribSnapshots;
static uint64 s_wyRecordedAttribBytes = 0;

void LatteBufferCache_WyInvalidateGpuSnapshotWrites(uint32 offset, uint32 size, MPTR exceptAddress)
{
	const bool l_wyScanDiag = WySnapScanDiagEnabled(); // OE389: opt-in read-only scan stats
	if (!size)
	{
		if (l_wyScanDiag)
		{
			performanceMonitor.wySnapScanCall++;
			performanceMonitor.wySnapScanSize0++;
		}
		return;
	}
	const uint64 end = (uint64)offset + size;
	// No captured interval can start farther back than the maximum snapshot size.
	const uint32 first = offset > WyMaxAttribSnapshotSize ? offset - WyMaxAttribSnapshotSize : 0;
	uint32 l_wyShadowFirst = 0;
	if (l_wyScanDiag)
	{
		const uint32 l_wyShadowBound = std::min<uint32>(s_wyGpuAttribMaxInsertedSize, WyMaxAttribSnapshotSize);
		l_wyShadowFirst = offset > l_wyShadowBound ? offset - l_wyShadowBound : 0;
		if (l_wyShadowBound > performanceMonitor.wySnapShadowBoundMax)
			performanceMonitor.wySnapShadowBoundMax = l_wyShadowBound;
	}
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
	decltype(s_wyRecordedAttribSnapshots) oldRecorded;
	s_wyAttribSnapshotLock.lock();
	oldSnapshots.swap(s_wyAttribSnapshots);
	oldPending.swap(s_wyPendingAttribSnapshots);
	oldRefs.swap(s_wyPendingSnapshotRefs);
	oldOrder.swap(s_wyPendingAttribOrder);
	oldRecorded.swap(s_wyRecordedAttribSnapshots);
	s_wyPendingAttribBytes = 0;
	s_wyRecordedAttribBytes = 0;
	++s_wyAttribEpoch;
	s_wyAttribSnapshotLock.unlock();
	s_wyBoundAttribSnapshots = {};
	s_wyGpuAttribIntervals.clear();
	s_wyGpuAttribSnapshots.clear();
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

uint64 LatteBufferCache_WyCaptureAttribSnapshot(MPTR address, const void* data, uint32 size, uint32 index, uint32 stride, const void* command)
{
	if (!WyAttribSnapshotInputValid(address, data, size, index, command))
		return 0;
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyAttribSnapshots.find(address);
	auto previous = it == s_wyAttribSnapshots.end() ? WyAttribSnapshot::Ref{} : it->second;
	const uint64 epoch = s_wyAttribEpoch;
	s_wyAttribSnapshotLock.unlock();
	auto snapshot = WyAttribSnapshot::Capture(previous, data, size);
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
	const uint64 begin = registerOffset;
	const uint64 end = begin + registerCount;
	for (uint32 i = 0; i < s_wyBoundAttribSnapshots.size(); ++i)
	{
		const uint32 slot = 0x8c0 + i * 7;
		if (begin < slot + 7 && end > slot)
			s_wyBoundAttribSnapshots[i] = {};
	}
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
	if (!WyAttribSnapshotInputValid(address, data, size, index, command))
		return;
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
	decltype(s_wyAttribSnapshots) oldSnapshots;
	decltype(s_wyRecordedAttribSnapshots) oldRecorded;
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
	auto it = s_wyRecordedAttribSnapshots.find((uintptr_t)command);
	if (it != s_wyRecordedAttribSnapshots.end())
	{
		s_wyRecordedAttribBytes -= it->second.data->size;
		oldData = std::move(it->second.data);
		s_wyRecordedAttribSnapshots.erase(it);
	}
	bool cleared = false;
	if (s_wyRecordedAttribSnapshots.size() >= 4096 || s_wyRecordedAttribBytes + size > 256 * 1024 * 1024)
	{
		oldRecorded.swap(s_wyRecordedAttribSnapshots);
		s_wyRecordedAttribBytes = 0;
		cleared = true;
	}
	s_wyRecordedAttribSnapshots.emplace((uintptr_t)command, WyPendingAttribSnapshot{address, std::move(snapshot), index, stride, command, epoch});
	s_wyRecordedAttribBytes += size;
	s_wyAttribSnapshotLock.unlock();
	if (cleared)
		cemuLog_log(LogType::Force, "WySnap: recorded snapshot limit reached; falling back to RAM");
}

void LatteBufferCache_WyForgetRecordedSnapshots(const void* start, uint32 size)
{
	const uintptr_t begin = (uintptr_t)start;
	const uintptr_t end = begin + size;
	if (!start || end < begin)
	{
		cemuLog_log(LogType::Force, "WySnap: invalid display list range");
		return;
	}
	std::vector<WyAttribSnapshot::Ref> oldData;
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyRecordedAttribSnapshots.lower_bound(begin);
	while (it != s_wyRecordedAttribSnapshots.end() && it->first < end)
	{
		s_wyRecordedAttribBytes -= it->second.data->size;
		oldData.push_back(std::move(it->second.data));
		it = s_wyRecordedAttribSnapshots.erase(it);
	}
	s_wyAttribSnapshotLock.unlock();
}

void LatteBufferCache_WyCopyRecordedSnapshots(const void* source, const void* destination, uint32 size)
{
	const uintptr_t begin = (uintptr_t)source, target = (uintptr_t)destination;
	const uintptr_t end = begin + size, targetEnd = target + size;
	if (!source || !destination || end < begin || targetEnd < target)
	{
		cemuLog_log(LogType::Force, "WySnap: invalid display list copy range");
		return;
	}
	std::vector<std::pair<uintptr_t, WyPendingAttribSnapshot>> copies;
	std::vector<WyAttribSnapshot::Ref> oldData;
	decltype(s_wyRecordedAttribSnapshots) oldRecorded;
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyRecordedAttribSnapshots.lower_bound(begin);
	while (it != s_wyRecordedAttribSnapshots.end() && it->first < end)
	{
		auto snapshot = it->second;
		snapshot.command = (const void*)(target + (it->first - begin));
		copies.emplace_back((uintptr_t)snapshot.command, std::move(snapshot));
		++it;
	}
	it = s_wyRecordedAttribSnapshots.lower_bound(target);
	while (it != s_wyRecordedAttribSnapshots.end() && it->first < targetEnd)
	{
		s_wyRecordedAttribBytes -= it->second.data->size;
		oldData.push_back(std::move(it->second.data));
		it = s_wyRecordedAttribSnapshots.erase(it);
	}
	uint64 extra = 0;
	for (const auto& copy : copies)
		extra += copy.second.data->size;
	bool cleared = false;
	if (s_wyRecordedAttribSnapshots.size() + copies.size() > 4096 ||
		s_wyRecordedAttribBytes + extra > 256 * 1024 * 1024)
	{
		oldRecorded.swap(s_wyRecordedAttribSnapshots);
		s_wyRecordedAttribBytes = 0;
		cleared = true;
	}
	for (auto& copy : copies)
	{
		s_wyRecordedAttribBytes += copy.second.data->size;
		s_wyRecordedAttribSnapshots.emplace(copy.first, std::move(copy.second));
	}
	s_wyAttribSnapshotLock.unlock();
	if (cleared)
		cemuLog_log(LogType::Force, "WySnap: recorded snapshot limit reached; falling back to RAM");
}

void LatteBufferCache_WyTryRecordedSnapshot(uint32 index, const void* command, MPTR address, uint32 size, uint32 stride)
{
	const bool l_wyDiag = WySnapCmpDiagEnabled(); // OE381s: opt-in stats, no extra comparisons/timers
	if (l_wyDiag)
		performanceMonitor.wySnapCmpCall++;
	if (index >= s_wyBoundAttribSnapshots.size())
	{
		if (l_wyDiag)
			performanceMonitor.wySnapCmpNoSnap++;
		return;
	}
	WyPendingAttribSnapshot snapshot{};
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyRecordedAttribSnapshots.find((uintptr_t)command);
	if (it != s_wyRecordedAttribSnapshots.end())
		snapshot = it->second;
	s_wyAttribSnapshotLock.unlock();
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
	if (!memory_isAddressRangeAccessible(memory_physicalToVirtual(address), size))
	{
		if (l_wyDiag)
			performanceMonitor.wySnapCmpInacc++;
		cemuLog_log(LogType::Force, "WySnap: recorded attribute memory is inaccessible");
		return;
	}
	const auto* ram = memory_getPointerFromPhysicalOffset(address);
	const int l_wySzBkt = (size <= 4096) ? 0 : (size <= 16384) ? 1 : (size <= 65536) ? 2 : (size <= 262144) ? 3 : 4;
	const size_t l_wyPageCount = snapshot.data->pageCount();
	const WyAttribSnapshot::Data* l_wyData = snapshot.data.get();
	if (WySnapRunCompareEnabled()) // OE381t: opt-in merged contiguous-page exact compare
	{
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
			if (std::memcmp(l_wyPageBytes.data(), ram + offset, length) != 0)
			{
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
		s_wyBoundAttribSnapshots[index] = std::move(snapshot);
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
	s_wyBoundAttribSnapshots[index] = std::move(snapshot);
}

bool LatteBufferCache_WyBindFromSnapshot(uint32 index, MPTR address, uint32 lookupRangeSize, uint32* bindOffsetOut)
{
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
	auto range = LatteBufferCache_reserveRange(address, std::max(size, lookupRangeSize));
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
		}
		gpuIt = s_wyGpuAttribSnapshots.try_emplace(address).first;
	}
	auto& gpu = gpuIt->second;
	if (!range->isRAMOnly())
	{
		performanceMonitor.wySnapRamCnt++;
		range->checkAndSyncModificationsIfChrononChanged(address, size);
		if (gpu.valid)
			s_wyGpuAttribIntervals.erase(gpu.interval);
		gpu.valid = false;
		*bindOffsetOut = offset;
		if (l_wyStageTiming)
			performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
		return true;
	}

	if (gpu.valid && gpu.offset == offset && gpu.uploaded == snapshot && gpu.uploadedGen == g_wyRingGenSerial)
	{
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
	if (gpu.valid)
		s_wyGpuAttribIntervals.erase(gpu.interval);
	gpu.interval = s_wyGpuAttribIntervals.emplace(offset, address);
	if (WySnapScanDiagEnabled() && size > s_wyGpuAttribMaxInsertedSize)
		s_wyGpuAttribMaxInsertedSize = size; // OE390: monotonic since clear; never shrinks on erase
	gpu.uploaded = snapshot;
	gpu.uploadedGen = g_wyRingGenSerial;
	gpu.offset = offset;
	gpu.valid = true;
	*bindOffsetOut = offset;
	if (l_wyStageTiming)
		performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
	return true;
}
