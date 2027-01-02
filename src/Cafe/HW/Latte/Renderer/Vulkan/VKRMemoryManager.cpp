#include "Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyBcGpu.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include <imgui.h>
#include <atomic>

// AndWellU: live counters for dedicated image allocations (diagnostics only)
static std::atomic<uint64> s_wyDedicatedBytes{ 0 };
static std::atomic<uint32> s_wyDedicatedCount{ 0 };

/* VKRSynchronizedMemoryBuffer */

VKRSynchronizedRingAllocator::~VKRSynchronizedRingAllocator()
{
	for(auto& buf : m_buffers)
	{
		m_vkrMemMgr->DeleteBuffer(buf.vk_buffer, buf.vk_mem);
	}
}

void VKRSynchronizedRingAllocator::addUploadBufferSyncPoint(AllocatorBuffer_t& buffer, uint32 offset)
{
	auto cmdBufferId = m_vkr->GetCurrentCommandBufferId();
	if (cmdBufferId == buffer.lastSyncpointCmdBufferId)
		return;
	buffer.lastSyncpointCmdBufferId = cmdBufferId;
	buffer.queue_syncPoints.emplace(cmdBufferId, offset);
}

bool VKRSynchronizedRingAllocator::allocateAdditionalUploadBuffer(uint32 sizeRequiredForAlloc)
{
	// calculate buffer size, should be a multiple of bufferAllocSize that is at least as large as sizeRequiredForAlloc
	uint32 bufferAllocSize = m_minimumBufferAllocSize;
	while (bufferAllocSize < sizeRequiredForAlloc)
		bufferAllocSize += m_minimumBufferAllocSize;

	AllocatorBuffer_t newBuffer{};
	newBuffer.writeIndex = 0;
	newBuffer.basePtr = nullptr;
	const auto l_t0 = std::chrono::steady_clock::now();
	bool l_created = false;
	if (m_bufferType == VKR_BUFFER_TYPE::STAGING)
	{
		VkBufferUsageFlags stUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		if (WyBcGpu::IsEnabled())
			stUsage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		l_created = m_vkrMemMgr->CreateBuffer(bufferAllocSize, stUsage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, newBuffer.vk_buffer, newBuffer.vk_mem);
	}
	else if (m_bufferType == VKR_BUFFER_TYPE::INDEX)
		l_created = m_vkrMemMgr->CreateBuffer(bufferAllocSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, newBuffer.vk_buffer, newBuffer.vk_mem);
	else if (m_bufferType == VKR_BUFFER_TYPE::STRIDE)
		l_created = m_vkrMemMgr->CreateBuffer(bufferAllocSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, newBuffer.vk_buffer, newBuffer.vk_mem);
	else
		cemu_assert_debug(false);
	if (!l_created)
	{
		cemuLog_log(LogType::Force, "VKRSynchronizedRingAllocator: CreateBuffer failed (type={} size={})", (uint32)m_bufferType, bufferAllocSize);
		return false;
	}

	void* bufferPtr = nullptr;
	const VkResult l_mapResult = vkMapMemory(m_vkr->GetLogicalDevice(), newBuffer.vk_mem, 0, VK_WHOLE_SIZE, 0, &bufferPtr);
	if (l_mapResult != VK_SUCCESS || bufferPtr == nullptr)
	{
		cemuLog_log(LogType::Force, "VKRSynchronizedRingAllocator: vkMapMemory failed (type={} size={} result={})", (uint32)m_bufferType, bufferAllocSize, (sint32)l_mapResult);
		m_vkrMemMgr->DeleteBuffer(newBuffer.vk_buffer, newBuffer.vk_mem);
		return false;
	}
	newBuffer.basePtr = (uint8*)bufferPtr;
	newBuffer.size = bufferAllocSize;
	newBuffer.index = (uint32)m_buffers.size();
	m_buffers.push_back(newBuffer);
	const double l_allocMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_t0).count();
	if (l_allocMs >= 1.0)
		cemuLog_log(LogType::Force, "[STAGINGALLOC] type={} idx={} sizeMB={} took={:.2f}ms", (uint32)m_bufferType, newBuffer.index, bufferAllocSize / (1024u * 1024u), l_allocMs);
	return true;
}

size_t VKRSynchronizedRingAllocator::GetReservedBytes() const
{
	size_t l_reserved = 0;
	for (const auto& itr : m_buffers)
		l_reserved += itr.size;
	return l_reserved;
}

bool VKRSynchronizedRingAllocator::CanAllocateWithinBudget(uint32 size, uint32 alignment) const
{
	if (m_bufferType != VKR_BUFFER_TYPE::STAGING)
		return true;
	if (alignment < 128)
		alignment = 128;
	size = (size + 127) & ~127u;
	for (const auto& itr : m_buffers)
	{
		const uint32 alignmentPadding = (alignment - (itr.writeIndex % alignment)) % alignment;
		uint32 distanceToSyncPoint;
		if (!itr.queue_syncPoints.empty())
		{
			if (itr.queue_syncPoints.front().offset < itr.writeIndex)
				distanceToSyncPoint = 0xFFFFFFFFu;
			else
				distanceToSyncPoint = itr.queue_syncPoints.front().offset - itr.writeIndex;
		}
		else
			distanceToSyncPoint = 0xFFFFFFFFu;
		uint32 spaceNeeded = alignmentPadding + size;
		if (spaceNeeded <= distanceToSyncPoint)
		{
			if ((itr.writeIndex + spaceNeeded) <= itr.size)
				return true;
			if (!itr.queue_syncPoints.empty() && size <= itr.queue_syncPoints.front().offset)
				return true;
			if (itr.queue_syncPoints.empty() && size <= itr.size)
				return true;
		}
	}
	uint32 l_nextSize = m_minimumBufferAllocSize;
	while (l_nextSize < size)
		l_nextSize += m_minimumBufferAllocSize;
	return GetReservedBytes() + l_nextSize <= kStagingBudgetBytes;
}

VKRSynchronizedRingAllocator::AllocatorReservation_t VKRSynchronizedRingAllocator::AllocateBufferMemory(uint32 size, uint32 alignment)
{
	if (alignment < 128)
		alignment = 128;
	size = (size + 127) & ~127;

	// Staging budget: 4 x 32MB = 128MB fixed reservation ceiling. Completed command
	// buffers are retired before growing; the allocator never submits by itself and
	// never grows past the ceiling. The safe-boundary coordinator in VulkanRenderer
	// rotates the command buffer when a request no longer fits.
	uint32 l_reclaimAttempts = 0;
	bool l_didNonBlockPoll = false;
	for (;;)
	{
		for (auto& itr : m_buffers)
		{
			// align pointer
			uint32 alignmentPadding = (alignment - (itr.writeIndex % alignment)) % alignment;
			uint32 distanceToSyncPoint;
			if (!itr.queue_syncPoints.empty())
			{
				if (itr.queue_syncPoints.front().offset < itr.writeIndex)
					distanceToSyncPoint = 0xFFFFFFFF;
				else
					distanceToSyncPoint = itr.queue_syncPoints.front().offset - itr.writeIndex;
			}
			else
				distanceToSyncPoint = 0xFFFFFFFF;
			uint32 spaceNeeded = alignmentPadding + size;
			if (spaceNeeded > distanceToSyncPoint)
				continue; // not enough space in current buffer
			if ((itr.writeIndex + spaceNeeded) > itr.size)
			{
				// wrap-around
				spaceNeeded = size;
				alignmentPadding = 0;
				// check if there is enough space in current buffer after wrap-around
				if (!itr.queue_syncPoints.empty())
				{
					distanceToSyncPoint = itr.queue_syncPoints.front().offset - 0;
					if (spaceNeeded > distanceToSyncPoint)
						continue;
				}
				else if (spaceNeeded > itr.size)
					continue;
				itr.writeIndex = 0;
			}
			addUploadBufferSyncPoint(itr, itr.writeIndex);
			itr.writeIndex += alignmentPadding;
			uint32 offset = itr.writeIndex;
			itr.writeIndex += size;
			itr.cleanupCounter = 0;
			VKRSynchronizedRingAllocator::AllocatorReservation_t res{};
			res.vkBuffer = itr.vk_buffer;
			res.vkMem = itr.vk_mem;
			res.memPtr = itr.basePtr + offset;
			res.bufferOffset = offset;
			res.size = size;
			res.bufferIndex = itr.index;
			updatePeakUsage();
			return res;
		}

		if (m_bufferType == VKR_BUFFER_TYPE::STAGING && m_buffers.size() > 0 &&
			!l_didNonBlockPoll && !m_inBudgetReclaim)
		{
			// Non-blocking fence poll before growing the STAGING ring: reuse any already-finished
			// 32MB chunk in 0ms instead of synchronously calling vkAllocateMemory(32MB).
			l_didNonBlockPoll = true;
			m_inBudgetReclaim = true;
			m_vkr->ProcessFinishedCommandBuffers();
			m_inBudgetReclaim = false;
			continue;
		}
		if (m_bufferType == VKR_BUFFER_TYPE::STAGING && m_buffers.size() > 1 &&
			l_reclaimAttempts < 8 && !m_inBudgetReclaim)
		{
			const size_t l_reserved = GetReservedBytes();
			uint32 l_nextSize = m_minimumBufferAllocSize;
			while (l_nextSize < size)
				l_nextSize += m_minimumBufferAllocSize;
			if (l_reserved + l_nextSize > kStagingBudgetBytes)
			{
				m_inBudgetReclaim = true;
				const bool l_retired = m_vkr->WyReclaimStagingBudget();
				m_inBudgetReclaim = false;
				l_reclaimAttempts++;
				if (l_retired)
				{
					m_budgetReclaimCount++;
					continue; // rescan all buffers after a fence retired
				}
			}
		}
		break;
	}

	if (m_bufferType == VKR_BUFFER_TYPE::STAGING)
	{
		uint32 l_nextSize = m_minimumBufferAllocSize;
		while (l_nextSize < size)
			l_nextSize += m_minimumBufferAllocSize;
		if (GetReservedBytes() + l_nextSize > kStagingBudgetBytes)
		{
			m_budgetRejectCount++;
			return VKRSynchronizedRingAllocator::AllocatorReservation_t{};
		}
	}

	// Allocate a fresh buffer and hand out its beginning directly (avoid recursing back into
	// the budget check right after growing).
	if (!allocateAdditionalUploadBuffer(size))
	{
		m_budgetRejectCount++;
		return VKRSynchronizedRingAllocator::AllocatorReservation_t{};
	}
	AllocatorBuffer_t& l_newBuffer = m_buffers.back();
	addUploadBufferSyncPoint(l_newBuffer, 0);
	l_newBuffer.writeIndex = size;
	l_newBuffer.cleanupCounter = 0;
	VKRSynchronizedRingAllocator::AllocatorReservation_t l_res;
	l_res.vkBuffer = l_newBuffer.vk_buffer;
	l_res.vkMem = l_newBuffer.vk_mem;
	l_res.memPtr = l_newBuffer.basePtr;
	l_res.bufferOffset = 0;
	l_res.size = size;
	l_res.bufferIndex = l_newBuffer.index;
	updatePeakUsage();
	return l_res;
}

void VKRSynchronizedRingAllocator::FlushReservation(AllocatorReservation_t& uploadReservation)
{
	cemu_assert_debug(m_bufferType == VKR_BUFFER_TYPE::STAGING); // only the staging buffer isn't coherent
	// todo - use nonCoherentAtomSize for flush size (instead of hardcoded constant)
	VkMappedMemoryRange flushedRange{};
	flushedRange.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
	flushedRange.memory = uploadReservation.vkMem;
	flushedRange.offset = uploadReservation.bufferOffset;
	flushedRange.size = uploadReservation.size;
	vkFlushMappedMemoryRanges(m_vkr->GetLogicalDevice(), 1, &flushedRange);
}

void VKRSynchronizedRingAllocator::CleanupBuffer(uint64 latestFinishedCommandBufferId)
{
	// ProcessFinishedCommandBuffers calls this with the id of the command buffer whose fence
	// just signaled (ids are dense and monotonic). Any sync point with id <= that fence is
	// already complete and its ring space is safe to reuse immediately. The old "-1 / strict >"
	// cushion retained every ring for two extra command buffers, which under staging pressure
	// forced the allocator to keep growing while completed memory sat unreachable.
	for (auto& itr : m_buffers)
	{
		while (!itr.queue_syncPoints.empty() && latestFinishedCommandBufferId >= itr.queue_syncPoints.front().commandBufferId)
		{
			itr.queue_syncPoints.pop();
		}
		if (itr.queue_syncPoints.empty())
			itr.cleanupCounter++;
	}

	// Release idle trailing buffers promptly while keeping up to 6 STAGING buffers (192 MB,
	// matching kStagingBudgetBytes) warm so bursts of streamed textures after brief steady
	// intervals do not repeatedly unmap, re-allocate, and soft-fault 32 MB ring chunks.
	const size_t l_keepBuffers = (m_bufferType == VKR_BUFFER_TYPE::STAGING) ? 6 : 1;
	while (m_buffers.size() > l_keepBuffers)
	{
		auto& lastBuffer = m_buffers.back();
		if (!lastBuffer.queue_syncPoints.empty() || lastBuffer.cleanupCounter < 60)
			break;
		vkUnmapMemory(m_vkr->GetLogicalDevice(), lastBuffer.vk_mem);
		m_vkrMemMgr->DeleteBuffer(lastBuffer.vk_buffer, lastBuffer.vk_mem);
		m_buffers.pop_back();
	}
}

void VKRSynchronizedRingAllocator::updatePeakUsage()
{
	uint32 l_numBuffers = 0;
	size_t l_total = 0, l_free = 0;
	GetStats(l_numBuffers, l_total, l_free);
	const size_t l_used = l_total > l_free ? l_total - l_free : 0;
	if (l_used > m_peakUsedBytes)
		m_peakUsedBytes = l_used;
}

VkBuffer VKRSynchronizedRingAllocator::GetBufferByIndex(uint32 index) const
{
	return m_buffers[index].vk_buffer;
}

void VKRSynchronizedRingAllocator::GetStats(uint32& numBuffers, size_t& totalBufferSize, size_t& freeBufferSize) const
{
	numBuffers = (uint32)m_buffers.size();
	totalBufferSize = 0;
	freeBufferSize = 0;
	for (auto& itr : m_buffers)
	{
		totalBufferSize += itr.size;
		// calculate free space in buffer
		uint32 distanceToSyncPoint;
		if (!itr.queue_syncPoints.empty())
		{
			if (itr.queue_syncPoints.front().offset < itr.writeIndex)
				distanceToSyncPoint = (itr.size - itr.writeIndex) + itr.queue_syncPoints.front().offset; // size with wrap-around
			else
				distanceToSyncPoint = itr.queue_syncPoints.front().offset - itr.writeIndex;
		}
		else
			distanceToSyncPoint = itr.size;
		freeBufferSize += distanceToSyncPoint;
	}
}

/* VKRSynchronizedHeapAllocator */

VKRSynchronizedHeapAllocator::VKRSynchronizedHeapAllocator(class VKRMemoryManager* vkMemoryManager, VKR_BUFFER_TYPE bufferType, size_t minimumBufferAllocSize)
	: m_vkrMemMgr(vkMemoryManager), m_chunkedHeap(bufferType, minimumBufferAllocSize) {};

VKRSynchronizedHeapAllocator::AllocatorReservation* VKRSynchronizedHeapAllocator::AllocateBufferMemory(uint32 size, uint32 alignment)
{
	CHAddr addr = m_chunkedHeap.alloc(size, alignment);
	m_activeAllocations.emplace_back(addr);
	AllocatorReservation* res = m_poolAllocatorReservation.allocObj();
	res->bufferIndex = addr.chunkIndex;
	res->bufferOffset = addr.offset;
	res->size = size;
	res->memPtr = m_chunkedHeap.GetChunkPtr(addr.chunkIndex) + addr.offset;
	m_chunkedHeap.GetChunkVkMemInfo(addr.chunkIndex, res->vkBuffer, res->vkMem);
	return res;
}

void VKRSynchronizedHeapAllocator::FreeReservation(AllocatorReservation* uploadReservation)
{
	// put the allocation on a delayed release queue for the current command buffer
	uint64 currentCommandBufferId = VulkanRenderer::GetInstance()->GetCurrentCommandBufferId();
	auto it = std::find_if(m_activeAllocations.begin(), m_activeAllocations.end(), [&uploadReservation](const TrackedAllocation& allocation) { return allocation.allocation.chunkIndex == uploadReservation->bufferIndex && allocation.allocation.offset == uploadReservation->bufferOffset; });
	cemu_assert_debug(it != m_activeAllocations.end());
	m_releaseQueue[currentCommandBufferId].emplace_back(it->allocation);
	m_activeAllocations.erase(it);
	m_poolAllocatorReservation.freeObj(uploadReservation);
}

void VKRSynchronizedHeapAllocator::FlushReservation(AllocatorReservation* uploadReservation)
{
	if (m_chunkedHeap.RequiresFlush(uploadReservation->bufferIndex))
	{
		VkMappedMemoryRange flushedRange{};
		flushedRange.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
		flushedRange.memory = uploadReservation->vkMem;
		flushedRange.offset = uploadReservation->bufferOffset;
		flushedRange.size = uploadReservation->size;
		vkFlushMappedMemoryRanges(VulkanRenderer::GetInstance()->GetLogicalDevice(), 1, &flushedRange);
	}
}

void VKRSynchronizedHeapAllocator::CleanupBuffer(uint64 latestFinishedCommandBufferId)
{
	auto it = m_releaseQueue.begin();
	while (it != m_releaseQueue.end())
	{
		if (it->first <= latestFinishedCommandBufferId)
		{
			// release allocations
			for(auto& addr : it->second)
				m_chunkedHeap.free(addr);
			it = m_releaseQueue.erase(it);
			continue;
		}
		it++;
	}
}

void VKRSynchronizedHeapAllocator::GetStats(uint32& numBuffers, size_t& totalBufferSize, size_t& freeBufferSize) const
{
	m_chunkedHeap.GetStats(numBuffers, totalBufferSize, freeBufferSize);
}

#ifdef __ANDROID__
namespace
{
struct WySpareChunkPool
{
	static constexpr size_t kTargetSpare = 2; // 2 * 32MB = 64MB pre-allocated cushion
	std::mutex mtx;
	std::condition_variable cv;
	std::thread worker;
	bool started = false;
	bool stop = false;
	VkDevice device = VK_NULL_HANDLE;
	uint32 memType = 0;
	uint32 chunkSize = 0;
	std::deque<VkDeviceMemory> ready;

	void ensureStartedLocked()
	{
		if (started) return;
		stop = false;
		started = true;
		worker = std::thread([this]() {
			for (;;)
			{
				VkDevice dev;
				uint32 mt;
				uint32 sz;
				{
					std::unique_lock<std::mutex> lk(mtx);
					cv.wait(lk, [&]() { return stop || (device != VK_NULL_HANDLE && chunkSize > 0 && ready.size() < kTargetSpare); });
					if (stop)
						return;
					dev = device;
					mt = memType;
					sz = chunkSize;
				}
				VkMemoryAllocateInfo allocInfo{};
				allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
				allocInfo.allocationSize = sz;
				allocInfo.memoryTypeIndex = mt;
				VkDeviceMemory mem = VK_NULL_HANDLE;
				VkResult r = vkAllocateMemory(dev, &allocInfo, nullptr, &mem);
				if (r != VK_SUCCESS || mem == VK_NULL_HANDLE)
				{
					std::unique_lock<std::mutex> lk(mtx);
					cv.wait_for(lk, std::chrono::milliseconds(50), [&]() { return stop; });
					if (stop)
						return;
					continue;
				}
				std::lock_guard<std::mutex> lk(mtx);
				if (!stop && device == dev && memType == mt && chunkSize == sz && ready.size() < kTargetSpare)
					ready.push_back(mem);
				else
					vkFreeMemory(dev, mem, nullptr);
			}
		});
	}

	void shutdown(VkDevice dev)
	{
		std::thread toJoin;
		{
			std::lock_guard<std::mutex> lk(mtx);
			if (dev != VK_NULL_HANDLE && device != dev)
				return;
			stop = true;
			if (worker.joinable())
				toJoin = std::move(worker);
			cv.notify_all();
		}
		if (toJoin.joinable())
			toJoin.join();
		std::lock_guard<std::mutex> lk(mtx);
		started = false;
		stop = false;
		while (!ready.empty())
		{
			if (device != VK_NULL_HANDLE)
				vkFreeMemory(device, ready.front(), nullptr);
			ready.pop_front();
		}
		device = VK_NULL_HANDLE;
		memType = 0;
		chunkSize = 0;
	}

	VkDeviceMemory tryPop(VkDevice dev, uint32 mt, uint32 sz)
	{
		if (dev == VK_NULL_HANDLE || sz == 0)
			return VK_NULL_HANDLE;
		{
			std::lock_guard<std::mutex> lk(mtx);
			if (device != VK_NULL_HANDLE && device != dev)
			{
				// Release lock to cleanly join worker bound to old device.
			}
			else
			{
				if (memType != mt || chunkSize != sz)
				{
					while (!ready.empty())
					{
						if (device != VK_NULL_HANDLE)
							vkFreeMemory(device, ready.front(), nullptr);
						ready.pop_front();
					}
					memType = mt;
					chunkSize = sz;
				}
				device = dev;
				ensureStartedLocked();
				if (!ready.empty())
				{
					VkDeviceMemory m = ready.front();
					ready.pop_front();
					cv.notify_one();
					return m;
				}
				cv.notify_one();
				return VK_NULL_HANDLE;
			}
		}
		shutdown(VK_NULL_HANDLE);
		std::lock_guard<std::mutex> lk(mtx);
		device = dev;
		memType = mt;
		chunkSize = sz;
		ensureStartedLocked();
		cv.notify_one();
		return VK_NULL_HANDLE;
	}
	uint64 getReadyBytes()
	{
		std::lock_guard<std::mutex> lk(mtx);
		return (uint64)ready.size() * (uint64)chunkSize;
	}
};
static WySpareChunkPool s_wySpareChunkPool;
} // namespace

void WySpareChunkPool_Shutdown(VkDevice device)
{
	s_wySpareChunkPool.shutdown(device);
}

uint64 WySpareChunkPool_GetReadyBytes()
{
	return s_wySpareChunkPool.getReadyBytes();
}
#else
void WySpareChunkPool_Shutdown(VkDevice) {}
uint64 WySpareChunkPool_GetReadyBytes() { return 0; }
#endif

/* VkTextureChunkedHeap */

VkTextureChunkedHeap::~VkTextureChunkedHeap()
{
	VkDevice device = VulkanRenderer::GetInstance()->GetLogicalDevice();
#ifdef __ANDROID__
	s_wySpareChunkPool.shutdown(device);
#endif
	for (auto& i : m_list_chunkInfo)
	{
		vkFreeMemory(device, i.mem, nullptr);
	}
}

uint32 VkTextureChunkedHeap::allocateNewChunk(uint32 chunkIndex, uint32 minimumAllocationSize)
{
	cemu_assert_debug(m_list_chunkInfo.size() == chunkIndex);
	m_list_chunkInfo.resize(m_list_chunkInfo.size() + 1);

	// pad minimumAllocationSize to 32KB alignment
	minimumAllocationSize = (minimumAllocationSize + (32 * 1024 - 1)) & ~(32 * 1024 - 1);

	uint32 allocationSize = 1024 * 1024 * 128;
#ifdef __ANDROID__
	static const uint32 s_androidChunkSizeMB = []() -> uint32 {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.chunkmb", p) > 0)
		{
			const int mb = atoi(p);
			if (mb >= 16 && mb <= 256)
				return (uint32)mb;
		}
		return 32u;
	}();
	static const bool s_androidAsyncChunk = []() -> bool {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.asyncchunk", p) == 0 || p[0] != '0';
	}();
	const uint32 androidChunkBytes = 1024u * 1024u * s_androidChunkSizeMB;
	allocationSize = androidChunkBytes;
#endif
	if (chunkIndex == 0)
	{
		// make the first allocation smaller, this decreases wasted memory when there are textures that require specific flags (and thus separate heaps)
		allocationSize = 1024 * 1024 * 16;
	}
	if (allocationSize < minimumAllocationSize)
		allocationSize = minimumAllocationSize;
	// get available memory types/heaps
	std::vector<uint32> deviceLocalMemoryTypeIndices = m_vkrMemoryManager->FindMemoryTypes(m_typeFilter, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	std::vector<uint32> hostLocalMemoryTypeIndices = m_vkrMemoryManager->FindMemoryTypes(m_typeFilter, 0);
	// remove device local memory types from host local vector
	auto pred = [&deviceLocalMemoryTypeIndices](const uint32& v) -> bool {
		return std::find(deviceLocalMemoryTypeIndices.begin(), deviceLocalMemoryTypeIndices.end(), v) != deviceLocalMemoryTypeIndices.end();
	};
	hostLocalMemoryTypeIndices.erase(std::remove_if(hostLocalMemoryTypeIndices.begin(), hostLocalMemoryTypeIndices.end(), pred), hostLocalMemoryTypeIndices.end());
	// allocate chunk memory
	VkDevice dev = VulkanRenderer::GetInstance()->GetLogicalDevice();
	for (sint32 t = 0; t < 3; t++)
	{
		// attempt to allocate from device local memory first
		for (auto memType : deviceLocalMemoryTypeIndices)
		{
#ifdef __ANDROID__
			if (s_androidAsyncChunk && chunkIndex >= 1 && allocationSize == androidChunkBytes)
			{
				if (VkDeviceMemory spare = s_wySpareChunkPool.tryPop(dev, memType, allocationSize))
				{
					m_list_chunkInfo[chunkIndex].mem = spare;
					return allocationSize;
				}
			}
#endif
			VkMemoryAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			allocInfo.allocationSize = allocationSize;
			allocInfo.memoryTypeIndex = memType;

			VkDeviceMemory imageMemory;
			const auto t0 = std::chrono::steady_clock::now();
			VkResult r = vkAllocateMemory(dev, &allocInfo, nullptr, &imageMemory);
			if (r != VK_SUCCESS)
				continue;
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			if (ms >= 1.0)
				cemuLog_log(LogType::Force, "[CHUNKALLOC] chunk={} sizeMB={} type={} took={:.2f}ms", chunkIndex, allocationSize / (1024u * 1024u), memType, ms);
			m_list_chunkInfo[chunkIndex].mem = imageMemory;
			return allocationSize;
		}
		// attempt to allocate from host-local memory
		for (auto memType : hostLocalMemoryTypeIndices)
		{
			VkMemoryAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
			allocInfo.allocationSize = allocationSize;
			allocInfo.memoryTypeIndex = memType;

			VkDeviceMemory imageMemory;
			VkResult r = vkAllocateMemory(VulkanRenderer::GetInstance()->GetLogicalDevice(), &allocInfo, nullptr, &imageMemory);
			if (r != VK_SUCCESS)
				continue;
			m_list_chunkInfo[chunkIndex].mem = imageMemory;
			return allocationSize;
		}
		// retry with smaller size if possible
		allocationSize /= 2;
		if (allocationSize < minimumAllocationSize)
			break;
		cemuLog_log(LogType::Force, "Failed to allocate texture memory chunk with size {}MB. Trying again with smaller allocation size", allocationSize / 1024 / 1024);
	}
	cemuLog_log(LogType::Force, "Unable to allocate image memory chunk ({} heaps)", deviceLocalMemoryTypeIndices.size());
	throw std::runtime_error("failed to allocate image memory!");
	return 0;
}

/* VkBufferChunkedHeap */

VKRBuffer* VKRBuffer::Create(VKR_BUFFER_TYPE bufferType, size_t bufferSize, VkMemoryPropertyFlags properties)
{
	auto* memMgr = VulkanRenderer::GetInstance()->GetMemoryManager();
	VkBuffer buffer;
	VkDeviceMemory bufferMemory;
	bool allocSuccess;
	if (bufferType == VKR_BUFFER_TYPE::STAGING)
		allocSuccess = memMgr->CreateBuffer(bufferSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, properties, buffer, bufferMemory);
	else if (bufferType == VKR_BUFFER_TYPE::INDEX)
		allocSuccess = memMgr->CreateBuffer(bufferSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, properties, buffer, bufferMemory);
	else if (bufferType == VKR_BUFFER_TYPE::STRIDE)
		allocSuccess = memMgr->CreateBuffer(bufferSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, properties, buffer, bufferMemory);
	else
		cemu_assert_debug(false);
	if (!allocSuccess)
		return nullptr;

	VKRBuffer* bufferObj = new VKRBuffer(buffer, bufferMemory);
	// if host visible, then map buffer
	void* data = nullptr;
	if (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
	{
		vkMapMemory(VulkanRenderer::GetInstance()->GetLogicalDevice(), bufferMemory, 0, bufferSize, 0, &data);
		bufferObj->m_requiresFlush = !HAS_FLAG(properties, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	}
	bufferObj->m_mappedMemory = (uint8*)data;
	return bufferObj;
}

VKRBuffer::~VKRBuffer()
{
	if (m_mappedMemory)
		vkUnmapMemory(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_bufferMemory);
	if (m_bufferMemory != VK_NULL_HANDLE)
		vkFreeMemory(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_bufferMemory, nullptr);
	if (m_buffer != VK_NULL_HANDLE)
		vkDestroyBuffer(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_buffer, nullptr);
}

VkBufferChunkedHeap::~VkBufferChunkedHeap()
{
	for (auto& chunk : m_chunkBuffers)
		delete chunk;
}

uint32 VkBufferChunkedHeap::allocateNewChunk(uint32 chunkIndex, uint32 minimumAllocationSize)
{
	size_t allocationSize = std::max<size_t>(m_minimumBufferAllocationSize, minimumAllocationSize);
	VKRBuffer* buffer = VKRBuffer::Create(m_bufferType, allocationSize, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if(!buffer)
		buffer = VKRBuffer::Create(m_bufferType, allocationSize, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
	if(!buffer)
		VulkanRenderer::GetInstance()->UnrecoverableError("Failed to allocate buffer memory for VkBufferChunkedHeap");
	cemu_assert_debug(buffer);
	cemu_assert_debug(m_chunkBuffers.size() == chunkIndex);
	m_chunkBuffers.emplace_back(buffer);
	// todo - VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT might be worth it?
	return allocationSize;
}

bool VKRMemoryManager::FindMemoryType(uint32 typeFilter, VkMemoryPropertyFlags properties, uint32& memoryIndex) const
{
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_vkr->GetPhysicalDevice(), &memProperties);

	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if (typeFilter & (1 << i) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
		{
			memoryIndex = i;
			return true;
		}
	}
	return false;
}

std::vector<uint32> VKRMemoryManager::FindMemoryTypes(uint32_t typeFilter, VkMemoryPropertyFlags properties) const
{
	std::vector<uint32> memoryTypes;
	memoryTypes.clear();
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_vkr->GetPhysicalDevice(), &memProperties);

	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if (typeFilter & (1 << i) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
			memoryTypes.emplace_back(i);
	}

	if (memoryTypes.empty())
		m_vkr->UnrecoverableError(fmt::format("Failed to find suitable memory type ({0:#08x} {1:#08x})", typeFilter, properties).c_str());

	return memoryTypes;
}

size_t VKRMemoryManager::GetTotalMemoryForBufferType(VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, size_t minimumBufferSize)
{
	VkDevice logicalDevice = m_vkr->GetLogicalDevice();
	// create temporary buffer object to get memory type
	VkBuffer temporaryBuffer;
	VkBufferCreateInfo bufferInfo{};
	bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bufferInfo.usage = usage;
	bufferInfo.size = minimumBufferSize; // the buffer size can theoretically influence the memory type, is there a better way to handle this?
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(logicalDevice, &bufferInfo, nullptr, &temporaryBuffer) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Vulkan: GetTotalMemoryForBufferType() failed to create temporary buffer");
		return 0;
	}

	// get memory requirements for buffer
	VkMemoryRequirements memRequirements;
	vkGetBufferMemoryRequirements(logicalDevice, temporaryBuffer, &memRequirements);
	uint32 typeFilter = memRequirements.memoryTypeBits;
	// destroy temporary buffer
	vkDestroyBuffer(logicalDevice, temporaryBuffer, nullptr);
	// get list of all suitable heaps
	std::unordered_set<uint32> list_heapIndices;
	VkPhysicalDeviceMemoryProperties memProperties{};
	vkGetPhysicalDeviceMemoryProperties(m_vkr->GetPhysicalDevice(), &memProperties);
	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if (typeFilter & (1 << i) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
			list_heapIndices.emplace(memProperties.memoryTypes[i].heapIndex);
	}
	// sum up size of heaps
	size_t total = 0;
	for (auto heapIndex : list_heapIndices)
	{
		if (heapIndex > memProperties.memoryHeapCount)
			continue;
		total += memProperties.memoryHeaps[heapIndex].size;
	}

	return total;
}

bool VKRMemoryManager::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, VkBuffer& buffer, VkDeviceMemory& bufferMemory, uint32* outMemoryTypeIndex) const
{
	VkBufferCreateInfo bufferInfo{};
	bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bufferInfo.usage = usage;
	bufferInfo.size = size;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(m_vkr->GetLogicalDevice(), &bufferInfo, nullptr, &buffer) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to create buffer (CreateBuffer)");
		return false;
	}

	VkMemoryRequirements memRequirements;
	vkGetBufferMemoryRequirements(m_vkr->GetLogicalDevice(), buffer, &memRequirements);

	VkMemoryAllocateInfo allocInfo{};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memRequirements.size;
	if (!FindMemoryType(memRequirements.memoryTypeBits, properties, allocInfo.memoryTypeIndex))
	{
		vkDestroyBuffer(m_vkr->GetLogicalDevice(), buffer, nullptr);
		buffer = VK_NULL_HANDLE;
		bufferMemory = VK_NULL_HANDLE;
		return false;
	}
	if (outMemoryTypeIndex)
		*outMemoryTypeIndex = allocInfo.memoryTypeIndex;
	if (vkAllocateMemory(m_vkr->GetLogicalDevice(), &allocInfo, nullptr, &bufferMemory) != VK_SUCCESS)
	{
		vkDestroyBuffer(m_vkr->GetLogicalDevice(), buffer, nullptr);
		buffer = VK_NULL_HANDLE;
		bufferMemory = VK_NULL_HANDLE;
		return false;
	}
	if (vkBindBufferMemory(m_vkr->GetLogicalDevice(), buffer, bufferMemory, 0) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to bind buffer (CreateBuffer)");
		vkDestroyBuffer(m_vkr->GetLogicalDevice(), buffer, nullptr);
		vkFreeMemory(m_vkr->GetLogicalDevice(), bufferMemory, nullptr);
		buffer = VK_NULL_HANDLE;
		bufferMemory = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

bool VKRMemoryManager::CreateBufferFromHostMemory(void* hostPointer, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, VkBuffer& buffer, VkDeviceMemory& bufferMemory) const
{
	VkBufferCreateInfo bufferInfo{};
	bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bufferInfo.usage = usage;
	bufferInfo.size = size;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	VkExternalMemoryBufferCreateInfo emb{};
	emb.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
	emb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;

	bufferInfo.pNext = &emb;

	if (vkCreateBuffer(m_vkr->GetLogicalDevice(), &bufferInfo, nullptr, &buffer) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to create buffer (CreateBuffer)");
		return false;
	}

	VkMemoryRequirements memRequirements;
	vkGetBufferMemoryRequirements(m_vkr->GetLogicalDevice(), buffer, &memRequirements);

	VkMemoryAllocateInfo allocInfo{};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memRequirements.size;

	VkImportMemoryHostPointerInfoEXT importHostMem{};
	importHostMem.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
	importHostMem.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
	importHostMem.pHostPointer = hostPointer;
	// VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT or
	// VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_MAPPED_FOREIGN_MEMORY_BIT_EXT
	// whats the difference ?

	allocInfo.pNext = &importHostMem;

	if (!FindMemoryType(memRequirements.memoryTypeBits, properties, allocInfo.memoryTypeIndex))
	{
		vkDestroyBuffer(m_vkr->GetLogicalDevice(), buffer, nullptr);
		buffer = VK_NULL_HANDLE;
		bufferMemory = VK_NULL_HANDLE;
		return false;
	}
	if (vkAllocateMemory(m_vkr->GetLogicalDevice(), &allocInfo, nullptr, &bufferMemory) != VK_SUCCESS)
	{
		vkDestroyBuffer(m_vkr->GetLogicalDevice(), buffer, nullptr);
		buffer = VK_NULL_HANDLE;
		bufferMemory = VK_NULL_HANDLE;
		return false;
	}
	if (vkBindBufferMemory(m_vkr->GetLogicalDevice(), buffer, bufferMemory, 0) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to bind buffer (CreateBufferFromHostMemory)");
		vkDestroyBuffer(m_vkr->GetLogicalDevice(), buffer, nullptr);
		vkFreeMemory(m_vkr->GetLogicalDevice(), bufferMemory, nullptr);
		buffer = VK_NULL_HANDLE;
		bufferMemory = VK_NULL_HANDLE;
		return false;
	}
	return true;
}

void VKRMemoryManager::DeleteBuffer(VkBuffer& buffer, VkDeviceMemory& deviceMem) const
{
	if (buffer != VK_NULL_HANDLE)
		vkDestroyBuffer(m_vkr->GetLogicalDevice(), buffer, nullptr);
	if (deviceMem != VK_NULL_HANDLE)
		vkFreeMemory(m_vkr->GetLogicalDevice(), deviceMem, nullptr);
	buffer = VK_NULL_HANDLE;
	deviceMem = VK_NULL_HANDLE;
}

VkImageMemAllocation* VKRMemoryManager::imageMemoryAllocate(VkImage image)
{
	VkMemoryRequirements memRequirements;
	vkGetImageMemoryRequirements(m_vkr->GetLogicalDevice(), image, &memRequirements);
	uint32 typeFilter = memRequirements.memoryTypeBits;
	uint32 allocationSize = (uint32)memRequirements.size;

	// Large textures use dedicated allocations so their memory is returned to the driver
	// immediately on eviction instead of staying resident in long-lived chunk heaps.
	// On Android/Mali, each vkAllocateMemory carries heavy per-allocation kernel/driver overhead
	// that spikes texture creation during streaming rotation, so default to 16MB (opt-in override
	// via debug.andwellu.dedtexmb).
	static const uint64 s_dedTexThreshold = []() -> uint64 {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.dedtexmb", p) > 0)
		{
			const int mb = atoi(p);
			if (mb > 0)
				return (uint64)mb * 1024ULL * 1024ULL;
		}
		return 16ULL * 1024ULL * 1024ULL;
#else
		return 1024ULL * 1024ULL;
#endif
	}();
	if (allocationSize >= s_dedTexThreshold)
	{
		VkDeviceMemory dedicatedMem = VK_NULL_HANDLE;
		if (imageMemoryAllocateDedicated(image, dedicatedMem))
		{
			auto* allocation = new VkImageMemAllocation(typeFilter, CHAddr::getInvalid(), allocationSize);
			allocation->dedicatedMem = dedicatedMem;
			return allocation;
		}
	}

	// get or create heap for this type filter
	VkTextureChunkedHeap* texHeap;
	auto it = map_textureHeap.find(typeFilter);
	if (it == map_textureHeap.end())
	{
		texHeap = new VkTextureChunkedHeap(this, typeFilter);
		map_textureHeap.emplace(typeFilter, texHeap);
	}
	else
		texHeap = it->second.get();

	// alloc mem from heap
	CHAddr mem = texHeap->allocMem(allocationSize, (uint32)memRequirements.alignment);
	if (!mem.isValid())
	{
		// allocation failed, try to make space by deleting textures
		// todo - improve this algorithm
		std::vector<LatteTexture*> deleteableTextures = LatteTC_GetDeleteableTextures();
		// delete up to 20 textures from the deletable textures list, then retry allocation
		while (!deleteableTextures.empty())
		{
			size_t numDelete = deleteableTextures.size();
			if (numDelete > 20)
				numDelete = 20;
			for (size_t i = 0; i < numDelete; i++)
				LatteTexture_Delete(deleteableTextures[i], "emergency");
			deleteableTextures.erase(deleteableTextures.begin(), deleteableTextures.begin() + numDelete);
			mem = texHeap->allocMem(allocationSize, (uint32)memRequirements.alignment);
			if (mem.isValid())
				break;
		}
		if (!mem.isValid())
		{
			m_vkr->UnrecoverableError("Ran out of VRAM for textures");
		}
	}

	vkBindImageMemory(m_vkr->GetLogicalDevice(), image, texHeap->getChunkMem(mem.chunkIndex), mem.offset);

	return new VkImageMemAllocation(typeFilter, mem, allocationSize);
}

bool VKRMemoryManager::imageMemoryAllocateDedicated(VkImage image, VkDeviceMemory& outMemory, uint64* outAllocationSize)
{
	outMemory = VK_NULL_HANDLE;
	VkMemoryRequirements memRequirements;
	vkGetImageMemoryRequirements(m_vkr->GetLogicalDevice(), image, &memRequirements);
	VkPhysicalDeviceMemoryProperties l_memProps;
	vkGetPhysicalDeviceMemoryProperties(m_vkr->GetPhysicalDevice(), &l_memProps);

	// Try every compatible non-lazily-allocated memory type, preferring device-local heaps.
	// Previously only the first matching type was attempted and a failure fell back to binding
	// the dedicated image into the chunk heap (invalid without VkMemoryDedicatedAllocateInfo).
	uint32 l_candidates[32];
	uint32 l_candidateCount = 0;
	for (uint32 l_i = 0; l_i < l_memProps.memoryTypeCount && l_candidateCount < 32; ++l_i)
	{
		if (!(memRequirements.memoryTypeBits & (1u << l_i)))
			continue;
		if (l_memProps.memoryTypes[l_i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)
			continue;
		l_candidates[l_candidateCount++] = l_i;
	}
	// stable partition: device-local types first
	uint32 l_write = 0;
	for (uint32 l_i = 0; l_i < l_candidateCount; ++l_i)
	{
		if (l_memProps.memoryTypes[l_candidates[l_i]].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
		{
			uint32 l_tmp = l_candidates[l_write];
			l_candidates[l_write] = l_candidates[l_i];
			l_candidates[l_i] = l_tmp;
			++l_write;
		}
	}
	VkMemoryDedicatedAllocateInfo dedicatedInfo{};
	dedicatedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
	dedicatedInfo.pNext = nullptr;
	dedicatedInfo.image = image;
	dedicatedInfo.buffer = VK_NULL_HANDLE;
	for (uint32 l_i = 0; l_i < l_candidateCount; ++l_i)
	{
		VkMemoryAllocateInfo allocInfo{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		allocInfo.pNext = &dedicatedInfo;
		allocInfo.allocationSize = memRequirements.size;
		allocInfo.memoryTypeIndex = l_candidates[l_i];
		VkDeviceMemory mem = VK_NULL_HANDLE;
		const auto l_daT0 = std::chrono::steady_clock::now();
		if (vkAllocateMemory(m_vkr->GetLogicalDevice(), &allocInfo, nullptr, &mem) != VK_SUCCESS)
			continue;
		if (vkBindImageMemory(m_vkr->GetLogicalDevice(), image, mem, 0) != VK_SUCCESS)
		{
			vkFreeMemory(m_vkr->GetLogicalDevice(), mem, nullptr);
			continue;
		}
		const double l_daMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_daT0).count();
		if (l_daMs >= 2.0)
			cemuLog_log(LogType::Force, "[DEDALLOC] sizeMB={} type={} took={:.2f}ms", memRequirements.size / (1024ull * 1024ull), l_candidates[l_i], l_daMs);
		outMemory = mem;
		if (outAllocationSize)
			*outAllocationSize = memRequirements.size;
		s_wyDedicatedBytes.fetch_add(memRequirements.size, std::memory_order_relaxed);
		s_wyDedicatedCount.fetch_add(1, std::memory_order_relaxed);
		return true;
	}
	return false;
}

void VKRMemoryManager::imageMemoryFreeDedicatedRaw(VkDeviceMemory& memory, uint64 allocationSize) const
{
	if (memory == VK_NULL_HANDLE)
		return;
	vkFreeMemory(m_vkr->GetLogicalDevice(), memory, nullptr);
	memory = VK_NULL_HANDLE;
	s_wyDedicatedBytes.fetch_sub(allocationSize, std::memory_order_relaxed);
	s_wyDedicatedCount.fetch_sub(1, std::memory_order_relaxed);
}

void VKRMemoryManager::imageMemoryFree(VkImageMemAllocation* imageMemAllocation)
{
	if (imageMemAllocation->dedicatedMem != VK_NULL_HANDLE)
	{
		vkFreeMemory(m_vkr->GetLogicalDevice(), imageMemAllocation->dedicatedMem, nullptr);
		s_wyDedicatedBytes.fetch_sub(imageMemAllocation->allocationSize, std::memory_order_relaxed);
		s_wyDedicatedCount.fetch_sub(1, std::memory_order_relaxed);
		imageMemAllocation->dedicatedMem = VK_NULL_HANDLE;
		delete imageMemAllocation;
		return;
	}
	auto heapItr = map_textureHeap.find(imageMemAllocation->typeFilter);
	if (heapItr == map_textureHeap.end())
	{
		cemuLog_log(LogType::Force, "Internal texture heap error");
		return;
	}
	heapItr->second->freeMem(imageMemAllocation->mem);
	delete imageMemAllocation;
}

void VKRMemoryManager::wyLogMemoryStatsOnce()
{
	static uint32 s_calls = 0;
	if (!cemuLog_spam() || (++s_calls % 150 != 0))
		return;
	uint32 stN = 0, idxN = 0, strN = 0;
	size_t stTotal = 0, stFree = 0, idxTotal = 0, idxFree = 0, strTotal = 0, strFree = 0;
	m_stagingBuffer.GetStats(stN, stTotal, stFree);
	m_indexBuffer.GetStats(idxN, idxTotal, idxFree);
	m_vertexStrideMetalBuffer.GetStats(strN, strTotal, strFree);
	uint64 heapTotal = 0, heapAlloc = 0;
	for (auto& itr : map_textureHeap)
	{
		uint32 hs = 0, ab = 0;
		itr.second->getStatistics(hs, ab);
		heapTotal += hs;
		heapAlloc += ab;
	}
	const size_t stUsed = stTotal > stFree ? stTotal - stFree : 0;
	const size_t idxUsed = idxTotal > idxFree ? idxTotal - idxFree : 0;
	const size_t strUsed = strTotal > strFree ? strTotal - strFree : 0;
	cemuLog_log(LogType::Force, "AndWellUMem: cmd={} staging={}x used={}MB reserved={}MB peak={}MB reclaim={} reject={} idx={}x used={}MB reserved={}MB stride={}x used={}MB reserved={}MB texHeap={}x {}/{}MB spare={}MB dedicated={}x/{}MB",
		s_calls, stN, stUsed / (1024 * 1024), stTotal / (1024 * 1024), m_stagingBuffer.GetPeakUsedBytes() / (1024 * 1024), m_stagingBuffer.GetStagingBudgetReclaimCount(), m_stagingBuffer.GetStagingBudgetRejectCount(),
		idxN, idxUsed / (1024 * 1024), idxTotal / (1024 * 1024),
		strN, strUsed / (1024 * 1024), strTotal / (1024 * 1024),
		(uint32)map_textureHeap.size(), heapAlloc / (1024 * 1024), heapTotal / (1024 * 1024),
		WySpareChunkPool_GetReadyBytes() / (1024 * 1024),
		s_wyDedicatedCount.load(std::memory_order_relaxed), s_wyDedicatedBytes.load(std::memory_order_relaxed) / (1024 * 1024));
}

void VKRMemoryManager::wyGetTextureMemoryStats(uint64& dedicatedBytes, uint64& heapAllocBytes, uint64& heapTotalBytes) const
{
	dedicatedBytes = s_wyDedicatedBytes.load(std::memory_order_relaxed);
	heapAllocBytes = 0;
	heapTotalBytes = 0;
	for (auto& itr : map_textureHeap)
	{
		uint32 hs = 0, ab = 0;
		itr.second->getStatistics(hs, ab);
		heapTotalBytes += hs;
		heapAllocBytes += ab;
	}
}

void VKRMemoryManager::appendOverlayHeapDebugInfo()
{
	for (auto& itr : map_textureHeap)
	{
		uint32 heapSize;
		uint32 allocatedBytes;
		itr.second->getStatistics(heapSize, allocatedBytes);

		uint32 heapSizeMB = (heapSize / 1024 / 1024);
		uint32 allocatedBytesMB = (allocatedBytes / 1024 / 1024);

		ImGui::Text("%s", fmt::format("{0:#08x} Size: {1}MB/{2}MB", itr.first, allocatedBytesMB, heapSizeMB).c_str());
	}
}
