#pragma once
#include <cstdint>

// OE383d: small host-testable state helpers for the opt-in clear shadow diagnostic.
// They own the lifetime-sensitive FBO references and clear-call nesting so the same
// transitions can be covered by tests/WyClrShadowStateTests.cpp without a Vulkan device.
namespace WyClrShadow
{
	struct State
	{
		static constexpr uint32_t kMaxPending = 64;

		bool open = false;
		uint32_t fbo = 0;
		uint64_t fboFull = 0;
		uint32_t lastFbo = 0;
		uint64_t lastFboFull = 0;
		bool actualTargetOpen = false;
		bool needsReopen = false;
		uint32_t fifoPending = 0;

		void Open(uint32_t f, uint64_t ff, bool rememberTarget)
		{
			open = true;
			fbo = f;
			fboFull = ff;
			if (rememberTarget)
			{
				lastFbo = f;
				lastFboFull = ff;
			}
		}

		uint32_t Close()
		{
			const uint32_t l_old = fbo;
			open = false;
			fbo = 0;
			fboFull = 0;
			fifoPending = 0;
			return l_old;
		}

		void LastTarget(uint32_t f, uint64_t ff)
		{
			lastFbo = f;
			lastFboFull = ff;
		}

		void ClearLastTarget()
		{
			lastFbo = 0;
			lastFboFull = 0;
			actualTargetOpen = false;
			needsReopen = false;
		}

		bool CapacityOk() const
		{
			return fifoPending < kMaxPending;
		}

		bool Enqueue(uint32_t calls = 1)
		{
			if (calls == 0 || calls > kMaxPending - fifoPending)
				return false;
			fifoPending += calls;
			return true;
		}

		void Dequeue(uint32_t calls)
		{
			fifoPending = calls >= fifoPending ? 0 : fifoPending - calls;
		}

		// Returns true if the currently open shadow pass referenced the destroyed FBO.
		// Either way, any saved "last target" reference to it is invalidated so a later
		// draw cannot reopen a dangling FBO pointer.
		bool OnFboDestroyed(uint64_t destroyedFull, uint32_t& outClosedFbo)
		{
			bool closed = false;
			if (fboFull != 0 && fboFull == destroyedFull)
			{
				outClosedFbo = Close();
				closed = true;
			}
			if (lastFboFull != 0 && lastFboFull == destroyedFull)
				ClearLastTarget();
			return closed;
		}
	};

	struct ClearScope
	{
		bool active = false;
		uint32_t depth = 0;
		uint32_t id = 0;
		uint8_t mode = 0; // 0 forced/ineligible, 1 deferrable, 2 unknown
		bool seenNoop = false;
		bool queued = false;

		uint32_t fbo = 0;
		uint32_t texPhys = 0;
		uint32_t texExt = 0;
		uint32_t texFmt = 0;
		int32_t slice = 0;
		int32_t mip = 0;
		uint32_t rangeStart = 0;
		uint32_t rangeEnd = 0;
		uint8_t aliasClass = 0;

		uint32_t nextId = 0;

		void Reset()
		{
			*this = ClearScope{};
		}

		uint32_t Enter(uint8_t m, uint32_t f, uint32_t phys, uint32_t ext, uint32_t fmt,
			int32_t sl, int32_t mp, uint8_t alias, uint32_t rs, uint32_t re)
		{
			if (active)
			{
				depth++;
				return id;
			}
			const uint32_t l_nextId = nextId;
			Reset();
			nextId = l_nextId;
			active = true;
			depth = 1;
			id = ++nextId;
			if (id == 0)
				id = ++nextId;
			mode = m;
			fbo = f;
			texPhys = phys;
			texExt = ext;
			texFmt = fmt;
			slice = sl;
			mip = mp;
			aliasClass = alias;
			rangeStart = rs;
			rangeEnd = re;
			return id;
		}

		// Returns remaining nesting depth when still active, 0 when the outer scope exited.
		uint32_t Leave(uint32_t token)
		{
			if (!active || id != token)
				return 0;
			if (depth > 1)
			{
				depth--;
				return depth;
			}
			const uint32_t l_nextId = nextId;
			Reset();
			nextId = l_nextId;
			return 0;
		}
	};

	// OE383d: bounded pending-track table with deterministic recycling of settled tracks.
	// A new clear identity first reuses a matching slot, then a free slot, then the least
	// recently used non-pending slot. If every slot is still pending the allocation is
	// rejected (and counted) instead of silently overwriting unresolved work.
	struct TrackKey
	{
		uint32_t fbo = 0;
		uint32_t texPhys = 0;
		uint32_t texExt = 0;
		uint32_t texFmt = 0;
		int32_t slice = 0;
		int32_t mip = 0;

		bool operator==(const TrackKey& o) const
		{
			return fbo == o.fbo && texPhys == o.texPhys && texExt == o.texExt &&
				texFmt == o.texFmt && slice == o.slice && mip == o.mip;
		}
	};

	struct TrackSlot
	{
		bool used = false;
		bool pending = false;
		TrackKey key{};
		uint64_t lastUse = 0;
		uint32_t pendingCalls = 0;
	};

	template<uint32_t MaxTracks>
	struct TrackTable
	{
		static constexpr uint32_t kMax = MaxTracks;
		static constexpr uint32_t kNoEvict = 0xFFFFFFFFu;

		TrackSlot slots[MaxTracks]{};
		uint32_t overflow = 0;
		uint32_t recycled = 0;

		void ResetSlot(uint32_t i, const TrackKey& key, uint64_t tick)
		{
			TrackSlot& s = slots[i];
			s = TrackSlot{};
			s.used = true;
			s.key = key;
			s.lastUse = tick;
		}

		// outEvicted is set when an existing settled slot had to be recycled; the caller
		// must flush/reset any parallel per-slot statistics before reusing that index.
		int32_t FindOrAlloc(const TrackKey& key, uint64_t tick, uint32_t& outEvicted)
		{
			outEvicted = kNoEvict;
			for (uint32_t i = 0; i < MaxTracks; ++i)
			{
				if (slots[i].used && slots[i].key == key)
				{
					slots[i].lastUse = tick;
					return (int32_t)i;
				}
			}
			for (uint32_t i = 0; i < MaxTracks; ++i)
			{
				if (!slots[i].used)
				{
					ResetSlot(i, key, tick);
					return (int32_t)i;
				}
			}
			int32_t victim = -1;
			uint64_t oldest = 0;
			for (uint32_t i = 0; i < MaxTracks; ++i)
			{
				if (!slots[i].used || slots[i].pending)
					continue;
				if (victim < 0 || slots[i].lastUse < oldest)
				{
					victim = (int32_t)i;
					oldest = slots[i].lastUse;
				}
			}
			if (victim < 0)
			{
				overflow++;
				return -1;
			}
			ResetSlot((uint32_t)victim, key, tick);
			recycled++;
			outEvicted = (uint32_t)victim;
			return victim;
		}

		bool MarkPending(int32_t idx, uint32_t calls = 1)
		{
			if (idx < 0 || (uint32_t)idx >= MaxTracks || calls == 0)
				return false;
			TrackSlot& s = slots[idx];
			if (!s.used)
				return false;
			s.pending = true;
			s.pendingCalls += calls;
			return true;
		}

		// Returns the number of queued calls that were settled (0 if already resolved).
		uint32_t Settle(uint32_t idx, uint64_t tick)
		{
			if (idx >= MaxTracks || !slots[idx].used || !slots[idx].pending)
				return 0;
			TrackSlot& s = slots[idx];
			const uint32_t n = s.pendingCalls ? s.pendingCalls : 1;
			s.pending = false;
			s.pendingCalls = 0;
			s.lastUse = tick;
			return n;
		}

		void Touch(uint32_t idx, uint64_t tick)
		{
			if (idx < MaxTracks && slots[idx].used)
				slots[idx].lastUse = tick;
		}
	};
}