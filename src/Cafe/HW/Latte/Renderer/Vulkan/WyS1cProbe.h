#pragma once
// S1c diagnostic probe (Stage 1c of docs/GPU转译优化指南.md)
// Opt-in via debug.andwellu.s1cprobe=1 (default OFF, zero behavior change when unset).
// Collects per-300-frame bucket:
//   dirtyBp        : p50/p90 of (dirty cells / 64x36 grid cells) * 10000 at each self-snapshot
//                    (union of draw scissor rects written to the color target since its last snapshot)
//   overlapBp      : p50/p90 of (sum of scissor areas / union dirty area) * 1000 (>1000 means redraw)
//   cpb            : copies-per-break distribution (self-snap copy count between two vkCmdBeginRenderPass)
//   spf            : snapshot copies per (target, frame) distribution + distinct targets per frame
//   ppAlt          : snapshots whose own target is pp-alt active / snapshots sampling another pp-alt texture
//   lin/aniso/lodB/mip : self-target sampler binding flags (linear filter, anisotropy>1, lodBias!=0, view mips>1)
//   cls/rej        : UV/sample classification of the consuming pixel shader (same analyzer as R17Rec)

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include "Cemu/Logging/CemuLogging.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace WyS1cProbe
{
	inline bool Enabled()
	{
#if defined(__ANDROID__)
		static std::atomic<uint32_t> s_tick{ 0 };
		static std::atomic<uint8_t> s_cached{ 0 };
		if ((s_tick.fetch_add(1, std::memory_order_relaxed) & 255u) == 0)
		{
			char p[PROP_VALUE_MAX] = { 0 };
			s_cached.store((__system_property_get("debug.andwellu.s1cprobe", p) > 0 && p[0] == '1') ? 1 : 0, std::memory_order_relaxed);
		}
		return s_cached.load(std::memory_order_relaxed) != 0;
#else
		return false;
#endif
	}

	namespace Detail
	{
		static constexpr int kRows = 36;
		static constexpr int kCols = 64;
		static constexpr int kCells = kRows * kCols; // 2304
		static constexpr int kSlots = 48;

		struct Entry
		{
			const void* tex{ nullptr };
			uint64_t rows[kRows]{};
			uint64_t sumArea{ 0 };
			uint32_t draws{ 0 };
			uint32_t w{ 0 }, h{ 0 };
			uint32_t lastSnapFrame{ 0 }, snapInFrame{ 0 };
			uint32_t lastDistinctFrame{ 0 };
		};

		struct Hist
		{
			std::vector<uint32_t> v;
			void add(uint32_t x) { v.push_back(x); }
			uint32_t pct(double p) const
			{
				if (v.empty()) return 0;
				std::vector<uint32_t> t = v;
				size_t i = (size_t)((double)(t.size() - 1) * p + 0.5);
				if (i >= t.size()) i = t.size() - 1;
				std::nth_element(t.begin(), t.begin() + i, t.end());
				return t[i];
			}
			uint32_t avg() const
			{
				if (v.empty()) return 0;
				uint64_t s = 0;
				for (uint32_t x : v) s += x;
				return (uint32_t)(s / v.size());
			}
			uint32_t maxv() const
			{
				uint32_t m = 0;
				for (uint32_t x : v) if (x > m) m = x;
				return m;
			}
		};

		struct FmtAgg { uint32_t cnt{ 0 }; uint64_t bytes{ 0 }; };

		struct Agg
		{
			uint64_t snap{ 0 }, snapBytes{ 0 }, s0{ 0 }, s1{ 0 }, s2{ 0 };
			uint64_t s0Bytes{ 0 }, s1Bytes{ 0 }, s2Bytes{ 0 };
			uint64_t bytesMax{ 0 };
			uint64_t depthCnt{ 0 }, depthBytes{ 0 };
			uint64_t mrtGt1{ 0 }, mrtSum{ 0 }, mrtMax{ 0 };
			uint64_t arrayCnt{ 0 };
			uint64_t copyInBrk{ 0 }, copyOutBrk{ 0 };
			uint64_t fcUv{ 0 };
			Hist dirty, overlap, cpb, spf;
			uint64_t distinctLastFrame{ 0 }, distinctCur{ 0 };
			std::vector<uint32_t> distinctSamples;
			uint64_t ppAltT{ 0 }, ppAltO{ 0 }, snapLin{ 0 };
			uint64_t bindTot{ 0 }, bLin{ 0 }, bAniso{ 0 }, bLod{ 0 }, bMip{ 0 };
			uint64_t cls[5]{};
			std::unordered_map<std::string, uint32_t> rej;
			std::unordered_map<uint32_t, FmtAgg> fmt;
		};

		inline Entry s_ent[kSlots];
		// separate table for per-target snapshot counters so draw-side eviction cannot wipe them
		struct SnapEnt
		{
			const void* tex{ nullptr };
			uint32_t lastSnapFrame{ 0 }, snapInFrame{ 0 };
			uint32_t lastDistinctFrame{ 0 };
		};
		inline SnapEnt s_snap[kSlots];
		inline uint32_t s_snapRr = 0;
		inline uint32_t s_rr = 0;
		inline uint32_t s_curEpiCopies = 0;
		inline Agg s_agg;
		inline uint32_t s_lastLogFrame = 0;

		inline Entry& slot(const void* tex, uint32_t w, uint32_t h)
		{
			for (int i = 0; i < kSlots; ++i)
			{
				if (s_ent[i].tex == tex)
				{
					s_ent[i].w = w; s_ent[i].h = h;
					return s_ent[i];
				}
			}
			Entry& e = s_ent[s_rr++ % kSlots];
			memset(&e, 0, sizeof(e));
			e.tex = tex; e.w = w; e.h = h;
			return e;
		}

		inline SnapEnt& snapSlot(const void* tex)
		{
			for (int i = 0; i < kSlots; ++i)
				if (s_snap[i].tex == tex)
					return s_snap[i];
			SnapEnt& e = s_snap[s_snapRr++ % kSlots];
			memset(&e, 0, sizeof(e));
			e.tex = tex;
			return e;
		}

		inline void ResetBucket()
		{
			Agg fresh;
			s_agg = fresh;
			for (int i = 0; i < kSlots; ++i)
			{
				// keep tex identity and in-frame counters, drop dirty state
				memset(&s_ent[i].rows, 0, sizeof(s_ent[i].rows));
				s_ent[i].sumArea = 0;
				s_ent[i].draws = 0;
			}
		}

		inline void MaybeLog(uint32_t curFr)
		{
			if (curFr == 0)
				return;
			// fetch per-frame distinct targets lazily
			if (s_agg.distinctLastFrame != curFr)
			{
				if (s_agg.distinctLastFrame != 0)
					s_agg.distinctSamples.push_back((uint32_t)s_agg.distinctCur);
				s_agg.distinctLastFrame = curFr;
				s_agg.distinctCur = 0;
			}
			if (s_lastLogFrame == 0)
			{
				s_lastLogFrame = curFr;
				return;
			}
			if (curFr < s_lastLogFrame + 300)
				return;
			const uint32_t dFr = curFr - s_lastLogFrame;
			s_lastLogFrame = curFr;
			Agg& a = s_agg;
			const double snapsF = (double)a.snap / dFr;
			const double mbF = (double)a.snapBytes / (1048576.0 * dFr);
			double avgDistinct = 0.0;
			if (!a.distinctSamples.empty())
			{
				uint64_t s = 0;
				for (uint32_t x : a.distinctSamples) s += x;
				avgDistinct = (double)s / a.distinctSamples.size();
			}
			std::string rej;
			for (const auto& kv : a.rej)
				rej += kv.first + "=" + std::to_string(kv.second) + " ";
			cemuLog_log(LogType::Force,
				"[S1C] fr={} frames={} snaps/f={:.1f}(s0={} s1={}) MB/f={:.2f} dirtyBp(p50={} p90={} avg={}) overlapBp(p50={} p90={}) cpb(n={} p50={} p90={} max={}) spf(p50={} p90={} max={}) distinct/f={:.2f} ppAlt(t={} o={}) linSnap={}/{} bind(lin={} aniso={} lodB={} mip={}) cls[d={} s={} o={} e={} n={}] rej[{}]",
				curFr, dFr, snapsF, a.s0, a.s1, mbF,
				a.dirty.pct(0.5), a.dirty.pct(0.9), a.dirty.avg(),
				a.overlap.pct(0.5), a.overlap.pct(0.9),
				a.cpb.v.size(), a.cpb.pct(0.5), a.cpb.pct(0.9), a.cpb.maxv(),
				a.spf.pct(0.5), a.spf.pct(0.9), a.spf.maxv(),
				avgDistinct, a.ppAltT, a.ppAltO,
				a.snapLin, a.snap, a.bLin, a.bAniso, a.bLod, a.bMip,
				a.cls[0], a.cls[1], a.cls[2], a.cls[3], a.cls[4], rej);
			// S1d census v1: mutually exclusive bandwidth/shape breakdown
			std::vector<std::pair<uint64_t, uint32_t>> l_fv;
			l_fv.reserve(a.fmt.size());
			for (const auto& kv : a.fmt) l_fv.push_back({ kv.second.bytes, kv.first });
			std::sort(l_fv.begin(), l_fv.end(), [](const std::pair<uint64_t, uint32_t>& x, const std::pair<uint64_t, uint32_t>& y) { return x.first > y.first; });
			std::string l_fmtStr;
			for (size_t i = 0; i < l_fv.size() && i < 10; ++i)
			{
				const auto itf = a.fmt.find(l_fv[i].second);
				if (!l_fmtStr.empty()) l_fmtStr += " ";
				l_fmtStr += "f" + std::to_string(l_fv[i].second) + "=" + std::to_string(itf->second.cnt) + "/" + std::to_string((uint32_t)((double)l_fv[i].first / (1048576.0 * dFr) + 0.5)) + "MB";
			}
			const double l_depthMbF = (double)a.depthBytes / (1048576.0 * dFr);
			const double l_meanBpc = a.snap ? (double)a.snapBytes / (double)a.snap : 0.0;
			cemuLog_log(LogType::Force,
				"[S1C2] fr={} frames={} sMB(s0={:.1f} s1={:.1f} s2={:.1f}) depth(n/f={:.1f} MB/f={:.1f}) mrt(gt1/f={:.1f} avg={:.2f} max={}) array/f={:.1f} bpc(mean={:.0f} max={}) brk(in={}/{} out={}/{} inBp={}) fcUv={}/{} fmt[{}]",
				curFr, dFr,
				(double)a.s0Bytes / (1048576.0 * dFr), (double)a.s1Bytes / (1048576.0 * dFr), (double)a.s2Bytes / (1048576.0 * dFr), // sMB/f
				(double)a.depthCnt / dFr, l_depthMbF,
				(double)a.mrtGt1 / dFr, a.snap ? (double)a.mrtSum / (double)a.snap : 0.0, a.mrtMax,
				(double)a.arrayCnt / dFr, l_meanBpc, a.bytesMax,
				a.copyInBrk, a.snap, a.copyOutBrk, a.snap, (uint32_t)((double)(a.copyInBrk + a.copyOutBrk) > 0 ? (10000.0 * (double)a.copyInBrk / (double)(a.copyInBrk + a.copyOutBrk)) : 0.0),
				a.fcUv, a.snap, l_fmtStr);
			ResetBucket();
		}
	}

	// Called right after a graphics draw is recorded, for each color attachment written by this draw.
	// Rect is the draw's clamped scissor rect in target texels [x0,x1) x [y0,y1).
	inline void OnDrawWrite(const void* tex, uint32_t w, uint32_t h, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
	{
		if (!Enabled() || !tex || w == 0 || h == 0)
			return;
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 > (int32_t)w) x1 = (int32_t)w;
		if (y1 > (int32_t)h) y1 = (int32_t)h;
		if (x1 <= x0 || y1 <= y0)
			return;
		using namespace Detail;
		Entry& e = slot(tex, w, h);
		int cx0 = (int)(((int64_t)x0 * kCols) / w);
		int cx1 = (int)((((int64_t)x1 * kCols) - 1) / w);
		int ry0 = (int)(((int64_t)y0 * kRows) / h);
		int ry1 = (int)((((int64_t)y1 * kRows) - 1) / h);
		if (cx0 < 0) cx0 = 0;
		if (ry0 < 0) ry0 = 0;
		if (cx1 >= kCols) cx1 = kCols - 1;
		if (ry1 >= kRows) ry1 = kRows - 1;
		if (cx0 > cx1 || ry0 > ry1)
			return;
		const int n = cx1 - cx0 + 1;
		const uint64_t m = (n >= 64) ? ~0ULL : (((1ULL << n) - 1ULL) << cx0);
		for (int r = ry0; r <= ry1; ++r)
			e.rows[r] |= m;
		e.sumArea += (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0);
		e.draws++;
	}

	// Called at each vkCmdBeginRenderPass: closes the current self-snap break episode (if any).
	inline void OnRenderPassBegin()
	{
		if (!Enabled())
			return;
		if (Detail::s_curEpiCopies > 0)
		{
			Detail::s_agg.cpb.add(Detail::s_curEpiCopies);
			Detail::s_curEpiCopies = 0;
		}
	}

	// Called right after each self-feedback snapshot vkCmdCopyImage.
	// site: 0 = multi-target/shadow snapshot (wy_getSelfFeedbackSnapshotDSMulti), 1 = single self snapshot
	inline void OnSnapshot(uint32_t site, const void* tex, uint32_t w, uint32_t h, uint32_t mipLevels, uint32_t layers, uint64_t bytes,
		uint32_t ppAltTarget, uint32_t ppAltOther, uint32_t bindCount,
		uint32_t anyLin, uint32_t anyAniso, uint32_t anyLod, uint32_t anyMip,
		int sampleCls, const char* rejReason,
		uint32_t vkFmt, uint32_t mrtCount, uint32_t isDepth, uint32_t isArray, uint32_t inBreak, uint32_t fcUv)
	{
		if (!Enabled() || !tex)
			return;
		using namespace Detail;
		const uint32_t curFr = LatteGPUState.frameCounter;
		Agg& a = s_agg;
		a.snap++;
		a.snapBytes += bytes;
		if (bytes > a.bytesMax) a.bytesMax = bytes;
		if (site == 0) { a.s0++; a.s0Bytes += bytes; }
		else if (site == 1) { a.s1++; a.s1Bytes += bytes; }
		else { a.s2++; a.s2Bytes += bytes; }
		if (isDepth) { a.depthCnt++; a.depthBytes += bytes; }
		a.mrtSum += mrtCount;
		if (mrtCount > 1) a.mrtGt1++;
		if (mrtCount > a.mrtMax) a.mrtMax = mrtCount;
		if (isArray) a.arrayCnt++;
		if (inBreak) a.copyInBrk++; else a.copyOutBrk++;
		if (fcUv) a.fcUv++;
		{
			FmtAgg& fa = a.fmt[vkFmt];
			fa.cnt++;
			fa.bytes += bytes;
		}
		a.ppAltT += ppAltTarget ? 1 : 0;
		a.ppAltO += ppAltOther ? 1 : 0;
		a.snapLin += anyLin ? 1 : 0;
		a.bindTot += bindCount;
		a.bLin += anyLin ? 1 : 0;
		a.bAniso += anyAniso ? 1 : 0;
		a.bLod += anyLod ? 1 : 0;
		a.bMip += anyMip ? 1 : 0;
		if (sampleCls >= 0 && sampleCls < 5) a.cls[sampleCls]++;
		if (rejReason && rejReason[0] && sampleCls == 2)
			a.rej[rejReason]++;

		Entry& e = slot(tex, (w > 0 ? w : 1), (h > 0 ? h : 1));
		uint32_t cells = 0;
		for (int r = 0; r < kRows; ++r)
#if defined(_MSC_VER)
			cells += (uint32_t)__popcnt64(e.rows[r]);
#else
			cells += (uint32_t)__builtin_popcountll(e.rows[r]);
#endif
		uint32_t dirtyBp = (uint32_t)((uint64_t)cells * 10000ull / (uint64_t)kCells);
		a.dirty.add(dirtyBp);
		const double cellArea = (double)(w > 0 ? w : 1) * (double)(h > 0 ? h : 1) / (double)kCells;
		const double unionArea = (double)cells * cellArea;
		uint32_t overlapBp = 0;
		if (unionArea > 0.0)
		{
			double r = (double)e.sumArea / unionArea;
			if (r > 100.0) r = 100.0;
			overlapBp = (uint32_t)(r * 1000.0);
		}
		a.overlap.add(overlapBp);
		// reset dirty state: this snapshot now holds the current contents
		memset(e.rows, 0, sizeof(e.rows));
		e.sumArea = 0;
		e.draws = 0;

		// per (target, frame) snapshot count
		SnapEnt& se = snapSlot(tex);
		if (se.lastSnapFrame == curFr)
			se.snapInFrame++;
		else
		{
			if (se.lastSnapFrame != 0)
				a.spf.add(se.snapInFrame);
			se.lastSnapFrame = curFr;
			se.snapInFrame = 1;
		}
		// distinct targets per frame
		if (se.lastDistinctFrame != curFr)
		{
			se.lastDistinctFrame = curFr;
			a.distinctCur++;
		}
		s_curEpiCopies++;

		MaybeLog(curFr);
	}
}
