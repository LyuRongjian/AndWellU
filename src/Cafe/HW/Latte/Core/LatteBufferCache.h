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

// WellYou: the game reuses its command-arena vertex buffers while the deferred GPU consumer
// is still behind, so the RAM content of an attrib buffer at draw-consume time can be garbage.
// Snapshots are captured in GX2SetAttribBuffer (game thread, data freshly written) and used
// at consume time instead of re-syncing from overwritten RAM.
void LatteBufferCache_WyCaptureAttribSnapshot(MPTR physAddress, const void* data, uint32 size);
bool LatteBufferCache_WyTryGetSnapshot(MPTR physAddress, uint32 size, std::vector<uint8>& dataOut);
uint32 LatteBufferCache_WyUploadSnapshot(MPTR physAddress, uint32 size, const void* snapshotData);

// WellYou OE326: latest compose-arena snapshot serve (address, cache-buffer offset, size)
// consumed by the GPU-side vertex-cache dump probe in VulkanRendererCore
extern uint32 g_wySnapAddr;
extern uint32 g_wySnapOff;
extern uint32 g_wySnapSize;
