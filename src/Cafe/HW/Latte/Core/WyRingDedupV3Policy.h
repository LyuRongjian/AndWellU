#pragma once

#include <cstddef>
#include <cstdint>
#include "Cafe/HW/Latte/Core/WyVtxDirtyPolicy.h"

// C-4 V3 early vertex-binding dedup policy.
// Pure, side-effect-free decision logic shared by runtime and host tests.
// It never reads/writes renderer, ring, snapshot or guest state; callers gather DedupFacts.
namespace WyRingDedupV3Policy
{
	constexpr uint32_t kWyRingOwnerSpanMax = 1024; // 256B units = 256KB, tunable before finalizing
	constexpr uint32_t kRingUnitShift = 8;
	constexpr uint32_t kRingUnitSize = 1u << kRingUnitShift;

	inline constexpr uint32_t kSourceMaskDirectRec = 1u << 0;
	inline constexpr uint32_t kSourceMaskSnapCpu = 1u << 1;
	inline constexpr uint32_t kSourceMaskSnapGpuPromoted = 1u << 2;
	inline constexpr uint32_t kSourceMaskUniformScratch = 1u << 3;
	inline constexpr uint32_t kSourceMaskGpuMirrorPiece = 1u << 4;
	inline constexpr uint32_t kSourceMaskScratchFill = 1u << 5;
	inline constexpr uint32_t kSourceMaskForbidden =
		kSourceMaskUniformScratch | kSourceMaskGpuMirrorPiece | kSourceMaskScratchFill;

	enum class BoundSource : uint8_t
	{
		None = 0,
		DirectRec = 1,
		SnapCpu = 2,
		SnapGpuPromoted = 3,
		Fallback = 4,
	};

	enum class DedupDecision : uint8_t
	{
		Hit = 0,
		NotCandidate,
		RejectTouchOverflow,
		RejectUnknownWrite,
		RejectBindGen,
		RejectCurrentState,
		RejectLastNotOk,
		RejectSource,
		RejectGuestMeta,
		RejectRange,
		RejectDirectRec,
		RejectOwnerSpan,
		RejectOwnerMismatch,
		RejectSnapSlot,
		RejectSnapSerial,
		RejectSnapGen,
		RejectSnapInvSeq,
		RejectSnapOverlap,
		RejectSnapGpuPending,
		RejectTouchChanged,
		RejectScratchOrMirror,
		RejectInvSeq,
		RejectRingGen,
	};

	// Pure touch-clock bump. Never wraps: UINT32_MAX latches overflow and returns false.
	inline bool BumpTouchClock(uint32_t& clock, bool& overflow)
	{
		if (overflow)
			return false;
		if (clock == UINT32_MAX)
		{
			overflow = true;
			return false;
		}
		++clock;
		return true;
	}

	// Computes the covered 256B unit span [u0,u1). Fails closed on zero size, OOB or overflow.
	inline bool ComputeUnitRange(uint32_t cacheOffset, uint32_t size, uint32_t ringCacheSize,
		uint32_t& u0, uint32_t& u1)
	{
		u0 = 0;
		u1 = 0;
		if (size == 0 || cacheOffset > ringCacheSize)
			return false;
		const uint64_t end = (uint64_t)cacheOffset + (uint64_t)size;
		if (end > (uint64_t)ringCacheSize)
			return false;
		const uint64_t endUnits = (end + (uint64_t)(kRingUnitSize - 1)) >> kRingUnitShift;
		if (endUnits == 0 || endUnits > UINT32_MAX)
			return false;
		u0 = cacheOffset >> kRingUnitShift;
		u1 = (uint32_t)endUnits;
		return u0 < u1;
	}

	struct DedupFacts
	{
		bool ringActive{};
		uint8_t mode{}; // 0=off, 1=verify (predict only), 2=fast path
		bool useHostMemoryForCache{};
		bool indexValid{};

		uint32_t bindOffset{};
		uint32_t bindSize{};
		uint32_t ringCacheSize{};

		bool touchOverflow{};
		bool unknownWrite{};

		uint64_t bindGen{};
		uint64_t currentBindGen{};
		uint64_t boundBindGen{};
		uint64_t invSeq{};
		uint64_t boundInvSeq{};
		uint32_t ringGen{};
		uint32_t boundRingGen{};

		bool lastOk{};
		BoundSource boundSource{};
		bool boundValid{};
		bool proofBufferIsRing{};
		bool currentBindingBufferIsRing{};
		uint32_t proofOffset{};       // ring offset recorded with the last successful proof
		uint32_t currentBindingOffset{};
		uint32_t boundCacheOffset{};
		uint32_t boundSize{};
		uint32_t guestAddress{};
		uint32_t boundGuestAddress{};
		uint32_t stride{};
		uint32_t boundStride{};

		// 256B owner/touch arrays (owned by renderer; policy only reads).
		const uint32_t* unitTouchSeq{};
		size_t unitTouchCount{};
		uint32_t ownerHighWater{};
		uint32_t ownerSpanMax{ kWyRingOwnerSpanMax };
		uint32_t boundTouchSeq{};

		// DirectRec proof (also includes owner/span, bindGen, ringGen, guest/cache metadata).
		WyVtxDirtyPolicy::BindingProof direct{};

		// SnapCpu / SnapGpuPromoted proof.
		uint32_t snapSlot{};       // 1-based slot+1 from wyVertexBoundSnapSlot (0=invalid)
		uint32_t snapCount{};
		uint32_t snapSerial{};
		uint32_t boundSnapSerial{};
		uint32_t snapGen{};
		uint32_t snapCacheOff{};
		uint32_t snapSize{};
		uint32_t snapRingOff{};
		uint64_t snapInvSeq{};
		bool snapCpuReadable{};
		bool snapGpuCopyPending{};
		bool snapGpuPromotionReady{}; // HasCommandBufferFinished() satisfied for built cmd buffer
		bool snapDirectHitBlocked{};
		bool snapHasUniformScratch{};
		bool snapHasMirrorPiece{};
		uint32_t snapSourceMask{};
	};

	inline DedupDecision CheckTouchSpan(const DedupFacts& in, uint32_t u0, uint32_t u1)
	{
		if (u0 >= u1 || !in.unitTouchSeq)
			return DedupDecision::RejectTouchOverflow;
		if ((size_t)u1 > in.unitTouchCount)
			return DedupDecision::RejectTouchOverflow;
		if (in.ownerHighWater == 0 || u1 > in.ownerHighWater)
			return DedupDecision::RejectTouchOverflow;
		for (uint32_t u = u0; u < u1; ++u)
		{
			if (in.unitTouchSeq[u] > in.boundTouchSeq)
				return DedupDecision::RejectTouchChanged;
		}
		return DedupDecision::Hit;
	}

	inline DedupDecision CheckDirectRec(const DedupFacts& in, uint32_t u0, uint32_t u1, uint32_t* outUnits)
	{
		WyVtxDirtyPolicy::BindingProof d = in.direct;
		const uint32_t effectiveSpanMax = in.ownerSpanMax != 0 ? in.ownerSpanMax : kWyRingOwnerSpanMax;
		d.maxOwnerUnits = effectiveSpanMax;
		uint32_t ownerUnits = 0;
		const auto r = WyVtxDirtyPolicy::CheckBinding(d, &ownerUnits);
		if (r != WyVtxDirtyPolicy::BindingCheck::Ok)
		{
			switch (r)
			{
			case WyVtxDirtyPolicy::BindingCheck::BindGeneration:
				return DedupDecision::RejectBindGen;
			case WyVtxDirtyPolicy::BindingCheck::ShadowInvalid:
			case WyVtxDirtyPolicy::BindingCheck::NotRing:
				return DedupDecision::RejectScratchOrMirror;
			case WyVtxDirtyPolicy::BindingCheck::GuestMeta:
				return DedupDecision::RejectGuestMeta;
			case WyVtxDirtyPolicy::BindingCheck::CacheSize:
			case WyVtxDirtyPolicy::BindingCheck::CacheOffset:
			case WyVtxDirtyPolicy::BindingCheck::RecordRange:
				return DedupDecision::RejectRange;
			case WyVtxDirtyPolicy::BindingCheck::RingGeneration:
				return DedupDecision::RejectRingGen;
			case WyVtxDirtyPolicy::BindingCheck::OwnerSpanReject:
				return DedupDecision::RejectOwnerSpan;
			case WyVtxDirtyPolicy::BindingCheck::OwnerMismatch:
				return DedupDecision::RejectOwnerMismatch;
			case WyVtxDirtyPolicy::BindingCheck::Invalid:
			case WyVtxDirtyPolicy::BindingCheck::RecordInvalid:
			case WyVtxDirtyPolicy::BindingCheck::RecordGeneration:
			case WyVtxDirtyPolicy::BindingCheck::RingOffset:
			default:
				return DedupDecision::RejectDirectRec;
			}
		}
		if (outUnits)
			*outUnits = ownerUnits;
		if (d.shadowRingOffset != in.proofOffset)
			return DedupDecision::RejectDirectRec;
		if (ownerUnits != (u1 - u0))
			return DedupDecision::RejectOwnerMismatch;
		return CheckTouchSpan(in, u0, u1);
	}

	inline DedupDecision CheckSnap(const DedupFacts& in, uint32_t u0, uint32_t u1)
	{
		if (in.snapSlot == 0 || in.snapSlot > in.snapCount)
			return DedupDecision::RejectSnapSlot;
		if (in.snapSerial == 0 || in.snapSerial != in.boundSnapSerial)
			return DedupDecision::RejectSnapSerial;
		if (in.snapGen != in.ringGen)
			return DedupDecision::RejectSnapGen;
		if (in.snapCacheOff != in.bindOffset || in.snapSize != in.bindSize)
			return DedupDecision::RejectRange;
		if (in.snapRingOff != in.currentBindingOffset || in.snapRingOff != in.proofOffset)
			return DedupDecision::RejectSnapOverlap;
		if (in.snapInvSeq != in.invSeq)
			return DedupDecision::RejectSnapInvSeq;
		if (in.snapDirectHitBlocked)
			return DedupDecision::RejectSnapOverlap;
		if (in.snapHasUniformScratch || in.snapHasMirrorPiece ||
			(in.snapSourceMask & kSourceMaskForbidden) != 0)
			return DedupDecision::RejectScratchOrMirror;

		if (in.boundSource == BoundSource::SnapCpu)
		{
			if (!in.snapCpuReadable || in.snapGpuCopyPending)
				return DedupDecision::RejectSnapGpuPending;
		}
		else if (in.boundSource == BoundSource::SnapGpuPromoted)
		{
			if (in.snapGpuCopyPending || !in.snapGpuPromotionReady)
				return DedupDecision::RejectSnapGpuPending;
		}
		else
		{
			return DedupDecision::RejectSource;
		}
		return CheckTouchSpan(in, u0, u1);
	}

	// Returns Hit only when every gate and the source-specific ownership/touch proof holds.
	// Never mutates any state; in particular it never sets snap.directHitBlocked.
	inline DedupDecision Check(const DedupFacts& in, uint32_t* outUnits = nullptr)
	{
		if (outUnits)
			*outUnits = 0;
		if (in.mode == 0 || !in.ringActive || in.useHostMemoryForCache || !in.indexValid)
			return DedupDecision::NotCandidate;

		uint32_t u0 = 0;
		uint32_t u1 = 0;
		if (!ComputeUnitRange(in.bindOffset, in.bindSize, in.ringCacheSize, u0, u1))
			return DedupDecision::RejectRange;

		if (in.touchOverflow)
			return DedupDecision::RejectTouchOverflow;
		if (in.unknownWrite)
			return DedupDecision::RejectUnknownWrite;
		if (in.bindGen != in.currentBindGen || in.bindGen != in.boundBindGen)
			return DedupDecision::RejectBindGen;
		if (!in.lastOk)
			return DedupDecision::RejectLastNotOk;
		if (in.boundSource != BoundSource::DirectRec &&
			in.boundSource != BoundSource::SnapCpu &&
			in.boundSource != BoundSource::SnapGpuPromoted)
			return DedupDecision::RejectSource;
		if (!in.boundValid)
			return DedupDecision::RejectCurrentState;
		if (!in.proofBufferIsRing || !in.currentBindingBufferIsRing)
			return DedupDecision::RejectCurrentState;
		if (in.proofOffset != in.currentBindingOffset)
			return DedupDecision::RejectCurrentState;
		if (in.boundCacheOffset != in.bindOffset || in.boundSize != in.bindSize)
			return DedupDecision::RejectRange;
		if (in.boundGuestAddress != in.guestAddress || in.boundStride != in.stride)
			return DedupDecision::RejectGuestMeta;
		if (in.boundRingGen != in.ringGen)
			return DedupDecision::RejectRingGen;
		if (in.boundInvSeq != in.invSeq)
			return DedupDecision::RejectInvSeq;

		if (outUnits)
			*outUnits = u1 - u0;

		if (in.boundSource == BoundSource::DirectRec)
			return CheckDirectRec(in, u0, u1, outUnits);
		return CheckSnap(in, u0, u1);
	}
}