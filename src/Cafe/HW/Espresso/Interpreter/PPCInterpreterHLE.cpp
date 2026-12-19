#include "../PPCState.h"
#include "PPCInterpreterInternal.h"
#include "PPCInterpreterHelper.h"
#include "Cafe/HW/Espresso/PPCCpuProf.h" // OE363: [C] HLE 归因
#include "Cafe/OS/common/OSCommon.h"

std::unordered_set<std::string> s_unsupportedHLECalls;

void PPCInterpreter_handleUnsupportedHLECall(PPCInterpreter_t* hCPU)
{
	const char* libFuncName = (char*)memory_getPointerFromVirtualOffset(hCPU->instructionPointer + 8);
	std::string tempString = fmt::format("Unsupported lib call: {}", libFuncName);
	if (s_unsupportedHLECalls.find(tempString) == s_unsupportedHLECalls.end())
	{
		cemuLog_log(LogType::UnsupportedAPI, "{}", tempString);
		s_unsupportedHLECalls.emplace(tempString);
	}
	hCPU->gpr[3] = 0;
	PPCInterpreter_nextInstruction(hCPU);
}

static constexpr size_t HLE_TABLE_CAPACITY = 0x4000;
HLECALL s_ppcHleTable[HLE_TABLE_CAPACITY]{};
sint32 s_ppcHleTableWriteIndex = 0;
std::mutex s_ppcHleTableMutex;

HLEIDX PPCInterpreter_registerHLECall(HLECALL hleCall, std::string hleName)
{
	std::unique_lock _l(s_ppcHleTableMutex);
	if (s_ppcHleTableWriteIndex >= HLE_TABLE_CAPACITY)
	{
		cemuLog_log(LogType::Force, "HLE table is full");
		cemu_assert(false);
	}
	for (sint32 i = 0; i < s_ppcHleTableWriteIndex; i++)
	{
		if (s_ppcHleTable[i] == hleCall)
		{
			return i;
		}
	}
	cemu_assert(s_ppcHleTableWriteIndex < HLE_TABLE_CAPACITY);
	s_ppcHleTable[s_ppcHleTableWriteIndex] = hleCall;
	HLEIDX funcIndex = s_ppcHleTableWriteIndex;
	s_ppcHleTableWriteIndex++;
	return funcIndex;
}

HLECALL PPCInterpreter_getHLECall(HLEIDX funcIndex)
{
	if (funcIndex < 0 || funcIndex >= HLE_TABLE_CAPACITY)
		return nullptr;
	return s_ppcHleTable[funcIndex];
}

std::mutex s_hleLogMutex;
std::mutex s_hleStubMutex;
std::unordered_map<uint32, std::string> s_hleStubNames;

std::string PPCInterpreter_getHLENameForStub(uint32 stubAddress)
{
	std::lock_guard _l(s_hleStubMutex);
	auto it = s_hleStubNames.find(stubAddress);
	if (it != s_hleStubNames.end())
		return it->second;
	it = s_hleStubNames.find(stubAddress - 4);
	if (it != s_hleStubNames.end())
		return it->second;
	return {};
}

void PPCInterpreter_virtualHLE(PPCInterpreter_t* hCPU, unsigned int opcode)
{
	uint32 hleFuncId = opcode & 0xFFFF;
	{
		static thread_local uint32 tlsLastStub = 0xFFFFFFFF;
		static thread_local std::string tlsLastName;
		uint32 stubAddress = hCPU->instructionPointer;
		if (stubAddress != tlsLastStub)
		{
			std::lock_guard _l(s_hleStubMutex);
			auto it = s_hleStubNames.find(stubAddress);
			if (it == s_hleStubNames.end())
			{
				std::string name = osLib_getHleName(hleFuncId);
				s_hleStubNames[stubAddress] = name;
				tlsLastName = name;
			}
			else
			{
				tlsLastName = it->second;
			}
			tlsLastStub = stubAddress;
		}
	}
	if (hleFuncId == 0xFFD0) [[unlikely]]
	{
		s_hleLogMutex.lock();
		PPCInterpreter_handleUnsupportedHLECall(hCPU);
		s_hleLogMutex.unlock();
	}
	else
	{
		// os lib function
		auto hleCall = PPCInterpreter_getHLECall(hleFuncId);
		cemu_assert(hleCall);
		static int s_hleTraceCount = 0;
		if (s_hleTraceCount < 400)
		{
			cemuLog_log(LogType::Force, "HLE {} {}", (uint32)hleFuncId, osLib_getHleName(hleFuncId));
			s_hleTraceCount++;
		}
		// OE363: [C] 解释器路径的 HLE 调用也计入
		const bool profOn = PPCCpuProf_IsEnabled();
		uint32 profPrevPhase = 0;
		uint64 profT0 = 0;
		if (profOn)
		{
			profPrevPhase = PPCCpuProf_GetPhase();
			PPCCpuProf_SetPhase(PPC_PROF_PHASE_HLE);
			profT0 = PPCCpuProf_Now();
		}
		hleCall(hCPU);
		if (profOn)
		{
			const uint64 profT1 = PPCCpuProf_Now();
			PPCCpuProf_SetPhase(profPrevPhase);
			PPCCpuProf_RecordHle(hleFuncId, profT1 - profT0);
		}
	}
}