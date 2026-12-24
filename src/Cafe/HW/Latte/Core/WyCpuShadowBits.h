#pragma once

#include <cstdint>
#include <cstring>

// B-1: dependency-free CPU-shadow bitmap helpers.
// Kept Vulkan-free so tests/WyCpuShadowModelTests.cpp can exercise the exact
// production write/invalidate/range-valid logic on a host or device.
namespace WyCpuShadowBits
{
	inline uint32_t BitWordCount(uint32_t bufferSize)
	{
		const uint32_t words = (bufferSize >> 2) + 1u;
		return (words + 63u) >> 6;
	}

	inline void Write(uint8_t* shadow, uint64_t* bits, uint32_t shadowSize, const uint8_t* data, uint32_t size, uint32_t bufferOffset)
	{
		if (!shadow || !bits || size == 0 || (uint64_t)bufferOffset + (uint64_t)size > (uint64_t)shadowSize)
			return;
		const uint32_t end = bufferOffset + size;
		std::memcpy(shadow + bufferOffset, data, size);
		// B-1 partial-overwrite safety: a write that only partially covers a 4-byte word leaves
		// that word a mix of old and new bytes, so it must not stay marked valid. Invalidate
		// any partial leading/trailing word before marking the fully covered interior words.
		const uint32_t firstW = bufferOffset >> 2;
		const uint32_t lastW = (end - 1u) >> 2;
		if ((bufferOffset & 3u) != 0u)
			bits[firstW >> 6] &= ~(1ull << (firstW & 63u));
		if ((end & 3u) != 0u)
			bits[lastW >> 6] &= ~(1ull << (lastW & 63u));
		uint32_t w = (bufferOffset + 3u) >> 2;
		const uint32_t wEnd = end >> 2;
		while (w < wEnd && (w & 63u) != 0u)
		{
			bits[w >> 6] |= (1ull << (w & 63u));
			++w;
		}
		while (w + 64u <= wEnd)
		{
			bits[w >> 6] = ~0ull;
			w += 64u;
		}
		while (w < wEnd)
		{
			bits[w >> 6] |= (1ull << (w & 63u));
			++w;
		}
	}

	inline void Invalidate(uint8_t* shadow, uint64_t* bits, uint32_t shadowSize, uint32_t bufferOffset, uint32_t size)
	{
		if (!shadow || !bits || size == 0 || (uint64_t)bufferOffset + (uint64_t)size > (uint64_t)shadowSize)
			return;
		const uint32_t end = bufferOffset + size;
		for (uint32_t w = bufferOffset >> 2; w <= (end - 1u) >> 2; ++w)
			bits[w >> 6] &= ~(1ull << (w & 63u));
	}

	inline void MarkValid(uint8_t* shadow, uint64_t* bits, uint32_t shadowSize, uint32_t bufferOffset, uint32_t size)
	{
		if (!shadow || !bits || size == 0 || (uint64_t)bufferOffset + (uint64_t)size > (uint64_t)shadowSize)
			return;
		const uint32_t end = bufferOffset + size;
		for (uint32_t w = (bufferOffset + 3u) >> 2; w < (end >> 2); ++w)
			bits[w >> 6] |= (1ull << (w & 63u));
	}

	inline bool RangeValid(const uint8_t* shadow, const uint64_t* bits, uint32_t shadowSize, uint32_t bufferOffset, uint32_t size)
	{
		if (!shadow || !bits || size == 0 || (uint64_t)bufferOffset + (uint64_t)size > (uint64_t)shadowSize)
			return false;
		uint32_t w = bufferOffset >> 2;
		const uint32_t wEnd = (bufferOffset + size - 1u) >> 2;
		while (w <= wEnd && (w & 63u) != 0u)
		{
			if ((bits[w >> 6] & (1ull << (w & 63u))) == 0)
				return false;
			++w;
		}
		while (w + 63u <= wEnd)
		{
			if (bits[w >> 6] != ~0ull)
				return false;
			w += 64u;
		}
		while (w <= wEnd)
		{
			if ((bits[w >> 6] & (1ull << (w & 63u))) == 0)
				return false;
			++w;
		}
		return true;
	}
}