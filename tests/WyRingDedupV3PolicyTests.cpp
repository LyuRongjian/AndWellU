#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "Cafe/HW/Latte/Core/WyRingDedupV3Policy.h"

using namespace WyRingDedupV3Policy;

namespace
{
	struct Fixture
	{
		std::vector<uint32_t> owner;
		std::vector<uint32_t> touches;
		DedupFacts f;

		Fixture()
		{
			owner.assign(64, 0);
			touches.assign(64, 0);
			ResetDirect();
		}

		void ResetBase()
		{
			f = DedupFacts{};
			touches.assign(64, 0);
			f.ringActive = true;
			f.mode = 2;
			f.useHostMemoryForCache = false;
			f.indexValid = true;
			f.bindOffset = 0x1000;
			f.bindSize = 0x300; // 3 units [16,19)
			f.ringCacheSize = 0x100000;
			f.touchOverflow = false;
			f.unknownWrite = false;
			f.bindGen = 7;
			f.currentBindGen = 7;
			f.boundBindGen = 7;
			f.invSeq = 9;
			f.boundInvSeq = 9;
			f.ringGen = 5;
			f.boundRingGen = 5;
			f.lastOk = true;
			f.boundSource = BoundSource::DirectRec;
			f.boundValid = true;
			f.proofBufferIsRing = true;
			f.currentBindingBufferIsRing = true;
			f.proofOffset = 0x2000;
			f.currentBindingOffset = 0x2000;
			f.boundCacheOffset = 0x1000;
			f.boundSize = 0x300;
			f.guestAddress = 0x80000000;
			f.boundGuestAddress = 0x80000000;
			f.stride = 16;
			f.boundStride = 16;
			f.unitTouchSeq = touches.data();
			f.unitTouchCount = touches.size();
			f.ownerHighWater = (uint32_t)owner.size();
			f.ownerSpanMax = kWyRingOwnerSpanMax;
			f.boundTouchSeq = 0;
		}

		void ResetDirect()
		{
			ResetBase();
			f.boundSource = BoundSource::DirectRec;
			f.direct = WyVtxDirtyPolicy::BindingProof{};
			f.direct.ringActive = true;
			f.direct.shadowValid = true;
			f.direct.shadowFromMirror = false;
			f.direct.shadowBufferIsRing = true;
			f.direct.bindGenEqual = true;
			f.direct.ringGenEqual = true;
			f.direct.shadowGuestAddress = f.guestAddress;
			f.direct.guestAddress = f.guestAddress;
			f.direct.shadowStride = f.stride;
			f.direct.stride = f.stride;
			f.direct.shadowCacheOffset = f.bindOffset;
			f.direct.cacheOffset = f.bindOffset;
			f.direct.shadowCacheSize = f.bindSize;
			f.direct.fixedBufferSize = f.bindSize;
			f.direct.shadowRingOffset = f.proofOffset;
			f.direct.shadowRecId = 1;
			f.direct.recCount = 10;
			f.direct.recGeneration = f.ringGen;
			f.direct.currentRingGeneration = f.ringGen;
			f.direct.recCacheOffset = 0x1000;
			f.direct.recLength = 0x400;
			f.direct.recRingOffset = 0x2000;
			f.direct.ringCacheSize = f.ringCacheSize;
			f.direct.owner = owner.data();
			f.direct.ownerUnitCount = owner.size();
			f.direct.maxOwnerUnits = kWyRingOwnerSpanMax;
			for (uint32_t u = 16; u < 19; ++u)
				owner[u] = 1;
		}

		void ResetSnap(BoundSource source = BoundSource::SnapCpu)
		{
			ResetBase();
			f.boundSource = source;
			f.snapSlot = 1;
			f.snapCount = 8;
			f.snapSerial = 42;
			f.boundSnapSerial = 42;
			f.snapGen = f.ringGen;
			f.snapCacheOff = f.bindOffset;
			f.snapSize = f.bindSize;
			f.snapRingOff = f.proofOffset;
			f.snapInvSeq = f.invSeq;
			f.snapCpuReadable = true;
			f.snapGpuCopyPending = false;
			f.snapGpuPromotionReady = true;
			f.snapDirectHitBlocked = false;
			f.snapHasUniformScratch = false;
			f.snapHasMirrorPiece = false;
			f.snapSourceMask = (source == BoundSource::SnapCpu) ? kSourceMaskSnapCpu : kSourceMaskSnapGpuPromoted;
		}
	};

	void ExpectAt(const DedupFacts& f, DedupDecision want, int line)
	{
		const DedupDecision got = Check(f);
		if (got != want)
		{
			std::fprintf(stderr, "MISMATCH line=%d want=%u got=%u\n", line, (unsigned)want, (unsigned)got);
			assert(got == want);
		}
	}
#define Expect(f, want) ExpectAt((f), (want), __LINE__)

	void TestValidDirectAndSnap()
	{
		Fixture fx;
		uint32_t units = 0;
		assert(Check(fx.f, &units) == DedupDecision::Hit);
		assert(units == 3);

		fx.f.ownerSpanMax = 1024;
		fx.ResetSnap(BoundSource::SnapCpu);
		assert(Check(fx.f) == DedupDecision::Hit);

		fx.ResetSnap(BoundSource::SnapGpuPromoted);
		assert(Check(fx.f) == DedupDecision::Hit);
	}

	void TestSnapSlotReuseAndGates()
	{
		Fixture fx;
		fx.ResetSnap();
		fx.f.snapSlot = 0;
		Expect(fx.f, DedupDecision::RejectSnapSlot);
		fx.f.snapSlot = 9; // > snapCount
		Expect(fx.f, DedupDecision::RejectSnapSlot);

		fx.ResetSnap();
		fx.f.snapSerial = 0;
		Expect(fx.f, DedupDecision::RejectSnapSerial);
		fx.f.snapSerial = 42;
		fx.f.boundSnapSerial = 41;
		Expect(fx.f, DedupDecision::RejectSnapSerial);

		fx.ResetSnap();
		fx.f.snapGen = fx.f.ringGen - 1;
		Expect(fx.f, DedupDecision::RejectSnapGen);

		fx.ResetSnap();
		fx.f.snapSize = fx.f.bindSize - 16;
		Expect(fx.f, DedupDecision::RejectRange);
		fx.f.snapSize = fx.f.bindSize;
		fx.f.snapCacheOff = fx.f.bindOffset + 256;
		Expect(fx.f, DedupDecision::RejectRange);

		fx.ResetSnap();
		fx.f.snapRingOff = fx.f.currentBindingOffset + 64;
		Expect(fx.f, DedupDecision::RejectSnapOverlap);
		fx.f.snapRingOff = fx.f.currentBindingOffset;
		fx.f.currentBindingOffset += 64;
		Expect(fx.f, DedupDecision::RejectCurrentState);

		fx.ResetSnap();
		fx.f.currentBindingBufferIsRing = false;
		Expect(fx.f, DedupDecision::RejectCurrentState);
		fx.f.currentBindingBufferIsRing = true;
		fx.f.proofBufferIsRing = false;
		Expect(fx.f, DedupDecision::RejectCurrentState);
	}

	void TestTouchClockOverflowAndBounds()
	{
		uint32_t clock = UINT32_MAX - 1;
		bool overflow = false;
		assert(BumpTouchClock(clock, overflow) == true);
		assert(clock == UINT32_MAX && !overflow);
		assert(BumpTouchClock(clock, overflow) == false);
		assert(clock == UINT32_MAX && overflow);
		assert(BumpTouchClock(clock, overflow) == false);
		assert(clock == UINT32_MAX && overflow);

		Fixture fx;
		fx.f.touchOverflow = true;
		Expect(fx.f, DedupDecision::RejectTouchOverflow);

		fx.ResetDirect();
		fx.f.unitTouchSeq = nullptr;
		Expect(fx.f, DedupDecision::RejectTouchOverflow);

		fx.ResetDirect();
		fx.f.ownerHighWater = 18; // u1=19
		Expect(fx.f, DedupDecision::RejectTouchOverflow);

		fx.ResetDirect();
		fx.f.unitTouchCount = 18;
		Expect(fx.f, DedupDecision::RejectTouchOverflow);

		uint32_t u0 = 0, u1 = 0;
		assert(!ComputeUnitRange(0, 0, 0x1000, u0, u1));
		assert(!ComputeUnitRange(0xFFFFFFFFu, 2, 0x1000, u0, u1));
		assert(!ComputeUnitRange(0x1000, 0x1001, 0x1000, u0, u1));
		assert(ComputeUnitRange(0, 1, 0x1000, u0, u1) && u0 == 0 && u1 == 1);
		assert(ComputeUnitRange(0x1000, 0x300, 0x100000, u0, u1) && u0 == 16 && u1 == 19);
		assert(ComputeUnitRange(0, 0xFFFFFFFFu, 0xFFFFFFFFu, u0, u1) && u1 == 0x1000000u);
	}

	void TestTouchNeighborAndSameUnitNonOverlap()
	{
		Fixture fx;
		fx.ResetSnap();
		// Neighbor 256B unit in the same 4KB chunk outside [16,19) must not reject.
		fx.touches[19] = 1;
		assert(Check(fx.f) == DedupDecision::Hit);

		// Covered unit touch changed => reject, without mutating directHitBlocked (same-unit non-overlap case).
		assert(fx.f.snapDirectHitBlocked == false);
		fx.touches[17] = 1;
		Expect(fx.f, DedupDecision::RejectTouchChanged);
		assert(fx.f.snapDirectHitBlocked == false);

		// Original exact-overlap path may later mark blocked; V3 must observe and reject.
		fx.ResetSnap();
		fx.f.snapDirectHitBlocked = true;
		Expect(fx.f, DedupDecision::RejectSnapOverlap);
		assert(fx.f.snapDirectHitBlocked == true);

		// DirectRec follows the same per-unit rule.
		fx.ResetDirect();
		fx.touches[19] = 1;
		assert(Check(fx.f) == DedupDecision::Hit);
		fx.touches[16] = 1;
		Expect(fx.f, DedupDecision::RejectTouchChanged);

		// Unknown/indirect invalidation fail-closed.
		fx.ResetSnap();
		fx.f.unknownWrite = true;
		Expect(fx.f, DedupDecision::RejectUnknownWrite);
	}

	void TestOwnerSpanHighWaterAndRecId()
	{
		Fixture fx;
		fx.f.ownerSpanMax = 2; // binding spans 3 units
		Expect(fx.f, DedupDecision::RejectOwnerSpan);

		fx.ResetDirect();
		fx.owner[17] = 3;
		Expect(fx.f, DedupDecision::RejectOwnerMismatch);

		// recId is 1-based: recId+1 in owner is a mismatch.
		fx.ResetDirect();
		fx.owner[16] = fx.f.direct.shadowRecId + 1;
		Expect(fx.f, DedupDecision::RejectOwnerMismatch);

		fx.ResetDirect();
		fx.f.direct.shadowRecId = 0;
		Expect(fx.f, DedupDecision::RejectDirectRec);
		fx.f.direct.shadowRecId = fx.f.direct.recCount + 1;
		Expect(fx.f, DedupDecision::RejectDirectRec);

		fx.ResetDirect();
		fx.f.boundSize = 0x200; // smaller than bindSize
		Expect(fx.f, DedupDecision::RejectRange);
		fx.f.boundSize = 0x400; // larger than bindSize
		Expect(fx.f, DedupDecision::RejectRange);
		fx.f.boundSize = fx.f.bindSize;
		fx.f.boundCacheOffset = fx.f.bindOffset + 256;
		Expect(fx.f, DedupDecision::RejectRange);
	}

	void TestDirectSourceAndMetadata()
	{
		Fixture fx;
		fx.f.direct.shadowFromMirror = true;
		Expect(fx.f, DedupDecision::RejectScratchOrMirror);
		fx.ResetDirect();
		fx.f.direct.shadowBufferIsRing = false;
		Expect(fx.f, DedupDecision::RejectScratchOrMirror);
		fx.ResetDirect();
		fx.f.direct.shadowValid = false;
		Expect(fx.f, DedupDecision::RejectScratchOrMirror);

		fx.ResetDirect();
		fx.f.direct.recGeneration = fx.f.ringGen - 1;
		Expect(fx.f, DedupDecision::RejectDirectRec);
		fx.f.direct.recGeneration = fx.f.ringGen;
		fx.f.direct.currentRingGeneration = fx.f.ringGen;
		fx.f.direct.recLength = 0;
		Expect(fx.f, DedupDecision::RejectDirectRec);

		fx.ResetDirect();
		fx.f.direct.shadowRingOffset += 256;
		Expect(fx.f, DedupDecision::RejectDirectRec);

		fx.ResetDirect();
		fx.f.boundGuestAddress ^= 0x1000;
		Expect(fx.f, DedupDecision::RejectGuestMeta);
		fx.f.boundGuestAddress = fx.f.guestAddress;
		fx.f.boundStride = 32;
		Expect(fx.f, DedupDecision::RejectGuestMeta);
	}

	void TestBindGenCurrentStateAndGenerations()
	{
		Fixture fx;
		fx.f.bindGen = 8;
		Expect(fx.f, DedupDecision::RejectBindGen);

		fx.ResetDirect();
		fx.f.currentBindGen = 8;
		Expect(fx.f, DedupDecision::RejectBindGen);
		fx.f.currentBindGen = fx.f.bindGen;
		fx.f.boundBindGen = 6;
		Expect(fx.f, DedupDecision::RejectBindGen);

		fx.ResetDirect();
		fx.f.currentBindingOffset += 16;
		Expect(fx.f, DedupDecision::RejectCurrentState);
		fx.f.currentBindingOffset = fx.f.proofOffset;
		fx.f.boundValid = false;
		Expect(fx.f, DedupDecision::RejectCurrentState);

		fx.ResetDirect();
		fx.f.boundInvSeq = fx.f.invSeq + 1;
		Expect(fx.f, DedupDecision::RejectInvSeq);

		fx.ResetDirect();
		fx.f.boundRingGen = fx.f.ringGen - 1;
		Expect(fx.f, DedupDecision::RejectRingGen);

		fx.ResetSnap();
		fx.f.snapInvSeq = fx.f.invSeq + 1;
		Expect(fx.f, DedupDecision::RejectSnapInvSeq);
		fx.f.snapInvSeq = fx.f.invSeq;
		fx.f.snapGen = fx.f.ringGen - 1;
		Expect(fx.f, DedupDecision::RejectSnapGen);
	}

	void TestScratchMirrorAndGpuPending()
	{
		Fixture fx;
		fx.ResetSnap(BoundSource::SnapCpu);
		fx.f.snapHasUniformScratch = true;
		Expect(fx.f, DedupDecision::RejectScratchOrMirror);
		fx.ResetSnap(BoundSource::SnapCpu);
		fx.f.snapHasMirrorPiece = true;
		Expect(fx.f, DedupDecision::RejectScratchOrMirror);
		fx.ResetSnap(BoundSource::SnapCpu);
		fx.f.snapSourceMask |= kSourceMaskScratchFill;
		Expect(fx.f, DedupDecision::RejectScratchOrMirror);

		fx.ResetSnap(BoundSource::SnapCpu);
		fx.f.snapCpuReadable = false;
		Expect(fx.f, DedupDecision::RejectSnapGpuPending);
		fx.f.snapCpuReadable = true;
		fx.f.snapGpuCopyPending = true;
		Expect(fx.f, DedupDecision::RejectSnapGpuPending);

		fx.ResetSnap(BoundSource::SnapGpuPromoted);
		fx.f.snapGpuPromotionReady = false;
		Expect(fx.f, DedupDecision::RejectSnapGpuPending);
		fx.f.snapGpuPromotionReady = true;
		fx.f.snapGpuCopyPending = true;
		Expect(fx.f, DedupDecision::RejectSnapGpuPending);
		fx.f.snapGpuCopyPending = false;
		assert(Check(fx.f) == DedupDecision::Hit);
	}

	void TestLastNotOkAndFallbackRecovery()
	{
		Fixture fx;
		fx.ResetDirect();
		fx.f.lastOk = false;
		Expect(fx.f, DedupDecision::RejectLastNotOk);
		fx.f.lastOk = true;
		fx.f.boundSource = BoundSource::Fallback;
		Expect(fx.f, DedupDecision::RejectSource);
		fx.f.boundSource = BoundSource::None;
		Expect(fx.f, DedupDecision::RejectSource);

		// After a real successful ring bind writes proof again, same facts become Hit.
		fx.ResetDirect();
		fx.f.lastOk = true;
		fx.f.boundSource = BoundSource::DirectRec;
		assert(Check(fx.f) == DedupDecision::Hit);
	}

	void TestTouchClearGenerationModel()
	{
		Fixture fx;
		fx.ResetSnap();
		// Model wyRingClearGenRecords: old V3 proof invalidated while orphan-rebind state remains.
		const bool savedBoundValid = fx.f.boundValid;
		const bool savedBufferIsRing = fx.f.currentBindingBufferIsRing;
		const uint32_t savedCurrentOffset = fx.f.currentBindingOffset;
		fx.f.lastOk = false;
		fx.f.boundSource = BoundSource::None;
		fx.f.boundTouchSeq = 0;
		fx.f.boundInvSeq = 0;
		fx.f.boundRingGen = UINT32_MAX;
		fx.f.boundSize = 0;
		Expect(fx.f, DedupDecision::RejectLastNotOk);
		assert(fx.f.boundValid == savedBoundValid);
		assert(fx.f.currentBindingBufferIsRing == savedBufferIsRing);
		assert(fx.f.currentBindingOffset == savedCurrentOffset);

		// After full clear + new gen, old snapshot must not hit via stale serial/gen.
		fx.ResetSnap();
		fx.f.ringGen += 1;
		fx.f.boundRingGen = fx.f.ringGen;
		Expect(fx.f, DedupDecision::RejectSnapGen);
	}

	void TestNotCandidateAndIntegerEdges()
	{
		Fixture fx;
		fx.f.mode = 0;
		Expect(fx.f, DedupDecision::NotCandidate);
		fx.f.mode = 2;
		fx.f.indexValid = false;
		Expect(fx.f, DedupDecision::NotCandidate);
		fx.f.indexValid = true;
		fx.f.useHostMemoryForCache = true;
		Expect(fx.f, DedupDecision::NotCandidate);
		fx.f.useHostMemoryForCache = false;
		fx.f.ringActive = false;
		Expect(fx.f, DedupDecision::NotCandidate);

		fx.ResetDirect();
		fx.f.bindSize = 0;
		Expect(fx.f, DedupDecision::RejectRange);
		fx.ResetDirect();
		fx.f.bindOffset = UINT32_MAX - 10;
		fx.f.bindSize = 20;
		Expect(fx.f, DedupDecision::RejectRange);
		fx.ResetDirect();
		fx.f.bindOffset = 0;
		fx.f.bindSize = 1;
		// Valid range but owner/touch proof for offset 0 is absent.
		fx.f.boundCacheOffset = 0;
		fx.f.boundSize = 1;
		fx.f.direct.shadowCacheOffset = 0;
		fx.f.direct.cacheOffset = 0;
		fx.f.direct.fixedBufferSize = 1;
		fx.f.direct.shadowCacheSize = 1;
		fx.f.direct.recCacheOffset = 0;
		fx.f.direct.recLength = 1;
		fx.f.direct.recRingOffset = fx.f.proofOffset;
		fx.f.direct.shadowRingOffset = fx.f.proofOffset;
		for (uint32_t u = 0; u < 19; ++u)
			fx.owner[u] = 0;
		fx.owner[0] = 1;
		fx.touches[0] = 0;
		assert(Check(fx.f) == DedupDecision::Hit);
	}

	void TestBoundSourceSnapshotOverlapAndGpuPendingFlags()
	{
		Fixture fx;
		fx.ResetSnap(BoundSource::SnapCpu);
		fx.f.snapCpuReadable = true;
		fx.f.snapGpuCopyPending = false;
		fx.f.snapDirectHitBlocked = false;
		assert(Check(fx.f) == DedupDecision::Hit);
		fx.f.snapDirectHitBlocked = true;
		Expect(fx.f, DedupDecision::RejectSnapOverlap);
	}
}

int main()
{
	TestValidDirectAndSnap();
	TestSnapSlotReuseAndGates();
	TestTouchClockOverflowAndBounds();
	TestTouchNeighborAndSameUnitNonOverlap();
	TestOwnerSpanHighWaterAndRecId();
	TestDirectSourceAndMetadata();
	TestBindGenCurrentStateAndGenerations();
	TestScratchMirrorAndGpuPending();
	TestLastNotOkAndFallbackRecovery();
	TestTouchClearGenerationModel();
	TestNotCandidateAndIntegerEdges();
	TestBoundSourceSnapshotOverlapAndGpuPendingFlags();
	std::printf("WyRingDedupV3PolicyTests: all passed\n");
	return 0;
}