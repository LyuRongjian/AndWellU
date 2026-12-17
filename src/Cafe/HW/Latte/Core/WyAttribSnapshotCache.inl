struct WyPendingAttribSnapshot
{
	MPTR address;
	WyAttribSnapshot::Ref data;
	uint32 index{};
	uint32 stride{};
	const void* command{};
	uint64 epoch{};
};

struct WyGpuAttribSnapshot
{
	WyAttribSnapshot::Ref uploaded;
	uint32 offset{};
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
static std::map<uintptr_t, WyPendingAttribSnapshot> s_wyRecordedAttribSnapshots;
static uint64 s_wyRecordedAttribBytes = 0;

void LatteBufferCache_WyInvalidateGpuSnapshotWrites(uint32 offset, uint32 size, MPTR exceptAddress)
{
	if (!size)
		return;
	const uint64 end = (uint64)offset + size;
	// No captured interval can start farther back than the maximum snapshot size.
	const uint32 first = offset > WyMaxAttribSnapshotSize ? offset - WyMaxAttribSnapshotSize : 0;
	auto it = s_wyGpuAttribIntervals.lower_bound(first);
	while (it != s_wyGpuAttribIntervals.end() && it->first < end)
	{
		auto& gpu = s_wyGpuAttribSnapshots.at(it->second);
		if (it->second != exceptAddress && offset < (uint64)gpu.offset + gpu.uploaded->size)
		{
			gpu.valid = false;
			it = s_wyGpuAttribIntervals.erase(it);
		}
		else
			++it;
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
}

uint64 LatteBufferCache_WyCaptureAttribSnapshot(MPTR address, const void* data, uint32 size, uint32 index, uint32 stride, const void* command)
{
	if (address == MPTR_NULL || data == nullptr || command == nullptr || index >= 16 || size == 0 || size > WyMaxAttribSnapshotSize)
	{
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: unsupported capture; falling back to RAM");
		return 0;
	}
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
	auto token = LatteBufferCache_WyCaptureAttribSnapshot(address, data, size, index, stride, command);
	if (!token)
		return;
	auto snapshot = WyTakePendingAttribSnapshot(token);
	if (!snapshot.data)
	{
		cemuLog_log(LogType::Force, "WySnap: recorded snapshot unavailable; falling back to RAM");
		return;
	}
	decltype(s_wyRecordedAttribSnapshots) oldRecorded;
	WyAttribSnapshot::Ref oldData;
	s_wyAttribSnapshotLock.lock();
	if (snapshot.epoch != s_wyAttribEpoch)
	{
		s_wyAttribSnapshotLock.unlock();
		cemuLog_log(LogType::Force, "WySnap: recording crossed cache reset; falling back to RAM");
		return;
	}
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
	s_wyRecordedAttribSnapshots.emplace((uintptr_t)command, std::move(snapshot));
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
	if (index >= s_wyBoundAttribSnapshots.size())
		return;
	WyPendingAttribSnapshot snapshot{};
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyRecordedAttribSnapshots.find((uintptr_t)command);
	if (it != s_wyRecordedAttribSnapshots.end())
		snapshot = it->second;
	s_wyAttribSnapshotLock.unlock();
	if (!snapshot.data)
		return;
	if (snapshot.index != index || snapshot.address != address || snapshot.data->size != size || snapshot.stride != stride)
	{
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: recorded command changed; falling back to RAM");
		return;
	}
	if (!memory_isAddressRangeAccessible(memory_physicalToVirtual(address), size))
	{
		cemuLog_log(LogType::Force, "WySnap: recorded attribute memory is inaccessible");
		return;
	}
	const auto* ram = memory_getPointerFromPhysicalOffset(address);
	for (size_t i = 0; i < snapshot.data->pageCount(); ++i)
	{
		const size_t offset = i * WyAttribSnapshot::PageSize;
		const size_t length = std::min(WyAttribSnapshot::PageSize, snapshot.data->size - offset);
		if (std::memcmp(snapshot.data->page(i)->bytes.data(), ram + offset, length) != 0)
		{
			static std::atomic<bool> logged{false};
			if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
				cemuLog_log(LogType::Force, "WySnap: recorded snapshot changed in RAM; falling back to RAM");
			return;
		}
	}
	s_wyBoundAttribSnapshots[index] = std::move(snapshot);
}

bool LatteBufferCache_WyBindFromSnapshot(uint32 index, MPTR address, uint32 lookupRangeSize, uint32* bindOffsetOut)
{
	const uint64 start = PPCTimer_getRawTsc();
	if (index >= s_wyBoundAttribSnapshots.size() || s_wyBoundAttribSnapshots[index].address != address ||
		!s_wyBoundAttribSnapshots[index].data)
	{
		static std::atomic<bool> logged{false};
		if (!logged.load(std::memory_order_relaxed) && !logged.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "WySnap: attribute has no matching command snapshot; falling back to RAM");
		performanceMonitor.wySnapMissCnt++;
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
		performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
		return true;
	}

	const bool partial = gpu.valid && gpu.offset == offset && gpu.uploaded->size == snapshot->size;
	if (partial && gpu.uploaded == snapshot)
	{
		performanceMonitor.wySnapReuseCnt++;
		*bindOffsetOut = offset;
		performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
		return true;
	}

	static thread_local std::vector<Renderer::BufferCacheUploadPart> parts;
	size_t i = 0;
	while (i < snapshot->pageCount())
	{
		if (partial && gpu.uploaded->page(i) == snapshot->page(i))
		{
			++i;
			continue;
		}
		const size_t first = i;
		parts.clear();
		uint32 bytes = 0;
		while (i < snapshot->pageCount() && (!partial || gpu.uploaded->page(i) != snapshot->page(i)))
		{
			const size_t pageOffset = i * WyAttribSnapshot::PageSize;
			const uint32 length = (uint32)std::min(WyAttribSnapshot::PageSize, snapshot->size - pageOffset);
			parts.push_back({snapshot->page(i)->bytes.data(), length});
			bytes += length;
			++i;
		}
		performanceMonitor.wySnapUploadCnt++;
		performanceMonitor.wySnapUploadBytes += bytes;
		if (!partial)
			performanceMonitor.wySnapUploadFullCnt++;
		performanceMonitor.wyUpSite[partial ? 4 : 5]++;
		performanceMonitor.wyCurSite = partial ? 4 : 5;
		LatteBufferCache_WyInvalidateGpuSnapshotWrites(offset + (uint32)(first * WyAttribSnapshot::PageSize), bytes, address);
		g_renderer->bufferCache_uploadParts(parts, offset + (uint32)(first * WyAttribSnapshot::PageSize));
	}
	if (!partial)
	{
		if (gpu.valid)
			s_wyGpuAttribIntervals.erase(gpu.interval);
		gpu.interval = s_wyGpuAttribIntervals.emplace(offset, address);
	}
	gpu.uploaded = snapshot;
	gpu.offset = offset;
	gpu.valid = true;
	*bindOffsetOut = offset;
	performanceMonitor.dcSubStageNs[17] += PPCTimer_getRawTsc() - start;
	return true;
}
