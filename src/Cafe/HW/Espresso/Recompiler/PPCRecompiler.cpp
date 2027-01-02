#include "Cafe/HW/Espresso/Interpreter/PPCInterpreterInternal.h"
#include "PPCFunctionBoundaryTracker.h"
#include "PPCRecompiler.h"
#include "Cafe/HW/Espresso/PPCCpuProf.h" // OE363: [C] guest CPU 归因
#include "Cafe/HW/Espresso/Recompiler/PPCRecompilerProfile.h"
#include "PPCRecompilerIml.h"
#include "util/containers/RangeStore.h"
#include "Cafe/OS/libs/coreinit/coreinit_CodeGen.h"
#include "Cafe/HW/MMU/MMU.h" // OE349o7
#include <map> // OE349o8
#include <cstdio> // OE349o7
#include <unordered_set>
#if defined(__ANDROID__)
#include <sys/resource.h>
#include <sys/system_properties.h>
#include "util/helpers/HostCpuAffinity.h"
#endif
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#include "Common/ExceptionHandler/ExceptionHandler.h"
#include "Common/cpu_features.h"
#include "util/helpers/fspinlock.h"
#include "util/helpers/helpers.h"
#include "util/MemMapper/MemMapper.h"

#include "IML/IML.h"
#include "IML/IMLRegisterAllocator.h"
#if defined(ARCH_X86_64)
#include "BackendX64/BackendX64.h"
#endif
#ifdef __aarch64__
#include "BackendAArch64/BackendAArch64.h"
#endif
#include "util/highresolutiontimer/HighResolutionTimer.h"

#define PPCREC_FORCE_SYNCHRONOUS_COMPILATION	0 // if 1, then function recompilation will block and execute on the thread that called PPCRecompiler_visitAddressNoBlock
#define PPCREC_LOG_RECOMPILATION_RESULTS		0

struct ppcInvalidationRange
{
	MPTR startAddress;
	uint32 size;

	ppcInvalidationRange(MPTR _startAddress, uint32 _size) : startAddress(_startAddress), size(_size) {};
};

struct ppcRecompilerFuncRange
{
	MPTR	ppcStart;
	uint32  ppcSize;
	void*   x86Start;
	size_t  x86Size;
};

struct
{
	std::atomic_bool initialized{false};
	FSpinlock recompilerSpinlock;
	std::queue<MPTR> targetQueue;
	std::vector<ppcInvalidationRange> invalidationRanges;
	std::vector<std::pair<uint32, uint32>> inFlightRanges;
	std::atomic<uint64_t> diagDedupSkip{0};
	std::atomic_int_fast32_t recompilerEnableCount{0};
	// recompiler threads
	std::vector<std::thread> workerThreads;
	std::atomic_bool workerThreadStopSignal{false};
	std::mutex reserveBlockMutex;
	// function storage
	RangeStore<PPCRecFunction_t*, uint32, 7703, 0x2000> functionStorage;
}s_ppcRecompilerState;

void ATTR_MS_ABI (*PPCRecompiler_enterRecompilerCode)(uint64 codeMem, uint64 ppcInterpreterInstance);
void ATTR_MS_ABI (*PPCRecompiler_leaveRecompilerCode_visited)();
void ATTR_MS_ABI (*PPCRecompiler_leaveRecompilerCode_unvisited)();

PPCRecompilerInstanceData_t* ppcRecompilerInstanceData;

#if PPCREC_FORCE_SYNCHRONOUS_COMPILATION
static std::mutex s_singleRecompilationMutex;
#endif

void PPCRecompiler_recompileAtAddress(uint32 address);

// this function does never block and can fail if the recompiler lock cannot be acquired immediately
void PPCRecompiler_visitAddressNoBlock(uint32 enterAddress)
{
	// OE349p: never treat addresses outside the code area as visitable
	if (enterAddress >= PPC_REC_CODE_AREA_END)
		return;
#if PPCREC_FORCE_SYNCHRONOUS_COMPILATION
	if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4] != PPCRecompiler_leaveRecompilerCode_unvisited)
		return;
	s_ppcRecompilerState.recompilerSpinlock.lock();
	if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4] != PPCRecompiler_leaveRecompilerCode_unvisited)
	{
		s_ppcRecompilerState.recompilerSpinlock.unlock();
		return;
	}
	ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4] = PPCRecompiler_leaveRecompilerCode_visited;
	s_ppcRecompilerState.recompilerSpinlock.unlock();
	s_singleRecompilationMutex.lock();
	if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4] == PPCRecompiler_leaveRecompilerCode_visited)
	{
		PPCRecompiler_recompileAtAddress(enterAddress);
	}
	s_singleRecompilationMutex.unlock();
	return;
#endif
	// OE349n: entries in never-reserved 4MB blocks read as zero. Commit that block's jump table
	// page and fill it with the unvisited marker so the visited-state machine below works.
	if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4] == nullptr)
		PPCRecompiler_reserveLookupTableBlock(enterAddress);
	// quick read-only check without lock
	if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4] != PPCRecompiler_leaveRecompilerCode_unvisited)
		return;
	// try to acquire lock
	if (!s_ppcRecompilerState.recompilerSpinlock.try_lock())
		return;
	auto funcPtr = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4];
	if (funcPtr != PPCRecompiler_leaveRecompilerCode_unvisited)
	{
		// was visited since previous check
		s_ppcRecompilerState.recompilerSpinlock.unlock();
		return;
	}
	// add to recompilation queue and flag as visited
	s_ppcRecompilerState.targetQueue.emplace(enterAddress);
	ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4] = PPCRecompiler_leaveRecompilerCode_visited;
	s_ppcRecompilerState.recompilerSpinlock.unlock();
}

void PPCRecompiler_recompileIfUnvisited(uint32 enterAddress)
{
	if (s_ppcRecompilerState.recompilerEnableCount <= 0)
		return;
	PPCRecompiler_visitAddressNoBlock(enterAddress);
}

void PPCRecompiler_enter(PPCInterpreter_t* hCPU, PPCREC_JUMP_ENTRY funcPtr)
{
	// OE363: [C] 把重编译代码执行单独归到 JIT 相位；若从 HLE/解释器回调进入，退出后恢复原相位
	const uint32 profPrevPhase = PPCCpuProf_GetPhase();
	PPCCpuProf_SetPhase(PPC_PROF_PHASE_JIT);
#if BOOST_OS_WINDOWS
	uint32 prevCsr = _mm_getcsr();
	if (prevCsr & _MM_ROUND_MASK) [[unlikely]]
		_mm_setcsr(prevCsr & ~_MM_ROUND_MASK);
	PPCRecompiler_enterRecompilerCode((uint64)funcPtr, (uint64)hCPU);
	if (prevCsr & _MM_ROUND_MASK) [[unlikely]]
		_mm_setcsr((_mm_getcsr() & ~_MM_ROUND_MASK) | (prevCsr & _MM_ROUND_MASK));
	// debug recompiler exit - useful to find frequently executed functions which couldn't be recompiled
	#ifdef CEMU_DEBUG_ASSERT
	if (hCPU->remainingCycles > 0 && GetAsyncKeyState(VK_F4))
	{
		auto t = std::chrono::high_resolution_clock::now();
		auto dur = std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
		cemuLog_log(LogType::Force, "Recompiler exit: 0x{:08x} LR: 0x{:08x} Timestamp {}.{:04}", hCPU->instructionPointer, hCPU->spr.LR, dur / 1000LL, (dur % 1000LL));
	}
	#endif
#else
	PPCRecompiler_enterRecompilerCode((uint64)funcPtr, (uint64)hCPU);
#endif
	PPCCpuProf_SetPhase(profPrevPhase);
	// after leaving recompiler prematurely attempt to recompile the code at the new location
	// OE336: dropped the remainingCycles>0 condition. When a JIT block exits because the quantum is
	// exhausted, the exit IP is exactly the region the interpreter will grind on next; skipping the
	// visit here left WWHD's audio mixing loops permanently uncompiled (OE335 root cause). The visit
	// itself is cheap (lock-free unvisited check first).
	PPCRecompiler_visitAddressNoBlock(hCPU->instructionPointer);
}

void PPCRecompiler_attemptEnterWithoutRecompile(PPCInterpreter_t* hCPU, uint32 enterAddress)
{
	cemu_assert_debug(hCPU->instructionPointer == enterAddress);
	if (s_ppcRecompilerState.recompilerEnableCount <= 0)
		return;
	// OE349n: addresses outside the direct jump table coverage would index out of bounds;
	// keep executing them in the interpreter instead.
	if (enterAddress >= PPC_REC_CODE_AREA_END)
		return;
	auto funcPtr = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4];
	if (funcPtr == nullptr)
	{
		// OE349n: block never got PPCRecompiler_allocateRange'ed (real RPL module code).
		// Commit the 4MB table block (idempotent) and continue as unvisited.
		PPCRecompiler_reserveLookupTableBlock(enterAddress);
		funcPtr = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4];
	}
	if (funcPtr == PPCRecompiler_leaveRecompilerCode_unvisited)
	{
		// OE336: quantum-start scheduling never triggers compilation by itself. Queue the address so
		// interpreter-heavy regions (e.g. WWHD audio mixing loops) eventually get recompiled; until
		// then they round-trip through PPCRecompiler_enter/leave on every call into compiled code.
		PPCRecompiler_visitAddressNoBlock(enterAddress);
	}
	else if (funcPtr != PPCRecompiler_leaveRecompilerCode_visited)
	{
		cemu_assert_debug(ppcRecompilerInstanceData != nullptr);
		PPCRecompiler_enter(hCPU, funcPtr);
	}
}

void PPCRecompiler_attemptEnter(PPCInterpreter_t* hCPU, uint32 enterAddress, uint32 callerIP, uint32 callerPath)
{
	cemu_assert_debug(hCPU->instructionPointer == enterAddress);
	if (s_ppcRecompilerState.recompilerEnableCount <= 0)
		return;
	if (hCPU->remainingCycles <= 0)
		return;
	// OE349n: addresses outside the direct jump table coverage would index out of bounds;
	// keep executing them in the interpreter instead.
	if (enterAddress >= PPC_REC_CODE_AREA_END)
		return;
	auto funcPtr = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4];
	if (funcPtr == nullptr)
	{
		// OE349n: block never got PPCRecompiler_allocateRange'ed (real RPL module code).
		// Commit the 4MB table block (idempotent) and continue as unvisited.
		PPCRecompiler_reserveLookupTableBlock(enterAddress);
		funcPtr = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4];
	}
	if (funcPtr == PPCRecompiler_leaveRecompilerCode_unvisited)
	{
		// OE349o8: detect execution flow entering the blank zone beyond the RPX text
		// (MH3G text ends at 0x02FCAC80; runaway threads land there and grind the JIT)
		if (enterAddress >= 0x02FCAC80)
		{
			static uint32 s_oe349o8BlankCount = 0;
			if (s_oe349o8BlankCount < 32)
			{
				s_oe349o8BlankCount++;
				cemuLog_log(LogType::Force, "OE349o8: blank-zone visit addr={:08x} callerIP={:08x} path={:08x} core={}",
					enterAddress, callerIP, callerPath, hCPU->spr.UPIR);
			}
		}
		PPCRecompiler_visitAddressNoBlock(enterAddress);
	}
	else if (funcPtr != PPCRecompiler_leaveRecompilerCode_visited)
	{
		// enter
		PPCRecompilerProfile_OnAttemptEnter(enterAddress, callerIP, callerPath);
		cemu_assert_debug(ppcRecompilerInstanceData != nullptr);
		PPCRecompiler_enter(hCPU, funcPtr);
	}
}
bool PPCRecompiler_ApplyIMLPasses(ppcImlGenContext_t& ppcImlGenContext);

PPCRecFunction_t* PPCRecompiler_recompileFunction(PPCFunctionBoundaryTracker::PPCRange_t range, std::set<uint32>& entryAddresses, std::vector<std::pair<MPTR, uint32>>& entryPointsOut, PPCFunctionBoundaryTracker& boundaryTracker)
{
	if (range.startAddress >= PPC_REC_CODE_AREA_END)
	{
		cemuLog_log(LogType::Force, "Attempting to recompile function outside of allowed code area");
		return nullptr;
	}
	uint32 codeGenRangeStart;
	uint32 codeGenRangeSize = 0;
	coreinit::OSGetCodegenVirtAddrRangeInternal(codeGenRangeStart, codeGenRangeSize);
	if (codeGenRangeSize != 0)
	{
		if (range.startAddress >= codeGenRangeStart && range.startAddress < (codeGenRangeStart + codeGenRangeSize))
		{
			if (coreinit::codeGenShouldAvoid())
			{
				return nullptr;
			}
		}
	}

	PPCRecFunction_t* ppcRecFunc = new PPCRecFunction_t();
	ppcRecFunc->ppcAddress = range.startAddress;
	ppcRecFunc->ppcSize = range.length;

#if PPCREC_LOG_RECOMPILATION_RESULTS
	BenchmarkTimer bt;
	bt.Start();
#endif

	// generate intermediate code
	ppcImlGenContext_t ppcImlGenContext = { 0 };
	ppcImlGenContext.debug_entryPPCAddress = range.startAddress;
	bool compiledSuccessfully = PPCRecompiler_generateIntermediateCode(ppcImlGenContext, ppcRecFunc, entryAddresses, boundaryTracker);
	if (compiledSuccessfully == false)
	{
		delete ppcRecFunc;
		return nullptr;
	}

	uint32 ppcRecLowerAddr = LaunchSettings::GetPPCRecLowerAddr();
	uint32 ppcRecUpperAddr = LaunchSettings::GetPPCRecUpperAddr();

	if (ppcRecLowerAddr != 0 && ppcRecUpperAddr != 0)
	{
		if (ppcRecFunc->ppcAddress < ppcRecLowerAddr || ppcRecFunc->ppcAddress > ppcRecUpperAddr)
		{
			delete ppcRecFunc;
			return nullptr;
		}
	}

	// apply passes
	if (!PPCRecompiler_ApplyIMLPasses(ppcImlGenContext))
	{
		delete ppcRecFunc;
		return nullptr;
	}

#if defined(ARCH_X86_64)
	// emit x64 code
	bool x64GenerationSuccess = PPCRecompiler_generateX64Code(ppcRecFunc, &ppcImlGenContext);
	if (x64GenerationSuccess == false)
	{
		return nullptr;
	}
#elif defined(__aarch64__)
	bool aarch64GenerationSuccess = PPCRecompiler_generateAArch64Code(ppcRecFunc, &ppcImlGenContext);
	if (aarch64GenerationSuccess == false)
	{
		return nullptr;
	}
#endif
	if (ActiveSettings::DumpRecompilerFunctionsEnabled())
	{
		FileStream* fs = FileStream::createFile2(ActiveSettings::GetUserDataPath(fmt::format("dump/recompiler/ppc_{:08x}.bin", ppcRecFunc->ppcAddress)));
		if (fs)
		{
			fs->writeData(ppcRecFunc->x86Code, ppcRecFunc->x86Size);
			delete fs;
		}
	}

	// collect list of PPC-->x64 entry points
	entryPointsOut.clear();
	for(IMLSegment* imlSegment : ppcImlGenContext.segmentList2)
	{
		if (imlSegment->isEnterable == false)
			continue;

		uint32 ppcEnterOffset = imlSegment->enterPPCAddress;
		uint32 x64Offset = imlSegment->x64Offset;

		entryPointsOut.emplace_back(ppcEnterOffset, x64Offset);
	}

#if PPCREC_LOG_RECOMPILATION_RESULTS
	bt.Stop();
	uint32 codeHash = 0;
	for (uint32 i = 0; i < ppcRecFunc->x86Size; i++)
	{
		codeHash = _rotr(codeHash, 3);
		codeHash += ((uint8*)ppcRecFunc->x86Code)[i];
	}
	cemuLog_log(LogType::Force, "[Recompiler] PPC 0x{:08x} -> x64: 0x{:x} Took {:.4}ms | Size {:04x} CodeHash {:08x}", (uint32)ppcRecFunc->ppcAddress, (uint64)(uintptr_t)ppcRecFunc->x86Code, bt.GetElapsedMilliseconds(), ppcRecFunc->x86Size, codeHash);
#endif

	PPCRecompilerProfile_OnBlockCompiled(ppcRecFunc->ppcAddress, ppcRecFunc->ppcSize);
	return ppcRecFunc;
}

void PPCRecompiler_NativeRegisterAllocatorPass(ppcImlGenContext_t& ppcImlGenContext)
{
	IMLRegisterAllocatorParameters raParam;

	for (auto& it : ppcImlGenContext.mappedRegs)
		raParam.regIdToName.try_emplace(it.second.GetRegID(), it.first);

#if defined(ARCH_X86_64)
	auto& gprPhysPool = raParam.GetPhysRegPool(IMLRegFormat::I64);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_RAX);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_RDX);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_RBX);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_RBP);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_RSI);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_RDI);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_R8);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_R9);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_R10);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_R11);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_R12);
	gprPhysPool.SetAvailable(IMLArchX86::PHYSREG_GPR_BASE + X86_REG_RCX);

	// add XMM registers, except XMM15 which is the temporary register
	auto& fprPhysPool = raParam.GetPhysRegPool(IMLRegFormat::F64);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 0);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 1);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 2);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 3);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 4);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 5);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 6);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 7);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 8);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 9);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 10);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 11);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 12);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 13);
	fprPhysPool.SetAvailable(IMLArchX86::PHYSREG_FPR_BASE + 14);
#elif defined(__aarch64__)
	auto& gprPhysPool = raParam.GetPhysRegPool(IMLRegFormat::I64);
	for (auto i = IMLArchAArch64::PHYSREG_GPR_BASE; i < IMLArchAArch64::PHYSREG_GPR_BASE + IMLArchAArch64::PHYSREG_GPR_COUNT; i++)
	{
		if (i == IMLArchAArch64::PHYSREG_GPR_BASE + 18)
			continue; // Skip reserved platform register
		gprPhysPool.SetAvailable(i);
	}

	auto& fprPhysPool = raParam.GetPhysRegPool(IMLRegFormat::F64);
	for (auto i = IMLArchAArch64::PHYSREG_FPR_BASE; i < IMLArchAArch64::PHYSREG_FPR_BASE + IMLArchAArch64::PHYSREG_FPR_COUNT; i++)
		fprPhysPool.SetAvailable(i);
#endif

	IMLRegisterAllocator_AllocateRegisters(&ppcImlGenContext, raParam);
}

bool PPCRecompiler_ApplyIMLPasses(ppcImlGenContext_t& ppcImlGenContext)
{
	// isolate entry points from function flow (enterable segments must not be the target of any other segment)
	// this simplifies logic during register allocation
	PPCRecompilerIML_isolateEnterableSegments(&ppcImlGenContext);

	// merge certain float load+store patterns
	IMLOptimizer_OptimizeDirectFloatCopies(&ppcImlGenContext);
	// delay byte swapping for certain load+store patterns
	IMLOptimizer_OptimizeDirectIntegerCopies(&ppcImlGenContext);

	IMLOptimizer_StandardOptimizationPass(ppcImlGenContext);

	IMLOptimizer_OptimizeSinglePrecisionStores(ppcImlGenContext);

	PPCRecompiler_NativeRegisterAllocatorPass(ppcImlGenContext);

	return true;
}

bool PPCRecompiler_makeRecompiledFunctionActive(uint32 initialEntryPoint, PPCFunctionBoundaryTracker::PPCRange_t& range, PPCRecFunction_t* ppcRecFunc, std::vector<std::pair<MPTR, uint32>>& entryPoints)
{
	// update jump table
	s_ppcRecompilerState.recompilerSpinlock.lock();

	// check if the initial entrypoint is still flagged for recompilation
	// its possible that the range has been invalidated during the time it took to translate the function
	if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[initialEntryPoint / 4] != PPCRecompiler_leaveRecompilerCode_visited)
	{
		s_ppcRecompilerState.recompilerSpinlock.unlock();
		return false;
	}

	// check if the current range got invalidated during the time it took to recompile it
	bool isInvalidated = false;
	for (auto& invRange : s_ppcRecompilerState.invalidationRanges)
	{
		MPTR rStartAddr = invRange.startAddress;
		MPTR rEndAddr = rStartAddr + invRange.size;
		for (auto& recFuncRange : ppcRecFunc->list_ranges)
		{
			if (recFuncRange.ppcAddress < (rEndAddr) && (recFuncRange.ppcAddress + recFuncRange.ppcSize) > rStartAddr)
			{
				isInvalidated = true;
				break;
			}
		}
	}
	s_ppcRecompilerState.invalidationRanges.clear();
	if (isInvalidated)
	{
		s_ppcRecompilerState.recompilerSpinlock.unlock();
		return false;
	}

	// update jump table and remember which entries we updated
	cemu_assert_debug(ppcRecFunc->jumpTableEntries.empty());
	for (auto& itr : entryPoints)
	{
		ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[itr.first / 4] = (PPCREC_JUMP_ENTRY)((uint8*)ppcRecFunc->x86Code + itr.second);
		ppcRecFunc->jumpTableEntries.emplace_back(itr.first, ((uint8*)ppcRecFunc->x86Code + itr.second));
	}

	// due to inlining, some entrypoints can get optimized away
	// therefore we reset all addresses that are still marked as visited (but not recompiled)
	// we dont remove the addresses from the queue but any address thats not marked as visited won't get recompiled
	// if they are reachable, the interpreter will queue them again
	for (uint32 v = range.startAddress; v < (range.startAddress + range.length); v += 4)
	{
		auto funcPtr = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[v / 4];
		if (funcPtr == PPCRecompiler_leaveRecompilerCode_visited)
			ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[v / 4] = PPCRecompiler_leaveRecompilerCode_unvisited;
	}

	// register ranges
	for (auto& r : ppcRecFunc->list_ranges)
	{
		r.storedRange = s_ppcRecompilerState.functionStorage.storeRange(ppcRecFunc, r.ppcAddress, r.ppcAddress + r.ppcSize);
	}
	s_ppcRecompilerState.recompilerSpinlock.unlock();
	return true;
}

void PPCRecompiler_recompileAtAddress(uint32 address)
{
	cemu_assert_debug(ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[address / 4] == PPCRecompiler_leaveRecompilerCode_visited);

	// get size
	PPCFunctionBoundaryTracker funcBoundaries;
	funcBoundaries.trackStartPoint(address);
	// get range that encompasses address
	PPCFunctionBoundaryTracker::PPCRange_t range;
	if (funcBoundaries.getRangeForAddress(address, range) == false)
	{
		cemu_assert_debug(false);
	}

	const uint32 rStart = range.startAddress;
	const uint32 rEnd = range.startAddress + range.length;

	// collect all currently known entry points for this range and deduplicate against in-flight workers
	s_ppcRecompilerState.recompilerSpinlock.lock();
	if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[address / 4] != PPCRecompiler_leaveRecompilerCode_visited)
	{
		s_ppcRecompilerState.recompilerSpinlock.unlock();
		s_ppcRecompilerState.diagDedupSkip.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	bool overlapsInFlight = false;
	bool addressCovered = false;
	for (const auto& ifr : s_ppcRecompilerState.inFlightRanges)
	{
		if (rStart < ifr.second && rEnd > ifr.first)
		{
			overlapsInFlight = true;
			if (address >= ifr.first && address < ifr.second)
				addressCovered = true;
			break;
		}
	}
	if (overlapsInFlight)
	{
		if (!addressCovered && ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[address / 4] == PPCRecompiler_leaveRecompilerCode_visited)
			ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[address / 4] = PPCRecompiler_leaveRecompilerCode_unvisited;
		s_ppcRecompilerState.recompilerSpinlock.unlock();
		s_ppcRecompilerState.diagDedupSkip.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	s_ppcRecompilerState.inFlightRanges.emplace_back(rStart, rEnd);
	std::set<uint32> entryAddresses;
	entryAddresses.emplace(address);
	s_ppcRecompilerState.recompilerSpinlock.unlock();

	struct InFlightGuard
	{
		uint32 start;
		uint32 end;
		~InFlightGuard()
		{
			s_ppcRecompilerState.recompilerSpinlock.lock();
			auto& vec = s_ppcRecompilerState.inFlightRanges;
			for (size_t i = vec.size(); i > 0; --i)
			{
				if (vec[i - 1].first == start && vec[i - 1].second == end)
				{
					vec[i - 1] = vec.back();
					vec.pop_back();
					break;
				}
			}
			s_ppcRecompilerState.recompilerSpinlock.unlock();
		}
	} guard{ rStart, rEnd };

	std::vector<std::pair<MPTR, uint32>> functionEntryPoints;
	PPCRecFunction_t* func = PPCRecompiler_recompileFunction(range, entryAddresses, functionEntryPoints, funcBoundaries);
	if (!func)
	{
		// OE349o10: OE335 log/dump removed (zero zone fully diagnosed; log spammed 748MB)
		return; // recompilation failed
	}
	if (!PPCRecompiler_makeRecompiledFunctionActive(address, range, func, functionEntryPoints))
	{
#ifdef __aarch64__
		if (func->x86Code)
			PPCRecompiler_cleanupAArch64Code(func->x86Code, func->x86Size);
#endif
		delete func;
	}
}

void PPCRecompiler_thread(int workerIdx)
{
	SetThreadName(workerIdx == 0 ? "PPCRecompiler" : fmt::format("PPCRecompiler{}", workerIdx).c_str());
#if PPCREC_FORCE_SYNCHRONOUS_COMPILATION
	return;
#endif
	int l_sleepMs = 1;
	bool l_diag = false;
#if defined(__ANDROID__)
	bool l_pinLittle = true;
	bool l_pinBig = false;
	{
		char l_pv[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.ppcrec_sleepms", l_pv) > 0)
		{
			const int v = atoi(l_pv);
			if (v >= 0 && v <= 50)
				l_sleepMs = v;
		}
		if (__system_property_get("debug.andwellu.ppcrec_diag", l_pv) > 0 && atoi(l_pv) != 0)
			l_diag = true;
		if (__system_property_get("debug.andwellu.ppcrec_prio", l_pv) > 0)
		{
			const int p = atoi(l_pv);
			if (p < 0 && p >= -10)
			{
				setpriority(PRIO_PROCESS, 0, p);
				cemuLog_log(LogType::Force, "AndWellU: PPCRecompiler[{}] setpriority nice={}", workerIdx, p);
			}
		}
		if (__system_property_get("debug.andwellu.ppcrec_big", l_pv) > 0 && atoi(l_pv) != 0)
		{
			l_pinBig = true;
			l_pinLittle = false;
		}
		else if (__system_property_get("debug.andwellu.ppcrec_little", l_pv) > 0 && l_pv[0] == '0')
		{
			l_pinLittle = false;
		}
		if (l_pinBig)
		{
			WyHostAffinity::PinCurrentThreadToBigCores(-1);
			cemuLog_log(LogType::Force, "AndWellU: PPCRecompiler[{}] pinned to big cores", workerIdx);
		}
		else if (l_pinLittle)
		{
			WyHostAffinity::PinCurrentThreadToLittleCores();
			cemuLog_log(LogType::Force, "AndWellU: PPCRecompiler[{}] pinned to little cores", workerIdx);
		}
	}
#endif
	static std::atomic<uint64_t> s_diagCount{0};
	static std::atomic<uint64_t> s_diagTotalUs{0};
	static std::atomic<uint64_t> s_diagMaxUs{0};
	static std::atomic<size_t> s_diagQueueMax{0};
	auto l_lastDiag = std::chrono::steady_clock::now();

	while (true)
	{
        if(s_ppcRecompilerState.workerThreadStopSignal)
            return;
		if (l_sleepMs > 0)
			std::this_thread::sleep_for(std::chrono::milliseconds(l_sleepMs));
		else
			std::this_thread::sleep_for(std::chrono::microseconds(500));
		// asynchronous recompilation:
		// 1) take address from queue
		// 2) check if address is still marked as visited
		// 3) if yes -> calculate size, gather all entry points, recompile and update jump table
		while (true)
		{
			s_ppcRecompilerState.recompilerSpinlock.lock();
			const size_t l_qSize = s_ppcRecompilerState.targetQueue.size();
			if (l_qSize == 0)
			{
				s_ppcRecompilerState.recompilerSpinlock.unlock();
				break;
			}
			if (l_diag)
			{
				size_t prevMax = s_diagQueueMax.load(std::memory_order_relaxed);
				while (l_qSize > prevMax && !s_diagQueueMax.compare_exchange_weak(prevMax, l_qSize, std::memory_order_relaxed)) {}
			}
			auto enterAddress = s_ppcRecompilerState.targetQueue.front();
			s_ppcRecompilerState.targetQueue.pop();

			auto funcPtr = ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[enterAddress / 4];
			if (funcPtr != PPCRecompiler_leaveRecompilerCode_visited)
			{
				// only recompile functions if marked as visited
				s_ppcRecompilerState.recompilerSpinlock.unlock();
				continue;
			}
			s_ppcRecompilerState.recompilerSpinlock.unlock();

			const auto l_t0 = l_diag ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
			PPCRecompiler_recompileAtAddress(enterAddress);
			if (l_diag)
			{
				const uint64_t l_us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - l_t0).count();
				s_diagCount.fetch_add(1, std::memory_order_relaxed);
				s_diagTotalUs.fetch_add(l_us, std::memory_order_relaxed);
				uint64_t prevMax = s_diagMaxUs.load(std::memory_order_relaxed);
				while (l_us > prevMax && !s_diagMaxUs.compare_exchange_weak(prevMax, l_us, std::memory_order_relaxed)) {}
				if (workerIdx == 0)
				{
					const auto l_now = std::chrono::steady_clock::now();
					if (l_now - l_lastDiag >= std::chrono::seconds(1))
					{
						cemuLog_log(LogType::Force, "AndWellU: [PPCREC] compiled={} dedup={} qNow={} qMax={} busyMs={:.1f} maxMs={:.2f}",
							s_diagCount.exchange(0, std::memory_order_relaxed),
							s_ppcRecompilerState.diagDedupSkip.exchange(0, std::memory_order_relaxed),
							l_qSize,
							s_diagQueueMax.exchange(0, std::memory_order_relaxed),
							s_diagTotalUs.exchange(0, std::memory_order_relaxed) / 1000.0,
							s_diagMaxUs.exchange(0, std::memory_order_relaxed) / 1000.0);
						l_lastDiag = l_now;
					}
				}
			}
			if(s_ppcRecompilerState.workerThreadStopSignal)
				return;
		}
	}
}

#define PPC_REC_ALLOC_BLOCK_SIZE	(4*1024*1024) // 4MB

constexpr uint32 PPCRecompiler_GetNumAddressSpaceBlocks()
{
    return (MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE + PPC_REC_ALLOC_BLOCK_SIZE - 1) / PPC_REC_ALLOC_BLOCK_SIZE;
}

std::bitset<PPCRecompiler_GetNumAddressSpaceBlocks()> ppcRecompiler_reservedBlockMask;

void PPCRecompiler_reserveLookupTableBlock(uint32 offset)
{
	uint32 blockIndex = offset / PPC_REC_ALLOC_BLOCK_SIZE;
	offset = blockIndex * PPC_REC_ALLOC_BLOCK_SIZE;

	if (ppcRecompiler_reservedBlockMask[blockIndex])
		return;
	std::lock_guard<std::mutex> lock(s_ppcRecompilerState.reserveBlockMutex);
	if (ppcRecompiler_reservedBlockMask[blockIndex])
		return;
	ppcRecompiler_reservedBlockMask[blockIndex] = true;

	void* p = MemMapper::AllocateMemory(&(ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[offset/4]), (PPC_REC_ALLOC_BLOCK_SIZE/4)*sizeof(void*), MemMapper::PAGE_PERMISSION::P_RW, true);
	if( !p )
	{
		cemuLog_log(LogType::Force, "Failed to allocate memory for recompiler (0x{:08x})", offset);
		cemu_assert(false);
		return;
	}
	for(uint32 i=0; i<PPC_REC_ALLOC_BLOCK_SIZE/4; i++)
	{
		ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[offset/4+i] = PPCRecompiler_leaveRecompilerCode_unvisited;
	}
}

bool PPCRecompiler_isLookupTableBlockReserved(uint32 offset)
{
	return ppcRecompiler_reservedBlockMask[offset / PPC_REC_ALLOC_BLOCK_SIZE];
}

void PPCRecompiler_allocateRange(uint32 startAddress, uint32 size)
{
	if (ppcRecompilerInstanceData == nullptr)
		return;
	uint32 endAddress = (startAddress + size + PPC_REC_ALLOC_BLOCK_SIZE - 1) & ~(PPC_REC_ALLOC_BLOCK_SIZE-1);
	startAddress = (startAddress) & ~(PPC_REC_ALLOC_BLOCK_SIZE-1);
	startAddress = std::min(startAddress, (uint32)MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE);
	endAddress = std::min(endAddress, (uint32)MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE);
	for (uint32 i = startAddress; i < endAddress; i += PPC_REC_ALLOC_BLOCK_SIZE)
	{
		PPCRecompiler_reserveLookupTableBlock(i);
	}
}

bool PPCRecompiler_findFuncRanges(uint32 addr, ppcRecompilerFuncRange* rangesOut, size_t* countInOut)
{
	s_ppcRecompilerState.recompilerSpinlock.lock();
	size_t countIn = *countInOut;
	size_t countOut = 0;

	s_ppcRecompilerState.functionStorage.findRanges(addr, addr + 4, [rangesOut, countIn, &countOut](uint32 start, uint32 end, PPCRecFunction_t* func)
	{
		if (countOut < countIn)
		{
			rangesOut[countOut].ppcStart = start;
			rangesOut[countOut].ppcSize = (end-start);
			rangesOut[countOut].x86Start = func->x86Code;
			rangesOut[countOut].x86Size = func->x86Size;
		}
		countOut++;
	}
	);
	s_ppcRecompilerState.recompilerSpinlock.unlock();
	*countInOut = countOut;
	if (countOut > countIn)
		return false;
	return true;
}

extern "C" DLLEXPORT uintptr_t* PPCRecompiler_getJumpTableBase()
{
	if (ppcRecompilerInstanceData == nullptr)
		return nullptr;
	return (uintptr_t*)ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable;
}

// OE349g: locate JIT-compiled function containing a host PC (crash diagnosis)
bool PPCRecompiler_debugFindFunctionByHostPC(void* hostPC, uint32* ppcAddrOut, uint32* hostOffsetOut)
{
	bool found = false;
	s_ppcRecompilerState.functionStorage.findRanges(0, 0xFFFFFFFF, [hostPC, ppcAddrOut, hostOffsetOut, &found](uint32 start, uint32 end, PPCRecFunction_t* func)
	{
		if (found || !func)
			return;
		uint8* base = (uint8*)func->x86Code;
		uint64 pc = (uint64)hostPC;
		if (base && pc >= (uint64)base && pc < (uint64)base + func->x86Size)
		{
			*ppcAddrOut = func->ppcAddress;
			*hostOffsetOut = (uint32)(pc - (uint64)base);
			found = true;
			// dump all block entries with distance from PC
			for (auto& e : func->jumpTableEntries)
			{
				uint64 ep = (uint64)e.hostEntrypoint;
				if (ep <= pc && pc - ep < 0x20000)
				{
					uint32 inBlockOff = (uint32)(pc - ep);
					cemuLog_log(LogType::Force, "OE349g: JIT block ppc={:08x} hostOffInBlock={:#x} hostSize={:#x} ppcSize={:#x}", e.ppcAddr, inBlockOff, func->x86Size, func->ppcSize);
					FILE* jf = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_jit_block.bin", "wb");
					if (jf) { fwrite(base, 1, func->x86Size, jf); fclose(jf); }
				}
			}
		}
	});
	return found;
}

#if defined(ANDWELLU_ENABLE_JITMAP_DIAG) && ANDWELLU_ENABLE_JITMAP_DIAG
// OE399: one-shot jitmap diagnostic. Copies function metadata under recompilerSpinlock into local
// storage, releases the lock, then writes jit_map.txt + jit_code.bin. Only compiled into diagnostic builds.
bool PPCRecompiler_debugDumpJitMap(const char* mapPath, const char* codePath, PPCRecompilerJitMapStats* outStats)
{
	if (outStats)
		*outStats = PPCRecompilerJitMapStats{};
	if (!mapPath || !codePath || !s_ppcRecompilerState.initialized.load(std::memory_order_acquire))
		return false;

	struct JitMapFuncSnap
	{
		uint32 rangeStart;
		uint32 rangeEnd;
		uint32 ppcAddress;
		uint32 ppcSize;
		uint64 hostBase;
		uint64 hostUsed;
		uint64 hostMax;
		uint32 firstJump;
		uint32 jumpCount;
	};
	struct JitMapJumpSnap
	{
		uint32 ppcAddr;
		uint64 hostEntry;
	};
	std::vector<JitMapFuncSnap> funcs;
	std::vector<JitMapJumpSnap> jumps;

	// First short pass: estimate counts so local vectors can be reserved before taking the lock again.
	uint32 estCount = 0;
	s_ppcRecompilerState.recompilerSpinlock.lock();
	s_ppcRecompilerState.functionStorage.findRanges(0, 0xFFFFFFFF, [&estCount](uint32, uint32, PPCRecFunction_t* func)
	{
		if (func)
			estCount++;
	});
	s_ppcRecompilerState.recompilerSpinlock.unlock();

	funcs.reserve((size_t)estCount + 1024);
	jumps.reserve(((size_t)estCount + 1024) * 2);
	std::unordered_set<PPCRecFunction_t*> seenFuncs;
	seenFuncs.reserve((size_t)estCount * 2 + 1024);

	s_ppcRecompilerState.recompilerSpinlock.lock();
	s_ppcRecompilerState.functionStorage.findRanges(0, 0xFFFFFFFF, [&](uint32 start, uint32 end, PPCRecFunction_t* func)
	{
		if (!func)
			return;
		if (!seenFuncs.insert(func).second)
			return; // function may have multiple registered ranges; keep one record per function
		JitMapFuncSnap fs{};
		fs.rangeStart = start;
		fs.rangeEnd = end;
		fs.ppcAddress = func->ppcAddress;
		fs.ppcSize = func->ppcSize;
		fs.hostBase = (uint64)(uintptr_t)func->x86Code;
		fs.hostMax = (uint64)func->x86Size;
		fs.hostUsed = (uint64)func->x86UsedSize;
		if (fs.hostUsed > fs.hostMax)
			fs.hostUsed = fs.hostMax;
		fs.firstJump = (uint32)jumps.size();
		for (const auto& je : func->jumpTableEntries)
		{
			if (jumps.size() <= 0xFFFFFFFFull)
				jumps.push_back(JitMapJumpSnap{ (uint32)je.ppcAddr, (uint64)(uintptr_t)je.hostEntrypoint });
		}
		fs.jumpCount = (uint32)jumps.size() - fs.firstJump;
		funcs.push_back(fs);
	});
	s_ppcRecompilerState.recompilerSpinlock.unlock();

	uint64 totalCodeBytes = 0;
	for (const auto& fs : funcs)
		totalCodeBytes += fs.hostUsed;

	FILE* mapFile = fopen(mapPath, "wb");
	if (!mapFile)
		return false;
	FILE* codeFile = fopen(codePath, "wb");
	if (!codeFile)
	{
		fclose(mapFile);
		return false;
	}

	// Files are written without holding recompilerSpinlock. Current recompiler never frees emitted
	// x86Code memory, so hostBase reads stay valid; metadata was already snapshotted under the lock.
	uint32 writeErrors = 0;
	fprintf(mapFile, "# JITMAP v1 funcs=%u jumps=%u codeBytes=%llu hostSizeFields=base,used,max\n",
		(uint32)funcs.size(), (uint32)jumps.size(), (unsigned long long)totalCodeBytes);
	uint64 codeOff = 0;
	for (size_t i = 0; i < funcs.size(); i++)
	{
		const auto& fs = funcs[i];
		fprintf(mapFile, "F idx=%u range=[%08x,%08x) ppcFunc=%08x ppcSize=%x hostBase=0x%llx hostUsed=0x%llx hostMax=0x%llx codeOff=0x%llx jcnt=%u\n",
			(uint32)i, fs.rangeStart, fs.rangeEnd, fs.ppcAddress, fs.ppcSize,
			(unsigned long long)fs.hostBase, (unsigned long long)fs.hostUsed, (unsigned long long)fs.hostMax,
			(unsigned long long)codeOff, fs.jumpCount);
		if (fs.hostBase && fs.hostUsed)
		{
			const size_t n = (size_t)fs.hostUsed;
			if (fwrite((const void*)(uintptr_t)fs.hostBase, 1, n, codeFile) != n)
				writeErrors++;
			codeOff += (uint64)n;
		}
		for (uint32 j = 0; j < fs.jumpCount; j++)
		{
			const auto& js = jumps[fs.firstJump + j];
			fprintf(mapFile, "J idx=%u ppc=%08x host=0x%llx\n", (uint32)i, js.ppcAddr, (unsigned long long)js.hostEntry);
		}
	}
	if (fclose(codeFile) != 0)
		writeErrors++;
	if (fclose(mapFile) != 0)
		writeErrors++;

	if (outStats)
	{
		outStats->functionCount = (uint32)funcs.size();
		outStats->jumpCount = (uint32)jumps.size();
		outStats->codeBytes = codeOff;
		outStats->writeErrors = writeErrors;
	}
	return writeErrors == 0;
}
#endif

void PPCRecompiler_deleteFunction(PPCRecFunction_t* func)
{
	cemu_assert_debug(s_ppcRecompilerState.recompilerSpinlock.is_locked());
	// unlink entrypoints from JumpTable
	for (auto& entrypoint : func->jumpTableEntries)
	{
		if (ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[entrypoint.ppcAddr / 4] == entrypoint.hostEntrypoint)
			ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[entrypoint.ppcAddr / 4] = PPCRecompiler_leaveRecompilerCode_unvisited;
	}
	// delete from storage
	for (auto& r : func->list_ranges)
	{
		if(r.storedRange)
			s_ppcRecompilerState.functionStorage.deleteRange(r.storedRange);
		r.storedRange = nullptr;
	}
	// todo - free x86 code
}

void PPCRecompiler_invalidateRange(uint32 startAddr, uint32 endAddr)
{
	if (!s_ppcRecompilerState.initialized)
		return;
	if (startAddr >= PPC_REC_CODE_AREA_SIZE)
		return;
	cemu_assert_debug(endAddr >= startAddr);

	s_ppcRecompilerState.recompilerSpinlock.lock();

	uint32 rStart;
	uint32 rEnd;
	PPCRecFunction_t* rFunc;
	// delete functions which intersect the invalidated range
	while (s_ppcRecompilerState.functionStorage.findFirstRange(startAddr, endAddr, rStart, rEnd, rFunc))
		PPCRecompiler_deleteFunction(rFunc);
	// add entry to invalidation queue, this is used to invalidate functions for which recompilation has already started
	s_ppcRecompilerState.invalidationRanges.emplace_back(startAddr, endAddr-startAddr);

	s_ppcRecompilerState.recompilerSpinlock.unlock();
}

#if defined(ARCH_X86_64)
void PPCRecompiler_initPlatform()
{
	ppcRecompilerInstanceData->_x64XMM_xorNegateMaskBottom[0] = 1ULL << 63ULL;
	ppcRecompilerInstanceData->_x64XMM_xorNegateMaskBottom[1] = 0ULL;
	ppcRecompilerInstanceData->_x64XMM_xorNegateMaskPair[0] = 1ULL << 63ULL;
	ppcRecompilerInstanceData->_x64XMM_xorNegateMaskPair[1] = 1ULL << 63ULL;
	ppcRecompilerInstanceData->_x64XMM_xorNOTMask[0] = 0xFFFFFFFFFFFFFFFFULL;
	ppcRecompilerInstanceData->_x64XMM_xorNOTMask[1] = 0xFFFFFFFFFFFFFFFFULL;
	ppcRecompilerInstanceData->_x64XMM_andAbsMaskBottom[0] = ~(1ULL << 63ULL);
	ppcRecompilerInstanceData->_x64XMM_andAbsMaskBottom[1] = ~0ULL;
	ppcRecompilerInstanceData->_x64XMM_andAbsMaskPair[0] = ~(1ULL << 63ULL);
	ppcRecompilerInstanceData->_x64XMM_andAbsMaskPair[1] = ~(1ULL << 63ULL);
	ppcRecompilerInstanceData->_x64XMM_andFloatAbsMaskBottom[0] = ~(1 << 31);
	ppcRecompilerInstanceData->_x64XMM_andFloatAbsMaskBottom[1] = 0xFFFFFFFF;
	ppcRecompilerInstanceData->_x64XMM_andFloatAbsMaskBottom[2] = 0xFFFFFFFF;
	ppcRecompilerInstanceData->_x64XMM_andFloatAbsMaskBottom[3] = 0xFFFFFFFF;
	ppcRecompilerInstanceData->_x64XMM_constDouble2p149[0] = 0x1p149;
	ppcRecompilerInstanceData->_x64XMM_constDouble2p149[1] = 0.0;
	ppcRecompilerInstanceData->_x64XMM_constDouble1_1[0] = 1.0;
	ppcRecompilerInstanceData->_x64XMM_constDouble1_1[1] = 1.0;
	ppcRecompilerInstanceData->_x64XMM_constDouble0_0[0] = 0.0;
	ppcRecompilerInstanceData->_x64XMM_constDouble0_0[1] = 0.0;
	ppcRecompilerInstanceData->_x64XMM_constFloat0_0[0] = 0.0f;
	ppcRecompilerInstanceData->_x64XMM_constFloat0_0[1] = 0.0f;
	ppcRecompilerInstanceData->_x64XMM_constFloat1_1[0] = 1.0f;
	ppcRecompilerInstanceData->_x64XMM_constFloat1_1[1] = 1.0f;
	*(uint32*)&ppcRecompilerInstanceData->_x64XMM_constFloatMin[0] = 0x00800000;
	*(uint32*)&ppcRecompilerInstanceData->_x64XMM_constFloatMin[1] = 0x00800000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMask1[0] = 0x7F800000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMask1[1] = 0x7F800000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMask1[2] = 0x7F800000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMask1[3] = 0x7F800000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMaskResetSignBits[0] = ~0x80000000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMaskResetSignBits[1] = ~0x80000000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMaskResetSignBits[2] = ~0x80000000;
	ppcRecompilerInstanceData->_x64XMM_flushDenormalMaskResetSignBits[3] = ~0x80000000;

	// mxcsr
	ppcRecompilerInstanceData->_x64XMM_mxCsr_ftzOn = 0x1F80 | 0x8000;
	ppcRecompilerInstanceData->_x64XMM_mxCsr_ftzOff = 0x1F80;
	ppcRecompilerInstanceData->_x64_pextSingleMask = 0xC7FFFFFFE0000000ULL; // sign, exponent bit 62, then bits 58-29
}
#else
void PPCRecompiler_initPlatform()
{

}
#endif

void PPCRecompiler_init()
{
	s_ppcRecompilerState.recompilerEnableCount = 0;
	if (ActiveSettings::GetCPUMode() == CPUMode::SinglecoreInterpreter)
	{
		cemuLog_log(LogType::Force, "Using singlecore interpreter");
		return;
	}
	if (LaunchSettings::ForceInterpreter() || LaunchSettings::ForceMultiCoreInterpreter())
	{
		cemuLog_log(LogType::Force, "Recompiler disabled. Command line --force-interpreter or force-multicore-interpreter was passed");
		return;
	}
	if (ppcRecompilerInstanceData)
	{
		MemMapper::FreeReservation(ppcRecompilerInstanceData, sizeof(PPCRecompilerInstanceData_t));
		ppcRecompilerInstanceData = nullptr;
	}
	cemuLog_logDebug(LogType::Force, "Reserving {}MB for recompiler instance data", (sint32)(sizeof(PPCRecompilerInstanceData_t) / 1024 / 1024));
	ppcRecompilerInstanceData = (PPCRecompilerInstanceData_t*)MemMapper::ReserveMemory(nullptr, sizeof(PPCRecompilerInstanceData_t), MemMapper::PAGE_PERMISSION::P_RW);
	MemMapper::AllocateMemory(&(ppcRecompilerInstanceData->_x64XMM_xorNegateMaskBottom), sizeof(PPCRecompilerInstanceData_t) - offsetof(PPCRecompilerInstanceData_t, _x64XMM_xorNegateMaskBottom), MemMapper::PAGE_PERMISSION::P_RW, true);
	// OE349n: make the entire direct jump table readable. ReserveMemory maps PROT_NONE and only
	// PPCRecompiler_allocateRange windows were committed; code from real RPL modules (e.g. MH3G's
	// mh3g_cafe.rpl, text allocated in TEXT_AREA after the RPX with no dedicated allocateRange) is
	// reachable via indirect branches and reading its never-committed table page raised
	// SIGSEGV_ACCERR in PPCRecompiler_attemptEnterWithoutRecompile. Physical pages stay lazy;
	// entries of unreserved blocks read as zero and are handled by the enter paths.
	MemMapper::AllocateMemory(&(ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[0]), offsetof(PPCRecompilerInstanceData_t, _x64XMM_xorNegateMaskBottom) - offsetof(PPCRecompilerInstanceData_t, ppcRecompilerDirectJumpTable), MemMapper::PAGE_PERMISSION::P_RW, true);
#ifdef ARCH_X86_64
	PPCRecompilerX64Gen_generateRecompilerInterfaceFunctions();
#elif defined(__aarch64__)
	PPCRecompilerAArch64Gen_generateRecompilerInterfaceFunctions();
#endif
    PPCRecompiler_allocateRange(0, 0x1000); // the first entry is used for fallback to interpreter
    PPCRecompiler_allocateRange(mmuRange_TRAMPOLINE_AREA.getBase(), mmuRange_TRAMPOLINE_AREA.getSize());
    PPCRecompiler_allocateRange(mmuRange_CODECAVE.getBase(), mmuRange_CODECAVE.getSize());

    PPCRecompiler_initPlatform();
	PPCRecompilerProfile_InitInstanceData(ppcRecompilerInstanceData);

	cemuLog_log(LogType::Force, "Recompiler initialized");

	s_ppcRecompilerState.initialized = true;
	s_ppcRecompilerState.recompilerEnableCount = 1; // enabled

	// launch recompilation threads
    s_ppcRecompilerState.workerThreadStopSignal = false;
	int l_numWorkers = 1;
#if defined(__ANDROID__)
	l_numWorkers = 2; // §92: 2 LITTLE-core workers + inFlightRanges dedup + WyRwxSlabAllocator
	{
		char l_pv[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.ppcrec_workers", l_pv) > 0)
		{
			const int w = atoi(l_pv);
			if (w >= 1 && w <= 4)
				l_numWorkers = w;
		}
	}
#endif
	cemuLog_log(LogType::Force, "AndWellU: PPCRecompiler launching {} worker(s)", l_numWorkers);
	s_ppcRecompilerState.workerThreads.clear();
	for (int i = 0; i < l_numWorkers; i++)
		s_ppcRecompilerState.workerThreads.emplace_back(PPCRecompiler_thread, i);
}

void PPCRecompiler_Shutdown()
{
	PPCRecompilerProfile_ShutdownDump();
    // shut down recompiler threads
    s_ppcRecompilerState.workerThreadStopSignal = true;
	for (auto& t : s_ppcRecompilerState.workerThreads)
	{
		if (t.joinable())
			t.join();
	}
	s_ppcRecompilerState.workerThreads.clear();
    // clean up queues
    while(!s_ppcRecompilerState.targetQueue.empty())
        s_ppcRecompilerState.targetQueue.pop();
    s_ppcRecompilerState.invalidationRanges.clear();
    s_ppcRecompilerState.inFlightRanges.clear();
    // clean range store
    s_ppcRecompilerState.functionStorage.clear();
    // clean up memory
    uint32 numBlocks = PPCRecompiler_GetNumAddressSpaceBlocks();
    for(uint32 i=0; i<numBlocks; i++)
    {
        if(!ppcRecompiler_reservedBlockMask[i])
            continue;
        // deallocate
        uint64 offset = i * PPC_REC_ALLOC_BLOCK_SIZE;
        MemMapper::FreeMemory(&(ppcRecompilerInstanceData->ppcRecompilerDirectJumpTable[offset/4]), (PPC_REC_ALLOC_BLOCK_SIZE/4)*sizeof(void*), true);
        // mark as unmapped
        ppcRecompiler_reservedBlockMask[i] = false;
    }
	s_ppcRecompilerState.recompilerEnableCount = 0;
	s_ppcRecompilerState.initialized = false;
}

// For each Enable call, Disable needs to be called once and vice versa
void PPCRecompiler_Enable()
{
	if (s_ppcRecompilerState.initialized)
		s_ppcRecompilerState.recompilerEnableCount++;
}

void PPCRecompiler_Disable()
{
	if (s_ppcRecompilerState.initialized)
		s_ppcRecompilerState.recompilerEnableCount--;
}