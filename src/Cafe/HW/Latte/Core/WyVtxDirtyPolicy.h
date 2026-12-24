#pragma once

#include <cstddef>
#include <cstdint>

// VtxDirty: pure policy checks shared by the runtime fast path and unit tests.
// These functions only reason about already-collected facts. They never touch guest memory,
// the ring buffer or renderer state, so callers remain responsible for gathering the facts.
namespace WyVtxDirtyPolicy
{
	enum class SnapshotCheck : uint8_t
	{
		Ok = 0,
		Invalid,
		TailMiss,
		Streamout,
		NoWatch,
		WatchDirty,
	};

	// fixedBufferSize is the whole vertex binding range the draw will read.
	// The recorded snapshot must cover it entirely, the range must be RAM-only and the page
	// write-watch must be present, cover the range and still be clean.
	inline SnapshotCheck CheckSnapshotRange(bool snapshotValid, uint32_t snapshotSize, uint32_t fixedBufferSize,
		bool streamout, bool ramOnly, bool watchPresent, bool watchCovered, bool watchClean)
	{
		if (!snapshotValid || fixedBufferSize == 0)
			return SnapshotCheck::Invalid;
		if (snapshotSize < fixedBufferSize)
			return SnapshotCheck::TailMiss;
		if (streamout || !ramOnly)
			return SnapshotCheck::Streamout;
		if (!watchPresent || !watchCovered)
			return SnapshotCheck::NoWatch;
		if (!watchClean)
			return SnapshotCheck::WatchDirty;
		return SnapshotCheck::Ok;
	}

	enum class BindingCheck : uint8_t
	{
		Ok = 0,
		Invalid,
		BindGeneration,
		ShadowInvalid,
		NotRing,
		RingGeneration,
		GuestMeta,
		CacheOffset,
		CacheSize,
		RecordInvalid,
		RecordGeneration,
		RecordRange,
		RingOffset,
		OwnerSpanReject,
		OwnerMismatch,
	};

	struct BindingProof
	{
		bool ringActive{};
		bool shadowValid{};
		bool shadowFromMirror{};
		bool shadowBufferIsRing{};
		bool bindGenEqual{};
		bool ringGenEqual{};

		uint32_t shadowGuestAddress{};
		uint32_t guestAddress{};
		uint32_t shadowStride{};
		uint32_t stride{};
		uint32_t shadowCacheOffset{};
		uint32_t cacheOffset{};
		uint32_t shadowCacheSize{};
		uint32_t fixedBufferSize{};
		uint32_t shadowRingOffset{};

		uint32_t shadowRecId{};
		uint32_t recCount{};
		uint32_t recGeneration{};
		uint32_t currentRingGeneration{};
		uint32_t recCacheOffset{};
		uint32_t recLength{};
		uint32_t recRingOffset{};

		uint32_t ringCacheSize{};
		const uint32_t* owner{};
		size_t ownerUnitCount{};
		uint32_t maxOwnerUnits{ 1024 };
	};

	// 256B owner-table proof. Caller must have already verified that the bound ring record
	// exists and covers [cacheOffset, cacheOffset + fixedBufferSize).
	inline BindingCheck CheckBinding(const BindingProof& in, uint32_t* outOwnerUnits = nullptr)
	{
		if (outOwnerUnits)
			*outOwnerUnits = 0;
		if (!in.ringActive || in.fixedBufferSize == 0 || !in.owner)
			return BindingCheck::Invalid;
		if (!in.bindGenEqual)
			return BindingCheck::BindGeneration;
		if (!in.shadowValid || in.shadowFromMirror)
			return BindingCheck::ShadowInvalid;
		if (!in.shadowBufferIsRing)
			return BindingCheck::NotRing;
		if (!in.ringGenEqual)
			return BindingCheck::RingGeneration;
		if (in.shadowGuestAddress != in.guestAddress || in.shadowStride != in.stride)
			return BindingCheck::GuestMeta;
		if (in.shadowCacheOffset != in.cacheOffset)
			return BindingCheck::CacheOffset;
		if (in.shadowCacheSize < in.fixedBufferSize)
			return BindingCheck::CacheSize;

		const uint64_t end = (uint64_t)in.cacheOffset + (uint64_t)in.fixedBufferSize;
		if (end > (uint64_t)in.ringCacheSize)
			return BindingCheck::RecordRange;
		if (in.shadowRecId == 0 || in.shadowRecId > in.recCount)
			return BindingCheck::RecordInvalid;
		if (in.recGeneration != in.currentRingGeneration || in.recLength == 0)
			return BindingCheck::RecordGeneration;
		if (in.cacheOffset < in.recCacheOffset || end > (uint64_t)in.recCacheOffset + in.recLength)
			return BindingCheck::RecordRange;
		const uint64_t expectedRingOff = (uint64_t)in.recRingOffset + (in.cacheOffset - in.recCacheOffset);
		if (expectedRingOff != in.shadowRingOffset)
			return BindingCheck::RingOffset;

		constexpr uint32_t ownerShift = 8; // 256B units
		const uint32_t u0 = in.cacheOffset >> ownerShift;
		const uint32_t u1 = (uint32_t)((end + ((1u << ownerShift) - 1)) >> ownerShift);
		if (u0 >= u1 || (size_t)u1 > in.ownerUnitCount)
			return BindingCheck::OwnerMismatch;
		const uint32_t units = u1 - u0;
		if (outOwnerUnits)
			*outOwnerUnits = units;
		if (in.maxOwnerUnits != 0 && units > in.maxOwnerUnits)
			return BindingCheck::OwnerSpanReject;
		for (uint32_t u = u0; u < u1; ++u)
		{
			if (in.owner[u] != in.shadowRecId)
				return BindingCheck::OwnerMismatch;
		}
		return BindingCheck::Ok;
	}
}