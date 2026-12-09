#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/RPL/rpl_structs.h"
#include "Cafe/OS/libs/coreinit/coreinit_DynLoad.h"
#include "Cafe/OS/libs/coreinit/coreinit_MEM.h"

namespace coreinit
{
	MPTR _osDynLoadFuncAlloc = MPTR_NULL;
	MPTR _osDynLoadFuncFree = MPTR_NULL;
	MPTR _osDynLoadTLSFuncAlloc = MPTR_NULL;
	MPTR _osDynLoadTLSFuncFree = MPTR_NULL;

	static std::vector<NotifyCallbackEntry> notifyCallbacks;

	uint32 OSDynLoad_SetAllocator(MPTR allocFunc, MPTR freeFunc)
	{
		_osDynLoadFuncAlloc = allocFunc;
		_osDynLoadFuncFree = freeFunc;
		return 0;
	}

	void OSDynLoad_SetTLSAllocator(MPTR allocFunc, MPTR freeFunc)
	{
		_osDynLoadTLSFuncAlloc = allocFunc;
		_osDynLoadTLSFuncFree = freeFunc;
	}

	uint32 OSDynLoad_GetAllocator(betype<MPTR>* funcAlloc, betype<MPTR>* funcFree)
	{
		*funcAlloc = _osDynLoadFuncAlloc;
		*funcFree = _osDynLoadFuncFree;
		return 0;
	}

	void OSDynLoad_GetTLSAllocator(betype<MPTR>* funcAlloc, betype<MPTR>* funcFree)
	{
		*funcAlloc = _osDynLoadTLSFuncAlloc;
		*funcFree = _osDynLoadTLSFuncFree;
	}

	void* OSDynLoad_AllocatorAlloc(sint32 size, sint32 alignment)
	{
		if (_osDynLoadFuncAlloc == MPTR_NULL)
			return MPTR_NULL;
		StackAllocator<MEMPTR<void>> _ptrStorage;
		int r = PPCCoreCallback(_osDynLoadFuncAlloc, size, alignment, _ptrStorage.GetMPTR());
		if (r != 0)
		{
			cemu_assert_debug(false);
			return MPTR_NULL;
		}
		return _ptrStorage->GetPtr();
	}

	void OSDynLoad_AllocatorFree(void* mem)
	{
		if (_osDynLoadFuncFree == MPTR_NULL)
			return;
		MEMPTR<void> _mem = mem;
		PPCCoreCallback(_osDynLoadFuncFree, _mem);
	}

	// OE349o48d: guest-thread level load lock. Two RPL load chains ran concurrently
	// (erreula chain still inside its UpdateDependencies/Link when gfc worker called
	// Acquire('swkbd.rpl'), depth=2) and RPL loader globals are unprotected -> UAF
	// crash (PC=libc+0x86c90 twice, x0=x1/x8=freed-memory pointer, x7=0x7f fill).
	// Owner is the guest thread (hCPU) VA so fibers sharing a host thread are
	// distinguished; same-guest-thread re-entry is allowed.
	static std::atomic<uint32> s_o48dLoadOwner{ 0 };
	static void o48dRplLoadLock()
	{
		auto* hCPU = PPCInterpreter_getCurrentInstance();
		if (!hCPU)
			return; // non-guest context (early boot), nothing to serialize
		uint32 self = memory_getVirtualOffsetFromPointer(hCPU);
		uint32 expected = 0;
		while (!s_o48dLoadOwner.compare_exchange_weak(expected, self))
		{
			if (expected == self)
				return; // re-entry by the same guest thread is legal
			expected = 0; // spin: owner runs on another host thread
		}
	}
	static void o48dRplLoadUnlock()
	{
		auto* hCPU = PPCInterpreter_getCurrentInstance();
		if (!hCPU)
			return;
		uint32 self = memory_getVirtualOffsetFromPointer(hCPU);
		s_o48dLoadOwner.compare_exchange_strong(self, 0);
	}

	uint32 OSDynLoad_AcquireInternal(const char* libName, uint32be* moduleHandleOut, bool checkOnly)
	{
		static std::atomic<uint32> s_o48b_depth{ 0 };
		uint32 o48bD = s_o48b_depth.fetch_add(1) + 1;
		cemuLog_log(LogType::Force, "OE349o48b: Acquire enter '{}' checkOnly={} depth={}", libName ? libName : "(null)", checkOnly ? 1 : 0, o48bD);
		// truncate path
		sint32 fileNameStartIndex = 0;
		sint32 tempLen = (sint32)strlen(libName);
		for (sint32 i = tempLen - 1; i >= 0; i--)
		{
			if (libName[i] == '/')
			{
				fileNameStartIndex = i + 1;
				break;
			}
		}
		// truncate file extension
		char tempLibName[512];
		strcpy(tempLibName, libName + fileNameStartIndex);
		tempLen = (sint32)strlen(tempLibName);
		for (sint32 i = tempLen - 1; i >= 0; i--)
		{
			if (tempLibName[i] == '.')
			{
				tempLibName[i] = '\0';
				break;
			}
		}
		// search for loaded modules with matching name
		// OE349o48d: check+load under the guest-thread load lock
		o48dRplLoadLock();
		uint32 rplHandle = RPLLoader_GetHandleByModuleName(libName);
		if (rplHandle == RPL_INVALID_HANDLE && !RPLLoader_HasDependency(libName))
		{
			if (checkOnly)
			{
				*moduleHandleOut = 0;
				o48dRplLoadUnlock();
				return 0;
			}
			cemuLog_log(LogType::Force, "OE349o48b: chain start '{}' dep->upd->link->entry (depth={})", libName, o48bD);
			RPLLoader_AddDependency(libName);
			cemuLog_log(LogType::Force, "OE349o48b: chain AddDependency done '{}'", libName);
			RPLLoader_UpdateDependencies();
			cemuLog_log(LogType::Force, "OE349o48b: chain UpdateDependencies done '{}'", libName);
			RPLLoader_Link();
			cemuLog_log(LogType::Force, "OE349o48b: chain Link done '{}'", libName);
			RPLLoader_CallEntrypoints();
			cemuLog_log(LogType::Force, "OE349o48b: chain CallEntrypoints done '{}'", libName);
			rplHandle = RPLLoader_GetHandleByModuleName(libName);
		}
		o48dRplLoadUnlock(); // OE349o48d: load chain complete
		if (rplHandle == RPL_INVALID_HANDLE)
			*moduleHandleOut = 0;
		else
			*moduleHandleOut = rplHandle;
		if (rplHandle == RPL_INVALID_HANDLE)
		{
			static std::atomic<uint32> s_o39_failCnt{ 0 };
			uint32 fc = s_o39_failCnt.fetch_add(1) + 1;
			if ((fc % 100) == 1)
				cemuLog_log(LogType::Force, "OE349o39: DynLoad_Acquire FAILED '{}' (count={})", libName, fc);
			cemuLog_logDebug(LogType::Force, "OSDynLoad_Acquire() failed to load module '{}'", libName);
			s_o48b_depth.fetch_sub(1);
			return 0xFFFCFFE9; // module not found
		}
		{
			static std::atomic<uint32> s_o39_okCnt{ 0 };
			uint32 oc = s_o39_okCnt.fetch_add(1) + 1;
			if ((oc % 200) == 1)
				cemuLog_log(LogType::Force, "OE349o39: DynLoad_Acquire ok '{}' (count={})", libName, oc);
		}

		for (const auto& cb : notifyCallbacks) 
		{
			MEMPTR<OSDynLoad_NotifyData> notifyData;
			notifyData = (OSDynLoad_NotifyData*)OSDynLoad_AllocatorAlloc(sizeof(OSDynLoad_NotifyData), 4);
			RPLModule* module = RPLLoader_GetModuleByName(tempLibName);

			if (!module) 
				break;

			notifyData->name = module->ppcName.GetMPTR();

			notifyData->textAddr = module->regionMappingBase_text.GetBEValue();
			notifyData->textOffset = module->regionMappingBase_text.GetMPTR() - module->regionOrigAddr_text;
			notifyData->textSize = module->regionSize_text;

			notifyData->dataAddr = module->regionMappingBase_data;
			notifyData->dataOffset = module->regionMappingBase_data - module->regionOrigAddr_data;
			notifyData->dataSize = module->regionSize_data;

			notifyData->readAddr = module->regionMappingBase_data;
			notifyData->readOffset = module->regionMappingBase_data - module->regionOrigAddr_data;
			notifyData->readSize = module->regionSize_data;

			PPCCoreCallback(cb.callback, moduleHandleOut, cb.userContext.GetMPTR(), 1, notifyData.GetMPTR());
			OSDynLoad_AllocatorFree(notifyData);

		}
		s_o48b_depth.fetch_sub(1);
		return 0;
	}

	uint32 OSDynLoad_Acquire(const char* libName, uint32be* moduleHandleOut)
	{
		return OSDynLoad_AcquireInternal(libName, moduleHandleOut, false);
	}

	void OSDynLoad_Release(uint32 moduleHandle)
	{
		if (moduleHandle == RPL_INVALID_HANDLE)
			return;

		for (const auto& cb : notifyCallbacks) 
		{
			MEMPTR<OSDynLoad_NotifyData> notifyData;
			notifyData = (OSDynLoad_NotifyData*)OSDynLoad_AllocatorAlloc(sizeof(OSDynLoad_NotifyData), 4);
			RPLModule* module = RPLLoader_GetModuleByName(RPLLoader_GetModuleNameByHandle(moduleHandle));

			if (!module) 
				break;

			notifyData->name = module->ppcName.GetMPTR();

			notifyData->textAddr = module->regionMappingBase_text.GetBEValue();
			notifyData->textOffset = module->regionMappingBase_text.GetMPTR() - module->regionOrigAddr_text;
			notifyData->textSize = module->regionSize_text;

			notifyData->dataAddr = module->regionMappingBase_data;
			notifyData->dataOffset = module->regionMappingBase_data - module->regionOrigAddr_data;
			notifyData->dataSize = module->regionSize_data;

			notifyData->readAddr = module->regionMappingBase_data;
			notifyData->readOffset = module->regionMappingBase_data - module->regionOrigAddr_data;
			notifyData->readSize = module->regionSize_data;

			PPCCoreCallback(cb.callback, moduleHandle, cb.userContext.GetMPTR(), 2, notifyData.GetMPTR());
			OSDynLoad_AllocatorFree(notifyData);

		}

		RPLLoader_RemoveDependency(moduleHandle);
		RPLLoader_UpdateDependencies();
	}

	uint32 OSDynLoad_IsModuleLoaded(const char* libName, uint32be* moduleHandleOut)
	{
		return OSDynLoad_AcquireInternal(libName, moduleHandleOut, true);
	}

	uint32 OSDynLoad_FindExport(uint32 moduleHandle, uint32 isData, const char* exportName, betype<MPTR>* addrOut)
	{
		if (moduleHandle == 0xFFFFFFFF)
		{
			// main module
			// Assassins Creed 4 has this handle hardcoded
			moduleHandle = RPLLoader_GetMainModuleHandle();
		}

		MPTR exportResult = RPLLoader_FindModuleOrHLEExport(moduleHandle, isData, exportName);
		*addrOut = exportResult;

		if (exportResult == MPTR_NULL)
			return 0xFFFFFFFF;
		return 0;
	}

	uint32 OSDynLoad_GetModuleName(uint32 moduleHandle, char* nameBuf, sint32be* nameBufSize) 
	{
		if (moduleHandle == 0xFFFFFFFF)
		{
			// main module
			// Assassins Creed 4 has this handle hardcoded
			moduleHandle = RPLLoader_GetMainModuleHandle();
		}

		const std::string moduleName = RPLLoader_GetModuleNameByHandle(moduleHandle);
		std::strncpy(nameBuf, moduleName.c_str(), *nameBufSize);

		return 0;

	}

	sint32 OSDynLoad_GetNumberOfRPLs()
	{
		return (sint32)RPLLoader_GetModuleList().size();
	}

	uint32 OSDynLoad_GetRPLInfo(uint32 first, uint32 count, OSDynLoad_NotifyData* outInfos) 
	{
		if (count == 0)
			return 1;
		auto modules = RPLLoader_GetModuleList();
		for (uint32 i = first; i < first + count; i++)
		{
			auto& outEntry = outInfos[i - first];
			if (i >= modules.size())
			{
				memset(&outEntry, 0, sizeof(OSDynLoad_NotifyData));
				continue;
			}
			outEntry.name = modules[i]->ppcName.GetMPTR();

			outEntry.textAddr = modules[i]->regionMappingBase_text.GetBEValue();
			outEntry.textOffset = modules[i]->regionMappingBase_text.GetMPTR() - modules[i]->regionOrigAddr_text;
			outEntry.textSize = modules[i]->regionSize_text;

			outEntry.dataAddr = modules[i]->regionMappingBase_data;
			outEntry.dataOffset = modules[i]->regionMappingBase_data - modules[i]->regionOrigAddr_data;
			outEntry.dataSize = modules[i]->regionSize_data;

			outEntry.readAddr = modules[i]->regionMappingBase_data;
			outEntry.readOffset = modules[i]->regionMappingBase_data - modules[i]->regionOrigAddr_data;
			outEntry.readSize = modules[i]->regionSize_data;
		}

		return 1;
	}

	uint32 OSDynLoad_AddNotifyCallback(MEMPTR<OSDynLoadNotifyFunc> notifyFn, MEMPTR<void> userContext)
	{
		if (!notifyFn)
			return 0xBAD1000E; // notify function pointer is null

		notifyCallbacks.emplace_back(notifyFn, userContext);
		return 0;
	}

	uint32 OSDynLoad_DelNotifyCallback(MEMPTR<OSDynLoadNotifyFunc> notifyFn, MEMPTR<void> userContext) 
	{
		std::erase_if(notifyCallbacks, [&](const NotifyCallbackEntry& entry) 
		{
			return entry.callback.GetMPTR() == notifyFn.GetMPTR() && entry.userContext == userContext;
		});

		return 0;
	}

	void InitializeDynLoad()
	{
		notifyCallbacks.clear();

		cafeExportRegister("coreinit", OSDynLoad_SetAllocator, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_SetTLSAllocator, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_GetAllocator, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_GetTLSAllocator, LogType::Placeholder);

		cafeExportRegister("coreinit", OSDynLoad_Acquire, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_Release, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_IsModuleLoaded, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_FindExport, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_GetModuleName, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_GetNumberOfRPLs, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_GetRPLInfo, LogType::Placeholder);

		cafeExportRegister("coreinit", OSDynLoad_AddNotifyCallback, LogType::Placeholder);
		cafeExportRegister("coreinit", OSDynLoad_DelNotifyCallback, LogType::Placeholder);
	}
}
