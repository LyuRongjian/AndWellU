#include "config/ActiveSettings.h"
#include "Cafe/OS/common/OSCommon.h"
#include "config/CemuConfig.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/Espresso/Debugger/GDBStub.h"
#include "ExceptionHandler.h"

bool crashLogCreated = false;

bool CrashLog_Create()
{
    if (crashLogCreated)
        return false; // only create one crashlog
    crashLogCreated = true;
    cemuLog_createLogFile(true);
    CrashLog_SetOutputChannels(true, true);
    return true;
}

static bool s_writeToStdErr{true};
static bool s_writeToLogTxt{true};

void CrashLog_SetOutputChannels(bool writeToStdErr, bool writeToLogTxt)
{
    s_writeToStdErr = writeToStdErr;
    s_writeToLogTxt = writeToLogTxt;
}

// outputs to both stderr and log.txt
void CrashLog_WriteLine(std::string_view text, bool newLine)
{
    if(s_writeToLogTxt)
        cemuLog_writeLineToLog(text, false, newLine);
    if(s_writeToStdErr)
    {
        fwrite(text.data(), sizeof(char), text.size(), stderr);
        if(newLine)
            fwrite("\n", sizeof(char), 1, stderr);
    }
}

void CrashLog_WriteHeader(const char* header)
{
    CrashLog_WriteLine("-----------------------------------------");
    CrashLog_WriteLine("   ", false);
    CrashLog_WriteLine(header);
    CrashLog_WriteLine("-----------------------------------------");
}

void ExceptionHandler_LogGeneralInfo()
{
    char dumpLine[1024];
    // info about game
    CrashLog_WriteLine("");
    CrashLog_WriteHeader("Game info");
    if (CafeSystem::IsTitleRunning())
    {
        CrashLog_WriteLine("Game: ", false);
        CrashLog_WriteLine(CafeSystem::GetForegroundTitleName());
        // title id
        CrashLog_WriteLine(fmt::format("TitleId: {:016x}", CafeSystem::GetForegroundTitleId()));
        // rpx hash
        sprintf(dumpLine, "RPXHash: %08x (Update: %08x)", CafeSystem::GetRPXHashBase(), CafeSystem::GetRPXHashUpdated());
        CrashLog_WriteLine(dumpLine);
    }
    else
    {
        CrashLog_WriteLine("Not running");
    }
    // info about active PPC instance:
    CrashLog_WriteLine("");
    CrashLog_WriteHeader("Active PPC instance");
	PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
    if (hCPU)
    {
        OSThread_t* currentThread = coreinit::OSGetCurrentThread();
        uint32 threadPtr = memory_getVirtualOffsetFromPointer(coreinit::OSGetCurrentThread());
        sprintf(dumpLine, "IP 0x%08x LR 0x%08x Thread 0x%08x", hCPU->instructionPointer, hCPU->spr.LR, threadPtr);
        CrashLog_WriteLine(dumpLine);

        // GPR info
        CrashLog_WriteLine("");
        auto gprs = hCPU->gpr;
        sprintf(dumpLine, "r0 =%08x r1 =%08x r2 =%08x r3 =%08x r4 =%08x r5 =%08x r6 =%08x r7 =%08x", gprs[0], gprs[1], gprs[2], gprs[3], gprs[4], gprs[5], gprs[6], gprs[7]);
        CrashLog_WriteLine(dumpLine);
        sprintf(dumpLine, "r8 =%08x r9 =%08x r10=%08x r11=%08x r12=%08x r13=%08x r14=%08x r15=%08x", gprs[8], gprs[9], gprs[10], gprs[11], gprs[12], gprs[13], gprs[14], gprs[15]);
        CrashLog_WriteLine(dumpLine);
        sprintf(dumpLine, "r16=%08x r17=%08x r18=%08x r19=%08x r20=%08x r21=%08x r22=%08x r23=%08x", gprs[16], gprs[17], gprs[18], gprs[19], gprs[20], gprs[21], gprs[22], gprs[23]);
        CrashLog_WriteLine(dumpLine);
        sprintf(dumpLine, "r24=%08x r25=%08x r26=%08x r27=%08x r28=%08x r29=%08x r30=%08x r31=%08x", gprs[24], gprs[25], gprs[26], gprs[27], gprs[28], gprs[29], gprs[30], gprs[31]);
        CrashLog_WriteLine(dumpLine);

        // stack trace
        MPTR currentStackVAddr = hCPU->gpr[1];
        CrashLog_WriteLine("");
        CrashLog_WriteHeader("PPC stack trace");
        DebugLogStackTrace(currentThread, currentStackVAddr);

        // stack dump
        CrashLog_WriteLine("");
        CrashLog_WriteHeader("PPC stack dump");
        for (uint32 i = 0; i < 16; i++)
        {
            MPTR lineAddr = currentStackVAddr + i * 8 * 4;
            if (memory_isAddressRangeAccessible(lineAddr, 8 * 4))
            {
                sprintf(dumpLine, "[0x%08x] %08x %08x %08x %08x - %08x %08x %08x %08x", lineAddr, memory_readU32(lineAddr + 0), memory_readU32(lineAddr + 4), memory_readU32(lineAddr + 8), memory_readU32(lineAddr + 12), memory_readU32(lineAddr + 16), memory_readU32(lineAddr + 20), memory_readU32(lineAddr + 24), memory_readU32(lineAddr + 28));
                CrashLog_WriteLine(dumpLine);
            }
            else
            {
                sprintf(dumpLine, "[0x%08x] ?", lineAddr);
                CrashLog_WriteLine(dumpLine);
            }
        }
    }
    else
    {
        CrashLog_WriteLine("Not active");
    }

    // PPC thread log
    CrashLog_WriteLine("");
    CrashLog_WriteHeader("PPC threads");
	std::span<OSThread_t*> activeThreads;
	bool hasThreadList = coreinit::OSTryLockActiveThreadList(activeThreads);
	if (hasThreadList)
	{
		if (activeThreads.empty())
		{
			CrashLog_WriteLine("None active");
		}
		for (auto& thread : activeThreads)
		{
			// get thread state
			OSThread_t::THREAD_STATE threadState = thread->state;
			const char* threadStateStr = "UNDEFINED";
			if (thread->suspendCounter != 0)
				threadStateStr = "SUSPENDED";
			else if (threadState == OSThread_t::THREAD_STATE::STATE_NONE)
				threadStateStr = "NONE";
			else if (threadState == OSThread_t::THREAD_STATE::STATE_READY)
				threadStateStr = "READY";
			else if (threadState == OSThread_t::THREAD_STATE::STATE_RUNNING)
				threadStateStr = "RUNNING";
			else if (threadState == OSThread_t::THREAD_STATE::STATE_WAITING)
				threadStateStr = "WAITING";
			else if (threadState == OSThread_t::THREAD_STATE::STATE_MORIBUND)
				threadStateStr = "MORIBUND";
			// generate log line
			uint8 affinity = thread->attr;
			sint32 effectivePriority = thread->effectivePriority;
			const char* threadName = "NULL";
			if (!thread->threadName.IsNull())
				threadName = thread->threadName.GetPtr();
			sprintf(dumpLine, "%08x Ent %08x IP %08x LR %08x %-9s Aff %d%d%d Pri %2d Name %s", MEMPTR<OSThread_t>(thread).GetMPTR(), thread->entrypoint.GetMPTR(), thread->context.srr0, _swapEndianU32(thread->context.lr), threadStateStr, (affinity >> 0) & 1, (affinity >> 1) & 1, (affinity >> 2) & 1, effectivePriority, threadName);
			// write line to log
			CrashLog_WriteLine(dumpLine);
			// OE349o45: full GPR snapshot + guest stack frame walk
			{
				auto& c45 = thread->context;
				for (int l = 0; l < 4; l++)
				{
					uint32* g45 = c45.gpr;
					sprintf(dumpLine, " o45 GPR[%02d] %08x %08x %08x %08x %08x %08x %08x %08x", l * 8,
						_swapEndianU32(g45[l*8+0]), _swapEndianU32(g45[l*8+1]), _swapEndianU32(g45[l*8+2]), _swapEndianU32(g45[l*8+3]),
						_swapEndianU32(g45[l*8+4]), _swapEndianU32(g45[l*8+5]), _swapEndianU32(g45[l*8+6]), _swapEndianU32(g45[l*8+7]));
					CrashLog_WriteLine(dumpLine);
				}
				sprintf(dumpLine, " o45 spr lr=%08x srr0=%08x ctr=%08x", _swapEndianU32(c45.lr), c45.srr0, c45.ctr);
				CrashLog_WriteLine(dumpLine);
				uint32 sp45 = _swapEndianU32(c45.gpr[1]);
				for (int f = 0; f < 10 && sp45 > 0x10000000 && sp45 < 0x7F000000 && memory_isAddressRangeAccessible(sp45, 8); f++)
				{
					uint32 callerSp45 = memory_readU32(sp45);
					uint32 retLr45 = memory_readU32(sp45 + 4);
					sprintf(dumpLine, " o45 frame%d sp=%08x lr=%08x", f, sp45, retLr45);
					CrashLog_WriteLine(dumpLine);
					if (callerSp45 <= sp45 || callerSp45 >= 0x7F000000)
						break;
					sp45 = callerSp45;
				}
			}
		}
		coreinit::OSUnlockActiveThreadList();
	}
	else
	{
		CrashLog_WriteLine("Not accessible");
	}
	// OE349o46: dump HLE index table (resolve 0400xxxx trampolines)
	osLib_dumpHleIndexTable();
	// OE349o48: dump RPX import trampoline table (0x04000000|index per 4 bytes)
	if (memory_isAddressRangeAccessible(0x03a00000, 0xc00))
	{
		CrashLog_WriteHeader("OE349o48 import trampolines 03a00000-03a00c00");
		for (uint32 a48 = 0x03a00000; a48 < 0x03a00c00; a48 += 64)
		{
			std::string l48 = fmt::format("{:08x}:", a48);
			for (uint32 k48 = 0; k48 < 64; k48 += 4)
				l48 += fmt::format(" {:08x}", memory_readU32(a48 + k48));
			CrashLog_WriteLine(l48);
		}
	}
	// OE349o45: dump SLC wrapper code regions to identify 03a00b64/b78/b80 + 03a00834
	if (memory_isAddressRangeAccessible(0x03a00b00, 0x100))
	{
		CrashLog_WriteHeader("OE349o45 wrapper code 03a00b00");
		for (uint32 i = 0; i < 0x100; i += 16)
		{
			sprintf(dumpLine, " %08x: %08x %08x %08x %08x", 0x03a00b00 + i, memory_readU32(0x03a00b00+i), memory_readU32(0x03a00b04+i), memory_readU32(0x03a00b08+i), memory_readU32(0x03a00b0c+i));
			CrashLog_WriteLine(dumpLine);
		}
	}
	if (memory_isAddressRangeAccessible(0x03a00800, 0x60))
	{
		CrashLog_WriteHeader("OE349o45 wrapper code 03a00800");
		for (uint32 i = 0; i < 0x60; i += 16)
		{
			sprintf(dumpLine, " %08x: %08x %08x %08x %08x", 0x03a00800 + i, memory_readU32(0x03a00800+i), memory_readU32(0x03a00804+i), memory_readU32(0x03a00808+i), memory_readU32(0x03a0080c+i));
			CrashLog_WriteLine(dumpLine);
		}
	}
}
