#include <cassert>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>
#include "Cafe/HW/Latte/Core/WyVtxSnapGuard.h"

using WyVtxSnapGuard::WouldSkipOldKeyLookup;
using WyVtxSnapGuard::kInvalidGen;

// Host-side synthetic model of the publication old-slot guard and snapshot map lifecycle.
// Mirrors: publication old-key find/erase, global generation clear, local invalidation,
// pending promotion check, same-key different-slot preservation, and diagnostic validation.
namespace
{
struct SimSlot
{
	uint32_t gen = kInvalidGen;
	uint64_t invSeq = 0;
	uint32_t cacheOff = 0;
	uint32_t size = 0;
	uint32_t serial = 0;
	bool cpuReadable = false;
	bool gpuCopyPending = false;
};

struct Sim
{
	explicit Sim(uint32_t n, bool guardOn, bool diagOn)
		: slots(n), guardEnabled(guardOn), diag(diagOn)
	{
	}

	std::vector<SimSlot> slots;
	uint32_t cursor = 0;
	std::unordered_map<uint64_t, uint32_t> latest;
	std::unordered_map<uint64_t, uint32_t> cpu;
	struct PendingItem { uint32_t slot; uint32_t serial; };
	std::vector<PendingItem> pending;
	size_t pendingHead = 0;
	uint32_t gen = 1;
	uint32_t invSeq = 1;
	uint32_t serial = 0;
	bool guardEnabled = false;
	bool diag = false;
	uint32_t guardSkip = 0;
	uint32_t guardErr = 0;

	static uint64_t Key(uint32_t off, uint32_t size)
	{
		return ((uint64_t)off << 32) | (uint64_t)size;
	}

	void GlobalRotate()
	{
		gen++; // unsigned wrap is intentional; mirrors m_wyRingGen++
		invSeq++;
		latest.clear();
		cpu.clear();
		pending.clear();
		pendingHead = 0;
	}

	void LocalInvalidate(uint32_t off, uint32_t size)
	{
		const uint64_t end = (uint64_t)off + (uint64_t)size;
		for (uint32_t i = 0; i < (uint32_t)slots.size(); ++i)
		{
			SimSlot& s = slots[i];
			if (s.size == 0 || s.gen != gen)
				continue;
			if (!((uint64_t)s.cacheOff < end && (uint64_t)off < (uint64_t)s.cacheOff + s.size))
				continue;
			const uint64_t key = Key(s.cacheOff, s.size);
			s.gen = kInvalidGen;
			// Pending entry is kept; promotion must skip it because gen no longer matches.
			auto it = latest.find(key);
			if (it != latest.end() && it->second == i)
				latest.erase(it);
			auto cit = cpu.find(key);
			if (cit != cpu.end() && cit->second == i)
				cpu.erase(cit);
		}
	}

	void DrainPending()
	{
		while (pendingHead < pending.size())
		{
			const PendingItem e = pending[pendingHead];
			SimSlot& s = slots[e.slot];
			if (s.serial != e.serial || s.gen != gen || !s.gpuCopyPending)
			{
				pendingHead++;
				continue;
			}
			s.cpuReadable = true;
			s.gpuCopyPending = false;
			cpu[Key(s.cacheOff, s.size)] = e.slot;
			pendingHead++;
		}
	}

	void Publish(uint32_t off, uint32_t size, bool cpuReadable, bool fast = true)
	{
		const uint32_t idx = cursor;
		cursor = (cursor + 1) % (uint32_t)slots.size();
		SimSlot& s = slots[idx];
		const uint64_t newKey = Key(off, size);
		if (s.size != 0 && fast)
		{
			const bool wantSkip = WouldSkipOldKeyLookup(guardEnabled, s.gen, gen);
			// Diagnostic stays on the original lookup path, then checks whether the proposed skip was safe.
			if (!wantSkip || diag)
			{
				const uint64_t oldKey = Key(s.cacheOff, s.size);
				auto it = latest.find(oldKey);
				const bool oldIsSlot = it != latest.end() && it->second == idx;
				if (oldIsSlot)
					latest.erase(it);
				auto cit = cpu.find(oldKey);
				const bool oldCpuIsSlot = cit != cpu.end() && cit->second == idx;
				if (oldCpuIsSlot)
					cpu.erase(cit);
				if (diag && wantSkip)
				{
					guardSkip++;
					if (oldIsSlot || oldCpuIsSlot)
						guardErr++;
				}
			}
		}
		s.gen = gen;
		s.invSeq = invSeq;
		s.cacheOff = off;
		s.size = size;
		s.serial = ++serial;
		s.cpuReadable = cpuReadable;
		s.gpuCopyPending = !cpuReadable;
		latest[newKey] = idx;
		if (cpuReadable)
			cpu[newKey] = idx;
		else
			pending.push_back({ idx, s.serial });
	}
};

void TestGuardPredicate()
{
	assert(WouldSkipOldKeyLookup(true, 1, 2));
	assert(!WouldSkipOldKeyLookup(false, 1, 2));
	assert(!WouldSkipOldKeyLookup(true, 2, 2));
	// Sentinel boundary: current gen == 0xFFFFFFFF must take the original path.
	assert(!WouldSkipOldKeyLookup(true, 0xFFFFFFFEu, kInvalidGen));
	assert(!WouldSkipOldKeyLookup(true, kInvalidGen, kInvalidGen));
	// Locally invalidated sentinel is stale against any normal current gen.
	assert(WouldSkipOldKeyLookup(true, kInvalidGen, 3));
}

void TestGlobalRotation()
{
	Sim sim(4, true, false);
	sim.Publish(0x100, 0x20, true);
	sim.Publish(0x200, 0x20, true);
	sim.Publish(0x300, 0x20, true);
	sim.Publish(0x400, 0x20, true);
	assert(sim.latest.size() == 4 && sim.cpu.size() == 4);
	const uint32_t oldGen = sim.gen;
	sim.GlobalRotate();
	assert(sim.gen == oldGen + 1 && sim.invSeq == 2);
	assert(sim.latest.empty() && sim.cpu.empty() && sim.pending.empty());
	// Cursor wrapped to slot 0; old slot is from the previous gen -> guard skips.
	sim.Publish(0x500, 0x20, true);
	assert(sim.latest.size() == 1 && sim.cpu.size() == 1);
	assert(sim.latest.count(Sim::Key(0x500, 0x20)) == 1);
	assert(sim.latest.count(Sim::Key(0x100, 0x20)) == 0);
}

void TestLocalInvalidation()
{
	Sim sim(4, true, false);
	sim.Publish(0x100, 0x40, true);
	assert(sim.latest[Sim::Key(0x100, 0x40)] == 0 && sim.cpu[Sim::Key(0x100, 0x40)] == 0);
	sim.LocalInvalidate(0x120, 0x8);
	assert(sim.slots[0].gen == kInvalidGen);
	assert(sim.latest.empty() && sim.cpu.empty());
	sim.Publish(0x600, 0x10, true);
	assert(sim.latest.size() == 1 && sim.cpu.size() == 1);
	assert(sim.latest.count(Sim::Key(0x600, 0x10)) == 1);
	assert(sim.latest.count(Sim::Key(0x100, 0x40)) == 0);
}

void TestPendingInvalidatedAndValidPromotion()
{
	{
		Sim sim(2, true, false);
		sim.Publish(0x100, 0x40, false);
		assert(sim.latest[Sim::Key(0x100, 0x40)] == 0);
		assert(sim.cpu.empty() && sim.pending.size() == 1);
		sim.LocalInvalidate(0x100, 0x40);
		assert(sim.slots[0].gen == kInvalidGen);
		assert(sim.latest.empty() && sim.cpu.empty());
		// Pending entry remains in the queue but must be dropped by the gen check.
		assert(sim.pending.size() == 1);
		sim.DrainPending();
		assert(sim.cpu.empty());
		assert(sim.latest.empty());
		sim.Publish(0x700, 0x10, true);
		assert(sim.latest.size() == 1 && sim.cpu.size() == 1);
		assert(sim.latest.count(Sim::Key(0x700, 0x10)) == 1);
	}
	{
		// Global rotation also clears pending entries.
		Sim sim(2, true, false);
		sim.Publish(0x100, 0x40, false);
		assert(sim.pending.size() == 1);
		sim.GlobalRotate();
		assert(sim.pending.empty() && sim.pendingHead == 0);
		sim.DrainPending();
		assert(sim.cpu.empty() && sim.latest.empty());
	}
	{
		// A still-current pending slot promotes normally.
		Sim sim(2, true, false);
		sim.Publish(0x100, 0x40, false);
		sim.DrainPending();
		assert(sim.slots[0].cpuReadable && !sim.slots[0].gpuCopyPending);
		assert(sim.cpu[Sim::Key(0x100, 0x40)] == 0);
	}
}

void TestSameKeyDifferentSlotPreserved()
{
	for (int guard = 0; guard < 2; ++guard)
	{
		Sim sim(2, guard != 0, false);
		// Slot 0: old K, then locally invalidated.
		sim.Publish(0x100, 0x40, true);
		sim.LocalInvalidate(0x100, 0x40);
		assert(sim.slots[0].gen == kInvalidGen);
		// Slot 1: fresh K is the current map target.
		sim.Publish(0x100, 0x40, true);
		assert(sim.slots[1].gen == sim.gen);
		assert(sim.latest[Sim::Key(0x100, 0x40)] == 1);
		assert(sim.cpu[Sim::Key(0x100, 0x40)] == 1);
		// Cursor wraps to slot 0 (stale gen) and publishes a different key.
		// Guard must skip old-key lookups, but even original logic must not erase slot 1.
		sim.Publish(0x800, 0x10, true);
		assert(sim.latest[Sim::Key(0x100, 0x40)] == 1);
		assert(sim.cpu[Sim::Key(0x100, 0x40)] == 1);
		assert(sim.latest[Sim::Key(0x800, 0x10)] == 0);
		assert(sim.cpu[Sim::Key(0x800, 0x10)] == 0);
	}
}

void TestGenWrapAndSentinelBoundary()
{
	{
		// Current gen becomes the sentinel value: guard must not skip; original path sees stale map pointer.
		Sim sim(2, true, false);
		sim.gen = 0xFFFFFFFEu;
		sim.invSeq = 7;
		sim.Publish(0x100, 0x40, true);
		sim.Publish(0x200, 0x40, true);
		sim.GlobalRotate();
		assert(sim.gen == kInvalidGen);
		// Simulate a stale map pointer to slot 0 (invariant violation) to prove original path runs.
		sim.latest[Sim::Key(0x100, 0x40)] = 0;
		sim.cpu[Sim::Key(0x100, 0x40)] = 0;
		sim.Publish(0x300, 0x10, true);
		assert(sim.latest.count(Sim::Key(0x100, 0x40)) == 0);
		assert(sim.cpu.count(Sim::Key(0x100, 0x40)) == 0);
		assert(sim.latest[Sim::Key(0x300, 0x10)] == 0);
	}
	{
		// Wrap from 0xFFFFFFFF to 0 with non-empty old slots: after rotation clears maps,
		// slot 0 still holds its previous (sentinel-gen) bytes and is reused on the next publication.
		Sim sim(2, true, true);
		sim.gen = kInvalidGen;
		sim.invSeq = 9;
		sim.Publish(0x100, 0x40, true); // slot 0, gen == 0xFFFFFFFF (guard must not skip: original path)
		sim.Publish(0x200, 0x40, true); // slot 1, cursor wraps back to 0
		assert(sim.cursor == 0);
		assert(sim.slots[0].size == 0x40 && sim.slots[0].gen == kInvalidGen);
		sim.GlobalRotate();
		assert(sim.gen == 0);
		assert(sim.latest.empty() && sim.cpu.empty() && sim.pending.empty());
		assert(sim.slots[0].size == 0x40 && sim.slots[0].gen == kInvalidGen); // old slot still non-empty
		const uint32_t beforeSkip = sim.guardSkip;
		sim.Publish(0x300, 0x10, true); // reuses non-empty slot 0 from previous gen -> guard skips
		assert(sim.guardSkip == beforeSkip + 1);
		assert(sim.guardErr == 0);
		assert(sim.slots[0].gen == 0 && sim.slots[0].cacheOff == 0x300 && sim.slots[0].size == 0x10);
		assert(sim.latest.size() == 1 && sim.cpu.size() == 1);
		assert(sim.latest.count(Sim::Key(0x300, 0x10)) == 1 && sim.latest.count(Sim::Key(0x100, 0x40)) == 0);
		assert(sim.cpu.count(Sim::Key(0x300, 0x10)) == 1 && sim.cpu.count(Sim::Key(0x100, 0x40)) == 0);
	}
	{
		// Sentinel boundary while currentGen == sentinel must use original path (helper check).
		assert(!WouldSkipOldKeyLookup(true, kInvalidGen, kInvalidGen));
		assert(WouldSkipOldKeyLookup(true, 0xFFFFFFFEu, 0u));
	}
}

void TestDiagnosticCatchesSkippedPointer()
{
	Sim sim(2, true, true);
	sim.Publish(0x100, 0x40, true);
	sim.Publish(0x200, 0x40, true);
	sim.LocalInvalidate(0x100, 0x40);
	assert(sim.slots[0].gen == kInvalidGen);
	assert(sim.latest.count(Sim::Key(0x100, 0x40)) == 0);
	assert(sim.cpu.count(Sim::Key(0x100, 0x40)) == 0);
	assert(sim.latest[Sim::Key(0x200, 0x40)] == 1);
	// Inject an invariant violation: maps still point at stale slot 0 with its old key.
	sim.latest[Sim::Key(0x100, 0x40)] = 0;
	sim.cpu[Sim::Key(0x100, 0x40)] = 0;
	// Cursor wraps to slot 0; diag on must run original find, count the error, and clean up.
	sim.Publish(0x300, 0x10, true);
	assert(sim.guardSkip == 1);
	assert(sim.guardErr == 1);
	assert(sim.latest.count(Sim::Key(0x100, 0x40)) == 0);
	assert(sim.cpu.count(Sim::Key(0x100, 0x40)) == 0);
	assert(sim.latest[Sim::Key(0x300, 0x10)] == 0);
	// Normal invariant-abiding publications keep error count unchanged.
	sim.Publish(0x400, 0x10, true);
	assert(sim.guardErr == 1);
}
}

int main()
{
	TestGuardPredicate();
	TestGlobalRotation();
	TestLocalInvalidation();
	TestPendingInvalidatedAndValidPromotion();
	TestSameKeyDifferentSlotPreserved();
	TestGenWrapAndSentinelBoundary();
	TestDiagnosticCatchesSkippedPointer();
	printf("WyVtxSnapGuardTests: all passed\n");
	return 0;
}