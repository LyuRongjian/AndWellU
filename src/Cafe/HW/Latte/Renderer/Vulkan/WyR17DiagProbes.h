#pragma once
// Round 137 diagnostic probes — ALL opt-in via debug.andwellu.r17* props, default OFF, zero behavior change when unset.
// Do NOT commit to main release branch.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace WyR17Probes
{
	inline bool ReadPropEq1(const char* name)
	{
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		return (__system_property_get(name, p) > 0 && p[0] == '1');
#else
		(void)name;
		return false;
#endif
	}

	// M1: debug.andwellu.r17ts=1
	inline bool TsEnabled()
	{
		static const bool s_en = ReadPropEq1("debug.andwellu.r17ts");
		return s_en;
	}

	// M4: debug.andwellu.r17ext=1
	inline bool ExtEnabled()
	{
		static const bool s_en = ReadPropEq1("debug.andwellu.r17ext");
		return s_en;
	}

	// M7: debug.andwellu.r17spvdump=1
	inline bool SpvDumpEnabled()
	{
		static const bool s_en = ReadPropEq1("debug.andwellu.r17spvdump");
		return s_en;
	}

	// S1k: pure diagnostics bundle (debug.andwellu.s1k=1, default off, no rendering behavior change)
	inline bool S1kEnabled()
	{
		static const bool s_en = ReadPropEq1("debug.andwellu.s1k");
		return s_en;
	}

	// S1l: multi-target self-feedback snapshot pre/post barrier batching (default ON; debug.andwellu.s1l=0 opt-out)
	inline bool S1lEnabled()
	{
		static const bool s_en = []() -> bool {
#if defined(__ANDROID__)
			char p[PROP_VALUE_MAX] = { 0 };
			const int len = __system_property_get("debug.andwellu.s1l", p);
			return !(len > 0 && p[0] == '0');
#else
			return true;
#endif
		}();
		return s_en;
	}

	// M6: debug.andwellu.r17slotstat=1
	inline bool SlotStatEnabled()
	{
		static const bool s_en = ReadPropEq1("debug.andwellu.r17slotstat");
		return s_en;
	}

	// M8: debug.andwellu.r17interval=1
	inline bool IntervalEnabled()
	{
		static const bool s_en = ReadPropEq1("debug.andwellu.r17interval");
		return s_en;
	}

	// M3 v3: debug.andwellu.r17m3=0(OFF) / 1(L1 CPU+R17CPY_ADDR) / 2(L2 pre-copy 64x36 diff, non-FPS)
	inline int M3Mode()
	{
		static const int s_mode = []() -> int {
#if defined(__ANDROID__)
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.r17m3", p) > 0)
			{
				if (p[0] == '2') return 2;
				if (p[0] == '1') return 1;
			}
			return 0;
#else
			return 0;
#endif
		}();
		return s_mode;
	}

	// M5: debug.andwellu.r17m5=1 (wallMs / renderCpuMs / fenceWaitMs)
	inline bool M5Enabled()
	{
		static const bool s_en = ReadPropEq1("debug.andwellu.r17m5");
		return s_en;
	}

	inline int TargetRtIndex(uint32_t addr)
	{
		if (addr == 0xf4ccf000u) return 0;
		if (addr == 0xf45c6000u) return 1;
		if (addr == 0xf494a800u) return 2;
		if (addr == 0xf4e91800u) return 3;
		return -1;
	}

	inline uint32_t TargetRtAddr(int idx)
	{
		static constexpr uint32_t kAddrs[4] = { 0xf4ccf000u, 0xf45c6000u, 0xf494a800u, 0xf4e91800u };
		return (idx >= 0 && idx < 4) ? kAddrs[idx] : 0u;
	}

	// M3 v3 tracker: L1 dual-denominator (per-draw + per-copy) + R17CPY_ADDR (all addresses) + L2 sample pacing
	struct M3Tracker
	{
		struct WinState
		{
			uint32_t draws = 0;
			int32_t minX = 0x7fffffff, minY = 0x7fffffff, maxX = -1, maxY = -1;
			uint32_t rtW = 0, rtH = 0;
			bool anyProvFull = false;
			bool anyScFull = false;
			void Reset() { draws = 0; minX = 0x7fffffff; minY = 0x7fffffff; maxX = -1; maxY = -1; anyProvFull = false; anyScFull = false; }
		};
		struct RtAgg
		{
			// per-draw
			uint64_t dTotal = 0, dProvFull = 0, dScFullUnprov = 0, dPartial = 0;
			std::map<std::string, uint64_t> rejHist;
			// per-copy
			uint64_t cTotal = 0, cAnyProvFull = 0, cScFullUnprov = 0, cPartial = 0;
			double cBboxPctSum = 0.0;
			uint64_t cDrawsSum = 0;
			void Reset() { dTotal = dProvFull = dScFullUnprov = dPartial = 0; rejHist.clear(); cTotal = cAnyProvFull = cScFullUnprov = cPartial = 0; cBboxPctSum = 0.0; cDrawsSum = 0; }
		};
		using ProofKey = std::tuple<uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t>;
		struct ProofVal { bool ok = false; const char* reason = "unk"; uint32_t detail = 0; };

		std::array<WinState, 4> win{};
		std::array<RtAgg, 4> agg{};
		std::array<uint32_t, 4> lastSampleFr{};
		std::map<uint32_t, uint64_t> cpyByAddr;
		std::map<ProofKey, ProofVal> proofCache;
		uint32_t bucket = 0;
		uint32_t lastFr = 0;

		static M3Tracker& Inst() { static M3Tracker s; return s; }

		bool LookupProof(const ProofKey& k, ProofVal& out) const
		{
			auto it = proofCache.find(k);
			if (it == proofCache.end()) return false;
			out = it->second;
			return true;
		}
		void StoreProof(const ProofKey& k, const ProofVal& v)
		{
			if (proofCache.size() < 4096) proofCache[k] = v;
		}

		void OnDraw(uint32_t addr, uint32_t rtW, uint32_t rtH, int32_t x0, int32_t y0, int32_t x1, int32_t y1,
			bool scFull, bool provFull, const char* rejReason, uint32_t rejDetail)
		{
			if (M3Mode() != 1) return;
			const int idx = TargetRtIndex(addr);
			if (idx < 0) return;
			auto& w = win[idx];
			auto& a = agg[idx];
			w.rtW = rtW; w.rtH = rtH;
			w.draws++;
			if (x1 > x0 && y1 > y0)
			{
				if (x0 < w.minX) w.minX = x0;
				if (y0 < w.minY) w.minY = y0;
				if (x1 > w.maxX) w.maxX = x1;
				if (y1 > w.maxY) w.maxY = y1;
			}
			a.dTotal++;
			if (provFull) { a.dProvFull++; w.anyProvFull = true; w.anyScFull = true; }
			else if (scFull)
			{
				a.dScFullUnprov++; w.anyScFull = true;
				char rbuf[64]{};
				std::snprintf(rbuf, sizeof(rbuf), "%s:%u", rejReason ? rejReason : "unk", rejDetail);
				a.rejHist[rbuf]++;
			}
			else { a.dPartial++; }
		}

		bool ShouldSampleL2(uint32_t addr, uint32_t curFr)
		{
			if (M3Mode() != 2) return false;
			const int idx = TargetRtIndex(addr);
			if (idx < 0) return false;
			if (lastSampleFr[idx] != 0 && curFr < lastSampleFr[idx] + 100u)
				return false;
			lastSampleFr[idx] = curFr;
			return true;
		}

		void OnCopy(uint32_t addr, uint32_t curFr)
		{
			if (M3Mode() != 1) return;
			cpyByAddr[addr]++;
			const int idx = TargetRtIndex(addr);
			if (idx >= 0)
			{
				auto& w = win[idx];
				auto& a = agg[idx];
				a.cTotal++;
				a.cDrawsSum += w.draws;
				double bboxPct = 0.0;
				if (w.rtW > 0 && w.rtH > 0 && w.maxX > w.minX && w.maxY > w.minY)
				{
					const double area = (double)(w.maxX - w.minX) * (double)(w.maxY - w.minY);
					bboxPct = std::min(100.0, 100.0 * area / ((double)w.rtW * (double)w.rtH));
				}
				a.cBboxPctSum += bboxPct;
				if (w.anyProvFull) a.cAnyProvFull++;
				else if (w.anyScFull) a.cScFullUnprov++;
				else a.cPartial++;
				w.Reset();
			}
			if (lastFr == 0) { lastFr = curFr; return; }
			if (curFr >= lastFr + 300)
			{
				const uint32_t dFr = std::max<uint32_t>(1u, curFr - lastFr);
				lastFr = curFr;
				for (int i = 0; i < 4; ++i)
				{
					auto& a = agg[i];
					if (a.dTotal == 0 && a.cTotal == 0) continue;
					std::vector<std::pair<uint64_t, std::string>> rejs;
					for (const auto& kv : a.rejHist) rejs.push_back({ kv.second, kv.first });
					std::sort(rejs.begin(), rejs.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
					std::string topRej;
					for (size_t k = 0; k < rejs.size() && k < 3; ++k)
					{
						if (!topRej.empty()) topRej += ',';
						topRej += rejs[k].second + "=" + std::to_string(rejs[k].first);
					}
					const double dt = (double)std::max<uint64_t>(1, a.dTotal);
					cemuLog_log(LogType::Force, "R17M3_DRAW bucket={} frames={} addr={:08x} draws={} provFull={}({:.1f}%) scFullUnprov={}({:.1f}%) partial={}({:.1f}%) topRej={}",
						bucket, dFr, TargetRtAddr(i), a.dTotal,
						a.dProvFull, 100.0 * a.dProvFull / dt,
						a.dScFullUnprov, 100.0 * a.dScFullUnprov / dt,
						a.dPartial, 100.0 * a.dPartial / dt,
						topRej.empty() ? "none" : topRej);
					const double ct = (double)std::max<uint64_t>(1, a.cTotal);
					cemuLog_log(LogType::Force, "R17M3_COPY bucket={} frames={} addr={:08x} copies={} anyProvFull={}({:.1f}%) scFullUnprov={}({:.1f}%) partial={}({:.1f}%) bboxPctAvg={:.1f}% drawsPerCopyAvg={:.1f}",
						bucket, dFr, TargetRtAddr(i), a.cTotal,
						a.cAnyProvFull, 100.0 * a.cAnyProvFull / ct,
						a.cScFullUnprov, 100.0 * a.cScFullUnprov / ct,
						a.cPartial, 100.0 * a.cPartial / ct,
						a.cBboxPctSum / ct, (double)a.cDrawsSum / ct);
					a.Reset();
				}
				// R17CPY_ADDR: all addresses Top-8 + other
				std::vector<std::pair<uint64_t, uint32_t>> ranked;
				uint64_t totalAll = 0;
				for (const auto& kv : cpyByAddr) { ranked.push_back({ kv.second, kv.first }); totalAll += kv.second; }
				std::sort(ranked.begin(), ranked.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
				std::string line;
				uint64_t shown = 0;
				for (size_t k = 0; k < ranked.size() && k < 8; ++k)
				{
					char buf[64]{};
					std::snprintf(buf, sizeof(buf), " %08x=%llu(%.1f/f)", ranked[k].second, (unsigned long long)ranked[k].first, (double)ranked[k].first / dFr);
					line += buf;
					shown += ranked[k].first;
				}
				const uint64_t other = (totalAll >= shown) ? (totalAll - shown) : 0;
				cemuLog_log(LogType::Force, "R17CPY_ADDR bucket={} frames={} total={}({:.1f}/f){} other={}({:.1f}/f)",
					bucket, dFr, totalAll, (double)totalAll / dFr, line, other, (double)other / dFr);
				cpyByAddr.clear();
				bucket++;
			}
		}
	};

	// M5 tracker: wallMs/f, renderCpuMs/f, fenceWaitMs/f (pure CPU, zero GPU overhead)
	struct M5Tracker
	{
		std::chrono::steady_clock::time_point lastWall{};
		uint64_t lastCpuNs = 0;
		uint64_t wallAccumNs = 0;
		uint64_t cpuAccumNs = 0;
		uint64_t fenceWaitAccumNs = 0;
		uint32_t frames = 0;
		uint32_t bucket = 0;
		bool init = false;

		static M5Tracker& Inst() { static M5Tracker s; return s; }

		static uint64_t GetThreadCpuNs()
		{
#if defined(__ANDROID__) || defined(__linux__)
			struct timespec ts{};
			clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
			return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
			return 0ull;
#endif
		}

		void OnFenceWaitNs(uint64_t ns)
		{
			if (!M5Enabled()) return;
			fenceWaitAccumNs += ns;
		}

		void OnFrameEnd()
		{
			if (!M5Enabled()) return;
			const auto nowW = std::chrono::steady_clock::now();
			const uint64_t nowC = GetThreadCpuNs();
			if (!init) { init = true; lastWall = nowW; lastCpuNs = nowC; return; }
			wallAccumNs += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(nowW - lastWall).count();
			if (nowC >= lastCpuNs) cpuAccumNs += (nowC - lastCpuNs);
			lastWall = nowW;
			lastCpuNs = nowC;
			frames++;
			if (frames >= 300)
			{
				const double d = (double)frames;
				cemuLog_log(LogType::Force, "R17M5 bucket={} frames={} wallMs/f={:.2f} renderCpuMs/f={:.2f} fenceWaitMs/f={:.2f}",
					bucket++, frames, (double)wallAccumNs / (1e6 * d), (double)cpuAccumNs / (1e6 * d), (double)fenceWaitAccumNs / (1e6 * d));
				wallAccumNs = cpuAccumNs = fenceWaitAccumNs = 0;
				frames = 0;
			}
		}
	};

	// M2: debug.andwellu.r17bisect=<hex[,hex...]> (only accepts f4ccf000 / f45c6000 / f494a800 / f4e91800)
	inline uint32_t GetBisectMask()
	{
		static const uint32_t s_mask = []() -> uint32_t {
#if defined(__ANDROID__)
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.r17bisect", p) <= 0 || p[0] == '\0' || (p[0] == '0' && p[1] == '\0'))
				return 0u;
			uint32_t mask = 0u;
			std::string active;
			const char* cur = p;
			while (*cur != '\0')
			{
				while (*cur == ' ' || *cur == '\t' || *cur == ',') ++cur;
				if (*cur == '\0') break;
				const char* start = cur;
				while (*cur != '\0' && *cur != ',') ++cur;
				std::string tok(start, cur);
				while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.pop_back();
				if (tok.empty()) continue;
				char* endp = nullptr;
				const unsigned long val = std::strtoul(tok.c_str(), &endp, 16);
				uint32_t bit = 0u;
				if (endp != tok.c_str() && *endp == '\0')
				{
					if (val == 0xf4ccf000ul) bit = 1u << 0;
					else if (val == 0xf45c6000ul) bit = 1u << 1;
					else if (val == 0xf494a800ul) bit = 1u << 2;
					else if (val == 0xf4e91800ul) bit = 1u << 3;
				}
				if (bit != 0u)
				{
					if ((mask & bit) == 0u)
					{
						mask |= bit;
						if (!active.empty()) active += ',';
						char buf[16]{};
						std::snprintf(buf, sizeof(buf), "%08x", (uint32_t)val);
						active += buf;
					}
				}
				else
				{
					cemuLog_log(LogType::Force, "R17BISECT ignored={}", tok);
				}
			}
			if (mask != 0u)
				cemuLog_log(LogType::Force, "R17BISECT active={}", active);
			return mask;
#else
			return 0u;
#endif
		}();
		return s_mask;
	}

	inline bool IsBisectAddr(uint32_t addr)
	{
		const uint32_t mask = GetBisectMask();
		if (mask == 0u) return false;
		if ((mask & (1u << 0)) && addr == 0xf4ccf000u) return true;
		if ((mask & (1u << 1)) && addr == 0xf45c6000u) return true;
		if ((mask & (1u << 2)) && addr == 0xf494a800u) return true;
		if ((mask & (1u << 3)) && addr == 0xf4e91800u) return true;
		return false;
	}

	// M7: SPV dump helper (<=10 unique (psHash, binding) modules)
	inline void MaybeDumpSpv(uint64_t psHash, uint32_t binding, std::span<const uint32_t> spv, uint32_t curFr)
	{
		if (!SpvDumpEnabled())
			return;
		static std::mutex s_mtx;
		struct Entry { uint64_t hits = 0; uint32_t words = 0; bool dumped = false; std::string file; };
		static std::map<std::pair<uint64_t, uint32_t>, Entry> s_entries;
		static uint32_t s_dumpedCount = 0;
		static uint32_t s_lastLogFr = 0;
		std::lock_guard<std::mutex> lk(s_mtx);
		auto key = std::make_pair(psHash, binding);
		auto& e = s_entries[key];
		e.hits++;
		if (!e.dumped && !spv.empty() && s_dumpedCount < 10)
		{
			std::error_code ec;
			const char* dir = "/sdcard/Android/data/dev.andwellu.emulator.debug/files/r17_spv";
			std::filesystem::create_directories(dir, ec);
			char fname[96]{};
			std::snprintf(fname, sizeof(fname), "ps_%016llx_b%u.spv", (unsigned long long)psHash, binding);
			std::string fullPath = std::string(dir) + "/" + fname;
			std::ofstream ofs(fullPath, std::ios::binary | std::ios::trunc);
			if (ofs.is_open())
			{
				ofs.write(reinterpret_cast<const char*>(spv.data()), (std::streamsize)(spv.size() * sizeof(uint32_t)));
				ofs.close();
				e.dumped = true;
				e.words = (uint32_t)spv.size();
				e.file = fname;
				s_dumpedCount++;
				cemuLog_log(LogType::Force, "R17SPV psHash={:016x} binding={} hits={} words={} file={}",
					psHash, binding, e.hits, e.words, e.file);
			}
		}
		if (s_lastLogFr == 0 || (curFr >= s_lastLogFr + 300))
		{
			s_lastLogFr = curFr;
			for (const auto& kv : s_entries)
			{
				if (kv.second.dumped)
				{
					cemuLog_log(LogType::Force, "R17SPV_STAT fr={} psHash={:016x} binding={} hits={} words={} file={}",
						curFr, kv.first.first, kv.first.second, kv.second.hits, kv.second.words, kv.second.file);
				}
			}
		}
	}

	// M8: write->sample interval histogram
	inline void IntervalOnWrite(const void* texPtr)
	{
		if (!IntervalEnabled() || !texPtr)
			return;
		static std::unordered_map<const void*, uint32_t> s_wr;
		s_wr[texPtr]++;
	}

	struct IntervalTracker
	{
		std::unordered_map<const void*, uint32_t> wrCount;
		uint64_t b1 = 0, b2_4 = 0, b5_8 = 0, b9_16 = 0, bGt16 = 0;
		uint32_t bucket = 0;
		uint32_t lastFr = 0;

		static IntervalTracker& Inst() { static IntervalTracker s; return s; }

		void OnWrite(const void* texPtr)
		{
			if (!IntervalEnabled() || !texPtr) return;
			wrCount[texPtr]++;
		}

		void OnSample(const void* texPtr, uint32_t curFr)
		{
			if (!IntervalEnabled() || !texPtr) return;
			auto it = wrCount.find(texPtr);
			const uint32_t n = (it != wrCount.end()) ? it->second : 0u;
			if (it != wrCount.end()) it->second = 0u;
			if (n <= 1) b1++;
			else if (n <= 4) b2_4++;
			else if (n <= 8) b5_8++;
			else if (n <= 16) b9_16++;
			else bGt16++;
			if (lastFr == 0) { lastFr = curFr; return; }
			if (curFr >= lastFr + 300)
			{
				const uint64_t tot = b1 + b2_4 + b5_8 + b9_16 + bGt16;
				const uint32_t dFr = curFr - lastFr;
				lastFr = curFr;
				cemuLog_log(LogType::Force, "R17INT bucket={} frames={} b1={} b2_4={} b5_8={} b9_16={} bGt16={} total={}",
					bucket++, dFr, b1, b2_4, b5_8, b9_16, bGt16, tot);
				b1 = b2_4 = b5_8 = b9_16 = bGt16 = 0;
			}
		}
	};

	// M6: dead-slot tracker across WyFboBrkSelfSnap breaks
	struct SlotStatTracker
	{
		std::array<const void*, 9> pendingTex{}; // 0..7 color, 8 depth
		std::array<bool, 9> pendingRead{};
		uint32_t pendingCount = 0;
		bool active = false;

		uint64_t breaks = 0, slotsTotal = 0, slotsRead = 0;
		uint32_t bucket = 0;
		uint32_t lastFr = 0;

		static SlotStatTracker& Inst() { static SlotStatTracker s; return s; }

		void FlushPending()
		{
			if (!active) return;
			for (uint32_t i = 0; i < 9; ++i)
			{
				if (!pendingTex[i]) continue;
				slotsTotal++;
				if (pendingRead[i]) slotsRead++;
			}
			active = false;
			pendingTex.fill(nullptr);
			pendingRead.fill(false);
			pendingCount = 0;
		}

		void OnBreak(const void* const colorTex[8], const void* depthTex, uint32_t curFr)
		{
			if (!SlotStatEnabled()) return;
			FlushPending();
			breaks++;
			uint32_t cnt = 0;
			for (uint32_t i = 0; i < 8; ++i)
			{
				pendingTex[i] = colorTex[i];
				pendingRead[i] = false;
				if (colorTex[i]) cnt++;
			}
			pendingTex[8] = depthTex;
			pendingRead[8] = false;
			if (depthTex) cnt++;
			pendingCount = cnt;
			active = (cnt > 0);
			if (lastFr == 0) { lastFr = curFr; return; }
			if (curFr >= lastFr + 300)
			{
				const uint64_t dead = (slotsTotal >= slotsRead) ? (slotsTotal - slotsRead) : 0;
				const double share = slotsTotal ? (100.0 * (double)dead / (double)slotsTotal) : 0.0;
				const uint32_t dFr = curFr - lastFr;
				lastFr = curFr;
				cemuLog_log(LogType::Force, "R17SLOT bucket={} frames={} breaks={} slotsTotal={} slotsRead={} deadSlots={} deadShare={:.1f}%",
					bucket++, dFr, breaks, slotsTotal, slotsRead, dead, share);
				breaks = slotsTotal = slotsRead = 0;
			}
		}

		void OnTextureRead(const void* tex)
		{
			if (!active || !tex) return;
			for (uint32_t i = 0; i < 9; ++i)
			{
				if (pendingTex[i] == tex)
					pendingRead[i] = true;
			}
		}
	};
}
