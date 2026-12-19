#include "Cafe/OS/libs/gx2/GX2.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"

#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/HW/Espresso/PPCCpuProf.h" // OE363: [C] guest CPU 归因
#include "Cafe/CafeSystem.h"
#include "Cemu/Logging/CemuLogging.h" // OE349p

uint32 ppcThreadQuantum = 45000; // execute 45000 instructions before thread reschedule happens, this value can be overwritten by game profiles

void PPCInterpreter_relinquishTimeslice()
{
	PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
	if( hCPU->remainingCycles >= 0 )
	{
		hCPU->skippedCycles = hCPU->remainingCycles + 1;
		hCPU->remainingCycles = -1;
	}
}

void PPCCore_boostQuantum(sint32 numCycles)
{
	PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
	hCPU->remainingCycles += numCycles;
}

void PPCCore_deboostQuantum(sint32 numCycles)
{
	PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
	hCPU->remainingCycles -= numCycles;
}

namespace coreinit
{
	void __OSThreadSwitchToNext();
}

void PPCCore_switchToScheduler()
{
	cemu_assert_debug(__OSHasSchedulerLock() == false); // scheduler lock must not be hold past thread time slice
	cemu_assert_debug(PPCInterpreter_getCurrentInstance()->coreInterruptMask != 0 || CafeSystem::GetForegroundTitleId() == 0x000500001019e600);
	__OSLockScheduler();
	coreinit::__OSThreadSwitchToNext();
	__OSUnlockScheduler();
}

void PPCCore_switchToSchedulerWithLock()
{
	cemu_assert_debug(__OSHasSchedulerLock() == true); // scheduler lock must be hold
	cemu_assert_debug(PPCInterpreter_getCurrentInstance()->coreInterruptMask != 0 || CafeSystem::GetForegroundTitleId() == 0x000500001019e600);
	coreinit::__OSThreadSwitchToNext();
}

void _PPCCore_callbackExit(PPCInterpreter_t* hCPU)
{
	PPCInterpreter_relinquishTimeslice();
	hCPU->instructionPointer = 0;
}

PPCInterpreter_t* PPCCore_executeCallbackInternal(uint32 functionMPTR)
{
	cemu_assert_debug(PPCInterpreter_getCurrentInstance()); // PPC callbacks can be only called from the dedicated PPC scheduler threads
	cemu_assert_debug(functionMPTR != 0);
	PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
	// remember LR and instruction pointer
	uint32 lr = hCPU->spr.LR;
	uint32 ip = hCPU->instructionPointer;
	// save area
	hCPU->gpr[1] -= 16 * 4;
	// set LR
	hCPU->spr.LR = PPCInterpreter_makeCallableExportDepr(_PPCCore_callbackExit);
	// set instruction pointer
	hCPU->instructionPointer = functionMPTR;
	// execute code until we return from the function
	while (true)
	{
		hCPU->remainingCycles = ppcThreadQuantum;
		hCPU->skippedCycles = 0;
		// OE349p4: guard moved before entry/interpreter - the old tail position was too
		// late because the first interpreter fetch already faults on the unmapped page.
		if (hCPU->instructionPointer >= PPC_REC_CODE_AREA_END)
		{
			cemuLog_log(LogType::Force, "OE349p4: callback runaway ip={:08x} lr={:08x} ctr={:08x} gpr1={:08x} r12={:08x} core={}",
				hCPU->instructionPointer, hCPU->spr.LR, hCPU->spr.CTR, hCPU->gpr[1], hCPU->gpr[12], hCPU->spr.UPIR);
			hCPU->remainingCycles += hCPU->skippedCycles;
			hCPU->skippedCycles = 0;
			break;
		}
		if (hCPU->remainingCycles > 0)
		{
			// OE363: callback 内的 JIT/解释器执行也计入对应相位
			PPCCpuProf_SetPhase(PPC_PROF_PHASE_JIT);
			// try to enter recompiler immediately
			PPCRecompiler_attemptEnter(hCPU, hCPU->instructionPointer, hCPU->instructionPointer, 0);
			// OE349p4b: re-check after attempt - a runaway bctr inside the JIT block may
			// have stored a bogus guest IP via the unvisited leave trampoline.
			if (hCPU->instructionPointer >= PPC_REC_CODE_AREA_END)
			{
				cemuLog_log(LogType::Force, "OE349p4b: callback runaway after enter ip={:08x} lr={:08x} ctr={:08x} core={}",
					hCPU->instructionPointer, hCPU->spr.LR, hCPU->spr.CTR, hCPU->spr.UPIR);
				hCPU->remainingCycles = 0;
			}
			else
			{
				PPCCpuProf_SetPhase(PPC_PROF_PHASE_INTERP);
				// execute any remaining instructions in interpreter
				while ((--hCPU->remainingCycles) >= 0)
				{
					PPCInterpreterSlim_executeInstruction(hCPU);
				};
			}
		}
		if (hCPU->instructionPointer == 0)
		{
			// restore remaining cycles
			hCPU->remainingCycles += hCPU->skippedCycles;
			hCPU->skippedCycles = 0;
			break;
		}
		coreinit::OSYieldThread();
	}
	// save area
	hCPU->gpr[1] += 16 * 4;
	// restore LR and instruction pointer
	hCPU->spr.LR = lr;
	hCPU->instructionPointer = ip;
	return hCPU;
}

void PPCCore_init()
{
}
