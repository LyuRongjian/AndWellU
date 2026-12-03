#include "Cafe/HW/Espresso/Recompiler/PPCRecompilerProfile.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/OS/RPL/rpl_symbol_storage.h"
#include "Cafe/HW/MMU/MMU.h"
#include "config/ActiveSettings.h"
#include "util/MemMapper/MemMapper.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

static void ProfileDumpToFile(bool isFinal);

// ---------------- sampled branch-target statistics ----------------
// Called from generated code via PPCRecompilerProfile_SampleThunk (1/4096 sampled).
static std::mutex s_profMutex;
static std::unordered_map<uint32, uint64> s_branchTargetCounts;
static std::atomic<uint64> s_attemptEnterCount{ 0 };
static std::atomic<uint64> s_compiledBlocks{ 0 };
static std::atomic<uint64> s_blockSizeHist[8] = {}; // PPC instr count: [1-2][3-4][5-8][9-16][17-32][33-64][65-128][129+]

static int ProfileBucketFor(uint32 n)
{
	if (n <= 2) return 0;
	if (n <= 4) return 1;
	if (n <= 8) return 2;
	if (n <= 16) return 3;
	if (n <= 32) return 4;
	if (n <= 64) return 5;
	if (n <= 128) return 6;
	return 7;
}

static std::thread s_dumpThread;
static std::atomic<bool> s_dumpStop{ false };

static void ProfileDumpThreadFunc()
{
	// dedicated thread: dumping must never stall the PPC emulation threads
	// (a stalled core changes multi-core timing and can trip upstream races)
	cemuLog_log(LogType::Force, "[ProfDump] thread started, dumping every 30s");
	while (!s_dumpStop.load(std::memory_order_relaxed))
	{
		for (int i = 0; i < 100 && !s_dumpStop.load(std::memory_order_relaxed); i++)
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		if (!s_dumpStop.load(std::memory_order_relaxed))
			ProfileDumpToFile(false);
	}
}

void PPCRecompilerProfile_InitInstanceData(void* instRaw)
{
	// commit the head page: prof fields live before the (page-aligned) jump table,
	// which is submitted by allocateRange starting at offset 4096 - page 0 is otherwise never committed
	MemMapper::AllocateMemory(instRaw, 4096, MemMapper::PAGE_PERMISSION::P_RW, true);
	auto* inst = (PPCRecompilerInstanceData_t*)instRaw;
	inst->profBranchCount = 0;
	inst->profSampleThunk = (void*)&PPCRecompilerProfile_SampleThunk;
	if (!s_dumpThread.joinable())
		s_dumpThread = std::thread(ProfileDumpThreadFunc);
}

extern "C" void PPCRecompilerProfile_SampleBranchTarget(uint32 targetAddr)
{
	std::lock_guard<std::mutex> lock(s_profMutex);
	s_branchTargetCounts[targetAddr] += 1;
}

static std::atomic<uint32> s_attemptEnterSampleCnt{0};
// OE335b: attemptEnter samples keyed by (callerPath<<32)|targetAddr, guarded by s_profMutex
static std::unordered_map<uint64, uint64> s_attemptEnterSamples;
static std::unordered_map<uint64, uint64> s_attemptEnterCallerSamples; // OE335c: (path<<32)|callerIP
static std::atomic<uint64> s_attemptEnterPathTotals[4] = {};

void PPCRecompilerProfile_OnAttemptEnter(uint32 enterAddress, uint32 callerIP, uint32 callerPath)
{
	// count only - dumping happens on the dedicated dump thread
	s_attemptEnterCount.fetch_add(1, std::memory_order_relaxed);
	// OE333: 1/256 address sampling of interpreter round-trips. On 3D titles most
	// cross-block jumps are direct `br` chains that never become MACRO_* IML ops, so
	// profBranchCount stays 0 and the macro-based sampler sees nothing. attemptEnter
	// (uncompiled target -> interpreter) is the dominant JIT-miss metric for these games.
	if ((s_attemptEnterSampleCnt.fetch_add(1, std::memory_order_relaxed) & 0xFF) == 0)
	{
		uint32 p = callerPath < 4 ? callerPath : 0;
		s_attemptEnterPathTotals[p].fetch_add(1, std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(s_profMutex);
		s_attemptEnterSamples[((uint64)p << 32) | enterAddress] += 1;
		if (p != 0) // OE335c: interpreter paths - histogram the code actually running in the interpreter
			s_attemptEnterCallerSamples[((uint64)p << 32) | callerIP] += 1;
	}
}

void PPCRecompilerProfile_OnBlockCompiled(uint32 addr, uint32 ppcSizeBytes)
{
	s_compiledBlocks.fetch_add(1, std::memory_order_relaxed);
	s_blockSizeHist[ProfileBucketFor(ppcSizeBytes / 4)].fetch_add(1, std::memory_order_relaxed);
}

void PPCRecompilerProfile_ShutdownDump()
{
	s_dumpStop.store(true, std::memory_order_relaxed);
	if (s_dumpThread.joinable())
		s_dumpThread.join();
	ProfileDumpToFile(true);
}

static void ProfileDumpToFile(bool isFinal)
{
	uint64 macroJumps = ppcRecompilerInstanceData ? ppcRecompilerInstanceData->profBranchCount : 0;
	uint64 attemptEnters = s_attemptEnterCount.load(std::memory_order_relaxed);
	uint64 blocks = s_compiledBlocks.load(std::memory_order_relaxed);

	std::vector<std::pair<uint32, uint64>> sorted;
	uint64 totalSamples = 0;
	{
		std::lock_guard<std::mutex> lock(s_profMutex);
		sorted.reserve(s_branchTargetCounts.size());
		for (auto& it : s_branchTargetCounts)
		{
			sorted.emplace_back(it.first, it.second);
			totalSamples += it.second;
		}
	}
	std::sort(sorted.begin(), sorted.end(), [](const std::pair<uint32, uint64>& a, const std::pair<uint32, uint64>& b) { return a.second > b.second; });

	auto path = ActiveSettings::GetUserDataPath("jit_profile.txt");
	std::ofstream out(path, std::ios::app);
	if (!out.is_open())
	{
		cemuLog_log(LogType::Force, "[ProfDump] open FAILED path={}", path.string());
		return;
	}
	cemuLog_log(LogType::Force, "[ProfDump] writing samples={} macroJumps={} attemptEnters={} blocks={}", totalSamples, macroJumps, attemptEnters, blocks);
	char buf[256];
	out << "===== WellYou JIT M0 profile (final=" << (isFinal ? 1 : 0) << ") =====\n";
	snprintf(buf, sizeof(buf), "macroJumps(cross-block branches): %llu\n", (unsigned long long)macroJumps);
	out << buf;
	snprintf(buf, sizeof(buf), "attemptEnter(interpreter round-trips): %llu\n", (unsigned long long)attemptEnters);
	out << buf;
	if (attemptEnters > 0)
	{
		snprintf(buf, sizeof(buf), "jumpsPerAttemptEnter: %.2f\n", (double)macroJumps / (double)attemptEnters);
		out << buf;
	}
	snprintf(buf, sizeof(buf), "compiledBlocks: %llu\n", (unsigned long long)blocks);
	out << buf;
	out << "blockSizeHist(PPC instr): ";
	static const char* bucketNames[8] = { "1-2", "3-4", "5-8", "9-16", "17-32", "33-64", "65-128", "129+" };
	for (int i = 0; i < 8; i++)
	{
		snprintf(buf, sizeof(buf), "[%s]:%llu ", bucketNames[i], (unsigned long long)s_blockSizeHist[i].load(std::memory_order_relaxed));
		out << buf;
	}
	out << "\n";
	snprintf(buf, sizeof(buf), "sampledBranchTargets: totalSamples=%llu distinct=%llu\n", (unsigned long long)totalSamples, (unsigned long long)sorted.size());
	out << buf;
	// OE335f: runtime jump-table state of the audio-region hot addresses
	if (ppcRecompilerInstanceData)
	{
		static const uint32 probeAddrs[] = { 0x0281cb18, 0x0281cb1c, 0x0281bf50, 0x0281b0f4, 0x0281adf0, 0x0281cb98, 0x0281b218,
			0x0281cb04, 0x0281cb08, 0x0281cb0c, 0x0281cb10, 0x0281cb14, 0x0281cb20, 0x0281cb24, 0x0281cb28, 0x0281cb2c, 0x0281cb30, 0x0281cb4c,
			0x0281caf8, 0x0281cafc, 0x0281cb00, 0x0281cb50 };
		for (uint32 a : probeAddrs)
		{
			// OE339b (jpt probe guard): probe addresses were chosen for WWHD's audio region; on
			// other titles the matching jpt block is reserved but never committed
			// (reserveLookupTableBlock never ran), so reading it segfaults the
			// dump thread. ppcRecompiler_reservedBlockMask tracks committed
			// blocks, so only touch the table when its block is committed.
			if (!PPCRecompiler_isLookupTableBlockReserved(a))
			{
				snprintf(buf, sizeof(buf), "OE335f table[0x%08x] = NO-RANGE\n", a);
				out << buf;
				continue;
			}
			auto v = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[a / 4];
			const char* state = "COMPILED";
			if (v == PPCRecompiler_leaveRecompilerCode_unvisited)
				state = "UNVISITED";
			else if (v == PPCRecompiler_leaveRecompilerCode_visited)
				state = "VISITED";
			snprintf(buf, sizeof(buf), "OE335f table[0x%08x] = %s\n", a, state);
			out << buf;
		}
	}
	out << "top100 branch targets:\n";
	size_t n = std::min<size_t>(sorted.size(), 100);
	for (size_t i = 0; i < n; i++)
	{
		double pct = totalSamples > 0 ? 100.0 * (double)sorted[i].second / (double)totalSamples : 0.0;
		snprintf(buf, sizeof(buf), "  0x%08x: %llu (%.3f%%)\n", sorted[i].first, (unsigned long long)sorted[i].second, pct);
		out << buf;
	}
	// OE335b: attemptEnter samples grouped by caller path
	static const char* pathNames[4] = { "scheduler", "interp-bl", "interp-bclr", "interp-bctr" };
	for (int p = 0; p < 4; p++)
	{
		std::vector<std::pair<uint32, uint64>> psorted;
		{
			std::lock_guard<std::mutex> lock(s_profMutex);
			for (auto& it : s_attemptEnterSamples)
			{
				if ((uint32)(it.first >> 32) == (uint32)p)
					psorted.emplace_back((uint32)it.first, it.second);
			}
		}
		std::sort(psorted.begin(), psorted.end(), [](const std::pair<uint32, uint64>& a, const std::pair<uint32, uint64>& b) { return a.second > b.second; });
		uint64 ptotal = s_attemptEnterPathTotals[p].load(std::memory_order_relaxed);
		snprintf(buf, sizeof(buf), "attemptEnterSamples path=%s: total=%llu distinct=%llu\n", pathNames[p], (unsigned long long)ptotal, (unsigned long long)psorted.size());
		out << buf;
		out << "top30 targets:\n";
		size_t pn = std::min<size_t>(psorted.size(), 30);
		for (size_t i = 0; i < pn; i++)
		{
			double pct = ptotal > 0 ? 100.0 * (double)psorted[i].second / (double)ptotal : 0.0;
			// OE342a: annotate with rpl symbol (HLE trampolines register their lib.function name)
			const char* symTxt = "";
			char symBuf[160];
			RPLStoredSymbol* sym = rplSymbolStorage_getByAddress(psorted[i].first);
			if (sym == nullptr)
				sym = rplSymbolStorage_getByClosestAddress(psorted[i].first);
			if (sym != nullptr)
			{
				uint32 symBase = sym->address;
				snprintf(symBuf, sizeof(symBuf), " [sym %s.%s +0x%x]", (const char*)sym->libName, (const char*)sym->symbolName, psorted[i].first - symBase);
				symTxt = symBuf;
			}
			snprintf(buf, sizeof(buf), "  0x%08x: %llu (%.3f%%)%s\n", psorted[i].first, (unsigned long long)psorted[i].second, pct, symTxt);
			out << buf;
			// OE342b: dump 64 bytes of guest code at the target for offline disasm
			{
				uint32 dumpAddr = psorted[i].first & ~3u;
				const uint8* p = (const uint8*)memory_getPointerFromVirtualOffset(dumpAddr);
				out << "    code:";
				for (int b = 0; b < 64; b++)
				{
					if ((b & 7) == 0)
					{
						if (b > 0)
							out << " |";
						out << " ";
					}
					char hb[4];
					snprintf(hb, sizeof(hb), "%02x", p[b]);
					out << hb;
				}
				out << "\n";
			}
		}
	}
	// OE335c: caller-IP histogram for interpreter paths (which code runs in the interpreter)
	for (int p = 1; p < 4; p++)
	{
		std::vector<std::pair<uint32, uint64>> psorted;
		{
			std::lock_guard<std::mutex> lock(s_profMutex);
			for (auto& it : s_attemptEnterCallerSamples)
			{
				if ((uint32)(it.first >> 32) == (uint32)p)
					psorted.emplace_back((uint32)it.first, it.second);
			}
		}
		std::sort(psorted.begin(), psorted.end(), [](const std::pair<uint32, uint64>& a, const std::pair<uint32, uint64>& b) { return a.second > b.second; });
		uint64 ptotal = 0;
		for (auto& it : psorted)
			ptotal += it.second;
		snprintf(buf, sizeof(buf), "attemptEnterCallers path=%s: total=%llu distinct=%llu\n", pathNames[p], (unsigned long long)ptotal, (unsigned long long)psorted.size());
		out << buf;
		out << "top30 caller IPs (code running in interpreter):\n";
		size_t pn = std::min<size_t>(psorted.size(), 30);
		for (size_t i = 0; i < pn; i++)
		{
			double pct = ptotal > 0 ? 100.0 * (double)psorted[i].second / (double)ptotal : 0.0;
			snprintf(buf, sizeof(buf), "  0x%08x: %llu (%.3f%%)\n", psorted[i].first, (unsigned long long)psorted[i].second, pct);
			out << buf;
		}
	}
	out << "===== end =====\n";
}

// ---------------- assembly thunk ----------------
// Entered from generated code with w0 = branch target (PPC address).
// Generated code may hold live guest-mirror values in x0-x17/x25/x26 and NZCV,
// and expects LR (x30) to survive the call. Save/restore everything volatile.
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void PPCRecompilerProfile_SampleThunk()
{
	asm volatile(
		"stp x16, x17, [sp, #-16]!\n"
		"stp x0, x1, [sp, #-16]!\n"
		"mov w0, w25\n"
		"stp x2, x3, [sp, #-16]!\n"
		"stp x4, x5, [sp, #-16]!\n"
		"stp x6, x7, [sp, #-16]!\n"
		"stp x8, x9, [sp, #-16]!\n"
		"stp x10, x11, [sp, #-16]!\n"
		"stp x12, x13, [sp, #-16]!\n"
		"stp x14, x15, [sp, #-16]!\n"
		"stp x25, x26, [sp, #-16]!\n"
		"stp x18, x30, [sp, #-16]!\n"
		"bl PPCRecompilerProfile_SampleBranchTarget\n"
		"ldp x18, x30, [sp], #16\n"
		"ldp x25, x26, [sp], #16\n"
		"ldp x14, x15, [sp], #16\n"
		"ldp x12, x13, [sp], #16\n"
		"ldp x10, x11, [sp], #16\n"
		"ldp x8, x9, [sp], #16\n"
		"ldp x6, x7, [sp], #16\n"
		"ldp x4, x5, [sp], #16\n"
		"ldp x2, x3, [sp], #16\n"
		"ldp x0, x1, [sp], #16\n"
		"ldp x16, x17, [sp], #16\n"
		"ret\n"
	);
}
#else
extern "C" void PPCRecompilerProfile_SampleThunk() {} // non-AArch64 builds never call this
#endif
