#include <cassert>
#include <cstdint>
#include <cstdio>
#include "Cafe/HW/Latte/Core/WyClrShadowState.h"

using namespace WyClrShadow;

static void TestShadowLifecycleAndFifo()
{
	State s;
	assert(!s.open && s.fbo == 0 && s.fboFull == 0 && s.fifoPending == 0);

	const uint64_t fboA = 0x1122334455667788ULL;
	s.Open(0x55667788u, fboA, true);
	assert(s.open && s.fbo == 0x55667788u && s.fboFull == fboA);
	assert(s.lastFbo == 0x55667788u && s.lastFboFull == fboA);
	assert(s.CapacityOk());

	for (uint32_t i = 0; i < State::kMaxPending; ++i)
		assert(s.Enqueue());
	assert(s.fifoPending == State::kMaxPending);
	assert(!s.CapacityOk());
	assert(!s.Enqueue());

	s.Dequeue(5);
	assert(s.fifoPending == State::kMaxPending - 5);
	assert(s.CapacityOk());
	s.Dequeue(1000);
	assert(s.fifoPending == 0);

	const uint32_t closed = s.Close();
	assert(closed == 0x55667788u);
	assert(!s.open && s.fbo == 0 && s.fboFull == 0 && s.fifoPending == 0);
}

static void TestFboDestroyedInvalidatesReferences()
{
	State s;
	const uint64_t fboA = 0x1111222233334444ULL;
	const uint64_t fboB = 0x5555666677778888ULL;

	// Destroying the open shadow FBO closes the shadow pass and clears both full/32-bit refs.
	s.Open((uint32_t)fboA, fboA, true);
	s.actualTargetOpen = true;
	s.needsReopen = true;
	assert(s.Enqueue(3));
	uint32_t closed = 0;
	assert(s.OnFboDestroyed(fboA, closed));
	assert(closed == (uint32_t)fboA);
	assert(!s.open && s.fbo == 0 && s.fboFull == 0 && s.fifoPending == 0);
	assert(s.lastFbo == 0 && s.lastFboFull == 0 && !s.actualTargetOpen && !s.needsReopen);

	// Destroying the saved last target while another target is open must not close the shadow,
	// but must prevent a later reopen through the dangling full pointer.
	s.Open((uint32_t)fboA, fboA, true);
	s.LastTarget((uint32_t)fboB, fboB);
	assert(!s.OnFboDestroyed(fboB, closed));
	assert(s.open && s.fbo == (uint32_t)fboA && s.fboFull == fboA);
	assert(s.lastFbo == 0 && s.lastFboFull == 0);

	// Unrelated destruction keeps everything intact.
	s.Open((uint32_t)fboA, fboA, true);
	assert(!s.OnFboDestroyed(0x9999AAAABBBBCCCCULL, closed));
	assert(s.open && s.lastFboFull == fboA);
}

static void TestClearScopeNestingAndQueueFlag()
{
	ClearScope c;
	assert(!c.active);
	const uint32_t id1 = c.Enter(1, 0x10u, 0x1000u, 0x050002D0u, 0x816u, 1, 0, 1, 100, 200);
	assert(id1 != 0 && c.active && c.depth == 1 && c.mode == 1);
	assert(c.fbo == 0x10u && c.texPhys == 0x1000u && c.texExt == 0x050002D0u && c.texFmt == 0x816u);
	assert(c.slice == 1 && c.mip == 0 && c.aliasClass == 1 && c.rangeStart == 100 && c.rangeEnd == 200);

	// A nested clear wrapper shares the outer call id and descriptor.
	const uint32_t id2 = c.Enter(0, 0x20u, 0x2000u, 0, 0, 2, 1, 0, 0, 0);
	assert(id2 == id1 && c.depth == 2 && c.mode == 1 && c.fbo == 0x10u && c.texPhys == 0x1000u);

	c.seenNoop = true;
	c.queued = true;
	assert(c.Leave(id1) == 1);
	assert(c.active && c.depth == 1 && c.queued);
	assert(c.Leave(id1) == 0);
	assert(!c.active && c.fbo == 0 && c.mode == 0 && !c.queued);

	// A new independent clear gets a new id and starts with a clean queued/no-op state.
	const uint32_t id3 = c.Enter(1, 0x10u, 0x3000u, 0, 0, 0, 0, 1, 0, 0);
	assert(id3 != id1 && c.active && c.depth == 1 && !c.queued && !c.seenNoop);
	assert(c.Leave(0xDEADBEEFu) == 0 && c.active); // stray token ignored
}

static void TestTrackTableRecyclingAndPendingSettlement()
{
	TrackTable<4> tab;
	TrackKey keys[6];
	for (uint32_t i = 0; i < 6; ++i)
	{
		keys[i].fbo = 0x1000u + i;
		keys[i].texPhys = 0x2000u + i;
		keys[i].texExt = 0x050002D0u;
		keys[i].texFmt = 0x816u;
		keys[i].slice = (int32_t)i;
		keys[i].mip = 0;
	}
	uint32_t evicted = 0xFFFFFFFFu;
	for (uint32_t i = 0; i < 4; ++i)
	{
		const int32_t idx = tab.FindOrAlloc(keys[i], 10 + i, evicted);
		assert(idx == (int32_t)i && evicted == TrackTable<4>::kNoEvict);
		assert(tab.MarkPending(idx, 1));
	}
	// Matching an existing pending key reuses its slot and updates lastUse.
	evicted = 0xFFFFFFFFu;
	assert(tab.FindOrAlloc(keys[1], 100, evicted) == 1 && evicted == TrackTable<4>::kNoEvict);
	assert(tab.slots[1].lastUse == 100 && tab.slots[1].pending && tab.slots[1].pendingCalls == 1);

	// All slots are pending: no eviction is allowed and the rejected allocation is counted.
	evicted = 0xFFFFFFFFu;
	assert(tab.FindOrAlloc(keys[4], 101, evicted) == -1);
	assert(evicted == TrackTable<4>::kNoEvict && tab.overflow == 1 && tab.recycled == 0);

	// Heavier pending count coalesces into pendingCalls and Settle reports all calls for fifo accounting.
	assert(tab.MarkPending(1, 2));
	assert(tab.slots[1].pendingCalls == 3);
	State shadow;
	shadow.Open(0x1000u, 0x1000ULL, true);
	assert(shadow.Enqueue(4));
	assert(shadow.Enqueue(3));
	const uint32_t settled = tab.Settle(1, 102);
	assert(settled == 3 && !tab.slots[1].pending && tab.slots[1].pendingCalls == 0);
	shadow.Dequeue(settled);
	assert(shadow.fifoPending == 4);
	assert(tab.Settle(1, 103) == 0); // double settle is a no-op

	// Once a slot is settled, a new identity recycles the least recently used settled slot
	// (slot 1) rather than overflowing, and reports which parallel stats slot to flush.
	evicted = 0xFFFFFFFFu;
	const int32_t nidx = tab.FindOrAlloc(keys[4], 104, evicted);
	assert(nidx == 1 && evicted == 1 && tab.recycled == 1 && tab.overflow == 1);
	assert(tab.slots[1].used && tab.slots[1].key == keys[4] && !tab.slots[1].pending);
	assert(tab.slots[1].pendingCalls == 0 && tab.slots[1].lastUse == 104);

	// Pending slots are never evicted: an old pending key still matches its original slot.
	evicted = 0xFFFFFFFFu;
	assert(tab.FindOrAlloc(keys[0], 105, evicted) == 0 && evicted == TrackTable<4>::kNoEvict);
	assert(tab.slots[0].pending && tab.slots[0].key == keys[0]);

	// A further new key evicts the only settled slot (slot 1, key4); slots 0/2/3 remain pending.
	evicted = 0xFFFFFFFFu;
	assert(tab.FindOrAlloc(keys[5], 106, evicted) == 1 && evicted == 1 && tab.recycled == 2);
	assert(tab.slots[1].key == keys[5] && !tab.slots[1].pending);
}

int main()
{
	TestShadowLifecycleAndFifo();
	TestFboDestroyedInvalidatesReferences();
	TestClearScopeNestingAndQueueFlag();
	TestTrackTableRecyclingAndPendingSettlement();
	printf("WyClrShadowStateTests: all passed\n");
	return 0;
}