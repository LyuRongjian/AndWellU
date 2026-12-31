#pragma once
// S1b diagnostic probes (Stage 1 of docs/GPU转译优化指南.md)
// Opt-in via debug.andwellu.s1bprobe=1 (default OFF, zero behavior change when unset).
// P1: self-dependency classification (false-positive candidate vs true dependency) + atSplit sub-count
// P2: 0xFE000020 snapshot copy attribution (site 0 = shadow snap, site 1 = self snap), dupInFrame vs dupConsec

#include <atomic>
#include <cstdint>
#include "Cemu/Logging/CemuLogging.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyR17DiagProbes.h"

namespace WyS1bProbe
{
	// Dynamically re-read the prop (every 256 calls) so the same app session can toggle s1bprobe for A/B.
	inline bool Enabled()
	{
#if defined(__ANDROID__)
		static std::atomic<uint32_t> s_tick{ 0 };
		static std::atomic<uint8_t> s_cached{ 0 };
		if ((s_tick.fetch_add(1, std::memory_order_relaxed) & 255u) == 0)
		{
			char p[PROP_VALUE_MAX] = { 0 };
			s_cached.store((__system_property_get("debug.andwellu.s1bprobe", p) > 0 && p[0] == '1') ? 1 : 0, std::memory_order_relaxed);
		}
		return s_cached.load(std::memory_order_relaxed) != 0;
#else
		return false;
#endif
	}

	// P1: classify a self-dependency hit (every draw checked by CheckForSelfDependency).
	// flags: bit0 = color aspect, bit1 = depth/stencil aspect, bit2 = sameBase + non-identity view overlap (false-positive candidate),
	//        bit3 = sameBase + identity view overlap (true dependency), bit4 = depth+stencil mixed aspect
	inline void OnSelfDep(uintptr_t fbo, uint32_t w, uint32_t h, uint32_t fmt, uint32_t flags)
	{
		if (!Enabled())
			return;
		struct Slot
		{
			std::atomic<uint64_t> n;
			std::atomic<uint64_t> by[4]; // 0=nonId, 1=id, 2=aspectMix, 3=unknown
		};
		static Slot s_slots[64];
		static std::atomic<uint64_t> s_total{ 0 };
		const uint32_t idx = (uint32_t)(((fbo >> 4) ^ (fbo >> 9)) & 63u);
		Slot& sl = s_slots[idx];
		sl.n.fetch_add(1, std::memory_order_relaxed);
		uint32_t r = 3;
		if (flags & 16u)
			r = 2;
		else if (flags & 4u)
			r = 0;
		else if (flags & 8u)
			r = 1;
		sl.by[r].fetch_add(1, std::memory_order_relaxed);
		const uint64_t t = s_total.fetch_add(1, std::memory_order_relaxed) + 1;
		if (t == 1 || (t % 20000ull) == 0)
		{
			uint64_t sum = 0, b0 = 0, b1 = 0, b2 = 0, b3 = 0;
			for (auto& s : s_slots)
			{
				sum += s.n.load(std::memory_order_relaxed);
				b0 += s.by[0].load(std::memory_order_relaxed);
				b1 += s.by[1].load(std::memory_order_relaxed);
				b2 += s.by[2].load(std::memory_order_relaxed);
				b3 += s.by[3].load(std::memory_order_relaxed);
			}
			cemuLog_log(LogType::Force, "[S1BSELF-SUM] tot={} nonId={} id={} aspectMix={} unk={} lastFbo={:#x} {}x{} fmt={:#x} flags={:#x}",
				sum, b0, b1, b2, b3, (uint64_t)fbo, w, h, fmt, flags);
		}
	}

	// P1b: actual split decision point (selfDependencyNeedsPassSplit == true in VulkanRendererCore).
	inline void OnSelfDepSplit(uint32_t aspectMask, bool vertexOrGeometry)
	{
		if (!Enabled())
			return;
		static std::atomic<uint64_t> s_tot{ 0 };
		static std::atomic<uint64_t> s_color{ 0 };
		static std::atomic<uint64_t> s_depth{ 0 };
		static std::atomic<uint64_t> s_vtxgs{ 0 };
		s_tot.fetch_add(1, std::memory_order_relaxed);
		if (aspectMask & 1u) s_color.fetch_add(1, std::memory_order_relaxed);
		if (aspectMask & 6u) s_depth.fetch_add(1, std::memory_order_relaxed);
		if (vertexOrGeometry) s_vtxgs.fetch_add(1, std::memory_order_relaxed);
		const uint64_t t = s_tot.load(std::memory_order_relaxed);
		if (t == 1 || (t % 20000ull) == 0)
			cemuLog_log(LogType::Force, "[S1BSELF-SPLIT] tot={} color={} depth={} vtxgs={}",
				t, s_color.load(std::memory_order_relaxed), s_depth.load(std::memory_order_relaxed), s_vtxgs.load(std::memory_order_relaxed));
	}

	// P2: snapshot copy attribution. site: 0 = shadow snap (VulkanRendererCore L3697), 1 = self snap (L4368)
	inline void OnSnapshot(uint32_t site, uintptr_t tex, uint32_t w, uint32_t h, uint32_t fmt, uintptr_t dst, uint64_t frame)
	{
		if (!Enabled())
			return;
		struct SiteStat
		{
			std::atomic<uint64_t> cnt;
			std::atomic<uint64_t> bytes;
			std::atomic<uint64_t> dupConsec;
			std::atomic<uint64_t> dupInFrame;
		};
		static SiteStat s_site[2];
		static std::atomic<uintptr_t> s_lastTex[2];
		static std::atomic<uintptr_t> s_lastDst[2];
		static std::atomic<uint64_t> s_lastFrame[2];
		static std::atomic<uint64_t> s_total{ 0 };
		const uint32_t si = site & 1u;
		SiteStat& s = s_site[si];
		s.cnt.fetch_add(1, std::memory_order_relaxed);
		s.bytes.fetch_add((uint64_t)w * (uint64_t)h * 4ull, std::memory_order_relaxed);
		const uintptr_t prevTex = s_lastTex[si].exchange(tex, std::memory_order_relaxed);
		const uintptr_t prevDst = s_lastDst[si].exchange(dst, std::memory_order_relaxed);
		const uint64_t prevFrame = s_lastFrame[si].exchange(frame, std::memory_order_relaxed);
		if (prevTex == tex)
			s.dupConsec.fetch_add(1, std::memory_order_relaxed);
		if (prevFrame == frame && prevTex == tex && prevDst == dst)
			s.dupInFrame.fetch_add(1, std::memory_order_relaxed);
		const uint64_t t = s_total.fetch_add(1, std::memory_order_relaxed) + 1;
		if (t == 1 || (t % 4000ull) == 0)
		{
			cemuLog_log(LogType::Force, "[S1BSNAP] site0={} {}MB dupC={} dupF={} | site1={} {}MB dupC={} dupF={} | last site={} tex={:#x} dst={:#x} {}x{} fmt={:#x} frame={}",
				s_site[0].cnt.load(std::memory_order_relaxed), (double)s_site[0].bytes.load(std::memory_order_relaxed) / 1048576.0,
				s_site[0].dupConsec.load(std::memory_order_relaxed), s_site[0].dupInFrame.load(std::memory_order_relaxed),
				s_site[1].cnt.load(std::memory_order_relaxed), (double)s_site[1].bytes.load(std::memory_order_relaxed) / 1048576.0,
				s_site[1].dupConsec.load(std::memory_order_relaxed), s_site[1].dupInFrame.load(std::memory_order_relaxed),
				si, (uint64_t)tex, (uint64_t)dst, w, h, fmt, frame);
		}
	}

	// P2b: why did a self-snapshot reach the GPU copy instead of reusing the clean cache?
	// mask bits: 1=reuseIfClean off, 2=neverValid, 4=diffTex, 8=cmdBufId, 16=transferSeq,
	//            32=overlapSum, 64=updateEvent, 128=flushWrite, 256=writeGen, 512=notSameOpenFbo
	inline void OnSelfSnapMiss(uint32_t mask)
	{
		if (!Enabled())
			return;
		static std::atomic<uint64_t> s_tot{ 0 };
		static std::atomic<uint64_t> s_bits[10];
		static std::atomic<uint64_t> s_wgMiss{ 0 };
		static std::atomic<uint64_t> s_bookMiss{ 0 };
		s_tot.fetch_add(1, std::memory_order_relaxed);
		for (uint32_t b = 0; b < 10; b++)
			if (mask & (1u << b))
				s_bits[b].fetch_add(1, std::memory_order_relaxed);
		if (mask & 256u)
			s_wgMiss.fetch_add(1, std::memory_order_relaxed);
		else if ((mask & 6u) == 0 && mask != 0)
			s_bookMiss.fetch_add(1, std::memory_order_relaxed);
		const uint64_t t = s_tot.load(std::memory_order_relaxed);
		if (t == 1 || (t % 4000ull) == 0)
		{
			cemuLog_log(LogType::Force, "[S1BSNAPWHY] tot={} noReuse={} neverValid={} diffTex={} cmdBuf={} xferSeq={} overlap={} updEv={} flushWr={} wrGen={} notSameFbo={} | wgMiss={} bookMiss={} lastMask={:#x}",
				t, s_bits[0].load(std::memory_order_relaxed), s_bits[1].load(std::memory_order_relaxed), s_bits[2].load(std::memory_order_relaxed),
				s_bits[3].load(std::memory_order_relaxed), s_bits[4].load(std::memory_order_relaxed), s_bits[5].load(std::memory_order_relaxed),
				s_bits[6].load(std::memory_order_relaxed), s_bits[7].load(std::memory_order_relaxed), s_bits[8].load(std::memory_order_relaxed),
				s_bits[9].load(std::memory_order_relaxed), s_wgMiss.load(std::memory_order_relaxed), s_bookMiss.load(std::memory_order_relaxed), mask);
		}
	}
}
