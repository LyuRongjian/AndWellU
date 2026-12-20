#include <cassert>
#include <cstdint>
#include <cstdio>
#include <set>
#include "Cafe/HW/Latte/Renderer/Vulkan/WyD720ShadowState.h"

using namespace AndWellUD720;

static void TestEligibility()
{
	EligibilityParams p{};
	p.isDepth = true;
	p.vkFormat = kFormatD32Sfloat;
	p.hasStencil = false;
	p.width = 1280;
	p.height = 720;
	p.mipLevels = 1;
	p.depth = 1;
	p.is2D = true;
	assert(IsEligible(p));

	EligibilityParams e = p; e.vkFormat = 124; assert(!IsEligible(e)); // D16_UNORM
	e = p; e.hasStencil = true; assert(!IsEligible(e));
	e = p; e.width = 1920; assert(!IsEligible(e));
	e = p; e.height = 1080; assert(!IsEligible(e));
	e = p; e.mipLevels = 2; assert(!IsEligible(e));
	e = p; e.depth = 2; assert(!IsEligible(e));
	e = p; e.is2D = false; assert(!IsEligible(e));
	e = p; e.compatibleRelations = 1; assert(!IsEligible(e));
	e = p; e.dataOverlaps = 1; assert(!IsEligible(e));
	e = p; e.dataOverlaps = 1; e.aliasTrackingEnabled = true; assert(IsEligible(e)); // overlaps are allowed only when watched
	e = p; e.aliasTrackingEnabled = false;
	e = p; e.reloadFromDynamic = true; assert(!IsEligible(e));
	e = p; e.isDepth = false; assert(!IsEligible(e));
}

static void TestPerSnapshotCleanIsolation()
{
	SnapshotBook book(16);
	SnapshotKey a{ 1, 0, 0 };
	SnapshotKey b{ 1, 1, 0 };
	auto ra = book.Acquire(a, 1);
	assert(ra.needsCopy);
	assert(book.MarkClean(a, ra.entry.uid, 1));
	assert(!book.Acquire(a, 1).needsCopy);

	// Write bumps the shared texture generation. B copies and is marked clean; A must remain dirty.
	auto rb = book.Acquire(b, 2);
	assert(rb.needsCopy);
	assert(rb.entry.uid != ra.entry.uid);
	assert(book.MarkClean(b, rb.entry.uid, 2));
	assert(!book.Acquire(b, 2).needsCopy);
	assert(book.Acquire(a, 2).needsCopy);
}

static void TestAbaAndCrossSlot()
{
	SnapshotBook book(16);
	SnapshotKey a{ 7, 0, 0x12345000u };
	SnapshotKey b{ 7, 1, 0x12345000u };
	auto ra = book.Acquire(a, 1);
	assert(ra.needsCopy);
	assert(book.MarkClean(a, ra.entry.uid, 1));
	auto rb = book.Acquire(b, 1);
	assert(rb.needsCopy);
	assert(book.MarkClean(b, rb.entry.uid, 1));

	// A->B->A with a write between B and A.
	assert(book.Acquire(a, 2).needsCopy);
	auto ra2 = book.Acquire(a, 2);
	assert(ra2.entry.uid == ra.entry.uid);
	assert(book.MarkClean(a, ra.entry.uid, 2));
	assert(!book.Acquire(a, 2).needsCopy);
	assert(book.Acquire(b, 2).needsCopy);
	assert(book.MarkClean(b, rb.entry.uid, 2));
	assert(!book.Acquire(b, 2).needsCopy);
	assert(!book.Acquire(a, 2).needsCopy);

	// Swizzle is part of the key: a different sampler swizzle must not alias the same slot.
	SnapshotKey c{ 7, 0, 0x00010000u };
	auto rc = book.Acquire(c, 2);
	assert(rc.needsCopy);
	assert(rc.entry.uid != ra.entry.uid);
}

static void TestLifecycleAndTextureReuse()
{
	SnapshotBook book(16);
	SnapshotKey oldA{ 100, 0, 0 };
	SnapshotKey oldB{ 100, 1, 0 };
	auto a = book.Acquire(oldA, 1);
	book.MarkClean(oldA, a.entry.uid, 1);
	auto b = book.Acquire(oldB, 1);
	assert(book.Size() == 2);
	auto released = book.ReleaseTexture(100);
	assert(released.size() == 2);
	assert(book.Size() == 0);
	std::set<uint64_t> oldUids;
	for (auto& e : released) oldUids.insert(e.uid);
	assert(oldUids.count(a.entry.uid) && oldUids.count(b.entry.uid));

	// A new texture object (even if the old pointer address is reused) gets a new unique id and uid.
	SnapshotKey newA{ 101, 0, 0 };
	auto na = book.Acquire(newA, 1);
	assert(na.needsCopy);
	assert(!oldUids.count(na.entry.uid));
	assert(!book.MarkClean(oldA, a.entry.uid, 1)); // old key is gone
}

static void TestEvictionAndUid()
{
	SnapshotBook book(2);
	SnapshotKey k1{ 1, 0, 0 }, k2{ 1, 1, 0 }, k3{ 1, 2, 0 };
	auto r1 = book.Acquire(k1, 1);
	book.MarkClean(k1, r1.entry.uid, 1);
	auto r2 = book.Acquire(k2, 1);
	book.MarkClean(k2, r2.entry.uid, 1);
	// Touch k1 so k2 is the least-recently-used entry.
	auto r1b = book.Acquire(k1, 1);
	assert(r1b.entry.uid == r1.entry.uid && !r1b.needsCopy);
	auto r3 = book.Acquire(k3, 1);
	assert(r3.needsCopy);
	assert(r3.evicted.size() == 1);
	assert(r3.evicted[0].key == k2);
	assert(r3.evicted[0].uid == r2.entry.uid);
	assert(book.Size() == 2);
	// Re-acquiring the evicted key creates a new uid, so a stale descriptor-set shadow key
	// cannot mistake the new snapshot for the old one.
	auto r2b = book.Acquire(k2, 1);
	assert(r2b.needsCopy);
	assert(r2b.entry.uid != r2.entry.uid);
	assert(!book.MarkClean(k2, r2.entry.uid, 1)); // stale uid must not mark new entry clean
}

static void TestInFlightDeferredFree()
{
	DeferredFreeQueue<uint32_t> queue;
	queue.Push(11, 5);
	queue.Push(22, 6);
	std::vector<uint32_t> freed;
	queue.Drain(5, [&](uint32_t v) { freed.push_back(v); }); // HasCommandBufferFinished(5) == (5 > 5) == false
	assert(freed.empty());
	assert(queue.Size() == 2);
	queue.Drain(6, [&](uint32_t v) { freed.push_back(v); }); // id 5 finished
	assert(freed.size() == 1 && freed[0] == 11);
	assert(queue.Size() == 1);
	queue.Drain(7, [&](uint32_t v) { freed.push_back(v); }); // id 6 finished
	assert(freed.size() == 2 && freed[1] == 22);
	assert(queue.Size() == 0);

	queue.Push(33, 10);
	queue.Push(44, 11);
	freed.clear();
	queue.Clear([&](uint32_t v) { freed.push_back(v); }); // shutdown path
	assert(freed.size() == 2 && queue.Size() == 0);
}

static void TestUnknownEventInvalidationModel()
{
	// Mirrors LatteTextureVk::wyD720ShadowCheckEvents(): an engine write/update event bumps the
	// texture write generation and therefore invalidates every snapshot of that texture.
	SnapshotBook book(16);
	SnapshotKey slot0{ 9, 0, 0 }, slot1{ 9, 1, 0 };
	uint64_t textureGen = 1;
	auto r0 = book.Acquire(slot0, textureGen);
	book.MarkClean(slot0, r0.entry.uid, textureGen);
	auto r1 = book.Acquire(slot1, textureGen);
	book.MarkClean(slot1, r1.entry.uid, textureGen);
	assert(!book.Acquire(slot0, textureGen).needsCopy);
	assert(!book.Acquire(slot1, textureGen).needsCopy);
	++textureGen; // event or explicit write (clear/load/copy/attachment)
	assert(book.Acquire(slot0, textureGen).needsCopy);
	assert(book.Acquire(slot1, textureGen).needsCopy);
}

int main()
{
	TestEligibility();
	TestPerSnapshotCleanIsolation();
	TestAbaAndCrossSlot();
	TestLifecycleAndTextureReuse();
	TestEvictionAndUid();
	TestInFlightDeferredFree();
	TestUnknownEventInvalidationModel();
	printf("WyD720SnapshotTests: all passed\n");
	return 0;
}