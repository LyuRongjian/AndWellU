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

HLECALL s_ppcHleTable[PPC_HLE_TABLE_CAPACITY]{};
sint32 s_ppcHleTableWriteIndex = 0;
std::mutex s_ppcHleTableMutex;

HLEIDX PPCInterpreter_registerHLECall(HLECALL hleCall, std::string hleName)
{
	if (hleCall == nullptr)
		return PPC_HLE_INVALID_INDEX;
	std::unique_lock _l(s_ppcHleTableMutex);
	for (sint32 i = 0; i < s_ppcHleTableWriteIndex; i++)
	{
		if (s_ppcHleTable[i] == hleCall)
		{
			return i;
		}
	}
	if (s_ppcHleTableWriteIndex >= (sint32)PPC_HLE_TABLE_CAPACITY)
	{
		// Fail closed: callers turn a negative index into an unsupported import stub.
		// Never write past s_ppcHleTable, even in Release builds.
		cemuLog_log(LogType::Force, "HLE table is full (capacity={}), cannot register {}", PPC_HLE_TABLE_CAPACITY, hleName);
		return PPC_HLE_INVALID_INDEX;
	}
	sint32 writeIndex = s_ppcHleTableWriteIndex;
	s_ppcHleTable[writeIndex] = hleCall;
	s_ppcHleTableWriteIndex++;
	return writeIndex;
}

HLECALL PPCInterpreter_getHLECall(HLEIDX funcIndex)
{
	if (funcIndex < 0 || funcIndex >= (HLEIDX)PPC_HLE_TABLE_CAPACITY)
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
		if (!hleCall)
		{
			std::string ipHex, lrHex;
			if (uint8* p = (uint8*)memory_getPointerFromVirtualOffset(hCPU->instructionPointer))
			{
				for (int i = 0; i < 16; i++)
					ipHex += fmt::format("{:02x}", p[i]);
			}
			uint32 lr = (uint32)hCPU->spr.LR;
			if (uint8* p = (uint8*)memory_getPointerFromVirtualOffset(lr - 8))
			{
				for (int i = 0; i < 16; i++)
					lrHex += fmt::format("{:02x}", p[i]);
			}
			cemuLog_log(LogType::Force, "HLE: unregistered call id={} opcode={:08x} name={} ip={:08x} ipBytes={} lr={:08x} lrBytes={} r3={:08x} r4={:08x} tableSize={} maskId={} maskName={} maskValid={}",
				hleFuncId, opcode, osLib_getHleName(hleFuncId), hCPU->instructionPointer, ipHex, lr, lrHex,
				(uint32)hCPU->gpr[3], (uint32)hCPU->gpr[4], s_ppcHleTableWriteIndex,
				hleFuncId & 0x3FFF, osLib_getHleName(hleFuncId & 0x3FFF), PPCInterpreter_getHLECall(hleFuncId & 0x3FFF) != nullptr);
		}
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