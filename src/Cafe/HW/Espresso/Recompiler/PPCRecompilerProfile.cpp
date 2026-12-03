#include "Cafe/HW/Espresso/Recompiler/PPCRecompilerProfile.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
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
	while (!s_dumpStop.load(std::memory_order_relaxed))
	{
		for (int i = 0; i < 300 && !s_dumpStop.load(std::memory_order_relaxed); i++)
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

void PPCRecompilerProfile_OnAttemptEnter(uint32 enterAddress)
{
	// count only - dumping happens on the dedicated dump thread
	s_attemptEnterCount.fetch_add(1, std::memory_order_relaxed);
	// OE333: 1/256 address sampling of interpreter round-trips. On 3D titles most
	// cross-block jumps are direct `br` chains that never become MACRO_* IML ops, so
	// profBranchCount stays 0 and the macro-based sampler sees nothing. attemptEnter
	// (uncompiled target -> interpreter) is the dominant JIT-miss metric for these games.
	if ((s_attemptEnterSampleCnt.fetch_add(1, std::memory_order_relaxed) & 0xFF) == 0)
		PPCRecompilerProfile_SampleBranchTarget(enterAddress);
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
		return;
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
	out << "top100 branch targets:\n";
	size_t n = std::min<size_t>(sorted.size(), 100);
	for (size_t i = 0; i < n; i++)
	{
		double pct = totalSamples > 0 ? 100.0 * (double)sorted[i].second / (double)totalSamples : 0.0;
		snprintf(buf, sizeof(buf), "  0x%08x: %llu (%.3f%%)\n", sorted[i].first, (unsigned long long)sorted[i].second, pct);
		out << buf;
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
		"mrs x16, nzcv\n"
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
		"msr nzcv, x16\n"
		"ret\n"
	);
}
#else
extern "C" void PPCRecompilerProfile_SampleThunk() {} // non-AArch64 builds never call this
#endif
