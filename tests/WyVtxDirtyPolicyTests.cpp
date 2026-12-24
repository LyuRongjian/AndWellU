#include <cassert>
#include <cstdint>
#include <vector>
#include "Cafe/HW/Latte/Core/WyVtxDirtyPolicy.h"

using namespace WyVtxDirtyPolicy;

static BindingProof MakeBaseProof(std::vector<uint32_t>& owner)
{
	constexpr uint32_t kCacheSize = 0x100000;
	constexpr uint32_t kUnitShift = 8;
	owner.assign(kCacheSize >> kUnitShift, 3);
	BindingProof in{};
	in.ringActive = true;
	in.shadowValid = true;
	in.shadowFromMirror = false;
	in.shadowBufferIsRing = true;
	in.bindGenEqual = true;
	in.ringGenEqual = true;
	in.guestAddress = 0x12345;
	in.shadowGuestAddress = 0x12345;
	in.stride = 16;
	in.shadowStride = 16;
	in.cacheOffset = 0x1000;
	in.shadowCacheOffset = 0x1000;
	in.fixedBufferSize = 0x400;
	in.shadowCacheSize = 0x400;
	in.shadowRecId = 3;
	in.recCount = 5;
	in.recGeneration = 7;
	in.currentRingGeneration = 7;
	in.recCacheOffset = 0x800;
	in.recLength = 0x2000;
	in.recRingOffset = 0x100;
	in.shadowRingOffset = 0x900; // recRingOffset + (cacheOffset - recCacheOffset)
	in.ringCacheSize = kCacheSize;
	in.owner = owner.data();
	in.ownerUnitCount = owner.size();
	in.maxOwnerUnits = 1024;
	return in;
}

int main()
{
	std::vector<uint32_t> owner;
	// Normal coverage is accepted and reports the actual 256B units touched.
	{
		auto in = MakeBaseProof(owner);
		uint32_t units = 0;
		assert(CheckBinding(in, &units) == BindingCheck::Ok);
		assert(units == 4); // [0x1000,0x1400) spans units 0x10..0x13
	}
	// Same-generation ring owner overwritten by another upload after the bind -> reject.
	{
		auto in = MakeBaseProof(owner);
		owner[18] = 4;
		assert(CheckBinding(in) == BindingCheck::OwnerMismatch);
	}
	// Tail outside the watched snapshot size -> reject as TailMiss.
	{
		assert(CheckSnapshotRange(true, 0x3FF, 0x400, false, true, true, true, true) == SnapshotCheck::TailMiss);
		assert(CheckSnapshotRange(true, 0x400, 0x400, false, true, true, true, true) == SnapshotCheck::Ok);
		assert(CheckSnapshotRange(false, 0x400, 0x400, false, true, true, true, true) == SnapshotCheck::Invalid);
	}
	// Streamout / non-RAMOnly -> reject.
	{
		assert(CheckSnapshotRange(true, 0x400, 0x400, true, true, true, true, true) == SnapshotCheck::Streamout);
		assert(CheckSnapshotRange(true, 0x400, 0x400, false, false, true, true, true) == SnapshotCheck::Streamout);
	}
	// Watch missing, uncovered or dirty -> reject.
	{
		assert(CheckSnapshotRange(true, 0x400, 0x400, false, true, false, true, true) == SnapshotCheck::NoWatch);
		assert(CheckSnapshotRange(true, 0x400, 0x400, false, true, true, false, true) == SnapshotCheck::NoWatch);
		assert(CheckSnapshotRange(true, 0x400, 0x400, false, true, true, true, false) == SnapshotCheck::WatchDirty);
	}
	// Cross command buffer / reset generation mismatch -> reject.
	{
		auto in = MakeBaseProof(owner);
		in.bindGenEqual = false;
		assert(CheckBinding(in) == BindingCheck::BindGeneration);
	}
	// Shadow state rejections.
	{
		auto in = MakeBaseProof(owner);
		in.shadowValid = false;
		assert(CheckBinding(in) == BindingCheck::ShadowInvalid);
		in = MakeBaseProof(owner);
		in.shadowFromMirror = true;
		assert(CheckBinding(in) == BindingCheck::ShadowInvalid);
		in = MakeBaseProof(owner);
		in.shadowBufferIsRing = false;
		assert(CheckBinding(in) == BindingCheck::NotRing);
		in = MakeBaseProof(owner);
		in.ringGenEqual = false;
		assert(CheckBinding(in) == BindingCheck::RingGeneration);
		in = MakeBaseProof(owner);
		in.shadowGuestAddress++;
		assert(CheckBinding(in) == BindingCheck::GuestMeta);
		in = MakeBaseProof(owner);
		in.shadowStride++;
		assert(CheckBinding(in) == BindingCheck::GuestMeta);
		in = MakeBaseProof(owner);
		in.shadowCacheOffset += 0x100;
		assert(CheckBinding(in) == BindingCheck::CacheOffset);
		in = MakeBaseProof(owner);
		in.shadowCacheSize -= 0x100;
		assert(CheckBinding(in) == BindingCheck::CacheSize);
	}
	// Record and ring-offset proof rejections.
	{
		auto in = MakeBaseProof(owner);
		in.shadowRecId = 0;
		assert(CheckBinding(in) == BindingCheck::RecordInvalid);
		in = MakeBaseProof(owner);
		in.recGeneration++;
		assert(CheckBinding(in) == BindingCheck::RecordGeneration);
		in = MakeBaseProof(owner);
		in.recLength = 0x100;
		assert(CheckBinding(in) == BindingCheck::RecordRange);
		in = MakeBaseProof(owner);
		in.shadowRingOffset += 0x100;
		assert(CheckBinding(in) == BindingCheck::RingOffset);
		in = MakeBaseProof(owner);
		in.owner = nullptr;
		assert(CheckBinding(in) == BindingCheck::Invalid);
	}
	// Owner span cap: 1024 units accepted, 1025 units rejected (aligned and unaligned).
	{
		constexpr uint32_t kCacheSize = 0x200000;
		std::vector<uint32_t> bigOwner(kCacheSize >> 8, 3);
		auto in = MakeBaseProof(bigOwner);
		in.ringCacheSize = kCacheSize;
		in.shadowCacheOffset = in.cacheOffset = 0x1000;
		in.fixedBufferSize = in.shadowCacheSize = 0x40000; // exactly 1024 units, aligned
		in.recCacheOffset = 0x800;
		in.recLength = 0x80000;
		in.recRingOffset = 0x100;
		in.shadowRingOffset = 0x100 + (0x1000 - 0x800);
		in.owner = bigOwner.data();
		in.ownerUnitCount = bigOwner.size();
		uint32_t units = 0;
		assert(CheckBinding(in, &units) == BindingCheck::Ok);
		assert(units == 1024);
		in.fixedBufferSize = in.shadowCacheSize = 0x40001; // unaligned end and > cap
		assert(CheckBinding(in, &units) == BindingCheck::OwnerSpanReject);
		in.fixedBufferSize = in.shadowCacheSize = 0x40000;
		in.shadowCacheOffset = in.cacheOffset = 0x1080; // unaligned start pushes touched units to 1025
		in.shadowRingOffset = 0x100 + (0x1080 - 0x800);
		assert(CheckBinding(in, &units) == BindingCheck::OwnerSpanReject);
		assert(units == 1025);
	}
	return 0;
}