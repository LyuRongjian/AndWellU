#pragma once

#include <cstdint>
#include <vector>

void LatteBufferCache_init(size_t bufferSize);
void LatteBufferCache_UnloadAll();

uint32 LatteBufferCache_retrieveDataInCache(MPTR physAddress, uint32 size);
void LatteBufferCache_copyStreamoutDataToCache(MPTR physAddress, uint32 size, uint32 streamoutBufferOffset);
void LatteBufferCache_invalidate(MPTR physAddress, uint32 size);

void LatteBufferCache_notifyDCFlush(MPTR address, uint32 size);
void LatteBufferCache_processDCFlushQueue();

void LatteBufferCache_processDeallocations();
void LatteBufferCache_incrementalCleanup();

void LatteBufferCache_getStats(uint32& heapSize, uint32& allocationSize, uint32& allocNum);

void LatteBufferCache_notifySwapTVScanBuffer();

// Direct GX2 attribute commands carry a token for the immutable capture made by the game thread.
// Untagged or expired commands fall back to the normal RAM cache path.
uint64 LatteBufferCache_WyCaptureAttribSnapshot(MPTR physAddress, const void* data, uint32 size, uint32 index, uint32 stride, const void* command);
void LatteBufferCache_WyInvalidateAttribSnapshots(uint32 registerOffset, uint32 registerCount);
void LatteBufferCache_WySetAttribSnapshot(uint32 index, uint64 token, const void* command, MPTR address, uint32 size, uint32 stride);
void LatteBufferCache_WyRecordAttribSnapshot(MPTR address, const void* data, uint32 size, uint32 index, uint32 stride, const void* command);
void LatteBufferCache_WyForgetRecordedSnapshots(const void* start, uint32 size);
void LatteBufferCache_WyCopyRecordedSnapshots(const void* source, const void* destination, uint32 size);
void LatteBufferCache_WyTryRecordedSnapshot(uint32 index, const void* command, MPTR address, uint32 size, uint32 stride);
void LatteBufferCache_WyInvalidateGpuSnapshotWrites(uint32 offset, uint32 size, MPTR exceptAddress = MPTR_NULL);
bool LatteBufferCache_WyBindFromSnapshot(uint32 index, MPTR physAddress, uint32 lookupRangeSize, uint32* bindOffsetOut);
// VtxDirty: command-side recorded-snapshot proof and draw-side clean binding proof.
bool LatteBufferCache_WyFastMatchRecordedSnapshot(uint32 index, const void* command, MPTR address, uint32 size, uint32 stride);
bool LatteBufferCache_WyFastBindFromSnapshot(uint32 index, MPTR physAddress, uint32 fixedBufferSize, uint32 stride, uint32& cacheOffsetOut);
bool LatteBufferCache_WyFastRangeInfo(MPTR physAddress, uint32 size, uint32& cacheOffsetOut, bool& streamoutOut);
uint32 LatteBufferCache_WyUploadSnapshot(MPTR physAddress, uint32 size, const void* snapshotData);
// OE381y: verify a Vulkan buffer-cache byte range lies inside one live BufferCacheNode allocation.
bool LatteBufferCache_WyGetCacheAllocationIdentity(uint32 cacheOffset, uint32 size, uint64& outIdentity);

