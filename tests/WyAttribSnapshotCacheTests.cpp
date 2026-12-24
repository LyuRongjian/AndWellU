#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <map>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>
#include "Cafe/HW/Latte/Core/WyAttribSnapshot.h"

using uint8 = uint8_t;
using uint32 = uint32_t;
using uint64 = uint64_t;
using MPTR = uint32;
constexpr MPTR MPTR_NULL = 0;
std::vector<uint8> guestMemory(2 * 1024 * 1024);
uint8* memory_getPointerFromPhysicalOffset(MPTR address) { return guestMemory.data() + address; }
MPTR memory_physicalToVirtual(MPTR address) { return address; }
bool memory_isAddressRangeAccessible(MPTR address, uint32 size) {
	return (uint64)address + size <= guestMemory.size();
}
struct FSpinlock {
	std::mutex mutex;
	void lock() { mutex.lock(); }
	void unlock() { mutex.unlock(); }
};
enum class LogType { Force };
template<class... T> void cemuLog_log(LogType, const char*, T...) {}
uint64 PPCTimer_getRawTsc() { return 0; }
bool WySnapCmpDiagEnabled() { return true; }
bool WyVtxDirtyEnabled() { return false; }
bool WyVtxDirtyDiagEnabled() { return false; }
bool g_wyTestSnapRun = false;
bool WySnapRunCompareEnabled() { return g_wyTestSnapRun; }
bool WyPerf_StageTimingEnabled() { return false; }
struct {
	uint64 wySnapMissCnt{}, wySnapReuseCnt{}, wySnapRamCnt{}, wySnapUploadCnt{};
	uint64 wySnapUploadBytes{}, wySnapUploadFullCnt{}, dcSubStageNs[32]{}, wyUpSite[8]{}, wyCurSite{};
	uint32 wySnapCmpCall{}, wySnapCmpNoSnap{}, wySnapCmpMeta{}, wySnapCmpInacc{};
	uint32 wySnapCmpMatch{}, wySnapCmpMismatch{}, wySnapCmpPages{};
	uint64 wySnapCmpBytes{}, wySnapCmpFirstPageSum{};
	uint32 wySnapCmpMatchPages{}, wySnapCmpMatchRuns{}, wySnapCmpRecheckUnknown{};
	uint32 wySnapCmpSzBkt[5][2]{}, wySnapCmpFirstBkt[5]{};
	uint32 vtxFastTailMiss{}, vtxFastUnsafe{};
} performanceMonitor;

uint32 reservedSize;
uint32 mockOffset;
struct Range {
	void flagInUse() {}
	uint32 getBufferOffset(MPTR) const { return mockOffset; }
	bool isRAMOnly() const { return true; }
	void checkAndSyncModificationsIfChrononChanged(MPTR, uint32) {}
};
Range* LatteBufferCache_reserveRange(MPTR, uint32 size) {
	static Range range;
	reservedSize = size;
	return &range;
}
bool LatteBufferCache_WyFastRangeInfo(MPTR, uint32, uint32&, bool&) {
	return false;
}
struct Renderer {
	struct BufferCacheUploadPart { const uint8* data; uint32 size; };
	std::vector<uint8> gpu = std::vector<uint8>(2 * 1024 * 1024, 0x9a);
	uint32 lastOffset = 0, lastSize = 0;
	void bufferCache_uploadParts(std::span<const BufferCacheUploadPart> parts, uint32 offset) {
		lastOffset = offset;
		lastSize = 0;
		for (auto part : parts) {
			std::memcpy(gpu.data() + offset, part.data, part.size);
			offset += part.size;
			lastSize += part.size;
		}
	}
} renderer;
Renderer* g_renderer = &renderer;
uint32_t g_wyRingGenSerial = 0;
#include "Cafe/HW/Latte/Core/WyAttribSnapshotCache.inl"

uint64 Capture(MPTR address, const void* data, uint32 size)
{
	return LatteBufferCache_WyCaptureAttribSnapshot(address, data, size, 0, 0, &renderer);
}
void Set(uint32 index, uint64 token)
{
	s_wyAttribSnapshotLock.lock();
	auto it = s_wyPendingAttribSnapshots.find(token);
	MPTR address = it == s_wyPendingAttribSnapshots.end() ? 0 : it->second.address;
	uint32 size = it == s_wyPendingAttribSnapshots.end() ? 0 : (uint32)it->second.data->size;
	s_wyAttribSnapshotLock.unlock();
	LatteBufferCache_WySetAttribSnapshot(index, token, &renderer, address, size, 0);
}
void SetMismatched(uint64 token, MPTR address, uint32 size)
{
	LatteBufferCache_WySetAttribSnapshot(0, token, nullptr, address, size, 0);
}
#define LatteBufferCache_WyCaptureAttribSnapshot Capture
#define LatteBufferCache_WySetAttribSnapshot Set

int main()
{
	constexpr MPTR address = 0x1000;
	std::vector<uint8> first(1025, 0x31), second(1025, 0x72);
	uint32 offset;
	auto token1 = LatteBufferCache_WyCaptureAttribSnapshot(address, first.data(), first.size());
	auto token2 = LatteBufferCache_WyCaptureAttribSnapshot(address, second.data(), second.size());
	LatteBufferCache_WySetAttribSnapshot(0, token1);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	assert(reservedSize == 1400 && offset == 0 && renderer.lastSize == first.size());
	assert(std::equal(first.begin(), first.end(), renderer.gpu.begin()) && renderer.gpu[1025] == 0x9a);
	LatteBufferCache_WySetAttribSnapshot(0, token2);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	assert(std::equal(second.begin(), second.end(), renderer.gpu.begin()) && renderer.gpu[1025] == 0x9a);
	second.back() = 0x88;
	auto tail = LatteBufferCache_WyCaptureAttribSnapshot(address, second.data(), second.size());
	LatteBufferCache_WySetAttribSnapshot(0, tail);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	assert(renderer.lastOffset == 0 && renderer.lastSize == 1025 && renderer.gpu[1025] == 0x9a);
	LatteBufferCache_WyInvalidateGpuSnapshotWrites(0, 1, MPTR_NULL);
	renderer.gpu[0] = 0;
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	assert(renderer.lastOffset == 0 && renderer.lastSize == 1025 && renderer.gpu[0] == 0x72);

	WyResetAttribSnapshots();
	std::array<uint8, 4> small{1, 2, 3, 4};
	for (uint32 i = 0; i < 3; ++i)
	{
		mockOffset = 65530 + i * 6;
		auto token = Capture(address + i * 0x1000, small.data(), small.size());
		Set(0, token);
		assert(LatteBufferCache_WyBindFromSnapshot(0, address + i * 0x1000, 4, &offset));
	}
	LatteBufferCache_WyInvalidateGpuSnapshotWrites(65532, 7, MPTR_NULL);
	assert(!s_wyGpuAttribSnapshots.at(address).valid);
	assert(!s_wyGpuAttribSnapshots.at(address + 0x1000).valid);
	assert(s_wyGpuAttribSnapshots.at(address + 0x2000).valid);
	LatteBufferCache_WyInvalidateGpuSnapshotWrites(65542, 4, address + 0x2000);
	assert(s_wyGpuAttribSnapshots.at(address + 0x2000).valid);
	mockOffset = 0;
	for (uint32 i = 0; i < 513; ++i)
	{
		auto token = Capture(0x10000 + i * 4, small.data(), small.size());
		Set(0, token);
		assert(LatteBufferCache_WyBindFromSnapshot(0, 0x10000 + i * 4, 4, &offset));
	}
	assert(s_wyGpuAttribSnapshots.size() == 512);
	assert(s_wyGpuAttribSnapshots.at(address + 0x2000).valid);
	WyResetAttribSnapshots();
	std::vector<uint8> largest(WyMaxAttribSnapshotSize, 0x5a);
	mockOffset = 65536;
	auto largeToken = Capture(address, largest.data(), largest.size());
	Set(0, largeToken);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, largest.size(), &offset));
	LatteBufferCache_WyInvalidateGpuSnapshotWrites(mockOffset + largest.size(), 1, MPTR_NULL);
	assert(s_wyGpuAttribSnapshots.at(address).valid);
	LatteBufferCache_WyInvalidateGpuSnapshotWrites(mockOffset + largest.size() - 1, 1, MPTR_NULL);
	assert(!s_wyGpuAttribSnapshots.at(address).valid);
	WyResetAttribSnapshots();
	mockOffset = 0;

	auto saved = LatteBufferCache_WyCaptureAttribSnapshot(address, first.data(), first.size());
	uint8 byte = 1;
	for (uint32 i = 0; i < 515; ++i)
		LatteBufferCache_WyCaptureAttribSnapshot(0x10000 + i * 0x1000, &byte, 1);
	LatteBufferCache_WySetAttribSnapshot(0, saved);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	assert(std::equal(first.begin(), first.end(), renderer.gpu.begin()));
	LatteBufferCache_WyInvalidateAttribSnapshots(0x8c1, 1);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	auto mismatched = Capture(address, first.data(), first.size());
	SetMismatched(mismatched, address, first.size());
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	auto beforeReset = Capture(address, first.data(), first.size());
	WyResetAttribSnapshots();
	auto afterReset = Capture(address, second.data(), second.size());
	assert(beforeReset != afterReset);
	Set(0, beforeReset);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	Set(0, afterReset);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	assert(std::equal(second.begin(), second.end(), renderer.gpu.begin()));
	WyResetAttribSnapshots();

	uint32 recordedCommand[9]{}, copiedCommand[9]{};
	std::copy(first.begin(), first.end(), guestMemory.begin() + address);
	LatteBufferCache_WyRecordAttribSnapshot(address, guestMemory.data() + address, first.size(), 0, 0, recordedCommand);
	auto newer = Capture(address, second.data(), second.size());
	LatteBufferCache_WyTryRecordedSnapshot(0, recordedCommand, address, first.size() - 1, 0);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	LatteBufferCache_WyTryRecordedSnapshot(0, recordedCommand, address, first.size(), 1);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	LatteBufferCache_WyTryRecordedSnapshot(1, recordedCommand, address, first.size(), 0);
	assert(!LatteBufferCache_WyBindFromSnapshot(1, address, 1400, &offset));
	LatteBufferCache_WyTryRecordedSnapshot(0, recordedCommand, address, first.size(), 0);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	assert(std::equal(first.begin(), first.end(), renderer.gpu.begin()));
	LatteBufferCache_WyCopyRecordedSnapshots(recordedCommand, copiedCommand, sizeof(recordedCommand));
	LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
	LatteBufferCache_WyTryRecordedSnapshot(0, copiedCommand, address, first.size(), 0);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
	LatteBufferCache_WyTryRecordedSnapshot(0, copiedCommand, address, first.size(), 0);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	guestMemory[address] ^= 1;
	LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
	LatteBufferCache_WyTryRecordedSnapshot(0, copiedCommand, address, first.size(), 0);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	guestMemory[address] ^= 1;
	LatteBufferCache_WyForgetRecordedSnapshots(copiedCommand, sizeof(copiedCommand));
	LatteBufferCache_WyTryRecordedSnapshot(0, copiedCommand, address, first.size(), 0);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	Set(0, newer);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	WyResetAttribSnapshots();
	LatteBufferCache_WyTryRecordedSnapshot(0, recordedCommand, address, first.size(), 0);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, 1400, &offset));
	LatteBufferCache_WyRecordAttribSnapshot(guestMemory.size() - 1, first.data(), first.size(), 0, 0, recordedCommand);
	LatteBufferCache_WyTryRecordedSnapshot(0, recordedCommand, guestMemory.size() - 1, first.size(), 0);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, guestMemory.size() - 1, 1400, &offset));
	WyResetAttribSnapshots();

	// OE382 stress: direct record path enforces the 4096-entry recorded cap under a large burst,
	// and the newest recorded command remains resolvable after an older-entry eviction.
	{
		std::vector<uint8> cmdPool(4104 * 8, 0);
		std::array<uint8, 8> payload{1, 2, 3, 4, 5, 6, 7, 8};
		std::copy(payload.begin(), payload.end(), guestMemory.begin() + address);
		for (uint32 i = 0; i < 4100; ++i)
			LatteBufferCache_WyRecordAttribSnapshot(address, guestMemory.data() + address, 8, 1, 0, &cmdPool[i * 8]);
		assert(s_wyRecordedAttribSnapshots.size() <= 4096);
		LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
		LatteBufferCache_WyTryRecordedSnapshot(1, &cmdPool[4099 * 8], address, 8, 0);
		assert(LatteBufferCache_WyBindFromSnapshot(1, address, 8, &offset));
		WyResetAttribSnapshots();
	}

	std::thread recorder([&] {
		for (uint32 i = 0; i < 2000; ++i)
			LatteBufferCache_WyRecordAttribSnapshot(address, first.data(), first.size(), 0, 0, recordedCommand);
	});
	for (uint32 i = 0; i < 2000; ++i)
		WyResetAttribSnapshots();
	recorder.join();
	WyResetAttribSnapshots();

	std::mutex mutex;
	std::condition_variable cv;
	std::deque<std::pair<uint64, uint8>> queue;
	unsigned completed = 0;
	auto produce = [&](unsigned seed) {
		std::vector<uint8> data(4097);
		for (unsigned i = 0; i < 256; ++i)
		{
			std::fill(data.begin(), data.end(), static_cast<uint8>(i + seed));
			auto token = Capture(address, data.data(), data.size());
			{
				std::lock_guard<std::mutex> guard(mutex);
				queue.emplace_back(token, static_cast<uint8>(i + seed));
			}
			cv.notify_one();
		}
		std::lock_guard<std::mutex> guard(mutex);
		++completed;
		cv.notify_one();
	};
	std::thread firstProducer(produce, 0), secondProducer(produce, 97);
	for (;;)
	{
		std::unique_lock<std::mutex> guard(mutex);
		cv.wait(guard, [&] { return completed == 2 || !queue.empty(); });
		if (queue.empty())
			break;
		auto item = queue.front();
		queue.pop_front();
		guard.unlock();
		Set(0, item.first);
		assert(LatteBufferCache_WyBindFromSnapshot(0, address, 4097, &offset));
		assert(std::all_of(renderer.gpu.begin(), renderer.gpu.begin() + 4097,
			[&](uint8 value) { return value == item.second; }));
	}
	firstProducer.join();
	secondProducer.join();
	WyResetAttribSnapshots();

	std::vector<uint8> large(1024 * 1024, 0x42);
	auto repeated = LatteBufferCache_WyCaptureAttribSnapshot(address, large.data(), large.size());
	for (unsigned i = 0; i < 256; ++i)
		LatteBufferCache_WyCaptureAttribSnapshot(address, large.data(), large.size());
	LatteBufferCache_WySetAttribSnapshot(0, repeated);
	assert(LatteBufferCache_WyBindFromSnapshot(0, address, large.size(), &offset));
	WyResetAttribSnapshots();

	auto evicted = LatteBufferCache_WyCaptureAttribSnapshot(address, large.data(), large.size());
	for (unsigned i = 0; i < 256; ++i)
	{
		large[0] ^= 1;
		LatteBufferCache_WyCaptureAttribSnapshot(address, large.data(), large.size());
	}
	LatteBufferCache_WySetAttribSnapshot(0, evicted);
	assert(!LatteBufferCache_WyBindFromSnapshot(0, address, large.size(), &offset));

	// OE381t: opt-in merged contiguous-page exact compare vs per-page compare
	for (int mode = 0; mode < 2; ++mode)
	{
		g_wyTestSnapRun = (mode == 1);
		WyResetAttribSnapshots();
		for (uint32 size : { 1025u, 4097u, 65539u })
		{
			std::vector<uint8> data(size);
			for (uint32 i = 0; i < size; ++i)
				data[i] = (uint8)(i * 131u + 7u);
			std::memcpy(guestMemory.data() + address, data.data(), size);
			WyResetAttribSnapshots();
			uint32 cmd[9]{};
			LatteBufferCache_WyRecordAttribSnapshot(address, guestMemory.data() + address, size, 0, 0, cmd);
			performanceMonitor.wySnapCmpMatchRuns = 0;
			LatteBufferCache_WyTryRecordedSnapshot(0, cmd, address, size, 0);
			assert(LatteBufferCache_WyBindFromSnapshot(0, address, size, &offset));
			// 65-page snapshot: 64 pages in first allocation + 1 page in second allocation -> 2 runs
			if (size == 65539u)
				assert(performanceMonitor.wySnapCmpMatchRuns == 2);
			for (uint32 pos : { 0u, size / 2, size - 1 })
			{
				guestMemory[address + pos] ^= 0x5a;
				LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
				LatteBufferCache_WyTryRecordedSnapshot(0, cmd, address, size, 0);
				assert(!LatteBufferCache_WyBindFromSnapshot(0, address, size, &offset));
				guestMemory[address + pos] ^= 0x5a;
				LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
				LatteBufferCache_WyTryRecordedSnapshot(0, cmd, address, size, 0);
				assert(LatteBufferCache_WyBindFromSnapshot(0, address, size, &offset));
			}
		}
		// COW mixed pages: change one page on recapture; shared pages and changed page must both be verified exactly
		WyResetAttribSnapshots();
		const uint32 cowSize = 65539u;
		std::vector<uint8> cow(cowSize, 0x21);
		std::memcpy(guestMemory.data() + address, cow.data(), cowSize);
		uint32 cowCmd[9]{};
		LatteBufferCache_WyRecordAttribSnapshot(address, guestMemory.data() + address, cowSize, 0, 0, cowCmd);
		cow[3 * 1024 + 5] ^= 0x7f;
		std::memcpy(guestMemory.data() + address, cow.data(), cowSize);
		LatteBufferCache_WyRecordAttribSnapshot(address, guestMemory.data() + address, cowSize, 0, 0, cowCmd);
		LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
		LatteBufferCache_WyTryRecordedSnapshot(0, cowCmd, address, cowSize, 0);
		assert(LatteBufferCache_WyBindFromSnapshot(0, address, cowSize, &offset));
		for (uint32 pos : { 0u, 3u * 1024u + 5u, cowSize - 1 })
		{
			guestMemory[address + pos] ^= 0x33;
			LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
			LatteBufferCache_WyTryRecordedSnapshot(0, cowCmd, address, cowSize, 0);
			assert(!LatteBufferCache_WyBindFromSnapshot(0, address, cowSize, &offset));
			guestMemory[address + pos] ^= 0x33;
			LatteBufferCache_WyInvalidateAttribSnapshots(0x8c0, 7);
			LatteBufferCache_WyTryRecordedSnapshot(0, cowCmd, address, cowSize, 0);
			assert(LatteBufferCache_WyBindFromSnapshot(0, address, cowSize, &offset));
		}
	}
	g_wyTestSnapRun = false;
	WyResetAttribSnapshots();
}
