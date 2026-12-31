#pragma once
// Dead-store census diagnostic (debug.andwellu.dscensus=1, default OFF).
// Pure accounting: never changes render/draw/copy ops or storeOps.
//
// Tracks every attachment STORE (phys/subresource) and classifies the first
// subsequent touch of that subresource as:
//   READ : sampled, attachment LOAD, copy source, readback, snapshot source
//   KILL : full-coverage CLEAR / LOAD_OP_DONT_CARE (or full-coverage copy dst overwrite)
//   NONE : remained untouched across a frame boundary
// Statistics are grouped by (VkFormat, isDepth, width x height).

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

#include "Cemu/Logging/CemuLogging.h"

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace WyDeadStoreCensus
{
	inline bool Enabled()
	{
#if defined(__ANDROID__)
		static const bool s_en = []() -> bool {
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.dscensus", p) > 0 && p[0] == '1';
		}();
		return s_en;
#else
		return false;
#endif
	}

	struct SubKey
	{
		const void* tex;
		uint32_t mip;
		uint32_t slice;
		bool operator==(const SubKey& o) const { return tex == o.tex && mip == o.mip && slice == o.slice; }
	};
	struct SubKeyHash
	{
		size_t operator()(const SubKey& k) const
		{
			uint64_t h = (uint64_t)(uintptr_t)k.tex;
			h ^= (uint64_t)k.mip * 0x9e3779b97f4a7c15ULL + ((uint64_t)k.slice << 32);
			h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 27;
			return (size_t)h;
		}
	};

	struct GroupKey
	{
		uint32_t fmt;
		uint32_t w;
		uint32_t h;
		uint32_t depth;
		bool operator==(const GroupKey& o) const { return fmt == o.fmt && w == o.w && h == o.h && depth == o.depth; }
	};
	struct GroupKeyHash
	{
		size_t operator()(const GroupKey& k) const
		{
			uint64_t h = ((uint64_t)k.fmt << 32) ^ ((uint64_t)k.w << 16) ^ (uint64_t)k.h ^ ((uint64_t)k.depth << 63);
			h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 27;
			return (size_t)h;
		}
	};

	struct Counters
	{
		uint64_t stores = 0, read = 0, kill = 0, none = 0;
		uint64_t bytesStore = 0, bytesKill = 0;
	};

	struct Pending
	{
		GroupKey g{};
		uint32_t frame = 0;
		uint32_t phys = 0;
		uint64_t bytes = 0;
	};

	struct State
	{
		std::unordered_map<SubKey, Pending, SubKeyHash> pending;
		std::unordered_map<GroupKey, Counters, GroupKeyHash> groups;
		uint32_t bucketStart = 0;
		uint32_t bucket = 0;
		uint64_t totalStores = 0, totalRead = 0, totalKill = 0, totalNone = 0;
		uint64_t totalBytesStore = 0, totalBytesKill = 0;
	};

	inline State& S()
	{
		static State s;
		return s;
	}

	inline void LogBucket(uint32_t fr, uint32_t frames)
	{
		State& s = S();
		if (s.totalStores == 0)
			return;
		const double invF = 1.0 / (double)std::max<uint32_t>(1, frames);
		cemuLog_log(LogType::Force, "[DSC] bucket={} fr={} frames={} stores/f={:.2f} read/f={:.2f} kill/f={:.2f} none/f={:.2f} stMB/f={:.2f} killMB/f={:.2f} pend={}",
			s.bucket++, fr, frames, (double)s.totalStores * invF, (double)s.totalRead * invF, (double)s.totalKill * invF, (double)s.totalNone * invF,
			(double)s.totalBytesStore / (1048576.0 * (double)std::max<uint32_t>(1, frames)),
			(double)s.totalBytesKill / (1048576.0 * (double)std::max<uint32_t>(1, frames)), (uint32_t)s.pending.size());
		struct Row { GroupKey g; Counters c; };
		std::vector<Row> rows;
		rows.reserve(s.groups.size());
		for (const auto& it : s.groups)
			rows.push_back({ it.first, it.second });
		std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
			if (a.c.bytesKill != b.c.bytesKill) return a.c.bytesKill > b.c.bytesKill;
			return a.c.stores > b.c.stores;
		});
		const size_t n = std::min<size_t>(rows.size(), 12);
		for (size_t i = 0; i < n; ++i)
		{
			const Row& r = rows[i];
			const double ratio = r.c.stores ? (double)r.c.kill / (double)r.c.stores : 0.0;
			cemuLog_log(LogType::Force, "[DSC] top#{} fmt={} dep={} {}x{} st/f={:.2f} rd/f={:.2f} kill/f={:.2f} none/f={:.2f} killMB/f={:.2f} kRatio={:.3f}",
				(uint32_t)i, r.g.fmt, r.g.depth, r.g.w, r.g.h,
				(double)r.c.stores * invF, (double)r.c.read * invF, (double)r.c.kill * invF, (double)r.c.none * invF,
				(double)r.c.bytesKill / (1048576.0 * (double)std::max<uint32_t>(1, frames)), ratio);
		}
		s.groups.clear();
		s.totalStores = s.totalRead = s.totalKill = s.totalNone = 0;
		s.totalBytesStore = s.totalBytesKill = 0;
	}

	inline void Advance(uint32_t frame)
	{
		State& s = S();
		if (frame == 0)
			return;
		if (s.bucketStart == 0)
		{
			s.bucketStart = frame;
			return;
		}
		if (frame < s.bucketStart)
			return;
		// Pending stores from an older frame were never touched again in their frame -> NONE.
		for (auto it = s.pending.begin(); it != s.pending.end(); )
		{
			if (it->second.frame < frame)
			{
				Counters& c = s.groups[it->second.g];
				c.none++;
				s.totalNone++;
				it = s.pending.erase(it);
			}
			else
				++it;
		}
		if (frame >= s.bucketStart + 300)
		{
			const uint32_t frames = frame - s.bucketStart;
			LogBucket(frame, frames);
			s.bucketStart = frame;
		}
	}

	inline void Resolve(const SubKey& k, uint8_t outcome) // 0=READ, 1=KILL, 2=NONE
	{
		State& s = S();
		auto it = s.pending.find(k);
		if (it == s.pending.end())
			return;
		Counters& c = s.groups[it->second.g];
		if (outcome == 0)
		{
			c.read++; s.totalRead++;
		}
		else if (outcome == 1)
		{
			c.kill++; c.bytesKill += it->second.bytes;
			s.totalKill++; s.totalBytesKill += it->second.bytes;
		}
		else
		{
			c.none++; s.totalNone++;
		}
		s.pending.erase(it);
	}

	// Register an attachment STORE at render-pass end.
	inline void OnStore(const void* tex, uint32_t phys, uint32_t mip, uint32_t firstSlice, uint32_t numSlice,
		uint32_t fmt, bool isDepth, uint32_t w, uint32_t h, uint64_t bytesPerPixel, uint32_t frame)
	{
		if (!Enabled())
			return;
		Advance(frame);
		State& s = S();
		GroupKey g{ fmt, w, h, isDepth ? 1u : 0u };
		for (uint32_t sl = 0; sl < std::max<uint32_t>(1, numSlice); ++sl)
		{
			SubKey k{ tex, mip, firstSlice + sl };
			// A previous pending store overwritten by another STORE without a read/kill: conservative READ.
			auto old = s.pending.find(k);
			if (old != s.pending.end())
				Resolve(k, 0);
			Pending p{};
			p.g = g;
			p.frame = frame;
			p.phys = phys;
			p.bytes = (uint64_t)w * (uint64_t)h * bytesPerPixel;
			s.pending.emplace(k, p);
			Counters& c = s.groups[g];
			c.stores++;
			c.bytesStore += p.bytes;
			s.totalStores++;
			s.totalBytesStore += p.bytes;
		}
	}

	// Resolve READ for every subresource in the view range (sampling, copy src, readback, snapshot src).
	inline void OnRead(const void* tex, uint32_t firstMip, uint32_t numMip, uint32_t firstSlice, uint32_t numSlice, uint32_t frame)
	{
		if (!Enabled())
			return;
		Advance(frame);
		State& s = S();
		if (s.pending.empty())
			return;
		const uint32_t mips = std::max<uint32_t>(1, numMip);
		const uint32_t slices = std::max<uint32_t>(1, numSlice);
		for (uint32_t m = 0; m < mips; ++m)
			for (uint32_t sl = 0; sl < slices; ++sl)
				Resolve(SubKey{ tex, firstMip + m, firstSlice + sl }, 0);
	}

	// Resolve at attachment load. loadOp: 0=LOAD, 1=CLEAR, 2=DONT_CARE.
	// killEligible must be true only when a whole subresource is covered by CLEAR/DONT_CARE.
	inline void OnAttachBegin(const void* tex, uint32_t mip, uint32_t slice, uint32_t loadOp, bool killEligible, uint32_t frame)
	{
		if (!Enabled())
			return;
		Advance(frame);
		if (loadOp == 0)
			Resolve(SubKey{ tex, mip, slice }, 0);
		else if (loadOp == 1 || loadOp == 2)
			Resolve(SubKey{ tex, mip, slice }, killEligible ? 1 : 0);
	}

	// Copy destination touch: full-coverage overwrite is KILL, partial write is conservative READ.
	inline void OnCopyDst(const void* tex, uint32_t mip, uint32_t slice, bool fullCover, uint32_t frame)
	{
		if (!Enabled())
			return;
		Advance(frame);
		Resolve(SubKey{ tex, mip, slice }, fullCover ? 1 : 0);
	}
}
