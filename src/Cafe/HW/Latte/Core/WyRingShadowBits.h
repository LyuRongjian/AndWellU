#pragma once
// B-1R: ring-offset-addressed CPU mirror validity bitmap.
// Logical units are 256-byte ring ranges. CPU uploads mark a unit valid only after the
// shadow bytes for the complete unit (including zeroed padding) have been written;
// GPU writes clear every overlapping unit before the copy command is recorded.
// A reader may only use the shadow for a range whose overlapping units are all valid.
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace WyRingShadowBits
{
	static constexpr uint32_t kUnitShift = 8;
	static constexpr uint32_t kUnitSize = 1u << kUnitShift;

	inline uint32_t UnitCount(uint32_t ringSize)
	{
		return (ringSize + kUnitSize - 1u) >> kUnitShift;
	}

	inline uint32_t WordCount(uint32_t ringSize)
	{
		return (UnitCount(ringSize) + 63u) >> 6;
	}

	inline void Reset(uint64_t* bits, uint32_t ringSize)
	{
		if (bits == nullptr || ringSize == 0)
			return;
		std::memset(bits, 0, (size_t)WordCount(ringSize) * sizeof(uint64_t));
	}

	inline void MarkRange(uint64_t* bits, uint32_t ringSize, uint32_t offset, uint32_t size)
	{
		if (bits == nullptr || ringSize == 0 || size == 0)
			return;
		const uint64_t end = (uint64_t)offset + (uint64_t)size;
		if (end > (uint64_t)ringSize)
			return;
		// Only complete 256-byte units are marked. Callers that own a 256-byte aligned slot
		// zero the slot padding first and pass the aligned length, so every unit in the slot
		// is byte-identical in shadow and ring.
		const uint32_t u0 = (uint32_t)(((uint64_t)offset + kUnitSize - 1u) >> kUnitShift);
		const uint32_t u1 = (uint32_t)(end >> kUnitShift);
		for (uint32_t u = u0; u < u1; ++u)
			bits[u >> 6] |= (uint64_t(1) << (u & 63u));
	}

	inline void ClearRange(uint64_t* bits, uint32_t ringSize, uint32_t offset, uint32_t size)
	{
		if (bits == nullptr || ringSize == 0 || size == 0)
			return;
		const uint64_t end = (uint64_t)offset + (uint64_t)size;
		if (offset >= ringSize)
			return;
		const uint64_t clippedEnd = std::min<uint64_t>(end, (uint64_t)ringSize);
		const uint32_t u0 = offset >> kUnitShift;
		const uint32_t u1 = (uint32_t)((clippedEnd + kUnitSize - 1u) >> kUnitShift);
		for (uint32_t u = u0; u < u1; ++u)
			bits[u >> 6] &= ~(uint64_t(1) << (u & 63u));
	}

	inline bool RangeValid(const uint64_t* bits, uint32_t ringSize, uint32_t offset, uint32_t size)
	{
		if (size == 0)
			return true;
		if (bits == nullptr || ringSize == 0)
			return false;
		const uint64_t end = (uint64_t)offset + (uint64_t)size;
		if (end > (uint64_t)ringSize)
			return false;
		const uint32_t u0 = offset >> kUnitShift;
		const uint32_t u1 = (uint32_t)((end + kUnitSize - 1u) >> kUnitShift);
		for (uint32_t u = u0; u < u1; ++u)
		{
			if ((bits[u >> 6] & (uint64_t(1) << (u & 63u))) == 0)
				return false;
		}
		return true;
	}

	// True if at least one unit overlapping [offset, offset+size) is still marked valid.
	// Used by production-path missed-clear checks: RangeValid() cannot detect a partial missed clear.
	inline bool AnyValid(const uint64_t* bits, uint32_t ringSize, uint32_t offset, uint32_t size)
	{
		if (size == 0 || bits == nullptr || ringSize == 0 || offset >= ringSize)
			return false;
		const uint64_t end = std::min<uint64_t>((uint64_t)offset + (uint64_t)size, (uint64_t)ringSize);
		const uint32_t u0 = offset >> kUnitShift;
		const uint32_t u1 = (uint32_t)((end + kUnitSize - 1u) >> kUnitShift);
		for (uint32_t u = u0; u < u1; ++u)
		{
			if ((bits[u >> 6] & (uint64_t(1) << (u & 63u))) != 0)
				return true;
		}
		return false;
	}

	// Coalesced ring-shadow copy is legal only when every piece maps to the same physical
	// ring delta (srcOff - dstOff) and destination pieces form a contiguous covering prefix.
	inline bool SameSourceDelta(int64_t baseDelta, uint32_t srcOff, uint32_t dstOff)
	{
		return ((int64_t)srcOff - (int64_t)dstOff) == baseDelta;
	}
}