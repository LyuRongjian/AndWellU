#include <zlib.h>
#include <unordered_map>
#include <string_view> // OE349o4
#include <cstdio> // OE349o5
#include <cstdlib>
#include <mutex>

#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/RPL/rpl_structs.h"
#include "Cafe/OS/RPL/rpl_symbol_storage.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/HW/Espresso/Debugger/Debugger.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "util/ChunkedHeap/ChunkedHeap.h"

#include "util/crypto/crc32.h"
#include "config/ActiveSettings.h"
#include "Cafe/OS/libs/coreinit/coreinit_DynLoad.h"
#include "COSModule.h"

class PPCCodeHeap : public VHeap
{
public:
	PPCCodeHeap(void* heapBase, uint32 heapSize) : VHeap(heapBase, heapSize) { };

	void* alloc(uint32 size, uint32 alignment = 4) override
	{
		return VHeap::alloc(size, alignment);
	}

	void free(void* addr) override
	{
		if (!addr)
			return;
		uint32 allocSize = getAllocationSizeFromAddr(addr);
		if (allocSize == 0)
		{
			cemuLog_log(LogType::Force, "PPCCodeHeap::free: ignoring non-allocated address {:p}", addr);
			return;
		}
		MPTR ppcAddr = memory_getVirtualOffsetFromPointer(addr);
		PPCRecompiler_invalidateRange(ppcAddr, ppcAddr + allocSize);
		VHeap::free(addr);
	}
};

// Serializes code-arena allocations/frees and HLE trampoline block growth. Guest
// OSDynLoad acquire/release is already serialized by coreinit_DynLoad, this mutex
// also covers host-side callers (e.g. MakePPCCallable) and module unload.
std::recursive_mutex g_rplArenaMutex;

static bool rplDebugDumpEnabled()
{
	static const bool enabled = []() {
		const char* v = getenv("ANDWELLU_RPL_DUMP");
		return v != nullptr && *v != '\0' && strcmp(v, "0") != 0;
	}();
	return enabled;
}

VHeap rplLoaderHeap_workarea(nullptr, MEMORY_RPLLOADER_AREA_SIZE);
PPCCodeHeap rplLoaderHeap_lowerAreaCodeMem2(nullptr, MEMORY_CODE_TRAMPOLINE_AREA_SIZE);
PPCCodeHeap rplLoaderHeap_codeArea2(nullptr, MEMORY_CODEAREA_SIZE);

ChunkedFlatAllocator<64 * 1024> g_heapTrampolineArea;

std::vector<RPLDependency*> s_rplDependencyList;
std::vector<RPLModule*> s_rplModuleList;

bool rplLoader_applicationHasMemoryControl = false;
uint32 rplLoader_maxCodeAddress = 0; // highest used code address
uint32 rplLoader_currentTLSModuleIndex = 1; // value 0 is reserved
uint32 rplLoader_currentHandleCounter = 0x00001000;
sint16 rplLoader_currentTlsModuleIndex = 0x0001;
RPLModule* rplLoader_mainModule = nullptr;
uint32 rplLoader_sdataAddr = MPTR_NULL; // r13
uint32 rplLoader_sdata2Addr = MPTR_NULL; // r2
uint32 rplLoader_currentDataAllocatorAddr = 0x10000000;

std::map<void(*)(PPCInterpreter_t* hCPU), uint32> g_map_callableExports;

struct RPLMappingRegion
{
	MPTR baseAddress;
	uint32 endAddress;
	uint32 calcEndAddress; // used to verify endAddress
	uint32 mappedBaseAddress; // actual guest destination for baseAddress
	uint32 mappedEndAddress;  // actual end of the allocated destination range
};

struct RPLRegionMappingTable
{
	RPLMappingRegion region[4];
};

#define RPL_MAPPING_REGION_DATA			0
#define RPL_MAPPING_REGION_LOADERINFO	1
#define RPL_MAPPING_REGION_TEXT			2
#define RPL_MAPPING_REGION_TEMP			3

void RPLLoader_UnloadModule(RPLDependency* rplDependency, bool skipPPCCalls);
void RPLLoader_RemoveDependency(std::string_view name);

uint8* RPLLoader_AllocateTrampolineCodeSpace(RPLModule* rplLoaderContext, sint32 size)
{	
	std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
	if (rplLoaderContext)
	{
		// allocation owned by rpl
		uint8* result = (uint8*)rplLoaderContext->heapTrampolineArea.alloc(size, 4);
		if (!result)
			cemuLog_log(LogType::Force, "RPL-Loader: module {} trampoline heap exhausted (request={})", rplLoaderContext->moduleName, size);
		return result;
	}
	// allocation owned by global context
	auto result = (uint8*)g_heapTrampolineArea.alloc(size, 4);
	if (!result)
	{
		cemuLog_log(LogType::Force, "RPL-Loader: global trampoline heap exhausted (request={})", size);
		return nullptr;
	}
	rplLoader_maxCodeAddress = std::max(rplLoader_maxCodeAddress, memory_getVirtualOffsetFromPointer(g_heapTrampolineArea.getCurrentBlockPtr()) + g_heapTrampolineArea.getCurrentBlockOffset());
	return result;
}

uint8* RPLLoader_AllocateTrampolineCodeSpace(sint32 size)
{
	return RPLLoader_AllocateTrampolineCodeSpace(nullptr, size);
}

MPTR RPLLoader_AllocateCodeSpace(uint32 size, uint32 alignment)
{
	cemu_assert_debug((alignment & (alignment - 1)) == 0); // alignment must be a power of 2
	std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
	void* ptr = rplLoaderHeap_codeArea2.alloc(size, alignment);
	if (!ptr)
		return MPTR_NULL;
	MPTR codeAddr = memory_getVirtualOffsetFromPointer(ptr);
	rplLoader_maxCodeAddress = std::max(rplLoader_maxCodeAddress, codeAddr + size);
	PPCRecompiler_allocateRange(codeAddr, size);
	return codeAddr;
}

uint32 RPLLoader_AllocateDataSpace(RPLModule* rpl, uint32 size, uint32 alignment)
{
	if (rplLoader_applicationHasMemoryControl)
	{
		StackAllocator<uint32be> memPtr;
		*(memPtr.GetPointer()) = 0;
		PPCCoreCallback(rpl->funcAlloc.value(), size, alignment, memPtr.GetPointer());
		return (uint32)*(memPtr.GetPointer());
	}
	uint64 alignedBump = ((uint64)rplLoader_currentDataAllocatorAddr + alignment - 1) & ~((uint64)alignment - 1);
	if (alignedBump + size > 0xFFFFFFFFULL)
		return 0; // fail closed instead of wrapping the 32-bit data allocator
	rplLoader_currentDataAllocatorAddr = (uint32)alignedBump;
	uint32 mem = rplLoader_currentDataAllocatorAddr;
	rplLoader_currentDataAllocatorAddr += size;
	return mem;
}

void RPLLoader_FreeData(RPLModule* rpl, void* ptr)
{
	PPCCoreCallback(rpl->funcFree.value(), ptr);
}

uint32 RPLLoader_GetDataAllocatorAddr()
{
	return (rplLoader_currentDataAllocatorAddr + 0xFFF) & (~0xFFF);
}

uint32 RPLLoader_GetMaxCodeOffset()
{
	return rplLoader_maxCodeAddress;
}

#define PPCASM_OPC_R_TEMPL_SIMM(_rD, _rA, _IMM) (((_rD)<<21)|((_rA)<<16)|((_IMM)&0xFFFF))

static bool rpl_calcRel24Offset(MPTR fromAddr, MPTR toAddr, sint32& offsetOut)
{
	sint64 diff = (sint64)(uint32)toAddr - (sint64)(uint32)fromAddr;
	if (diff < -0x02000000LL || diff > 0x01FFFFFCLL)
		return false;
	if ((diff & 3) != 0)
		return false;
	offsetOut = (sint32)diff;
	return true;
}

// generates 32-bit jump. Modifies R11 and CTR
// The veneer is allocated inside the code arena within +/-32MB of callSiteAddr so the
// relocation at callSiteAddr can always use a relative b/bl (PPC S26) to reach it.
// Absolute (AA=1) branches are intentionally not used here: their 26-bit signed target
// cannot encode addresses >= 0x02000000, which made the old fixed-pool trampoline path invalid.
MPTR _generateTrampolineFarJump(RPLModule* rplLoaderContext, MPTR destAddr, MPTR callSiteAddr)
{
	if (rplLoaderContext == nullptr)
		return MPTR_NULL;
	std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
	auto itr = rplLoaderContext->trampolineMap.find(destAddr);
	if (itr != rplLoaderContext->trampolineMap.end())
	{
		for (MPTR existingVeneer : itr->second)
		{
			sint32 cachedOffset;
			if (rpl_calcRel24Offset(callSiteAddr, existingVeneer, cachedOffset))
				return existingVeneer;
		}
	}
	// The veneer must live in the code arena, but the call site itself may be slightly
	// outside it (e.g. data/trampoline adjacent ranges). Clamp the search target to the
	// arena and verify reachability after allocation.
	uint32 targetOffset;
	if (callSiteAddr <= MEMORY_CODEAREA_ADDR)
		targetOffset = 0;
	else if (callSiteAddr >= MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE)
		targetOffset = MEMORY_CODEAREA_SIZE;
	else
		targetOffset = callSiteAddr - MEMORY_CODEAREA_ADDR;
	void* veneerPtr = rplLoaderHeap_codeArea2.allocNear(targetOffset, 0x01FFF000, 16, 4);
	if (!veneerPtr)
	{
		// Explicit fail-closed behavior: layouts where no reachable hole exists
		// (e.g. a contiguous >64MiB text module with no gap within +/-32MiB of the
		// call site) are rejected by the caller rather than branched to garbage.
		cemuLog_log(LogType::Force, "RPL-Loader: Failed to allocate REL24 veneer near callsite (module={} callsite=0x{:08x} dest=0x{:08x})", rplLoaderContext->moduleName, callSiteAddr, destAddr);
		return MPTR_NULL;
	}
	MPTR trampolineAddr = memory_getVirtualOffsetFromPointer(veneerPtr);
	sint32 trampolineOffset;
	if (!rpl_calcRel24Offset(callSiteAddr, trampolineAddr, trampolineOffset))
	{
		cemuLog_log(LogType::Force, "RPL-Loader: Allocated REL24 veneer is out of range (module={} callsite=0x{:08x} veneer=0x{:08x})", rplLoaderContext->moduleName, callSiteAddr, trampolineAddr);
		rplLoaderHeap_codeArea2.free(veneerPtr);
		return MPTR_NULL;
	}
	uint32 destAddrU32 = (uint32)destAddr;
	uint32 ppcOpcode = 0;
	// ADDI R11, R0, ...
	ppcOpcode = PPCASM_OPC_R_TEMPL_SIMM(11, 0, destAddrU32 & 0xFFFF);
	ppcOpcode |= (14 << 26);
	memory_writeU32(trampolineAddr + 0x0, ppcOpcode);
	// ADDIS R11, R11, ...<<16
	ppcOpcode = PPCASM_OPC_R_TEMPL_SIMM(11, 11, ((destAddrU32 >> 16) + ((destAddrU32 >> 15) & 1)) & 0xFFFF);
	ppcOpcode |= (15 << 26);
	memory_writeU32(trampolineAddr + 0x4, ppcOpcode);
	// MTCTR r11
	memory_writeU32(trampolineAddr + 0x8, 0x7D6903A6);
	// BCTR
	memory_writeU32(trampolineAddr + 0xC, 0x4E800420);
	// if the destination is a known symbol, create a proxy (duplicate) symbol at the jump
	rplSymbolStorage_createJumpProxySymbol(trampolineAddr, destAddr);
	rplLoaderContext->trampolineMap[destAddr].push_back(trampolineAddr);
	rplLoaderContext->veneerAllocations.push_back(trampolineAddr);
	rplLoader_maxCodeAddress = std::max(rplLoader_maxCodeAddress, trampolineAddr + 16);
	PPCRecompiler_allocateRange(trampolineAddr, 16);
	return trampolineAddr;
}

void* RPLLoader_AllocWorkarea(uint32 size, uint32 alignment, uint32* allocSize)
{
	size = (size + 31)&~31;
	*allocSize = size;
	void* allocAddr = rplLoaderHeap_workarea.alloc(size, alignment);
	cemu_assert(allocAddr != nullptr);
	memset(allocAddr, 0, size);
	return allocAddr;
}

void RPLLoader_FreeWorkarea(void* allocAddr)
{
	if (!allocAddr)
		return;
	rplLoaderHeap_workarea.free(allocAddr);
}

// Release every allocation owned by a module that failed during loading (before it was
// published in s_rplModuleList). Mirrors the resource part of RPLLoader_UnloadModule.
static void RPLLoader_DestroyFailedModule(RPLModule* rpl)
{
	if (!rpl)
		return;
	{
		std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
		for (MPTR veneerAddr : rpl->veneerAllocations)
		{
			rplSymbolStorage_removeRange(veneerAddr, 16);
			if (veneerAddr >= MEMORY_CODEAREA_ADDR && (uint64)veneerAddr + 16 <= (uint64)MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE)
				rplLoaderHeap_codeArea2.free(memory_getPointerFromVirtualOffset(veneerAddr));
		}
		rpl->veneerAllocations.clear();
		rpl->trampolineMap.clear();
		if (rpl->regionMappingBase_text)
		{
			rplLoaderHeap_codeArea2.free(rpl->regionMappingBase_text.GetPtr());
			rpl->regionMappingBase_text = nullptr;
		}
		rpl->textAllocatedSize = 0;
		rpl->heapTrampolineArea.releaseAll();
	}
	if (rpl->tempRegionPtr)
	{
		RPLLoader_FreeWorkarea(rpl->tempRegionPtr);
		rpl->tempRegionPtr = nullptr;
		rpl->tempRegionAllocSize = 0;
	}
	if (rplLoader_applicationHasMemoryControl && (uint32)rpl->funcFree != 0)
	{
		if (rpl->regionMappingBase_data)
		{
			RPLLoader_FreeData(rpl, MEMPTR<void>(rpl->regionMappingBase_data).GetPtr());
			rpl->regionMappingBase_data = 0;
		}
		if (rpl->regionMappingBase_loaderInfo)
		{
			RPLLoader_FreeData(rpl, MEMPTR<void>(rpl->regionMappingBase_loaderInfo).GetPtr());
			rpl->regionMappingBase_loaderInfo = 0;
		}
	}
	else if (rpl->dataUsedBumpAllocator)
	{
		// No guest allocator callback: data/loaderInfo came from the module bump allocator.
		// The RPL load lock is held, so rolling the watermark back to the pre-load value is safe.
		rplLoader_currentDataAllocatorAddr = rpl->dataBumpBeforeLoad;
	}
	delete rpl;
}

bool RPLLoader_CheckBounds(RPLModule* rplLoaderContext, uint32 offset, uint32 size)
{
	if (offset > 1024*1024*500 || size > 1024*1024*500) // reject excessively large offset or size values (must be <=500MB each)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Failed a bounds check. Offset = {:0x} Size = {:0x}", offset, size);
		return false;
	}
	if ((uint64)offset + (uint64)size > (uint64)rplLoaderContext->RPLRawData.size_bytes())
		return false;
	return true;
}

bool RPLLoader_ProcessHeaders(std::string_view moduleName, uint8* rplData, uint32 rplSize, RPLModule** rplLoaderContextOut)
{
	RPLFileHeader* rplHeader = (RPLFileHeader*)rplData;
	*rplLoaderContextOut = nullptr;
	if (rplSize < sizeof(RPLFileHeader))
		return false;
	if (rplHeader->version04 != 0x01)
		return false;
	if (rplHeader->ukn05 != 0x02)
		return false;
	if (rplHeader->magic2_0 != 0xCA)
		return false;
	if (rplHeader->magic2_1 != 0xFE)
		return false;
	if (rplHeader->ukn06 > 1)
		return false;
	if (rplHeader->ukn12 != 0x14)
		return false;
	if (rplHeader->ukn14 != 0x01)
		return false;
	if (rplHeader->sectionTableEntryCount < 2)
		return false; // RPL must end with two sections: CRCS + FILEINFO
	// setup RPL info struct
	std::unique_ptr<RPLModule> rplLoaderContext = std::make_unique<RPLModule>();
	rplLoaderContext->RPLRawData = std::span<uint8>(rplData, rplSize);
	rplLoaderContext->heapTrampolineArea.setBaseAllocator(&rplLoaderHeap_lowerAreaCodeMem2);
	// load section table
	cemu_assert(rplHeader->sectionTableEntrySize == sizeof(RPLFileSectionEntry)); // unsupported entry size
	sint32 sectionCount = (sint32)rplHeader->sectionTableEntryCount;
	cemu_assert(sectionCount >= 0);
	sint32 sectionTableSize = (sint32)rplHeader->sectionTableEntrySize * sectionCount;
	if (!RPLLoader_CheckBounds(rplLoaderContext.get(), (uint32)(rplHeader->sectionTableOffset), sectionTableSize))
	{
		cemuLog_logDebug(LogType::Force, "RPLLoader: Section table out of bounds");
		return false;
	}
	rplLoaderContext->sectionTable.resize(sectionCount);
	std::memcpy(rplLoaderContext->sectionTable.data(), rplData + (uint32)(rplHeader->sectionTableOffset), sectionTableSize);
	// copy rpl header
	memcpy(&rplLoaderContext->rplHeader, rplHeader, sizeof(RPLFileHeader));
	// verify that section n-1 is FILEINFO
	RPLFileSectionEntry& fileinfoSection = rplLoaderContext->sectionTable[rplLoaderContext->sectionTable.size() - 1];
	if (fileinfoSection.fileOffset == 0 || fileinfoSection.fileOffset >= rplSize || (uint32)fileinfoSection.type != SHT_RPL_FILEINFO)
	{
		cemuLog_logDebug(LogType::Force, "RPLLoader: Last section not FILEINFO");
		return false;
	}
	// verify that section n-2 is CRCs
	RPLFileSectionEntry& crcSection = rplLoaderContext->sectionTable[rplLoaderContext->sectionTable.size() - 2];
	if (crcSection.fileOffset == 0 || crcSection.fileOffset >= rplSize || (uint32)crcSection.type != SHT_RPL_CRCS)
	{
		cemuLog_logDebug(LogType::Force, "RPLLoader: The section before FILEINFO must be CRCs");
	}
	// load FILEINFO section
	if (fileinfoSection.sectionSize < sizeof(RPLFileInfoData))
	{
		cemuLog_log(LogType::Force, "RPLLoader: FILEINFO section size is below expected size");
		return false;
	}

	// read RPL mapping info
	uint8* fileInfoRawPtr = (uint8*)(rplData + fileinfoSection.fileOffset);
	if (((uint64)fileinfoSection.fileOffset+fileinfoSection.sectionSize) > (uint64)rplSize)
	{
		cemuLog_log(LogType::Force, "RPLLoader: FILEINFO section outside of RPL file bounds");
		return false;
	}
	rplLoaderContext->sectionData_fileInfo.resize(fileinfoSection.sectionSize);
	memcpy(rplLoaderContext->sectionData_fileInfo.data(), fileInfoRawPtr, rplLoaderContext->sectionData_fileInfo.size());

	RPLFileInfoData* fileInfoPtr = (RPLFileInfoData*)rplLoaderContext->sectionData_fileInfo.data();
	if (fileInfoPtr->fileInfoMagic != 0xCAFE0402)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Invalid FILEINFO magic");
		return false;
	}

	// process FILEINFO
	rplLoaderContext->fileInfo.textRegionSize = fileInfoPtr->textRegionSize;
	rplLoaderContext->fileInfo.dataRegionSize = fileInfoPtr->dataRegionSize;
	rplLoaderContext->fileInfo.baseAlign = fileInfoPtr->baseAlign;
	rplLoaderContext->fileInfo.ukn14 = fileInfoPtr->ukn14;
	rplLoaderContext->fileInfo.trampolineAdjustment = fileInfoPtr->trampolineAdjustment;
	rplLoaderContext->fileInfo.ukn4C = fileInfoPtr->ukn4C;
	rplLoaderContext->fileInfo.tlsModuleIndex = fileInfoPtr->tlsModuleIndex;
	rplLoaderContext->fileInfo.sdataBase1 = fileInfoPtr->sdataBase1;
	rplLoaderContext->fileInfo.sdataBase2 = fileInfoPtr->sdataBase2;
	rplLoaderContext->fileInfo.flags = fileInfoPtr->flags;

	// init section address table
	rplLoaderContext->sectionAddressTable.resize(sectionCount);
	// init modulename
	rplLoaderContext->moduleName.assign(moduleName);

	std::string fileName{moduleName};
	fileName.append(rplLoaderContext->IsRPX() ? ".rpx" : ".rpl");

	// allocate modulename in PPC memory
	rplLoaderContext->ppcName = OSAllocFromSystem(fileName.size() + 1, 4);
	memcpy(rplLoaderContext->ppcName.GetPtr(), fileName.data(), fileName.size() + 1);

	// load CRC section
	uint32 crcTableExpectedSize = sectionCount * sizeof(uint32be);
	if (!RPLLoader_CheckBounds(rplLoaderContext.get(), crcSection.fileOffset, crcTableExpectedSize))
	{
		cemuLog_log(LogType::Force, "RPLLoader: CRC section outside of RPL file bounds");
		crcSection.sectionSize = 0;
	}
	else if (crcSection.sectionSize < crcTableExpectedSize)
	{
		cemuLog_log(LogType::Force, "RPLLoader: CRC section size (0x{:x}) less than required (0x{:x})", (uint32)crcSection.sectionSize, crcTableExpectedSize);
	}
	else if (crcSection.sectionSize != crcTableExpectedSize)
	{
		cemuLog_log(LogType::Force, "RPLLoader: CRC section size (0x{:x}) does not match expected size (0x{:x})", (uint32)crcSection.sectionSize, crcTableExpectedSize);
	}

	uint32 storedCRCCount = crcSection.sectionSize / sizeof(uint32); // how many CRCs are actually stored
	if (storedCRCCount != sectionCount)
	{
		cemuLog_log(LogType::Force, "RPL stores a different amount of section CRCs than it has sections");
		storedCRCCount = std::min<uint32>(storedCRCCount, sectionCount);
	}

	rplLoaderContext->crcTable.resize(sectionCount);
	if (storedCRCCount > 0)
	{
		uint32be* crcTableData = (uint32be*)(rplData + crcSection.fileOffset);
		for (uint32 i = 0; i < storedCRCCount; i++)
			rplLoaderContext->crcTable[i] = crcTableData[i];
	}

	// verify CRC of FILEINFO section
	uint32 crcCalcFileinfo = crc32_calc(0, rplLoaderContext->sectionData_fileInfo.data(), rplLoaderContext->sectionData_fileInfo.size());
	uint32 crcFileinfo = rplLoaderContext->GetSectionCRC(sectionCount - 1);
	if (crcCalcFileinfo != crcFileinfo)
	{
		cemuLog_log(LogType::Force, "RPLLoader: FILEINFO section has CRC mismatch - Calculated: {:08x} Actual: {:08x}", crcCalcFileinfo, crcFileinfo);
	}

	rplLoaderContext->sectionAddressTable[sectionCount - 1].ptr = rplLoaderContext->sectionData_fileInfo.data();
	rplLoaderContext->sectionAddressTable[sectionCount - 2].ptr = nullptr;// rplLoaderContext->crcTablePtr;

	// set output
	*rplLoaderContextOut = rplLoaderContext.release();
	return true;
}

class RPLUncompressedSection
{
public:
	std::vector<uint8> sectionData;
};

RPLFileSectionEntry* RPLLoader_GetSection(RPLModule* rplLoaderContext, sint32 sectionIndex)
{
	if (sectionIndex < 0 || sectionIndex >= (sint32)rplLoaderContext->sectionTable.size())
	{
		cemuLog_log(LogType::Force, "RPLLoader: Section index out of bounds");
		rplLoaderContext->hasError = true;
		return nullptr;
	}
	return &rplLoaderContext->sectionTable[sectionIndex];
}

RPLUncompressedSection* RPLLoader_LoadUncompressedSection(RPLModule* rplLoaderContext, sint32 sectionIndex)
{
	const RPLFileSectionEntry* section = RPLLoader_GetSection(rplLoaderContext, sectionIndex);
	if (section == nullptr)
		return nullptr;

	RPLUncompressedSection* uSection = new RPLUncompressedSection();

	if ((uint32)section->type == 0x8)
	{
		uSection->sectionData.resize(section->sectionSize);
		std::fill(uSection->sectionData.begin(), uSection->sectionData.end(), 0);
		return uSection;
	}

	// check if raw size does not exceed bounds of rpl
	if (!RPLLoader_CheckBounds(rplLoaderContext, section->fileOffset, section->sectionSize))
	{
		// BSS
		cemuLog_log(LogType::Force, "RPLLoader: Raw data for section {} exceeds bounds of RPL file", sectionIndex);
		rplLoaderContext->hasError = true;
		delete uSection;
		return nullptr;
	}

	uint32 sectionFlags = section->flags;
	if ((sectionFlags & SHF_RPL_COMPRESSED) != 0)
	{
		// compressed sections start with a 4-byte big-endian uncompressed size
		if (section->sectionSize < sizeof(uint32be))
		{
			cemuLog_log(LogType::Force, "RPLLoader: Compressed section {} is too small ({} bytes)", sectionIndex, (uint32)section->sectionSize);
			rplLoaderContext->hasError = true;
			delete uSection;
			return nullptr;
		}
		// decompress
		if (!RPLLoader_CheckBounds(rplLoaderContext, section->fileOffset, sizeof(uint32be)) )
		{
			cemuLog_log(LogType::Force, "RPLLoader: Uncompressed data of section {} is too large", sectionIndex);
			rplLoaderContext->hasError = true;
			delete uSection;
			return nullptr;
		}
		uint32 uncompressedSize = *(uint32be*)(rplLoaderContext->RPLRawData.data() + (uint32)section->fileOffset);
		if (uncompressedSize >= 1*1024*1024*1024) // sections bigger than 1GB not allowed
		{
			cemuLog_log(LogType::Force, "RPLLoader: Uncompressed data of section {} is too large", sectionIndex);
			rplLoaderContext->hasError = true;
			delete uSection;
			return nullptr;
		}
		int ret;
		z_stream strm;
		strm.zalloc = Z_NULL;
		strm.zfree = Z_NULL;
		strm.opaque = Z_NULL;
		ret = inflateInit(&strm);
		if (ret == Z_OK)
		{
			strm.avail_in = (uint32)section->sectionSize - 4;
			strm.next_in = rplLoaderContext->RPLRawData.data() + (uint32)section->fileOffset + 4;
			strm.avail_out = uncompressedSize;
			uSection->sectionData.resize(uncompressedSize);
			strm.next_out = uSection->sectionData.data();
			ret = inflate(&strm, Z_FULL_FLUSH);
			inflateEnd(&strm);
			if ((ret != Z_OK && ret != Z_STREAM_END) || strm.avail_in != 0 || strm.avail_out != 0)
			{
				cemuLog_log(LogType::Force, "RPLLoader: Error while inflating data for section {}", sectionIndex);
				rplLoaderContext->hasError = true;
				delete uSection;
				return nullptr;
			}
		}
	}
	else
	{
		// no decompression
		uSection->sectionData.resize(section->sectionSize);
		const uint8* sectionDataBegin = rplLoaderContext->RPLRawData.data() + (uint32)section->fileOffset;
		std::copy(sectionDataBegin, sectionDataBegin + section->sectionSize, uSection->sectionData.data());
	}
	return uSection;
}

bool RPLLoader_LoadSingleSection(RPLModule* rplLoaderContext, sint32 sectionIndex, RPLMappingRegion* regionMappingInfo, MPTR mappedAddress)
{
	RPLFileSectionEntry* section = RPLLoader_GetSection(rplLoaderContext, sectionIndex);
	if (section == nullptr)
		return false;

	// extract section before touching guest memory so a malformed section cannot write out of bounds
	RPLUncompressedSection* uncompressedSection = RPLLoader_LoadUncompressedSection(rplLoaderContext, sectionIndex);
	if (uncompressedSection == nullptr)
	{
		rplLoaderContext->hasError = true;
		return false;
	}

	uint64 sectionStart = (uint64)section->virtualAddress;
	uint64 sectionSize = uncompressedSection->sectionData.size();
	uint64 sectionEnd = sectionStart + sectionSize;
	uint64 regionStart = (uint64)regionMappingInfo->baseAddress;
	uint64 regionEnd = (uint64)regionMappingInfo->endAddress;
	if (sectionStart < regionStart || sectionEnd > regionEnd)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Module {} section {} (0x{:08x} to 0x{:x}) is not fully contained in its bounding region (0x{:08x} to 0x{:08x})", rplLoaderContext->moduleName, sectionIndex, section->virtualAddress, sectionEnd, regionMappingInfo->baseAddress, regionMappingInfo->endAddress);
		rplLoaderContext->hasError = true;
		delete uncompressedSection;
		return false;
	}
	uint64 mappingOffset64 = sectionStart - regionStart;
	uint64 targetAddress64 = (uint64)mappedAddress + mappingOffset64;
	uint64 targetEnd64 = targetAddress64 + sectionSize;
	if (targetAddress64 < (uint64)regionMappingInfo->mappedBaseAddress || targetEnd64 > (uint64)regionMappingInfo->mappedEndAddress || targetEnd64 < targetAddress64)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Module {} section {} destination 0x{:x} to 0x{:x} exceeds actual allocation (0x{:08x} to 0x{:08x})", rplLoaderContext->moduleName, sectionIndex, targetAddress64, targetEnd64, regionMappingInfo->mappedBaseAddress, regionMappingInfo->mappedEndAddress);
		rplLoaderContext->hasError = true;
		delete uncompressedSection;
		return false;
	}
	if (mappingOffset64 >= 0x10000000)
		cemuLog_logDebug(LogType::Force, "Suspicious section mapping offset: 0x{:x}", mappingOffset64);
	uint32 mappingOffset = (uint32)mappingOffset64;
	uint32 sectionAddress = mappedAddress + mappingOffset;
	rplLoaderContext->sectionAddressTable[sectionIndex].ptr = memory_getPointerFromVirtualOffset(sectionAddress);

	// copy to mapped address
	uint8* sectionAddressPtr = memory_getPointerFromVirtualOffset(sectionAddress);
	std::copy(uncompressedSection->sectionData.begin(), uncompressedSection->sectionData.end(), sectionAddressPtr);

	// update size in section (todo - use separate field)
	if (uncompressedSection->sectionData.size() < section->sectionSize)
		cemuLog_log(LogType::Force, "RPLLoader: Section {} uncompresses to {} bytes but sectionSize is {}", sectionIndex, uncompressedSection->sectionData.size(), (uint32)section->sectionSize);

	section->sectionSize = uncompressedSection->sectionData.size();

	delete uncompressedSection;
	return true;
}

bool RPLLoader_LoadSections(sint32 aProcId, RPLModule* rplLoaderContext)
{
	RPLRegionMappingTable regionMappingTable;
	memset(&regionMappingTable, 0, sizeof(RPLRegionMappingTable));
	regionMappingTable.region[0].baseAddress = 0xFFFFFFFF;
	regionMappingTable.region[1].baseAddress = 0xFFFFFFFF;
	regionMappingTable.region[2].baseAddress = 0xFFFFFFFF;
	regionMappingTable.region[3].baseAddress = 0xFFFFFFFF;
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		uint32 sectionFlags = section.flags;
		uint32 sectionVirtualAddr = section.virtualAddress;
		uint32 sectionFileOffset = section.fileOffset;
		uint32 sectionSize = section.sectionSize;
		if(sectionSize == 0)
			continue;
		if (sectionType == SHT_RPL_CRCS)
			continue;
		if (sectionType == SHT_RPL_FILEINFO)
			continue;
		//if (sectionType == SHT_RPL_IMPORTS) -> The official loader seems to skip these, leading to incorrect boundary calculations
		//	continue;
		if ((sectionFlags & 2) == 0)
		{
			uint32 endFileOffset = sectionFileOffset + sectionSize;
			regionMappingTable.region[RPL_MAPPING_REGION_TEMP].baseAddress = std::min(regionMappingTable.region[RPL_MAPPING_REGION_TEMP].baseAddress, sectionFileOffset);
			regionMappingTable.region[RPL_MAPPING_REGION_TEMP].endAddress = std::max(regionMappingTable.region[RPL_MAPPING_REGION_TEMP].endAddress, endFileOffset);
			continue;
		}
		if ((sectionFlags & 4) != 0 && sectionType != SHT_RPL_EXPORTS && sectionType != SHT_RPL_IMPORTS)
		{
			regionMappingTable.region[RPL_MAPPING_REGION_TEXT].baseAddress = std::min(regionMappingTable.region[RPL_MAPPING_REGION_TEXT].baseAddress, sectionVirtualAddr);
			continue;
		}
		if ((sectionFlags & 1) != 0)
		{
			regionMappingTable.region[RPL_MAPPING_REGION_DATA].baseAddress = std::min(regionMappingTable.region[RPL_MAPPING_REGION_DATA].baseAddress, sectionVirtualAddr);
			continue;
		}
		else
		{
			regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].baseAddress = std::min(regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].baseAddress, sectionVirtualAddr);
			continue;

		}
	}
	for (sint32 i = 0; i < 4; i++)
	{
		if (regionMappingTable.region[i].baseAddress == 0xFFFFFFFF)
			regionMappingTable.region[i].baseAddress = 0;
	}
	if (rplLoaderContext->fileInfo.trampolineAdjustment > rplLoaderContext->fileInfo.textRegionSize)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Module {} has trampolineAdjustment 0x{:08x} larger than textRegionSize 0x{:08x}", rplLoaderContext->moduleName, rplLoaderContext->fileInfo.trampolineAdjustment, rplLoaderContext->fileInfo.textRegionSize);
		rplLoaderContext->hasError = true;
		return false;
	}
	uint64 textRegionEnd64 = (uint64)regionMappingTable.region[RPL_MAPPING_REGION_TEXT].baseAddress + (uint64)rplLoaderContext->fileInfo.textRegionSize - rplLoaderContext->fileInfo.trampolineAdjustment;
	if (textRegionEnd64 > 0xFFFFFFFFULL)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Module {} text region wraps 32-bit address space", rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	uint64 dataRegionEnd64 = (uint64)regionMappingTable.region[RPL_MAPPING_REGION_DATA].baseAddress + rplLoaderContext->fileInfo.dataRegionSize;
	uint64 loaderInfoRegionEnd64 = (uint64)regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].baseAddress + rplLoaderContext->fileInfo.ukn14 - rplLoaderContext->fileInfo.ukn4C;
	if (dataRegionEnd64 > 0xFFFFFFFFULL || loaderInfoRegionEnd64 > 0xFFFFFFFFULL)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Module {} data/loaderInfo region wraps 32-bit address space", rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	regionMappingTable.region[RPL_MAPPING_REGION_TEXT].endAddress = (uint32)textRegionEnd64;
	regionMappingTable.region[RPL_MAPPING_REGION_DATA].endAddress = (uint32)dataRegionEnd64;
	regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].endAddress = (uint32)loaderInfoRegionEnd64;

	// calculate region size
	uint32 regionDataSize = regionMappingTable.region[RPL_MAPPING_REGION_DATA].endAddress - regionMappingTable.region[RPL_MAPPING_REGION_DATA].baseAddress;
	uint32 regionLoaderinfoSize = regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].endAddress - regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].baseAddress;
	uint32 regionTextSize = regionMappingTable.region[RPL_MAPPING_REGION_TEXT].endAddress - regionMappingTable.region[RPL_MAPPING_REGION_TEXT].baseAddress;

	rplLoaderContext->regionMappingBase_data = RPLLoader_AllocateDataSpace(rplLoaderContext, regionDataSize, 0x1000);
	if (regionDataSize != 0 && rplLoaderContext->regionMappingBase_data == 0)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Failed to allocate 0x{:08x} bytes of data space for module {}", regionDataSize, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	rplLoaderContext->regionMappingBase_loaderInfo = RPLLoader_AllocateDataSpace(rplLoaderContext, regionLoaderinfoSize, 0x1000);
	if (regionLoaderinfoSize != 0 && rplLoaderContext->regionMappingBase_loaderInfo == 0)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Failed to allocate 0x{:08x} bytes of loaderInfo space for module {}", regionLoaderinfoSize, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	uint64 mappedDataEnd64 = (uint64)rplLoaderContext->regionMappingBase_data + regionDataSize;
	uint64 mappedLoaderInfoEnd64 = (uint64)rplLoaderContext->regionMappingBase_loaderInfo + regionLoaderinfoSize;
	if (mappedDataEnd64 > 0xFFFFFFFFULL || mappedLoaderInfoEnd64 > 0xFFFFFFFFULL)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Module {} data/loaderInfo allocation wraps 32-bit address space", rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	regionMappingTable.region[RPL_MAPPING_REGION_DATA].mappedBaseAddress = rplLoaderContext->regionMappingBase_data;
	regionMappingTable.region[RPL_MAPPING_REGION_DATA].mappedEndAddress = (uint32)mappedDataEnd64;
	regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].mappedBaseAddress = rplLoaderContext->regionMappingBase_loaderInfo;
	regionMappingTable.region[RPL_MAPPING_REGION_LOADERINFO].mappedEndAddress = (uint32)mappedLoaderInfoEnd64;
	// OE349o11: official Cafe OS loader maps the main module text by its ACTUAL section
	// footprint, not the declared textRegionSize. MH3G (JPN) declares 0xFCAC80 but its
	// compressed text section only decompresses to 0xFB41AC(-0x20); the remaining gap is
	// where dependent system RPLs (swkbd/erreula, shipped in the game package) get mapped
	// on hardware. Allocating the declared size pushes those modules past 0x02FCB080 and
	// the game's direct bl's into the gap (e.g. bl 0x2fb5550) land in zero-filled memory.
	uint64 textRegionBase64 = (uint64)regionMappingTable.region[RPL_MAPPING_REGION_TEXT].baseAddress;
	uint64 declaredTextEnd64 = (uint64)regionMappingTable.region[RPL_MAPPING_REGION_TEXT].endAddress;
	uint64 actualTextEnd = textRegionBase64;
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		if (section.sectionSize == 0)
			continue;
		uint32 sectionFlags = section.flags;
		uint32 sectionType = section.type;
		if ((sectionFlags & 2) == 0) continue; // not allocatable
		if ((sectionFlags & 4) == 0) continue; // not executable
		if (sectionType == SHT_RPL_EXPORTS || sectionType == SHT_RPL_IMPORTS) continue;
		uint32 actualSize;
		if ((sectionFlags & SHF_RPL_COMPRESSED) != 0)
		{
			// read the 4-byte uncompressed-size prefix only after validating file bounds
			if (!RPLLoader_CheckBounds(rplLoaderContext, (uint32)section.fileOffset, sizeof(uint32be)))
			{
				cemuLog_log(LogType::Force, "RPLLoader: Module {} compressed text section {} has out-of-bounds size prefix (fileOffset=0x{:08x})", rplLoaderContext->moduleName, i, (uint32)section.fileOffset);
				rplLoaderContext->hasError = true;
				return false;
			}
			actualSize = *(uint32be*)(rplLoaderContext->RPLRawData.data() + (uint32)section.fileOffset);
		}
		else
			actualSize = (uint32)section.sectionSize;
		uint64 eachStart = (uint64)(uint32)section.virtualAddress;
		uint64 eachEnd = eachStart + actualSize;
		if (eachStart < textRegionBase64 || eachEnd > declaredTextEnd64)
		{
			cemuLog_log(LogType::Force, "RPLLoader: Module {} text section {} (0x{:08x}..0x{:x}) exceeds declared text region (0x{:08x}..0x{:08x})", rplLoaderContext->moduleName, i, (uint32)section.virtualAddress, eachEnd, (uint32)textRegionBase64, (uint32)declaredTextEnd64);
			rplLoaderContext->hasError = true;
			return false;
		}
		if (eachEnd > actualTextEnd)
			actualTextEnd = eachEnd;
	}
	uint64 actualTextSize64 = actualTextEnd - textRegionBase64;
	uint64 actualTextAligned64 = (actualTextSize64 + 0xFFFULL) & ~0xFFFULL;
	uint64 declaredFullTextSize64 = (uint64)rplLoaderContext->fileInfo.textRegionSize;
	// The mapped text base is regionMappingBase_text + trampolineAdjustment, so the
	// actual allocation must include trampolineAdjustment before the first section.
	// Validate the unaligned content end against the declared region, then round
	// the allocation up for page alignment (the last page may extend past textRegionSize).
	uint32 allocTextSize = (uint32)std::min<uint64>(declaredFullTextSize64, 0xFFFFFFFFULL);
	if (actualTextSize64 == 0)
	{
		allocTextSize = (uint32)declaredFullTextSize64;
	}
	else
	{
		if ((uint64)rplLoaderContext->fileInfo.trampolineAdjustment + actualTextSize64 > declaredFullTextSize64)
		{
			cemuLog_log(LogType::Force, "RPLLoader: Module {} text allocation (0x{:x} + trampolineAdjustment 0x{:x}) exceeds declared textRegionSize 0x{:08x}", rplLoaderContext->moduleName, actualTextSize64, rplLoaderContext->fileInfo.trampolineAdjustment, rplLoaderContext->fileInfo.textRegionSize);
			rplLoaderContext->hasError = true;
			return false;
		}
		uint64 fullTextSize64 = (uint64)rplLoaderContext->fileInfo.trampolineAdjustment + actualTextSize64;
		fullTextSize64 = (fullTextSize64 + 0xFFFULL) & ~0xFFFULL;
		if (fullTextSize64 > 0xFFFFFFFFULL)
		{
			rplLoaderContext->hasError = true;
			return false;
		}
		allocTextSize = (uint32)fullTextSize64;
	}
	cemuLog_log(LogType::Force, "OE349o11: {} textRegionSize={:08x} actualTextSize={:08x} trampolineAdjustment={:08x} allocTextSize={:08x}", rplLoaderContext->moduleName, regionTextSize, (uint32)actualTextAligned64, rplLoaderContext->fileInfo.trampolineAdjustment, allocTextSize);
	{
		std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
		rplLoaderContext->regionMappingBase_text = rplLoaderHeap_codeArea2.alloc(allocTextSize, 0x1000); // OE349o12: no slack, next module must land right after (matches HW layout)
		if (rplLoaderContext->regionMappingBase_text)
		{
			rplLoaderContext->textAllocatedSize = allocTextSize;
			rplLoader_maxCodeAddress = std::max(rplLoader_maxCodeAddress, rplLoaderContext->regionMappingBase_text.GetMPTR() + allocTextSize);
			PPCRecompiler_allocateRange(rplLoaderContext->regionMappingBase_text.GetMPTR(), allocTextSize);
		}
	}
	if (rplLoaderContext->regionMappingBase_text == nullptr)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Failed to allocate 0x{:08x} bytes of text space for module {}", allocTextSize, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	regionMappingTable.region[RPL_MAPPING_REGION_TEXT].mappedBaseAddress = rplLoaderContext->regionMappingBase_text.GetMPTR() + rplLoaderContext->fileInfo.trampolineAdjustment;
	regionMappingTable.region[RPL_MAPPING_REGION_TEXT].mappedEndAddress = rplLoaderContext->regionMappingBase_text.GetMPTR() + allocTextSize;

	// workaround for DKC Tropical Freeze
	if (rplLoaderContext->moduleName == "rs10_production")
	{
		// allocate additional 12MB of unused data to get below a size of 0x3E200000 for the main ExpHeap
		// otherwise the game will assume it's running on a Devkit unit with 2GB of RAM and subtract 1GB from available space
		RPLLoader_AllocateDataSpace(rplLoaderContext, 12*1024*1024, 0x1000);
	}
	// set region sizes
	rplLoaderContext->regionSize_data = regionDataSize;
	rplLoaderContext->regionSize_loaderInfo = regionLoaderinfoSize;
	rplLoaderContext->regionSize_text = regionTextSize;

	// set original base addresses
	rplLoaderContext->regionOrigAddr_text = regionMappingTable.region[RPL_MAPPING_REGION_TEXT].baseAddress;
	rplLoaderContext->regionOrigAddr_data = regionMappingTable.region[RPL_MAPPING_REGION_DATA].baseAddress;

	// load data sections
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		uint32 sectionFlags = section.flags;
		if (section.sectionSize == 0)
			continue;
		if( rplLoaderContext->sectionAddressTable[i].ptr != nullptr )
			continue;
		if ((sectionFlags & 2) == 0)
			continue;
		if ((sectionFlags & 1) == 0)
			continue;
		if (!RPLLoader_LoadSingleSection(rplLoaderContext, i, regionMappingTable.region + RPL_MAPPING_REGION_DATA, rplLoaderContext->regionMappingBase_data))
		{
			rplLoaderContext->hasError = true;
			return false;
		}
	}
	// load loaderinfo sections
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		uint32 sectionFlags = section.flags;
		if (section.sectionSize == 0)
			continue;
		if (rplLoaderContext->sectionAddressTable[i].ptr != nullptr)
			continue;
		if ((sectionFlags & 2) == 0)
			continue;
		if(sectionType != SHT_RPL_EXPORTS && sectionType != SHT_RPL_IMPORTS && (sectionFlags&5) != 0 )
			continue;
		if (!RPLLoader_LoadSingleSection(rplLoaderContext, i, regionMappingTable.region + RPL_MAPPING_REGION_LOADERINFO, rplLoaderContext->regionMappingBase_loaderInfo))
		{
			rplLoaderContext->hasError = true;
			return false;
		}
		if (sectionType == SHT_RPL_EXPORTS)
		{
			uint8* sectionAddress = (uint8*)rplLoaderContext->sectionAddressTable[i].ptr;
			if ((sectionFlags & 4) != 0)
			{
				rplLoaderContext->exportFCount = *(uint32be*)(sectionAddress + 0);
				rplLoaderContext->exportFDataPtr = (RPLFileExportTableEntry*)(sectionAddress + 8);
			}
			else
			{
				rplLoaderContext->exportDCount = *(uint32be*)(sectionAddress + 0);
				rplLoaderContext->exportDDataPtr = (RPLFileExportTableEntry*)(sectionAddress + 8);
			}
		}
	}
	// load text sections
	uint32 textSectionMappedBase = rplLoaderContext->regionMappingBase_text.GetMPTR() + (uint32)rplLoaderContext->fileInfo.trampolineAdjustment; // leave some space for trampolines before the code section begins
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		uint32 sectionFlags = section.flags;
		if( section.sectionSize == 0 )
			continue;
		if (rplLoaderContext->sectionAddressTable[i].ptr != nullptr)
			continue;
		if ((sectionFlags & 2) == 0)
			continue;
		if ((sectionFlags & 4) == 0)
			continue;
		if( sectionType == SHT_RPL_EXPORTS)
			continue;
		if (section.type == SHT_NOBITS)
		{
			cemuLog_log(LogType::Force, "RPLLoader: Unsupported text section type SHT_NOBITS");
			cemu_assert_debug(false);
		}
		if (!RPLLoader_LoadSingleSection(rplLoaderContext, i, regionMappingTable.region + RPL_MAPPING_REGION_TEXT, textSectionMappedBase))
		{
			rplLoaderContext->hasError = true;
			return false;
		}
	}
	// load temp region sections
	uint32 tempRegionSize = regionMappingTable.region[RPL_MAPPING_REGION_TEMP].endAddress - regionMappingTable.region[RPL_MAPPING_REGION_TEMP].baseAddress;
	uint8* tempRegionPtr;
	uint32 tempRegionAllocSize = 0;
	tempRegionPtr = (uint8*)RPLLoader_AllocWorkarea(tempRegionSize, 0x20, &tempRegionAllocSize);
	rplLoaderContext->tempRegionPtr = tempRegionPtr;
	rplLoaderContext->tempRegionAllocSize = tempRegionAllocSize;
	memcpy(tempRegionPtr, rplLoaderContext->RPLRawData.data()+regionMappingTable.region[RPL_MAPPING_REGION_TEMP].baseAddress, tempRegionSize);
	// load temp region sections
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		uint32 sectionFlags = section.flags;
		if (section.sectionSize == 0)
			continue;
		if (rplLoaderContext->sectionAddressTable[i].ptr != nullptr)
			continue;
		if (sectionType == SHT_RPL_FILEINFO || sectionType == SHT_RPL_CRCS)
			continue;
		// calculate offset within temp section
		uint32 sectionFileOffset = section.fileOffset;
		uint32 sectionSize = section.sectionSize;
		cemu_assert_debug(sectionFileOffset >= regionMappingTable.region[RPL_MAPPING_REGION_TEMP].baseAddress);
		cemu_assert_debug((sectionFileOffset + sectionSize) <= regionMappingTable.region[RPL_MAPPING_REGION_TEMP].endAddress);
		rplLoaderContext->sectionAddressTable[i].ptr = (tempRegionPtr + (sectionFileOffset - regionMappingTable.region[RPL_MAPPING_REGION_TEMP].baseAddress));

		uint32 sectionEndAddress = sectionFileOffset + sectionSize;
		regionMappingTable.region[RPL_MAPPING_REGION_TEMP].calcEndAddress = std::max(regionMappingTable.region[RPL_MAPPING_REGION_TEMP].calcEndAddress, sectionEndAddress);
	}
	// todo: Verify calcEndAddress<=endAddress for each region

	// dump loaded sections
	/*
	for (sint32 i = 0; i < (sint32)rplLoaderContext->rplHeader.sectionTableEntryCount; i++)
	{
		rplSectionEntryNew_t* section = rplLoaderContext->sectionTablePtr + i;
		uint32 sectionType = section->type;
		uint32 sectionFlags = section->flags;
		if (section->sectionSize == 0)
			continue;
		if (rplLoaderContext->sectionAddressTable2[i].ptr == nullptr)
			continue;
		FileStream* fs = FileStream::createFile2(fmt::format("dump/rpl_sections/{}_{:08x}_type{:08x}.bin", i, (uint32)section->virtualAddress, (uint32)sectionType));
		fs->writeData(rplLoaderContext->sectionAddressTable2[i].ptr, section->sectionSize);
		delete fs;
	}
	*/
	return true;
}

struct RPLFileSymtabEntry
{
	/* +0x0 */ uint32be ukn00;
	/* +0x4 */ uint32be symbolAddress;
	/* +0x8 */ uint32be ukn08;
	/* +0xC */ uint8    info;
	/* +0xD */ uint8    ukn0D;
	/* +0xE */ uint16be sectionIndex;
};

struct RPLSharedImportTracking
{
	RPLModule* rplLoaderContext; // rpl loader context of module with exports
	RPLFileSectionEntry* exportSection; // export section
	char modulename[RPL_MODULE_NAME_LENGTH];
};

static_assert(sizeof(RPLFileSymtabEntry) == 0x10, "rplSymtabEntry_t has invalid size");

typedef struct
{
	uint64 hash1;
	uint64 hash2;
	uint32 address;
}mappedFunctionImport_t;

std::vector<mappedFunctionImport_t> list_mappedFunctionImports = std::vector<mappedFunctionImport_t>();

void _calculateMappedImportNameHash(const char* rplName, const char* funcName, uint64* h1Out, uint64* h2Out)
{
	uint64 h1 = 0;
	uint64 h2 = 0;
	// rplName
	while (*rplName)
	{
		uint64 v = (uint64)*rplName;
		h1 += v;
		h2 ^= v;
		h1 = std::rotl<uint64>(h1, 3);
		h2 = std::rotl<uint64>(h2, 7);
		rplName++;
	}
	// funcName
	while (*funcName)
	{
		uint64 v = (uint64)*funcName;
		h1 += v;
		h2 ^= v;
		h1 = std::rotl<uint64>(h1, 3);
		h2 = std::rotl<uint64>(h2, 7);
		funcName++;
	}
	*h1Out = h1;
	*h2Out = h2;
}

uint32 RPLLoader_MakePPCCallable(void(*ppcCallableExport)(PPCInterpreter_t* hCPU))
{
	std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
	auto it = g_map_callableExports.find(ppcCallableExport);
	if (it != g_map_callableExports.end())
		return it->second;
	// get HLE function index
	sint32 functionIndex = PPCInterpreter_registerHLECall(ppcCallableExport, fmt::format("PPCCallback{:x}", (uintptr_t)ppcCallableExport));
	if (functionIndex < 0 || functionIndex >= (sint32)PPC_HLE_TABLE_CAPACITY)
	{
		cemuLog_log(LogType::Force, "RPLLoader_MakePPCCallable: HLE table full, cannot create callable export");
		return 0;
	}
	uint8* codeSpace = RPLLoader_AllocateTrampolineCodeSpace(4);
	if (!codeSpace)
	{
		cemuLog_log(LogType::Force, "RPLLoader_MakePPCCallable: failed to allocate trampoline code space");
		return 0;
	}
	MPTR codeAddr = memory_getVirtualOffsetFromPointer(codeSpace);
	uint32 opcode = (1 << 26) | functionIndex;
	memory_write<uint32>(codeAddr, opcode);
	g_map_callableExports[ppcCallableExport] = codeAddr;
	return codeAddr;
}

uint32 rpl_mapHLEImport(RPLModule* rplLoaderContext, const char* rplName, const char* funcName, bool functionMustExist)
{
	std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
	// calculate import name hash
	uint64 mappedImportHash1;
	uint64 mappedImportHash2;
	_calculateMappedImportNameHash(rplName, funcName, &mappedImportHash1, &mappedImportHash2);
	// find already mapped name
	for (auto& importItr : list_mappedFunctionImports)
	{
		if (importItr.hash1 == mappedImportHash1 && importItr.hash2 == mappedImportHash2)
		{
			return importItr.address;
		}
	}
	// copy lib file name and cut off .rpl from libName if present
	char libName[512];
	strcpy_s(libName, rplName);
	for (sint32 i = 0; i < sizeof(libName); i++)
	{
		if (libName[i] == '\0')
			break;
		if (libName[i] == '.')
		{
			libName[i] = '\0';
			break;
		}
	}
	// find import in list of known exports
	sint32 functionIndex = osLib_getFunctionIndex(libName, funcName);
	if (functionIndex < 0 && osLib_hasHleTableOverflow())
	{
		// Distinguish a full HLE table from a genuinely unimplemented symbol: an
		// overflowed table must fail the link instead of silently producing a stub.
		cemuLog_log(LogType::Force, "RPL-Loader: HLE table overflowed, cannot resolve {}.{} as a callable import", libName, funcName);
		return MPTR_NULL;
	}
	if (strstr(funcName, "Amiibo") != nullptr)
		cemuLog_log(LogType::Force, "HLE lookup {}.{} -> index {}", libName, funcName, functionIndex);
	if (strcmp(funcName, "OSLockMutex") == 0)
		cemuLog_log(LogType::Force, "OE349o13: mapHLEImport {}.{} -> index {} ctx={:p} rpl={}", libName, funcName, functionIndex, (void*)rplLoaderContext, rplLoaderContext ? rplLoaderContext->moduleName : "(null)");
	if (strstr(libName, "vpad") != nullptr || strstr(funcName, "VPAD") != nullptr)
		cemuLog_log(LogType::Force, "OE349o24: mapHLEImport {}.{} -> index {} mustExist={}", libName, funcName, functionIndex, functionMustExist);
	if (functionIndex >= 0 && functionIndex < (sint32)PPC_HLE_TABLE_CAPACITY)
	{
		uint8* codeSpace = RPLLoader_AllocateTrampolineCodeSpace(4);
		if (!codeSpace)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: failed to allocate HLE import stub for {}.{}", libName, funcName);
			return MPTR_NULL;
		}
		MPTR codeAddr = memory_getVirtualOffsetFromPointer(codeSpace);
		uint32 opcode = (1 << 26) | functionIndex;
		memory_write<uint32>(codeAddr, opcode);
		// register mapped import
		mappedFunctionImport_t newImport;
		newImport.hash1 = mappedImportHash1;
		newImport.hash2 = mappedImportHash2;
		newImport.address = codeAddr;
		list_mappedFunctionImports.push_back(newImport);
		// remember in symbol storage for debugger
		rplSymbolStorage_store(libName, funcName, codeAddr);
		return codeAddr;
	}
	else
	{
		if (functionIndex >= (sint32)PPC_HLE_TABLE_CAPACITY)
			cemuLog_log(LogType::Force, "RPL-Loader: HLE index out of range for {}.{} -> {} (max 0x{:x}), using unsupported stub", libName, funcName, functionIndex, PPC_HLE_TABLE_CAPACITY - 1);
		if (functionMustExist == false)
			return MPTR_NULL;
	}
	// create code for unsupported import
	uint8* unsupportedCodeSpace = RPLLoader_AllocateTrampolineCodeSpace(256);
	if (!unsupportedCodeSpace)
	{
		cemuLog_log(LogType::Force, "RPL-Loader: failed to allocate unsupported import stub for {}.{}", libName, funcName);
		return MPTR_NULL;
	}
	uint32 codeStart = memory_getVirtualOffsetFromPointer(unsupportedCodeSpace);
	uint32 currentAddress = codeStart;
	uint32 opcode = (1 << 26) | (0xFFD0); // opcode for HLE: Unsupported import
	memory_write<uint32>(codeStart + 0, opcode);
	memory_write<uint32>(codeStart + 4, 0x4E800020);
	currentAddress += 8;
	// write name of lib/function
	sint32 libNameLength = std::min(128, (sint32)strlen(libName));
	sint32 funcNameLength = std::min(128, (sint32)strlen(funcName));
	memcpy(memory_getPointerFromVirtualOffset(currentAddress), libName, libNameLength);
	currentAddress += libNameLength;
	memory_writeU8(currentAddress, '.');
	currentAddress++;
	memcpy(memory_getPointerFromVirtualOffset(currentAddress), funcName, funcNameLength);
	currentAddress += funcNameLength;
	memory_writeU8(currentAddress, '\0');
	currentAddress++;
	// align address to 4 byte boundary
	currentAddress = (currentAddress + 3)&~3;
	// register mapped import
	mappedFunctionImport_t newImport;
	newImport.hash1 = mappedImportHash1;
	newImport.hash2 = mappedImportHash2;
	newImport.address = codeStart;
	list_mappedFunctionImports.push_back(newImport);
	// remember in symbol storage for debugger
	rplSymbolStorage_store(libName, funcName, codeStart);
	// return address of code start
	return codeStart;
}

MPTR RPLLoader_FindRPLExport(RPLModule* rplLoaderContext, const char* symbolName, bool isData)
{
	if (isData)
	{
		cemu_assert_debug(false);
		// todo - look in DDataPtr
	}
	if (rplLoaderContext->exportFDataPtr)
	{
		char* exportNameData = (char*)((uint8*)rplLoaderContext->exportFDataPtr - 8);
		for (uint32 f = 0; f < rplLoaderContext->exportFCount; f++)
		{
			char* name = exportNameData + (uint32)rplLoaderContext->exportFDataPtr[f].nameOffset;
			if (strcmp(name, symbolName) == 0)
			{
				return (uint32)rplLoaderContext->exportFDataPtr[f].virtualOffset;
			}
		}
	}
	return MPTR_NULL;
}

MPTR _findHLEExport(RPLModule* rplLoaderContext, RPLSharedImportTracking* sharedImportTrackingEntry, char* libname, char* symbolName, bool isData)
{
	if (isData)
	{
		// data export
		MPTR weakExportAddr = osLib_getPointer(libname, symbolName);
		if (weakExportAddr != 0xFFFFFFFF)
			return weakExportAddr;
		cemuLog_logDebug(LogType::Force, "Unsupported data export ({}): {}.{}", rplLoaderContext->moduleName, libname, symbolName);
		return MPTR_NULL;
	}
	else
	{
		// try to find HLE/placeholder export
		MPTR mappedFunctionAddr = rpl_mapHLEImport(rplLoaderContext, libname, symbolName, true);
		if (mappedFunctionAddr == MPTR_NULL)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: HLE import {}.{} failed to resolve/allocate trampoline (module={})", libname, symbolName, rplLoaderContext->moduleName);
			rplLoaderContext->hasError = true;
			cemu_assert_debug(false);
		}
		return mappedFunctionAddr;
	}
}

uint32 RPLLoader_FindModuleExport(RPLModule* rplLoaderContext, bool isData, const char* exportName)
{
	if (isData == false)
	{
		// find function export
		char* exportNameData = (char*)((uint8*)rplLoaderContext->exportFDataPtr - 8);
		for (uint32 f = 0; f < rplLoaderContext->exportFCount; f++)
		{
			char* name = exportNameData + (uint32)rplLoaderContext->exportFDataPtr[f].nameOffset;
			if (strcmp(name, exportName) == 0)
			{
				uint32 exportAddress = rplLoaderContext->exportFDataPtr[f].virtualOffset;
				return exportAddress;
			}
		}
	}
	else
	{
		// find data export
		char* exportNameData = (char*)((uint8*)rplLoaderContext->exportDDataPtr - 8);
		for (uint32 f = 0; f < rplLoaderContext->exportDCount; f++)
		{
			char* name = exportNameData + (uint32)rplLoaderContext->exportDDataPtr[f].nameOffset;
			if (strcmp(name, exportName) == 0)
			{
				uint32 exportAddress = rplLoaderContext->exportDDataPtr[f].virtualOffset;
				return exportAddress;
			}
		}
	}
	return 0;
}

bool RPLLoader_FixImportSymbols(RPLModule* rplLoaderContext, sint32 symtabSectionIndex, RPLFileSectionEntry* symTabSection, std::span<RPLSharedImportTracking> sharedImportTracking, uint32 linkMode)
{
	uint32 sectionSize = symTabSection->sectionSize;
	uint32 symbolEntrySize = symTabSection->symbolEntrySize;
	if (symbolEntrySize == 0)
		symbolEntrySize = 0x10;
	cemu_assert(symbolEntrySize == 0x10);
	cemu_assert((sectionSize % symbolEntrySize) == 0);
	uint32 symbolCount = sectionSize / symbolEntrySize;
	cemu_assert(symbolCount >= 2);

	uint8* symtabData = (uint8*)rplLoaderContext->sectionAddressTable[symtabSectionIndex].ptr;
	uint32 strtabSectionIndex = symTabSection->symtabSectionIndex;
	uint8* strtabData = (uint8*)rplLoaderContext->sectionAddressTable[strtabSectionIndex].ptr;
	uint32 strtabSize = rplLoaderContext->sectionTable[strtabSectionIndex].sectionSize;
	cemuLog_log(LogType::Force, "OE349g: FixImportSymbols sec={} count={} strtabSize={:#x}", symtabSectionIndex, (uint32)symTabSection->sectionSize / 0x10, strtabSize);
	// OE349o4: lazily built map of local (non-UNDEF) symbol definitions by name,
	// used to resolve GHS weak vtable references (__vtbl__...) that appear as
	// sectionIndex==0 symbols without the 0xC0 plabel form.
	std::unordered_map<std::string_view, uint32> oe349o4DefMap;
	bool oe349o4DefMapBuilt = false;

	// OE349g: runtime scan to compare SYMTAB memory vs static parse
	{
		uint32 secIdx0 = 0, c0 = 0, nameBad = 0, nameZero = 0;
		for (uint32 i = 0; i < symbolCount; i++)
		{
			RPLFileSymtabEntry* sym = (RPLFileSymtabEntry*)(symtabData + i * symbolEntrySize);
			if ((uint32)sym->sectionIndex != 0)
				continue;
			secIdx0++;
			uint32 a = (uint32)sym->symbolAddress;
			uint32 n = (uint32)sym->ukn00;
			if ((a & 0xFF000000) == 0xC0000000)
				c0++;
			if (n >= strtabSize)
				nameBad++;
			else if (n == 0)
				nameZero++;
			if (secIdx0 == 1)
				cemuLog_log(LogType::Force, "OE349g: scan first secIdx0: addr={:08x} nameOff={:#x} info={:#x} ukn08={:#x} ukn0D={:#x}", a, n, (uint32)sym->info, (uint32)sym->ukn08, (uint32)sym->ukn0D);
		}
		cemuLog_log(LogType::Force, "OE349g: scan secIdx0={} c0={} nameBad={} nameZero={}", secIdx0, c0, nameBad, nameZero);
		if (secIdx0 < 10)
		{
			for (uint32 t = 22; t < 25 && t < sharedImportTracking.size(); t++)
			{
				RPLFileSectionEntry& isec = rplLoaderContext->sectionTable[t];
				cemuLog_log(LogType::Force, "OE349g: IMPORTS[{}] type={:#x} flags={:#x} size={:#x} ptr={:p} track_ctx={} name='{}'",
					t, (uint32)isec.type, (uint32)isec.flags, (uint32)isec.sectionSize, rplLoaderContext->sectionAddressTable[t].ptr,
					(void*)sharedImportTracking[t].rplLoaderContext, sharedImportTracking[t].modulename);
				if (rplLoaderContext->sectionAddressTable[t].ptr)
				{
					uint8* p = (uint8*)rplLoaderContext->sectionAddressTable[t].ptr;
					std::string h2;
					for (uint32 b = 0; b < 16; b++)
						h2 += fmt::format("{:02x}", p[b]);
					cemuLog_log(LogType::Force, "OE349g: IMPORTS[{}] data[0:16]={}", t, h2);
				}
			}
			FILE* f = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_symtab_runtime.bin", "wb");
			if (f) { fwrite(symtabData, 1, symbolCount * symbolEntrySize, f); fclose(f); }
			FILE* f2 = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_strtab_runtime.bin", "wb");
			if (f2) { fwrite(strtabData, 1, strtabSize, f2); fclose(f2); }
			cemuLog_log(LogType::Force, "OE349g: runtime dump written symtab={} strtab={:#x}", symbolCount * symbolEntrySize, strtabSize);
		}
		std::string hex;
		for (uint32 b = 0; b < 0x40 && b < symTabSection->sectionSize; b++)
			hex += fmt::format("{:02x}", symtabData[b]);
		cemuLog_log(LogType::Force, "OE349g: symtab hex[0:40]={}", hex);
	}

	for (uint32 i = 0; i < symbolCount; i++)
	{
		RPLFileSymtabEntry* sym = (RPLFileSymtabEntry*)(symtabData + i*symbolEntrySize);
		uint16 symSectionIndex = sym->sectionIndex;
		if (symSectionIndex == 0)
		{
			// OE349g: GHS-style RPX (Bayonetta2) stores external ($UNDEF) symbols with
			// symbolAddress pointing at a plabel stub in the text-region tail (virtual
			// 0xC0000000 range in file layout). That stub area is never filled by the
			// loader, so any call lands on zeroed memory and crashes. Resolve by name
			// against all tracked HLE modules; unresolved symbols fall back to an
			// "unsupported import" HLE stub so calls no longer crash.
			uint32 undefAddr = (uint32)sym->symbolAddress;
			uint32 nameOffset = (uint32)sym->ukn00;
			// OE349o3: named UNDEF symbols without the GHS plabel form stay unresolved
			// (MH3G: 442 secIdx0 symbols, none with 0xC0 plabel, 46 named). Dump their
			// names to decide the correct resolution strategy.
			if (nameOffset != 0 && nameOffset < strtabSize && (undefAddr & 0xFF000000) != 0xC0000000)
			{
				static int s_oe349o3NamedDumped = 0;
				if (s_oe349o3NamedDumped < 64)
				{
					s_oe349o3NamedDumped++;
					cemuLog_log(LogType::Force, "OE349o3: UNDEF-NAMED[{}] addr={:08x} name={}", i, undefAddr, (char*)strtabData + nameOffset);
				}
			}
			if ((undefAddr & 0xFF000000) == 0xC0000000 && nameOffset != 0 && nameOffset < strtabSize)
			{
				char* symbolName = (char*)strtabData + nameOffset;
				MPTR resolved = MPTR_NULL;
				for (uint32 t = 0; t < sharedImportTracking.size() && resolved == MPTR_NULL; t++)
				{
					if (sharedImportTracking[t].rplLoaderContext != HLE_MODULE_PTR)
						continue;
					char* hleModuleName = sharedImportTracking[t].modulename;
					if (osLib_getFunctionIndex(hleModuleName, symbolName) >= 0)
						resolved = rpl_mapHLEImport(rplLoaderContext, hleModuleName, symbolName, true);
					else if (osLib_getPointer(hleModuleName, symbolName) != 0xFFFFFFFF)
						resolved = osLib_getPointer(hleModuleName, symbolName);
				}
				if (resolved == MPTR_NULL)
				{
					resolved = rpl_mapHLEImport(rplLoaderContext, "?undef", symbolName, true); // unsupported-import stub
					if (resolved == MPTR_NULL)
					{
						cemuLog_log(LogType::Force, "RPL-Loader: failed to allocate unsupported-import stub for UNDEF {} in module {}", symbolName, rplLoaderContext->moduleName);
						rplLoaderContext->hasError = true;
						return false;
					}
				}
				cemuLog_log(LogType::Force, "OE349g: UNDEF[{}] {} -> {:08x}", i, symbolName, (uint32)resolved);
				sym->symbolAddress = resolved;
				// OE349o24: one-shot dump of the resolved symtab (after UNDEF rewrite)
				{
					static bool s_o24_symdumped = false;
					if (!s_o24_symdumped)
					{
						s_o24_symdumped = true;
						FILE* f3 = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_symtab_after.bin", "wb");
						if (f3) { fwrite(symtabData, 1, symbolCount * symbolEntrySize, f3); fclose(f3); }
						FILE* f4 = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_strtab_after.bin", "wb");
						if (f4) { fwrite(strtabData, 1, strtabSize, f4); fclose(f4); }
						cemuLog_log(LogType::Force, "OE349o24: post-resolution symtab dump written symbols={}", symbolCount);
					}
				}
			}
		// OE349o4: GHS weak vtable references (__vtbl__<Class>) have no 0xC0 plabel
			// form. A real linker binds them to the weak definition inside the same
			// module; leaving them at 0 made MH3G synthesize 0-0x13914-style garbage
			// (alarm thread fetch ip=0xffffc6ec).
			else if (nameOffset != 0 && nameOffset < strtabSize)
			{
				if (!oe349o4DefMapBuilt)
				{
					oe349o4DefMapBuilt = true;
					for (uint32 d = 0; d < symbolCount; d++)
					{
						RPLFileSymtabEntry* de = (RPLFileSymtabEntry*)(symtabData + d * symbolEntrySize);
						uint32 dSec = de->sectionIndex;
						uint32 dName = (uint32)de->ukn00;
						uint32 dAddr = (uint32)de->symbolAddress;
						if (dSec == 0 || dAddr == 0 || dName == 0 || dName >= strtabSize)
							continue;
						const char* dn = (const char*)strtabData + dName;
						oe349o4DefMap.emplace(std::string_view(dn, strnlen(dn, strtabSize - dName)), dAddr);
					}
					cemuLog_log(LogType::Force, "OE349o4: local definition map built, {} entries", (uint32)oe349o4DefMap.size());
				}
				const char* symbolNameC = (const char*)strtabData + nameOffset;
				auto it = oe349o4DefMap.find(std::string_view(symbolNameC, strnlen(symbolNameC, strtabSize - nameOffset)));
				if (it != oe349o4DefMap.end())
				{
					cemuLog_log(LogType::Force, "OE349o4: UNDEF-WEAK[{}] {} -> local def {:08x}", i, symbolNameC, it->second);
					sym->symbolAddress = it->second;
				}
				else
				{
					cemuLog_log(LogType::Force, "OE349o4: UNDEF-WEAK[{}] {} has no local definition, stays 0", i, symbolNameC);
				}
			}
			continue;
		}
		if (symSectionIndex >= rplLoaderContext->sectionTable.size())
			continue;
		void* symbolSectionAddress = rplLoaderContext->sectionAddressTable[symSectionIndex].ptr;
		if (symbolSectionAddress == nullptr)
		{
			sym->symbolAddress = 0xCD000000 | i;
			continue;
		}
		RPLFileSectionEntry& symbolSection = rplLoaderContext->sectionTable[symSectionIndex];
		uint32 symbolOffset = sym->symbolAddress - symbolSection.virtualAddress;

		if (symSectionIndex >= sharedImportTracking.size())
		{
			cemuLog_log(LogType::Force, "RPL-Loader: Symbol {} references invalid section", i);
		}
		else if (sharedImportTracking[symSectionIndex].rplLoaderContext != nullptr)
		{
			if (linkMode == 0)
			{
				continue; // ?
			}
			if (symbolOffset < 8)
			{
				cemu_assert(symbolSectionAddress >= memory_base && symbolSectionAddress <= (memory_base + 0x100000000ULL));
				uint32 symbolSectionMPTR = memory_getVirtualOffsetFromPointer(symbolSectionAddress);
				uint32 symbolRelativeAddress = (uint32)sym->symbolAddress - (uint32)symbolSection.virtualAddress;

				sym->symbolAddress = (symbolSectionMPTR + symbolRelativeAddress);
				continue; // ?
			}

			if (sharedImportTracking[symSectionIndex].rplLoaderContext == HLE_MODULE_PTR)
			{
				// get address
				uint32 nameOffset = sym->ukn00;
				char* symbolName = (char*)strtabData + nameOffset;
				if (nameOffset >= strtabSize)
				{
					cemuLog_log(LogType::Force, "RPLLoader: Symbol {} in section {} has out-of-bounds name offset", i, symSectionIndex);
					continue;
				}

				uint32 exportAddress;
				if (nameOffset == 0)
				{
					cemu_assert_debug(symbolName[0] == '\0');
					exportAddress = 0;
				}
				else
				{
					bool isDataExport = (symbolSection.flags & 0x4) == 0;
					exportAddress = _findHLEExport(rplLoaderContext, sharedImportTracking.data() + symSectionIndex, sharedImportTracking[symSectionIndex].modulename, symbolName, isDataExport);
				}

				sym->symbolAddress = exportAddress;
			}
			else
			{
				RPLModule* ctxExportModule = sharedImportTracking[symSectionIndex].rplLoaderContext;
				uint32 nameOffset = sym->ukn00;
				char* symbolName = (char*)strtabData + nameOffset;

				bool foundExport = false;
				if ((symbolSection.flags & 0x4) != 0)
				{
					// find function export
					char* exportNameData = (char*)((uint8*)ctxExportModule->exportFDataPtr - 8);
					for (uint32 f = 0; f < ctxExportModule->exportFCount; f++)
					{
						char* name = exportNameData + (uint32)ctxExportModule->exportFDataPtr[f].nameOffset;
						if (strcmp(name, symbolName) == 0)
						{
							uint32 exportAddress = ctxExportModule->exportFDataPtr[f].virtualOffset;
							sym->symbolAddress = exportAddress;
							foundExport = true;
							break;
						}
					}
				}
				else
				{
					// find data export
					char* exportNameData = (char*)((uint8*)ctxExportModule->exportDDataPtr - 8);
					for (uint32 f = 0; f < ctxExportModule->exportDCount; f++)
					{
						char* name = exportNameData + (uint32)ctxExportModule->exportDDataPtr[f].nameOffset;
						if (strcmp(name, symbolName) == 0)
						{
							uint32 exportAddress = ctxExportModule->exportDDataPtr[f].virtualOffset;
							sym->symbolAddress = exportAddress;
							foundExport = true;
							break;
						}
					}
				}
				if (foundExport == false)
				{
#ifdef CEMU_DEBUG_ASSERT
					if (nameOffset > 0)
					{
						cemuLog_logDebug(LogType::Force, "export not found - force lookup in function exports");
						// workaround - force look up export in function exports
						char* exportNameData = (char*)((uint8*)ctxExportModule->exportFDataPtr - 8);
						for (uint32 f = 0; f < ctxExportModule->exportFCount; f++)
						{
							char* name = exportNameData + (uint32)ctxExportModule->exportFDataPtr[f].nameOffset;
							if (strcmp(name, symbolName) == 0)
							{
								uint32 exportAddress = ctxExportModule->exportFDataPtr[f].virtualOffset;
								sym->symbolAddress = exportAddress;
								foundExport = true;
								break;
							}
						}
					}
#endif
					continue;
				}
			}
		}
		else
		{
			uint32 symbolType = sym->info & 0xF;
			if (symbolType == 6)
				continue;
			if (((uint32)symbolSection.type != SHT_RPL_IMPORTS && linkMode != 2) ||
				((uint32)symbolSection.type == SHT_RPL_IMPORTS && linkMode != 1 && linkMode != 2)
				)
			{
				// update virtual address to match actual mapped address
				cemu_assert(symbolSectionAddress >= memory_base && symbolSectionAddress <= (memory_base + 0x100000000ULL));
				uint32 symbolSectionMPTR = memory_getVirtualOffsetFromPointer(symbolSectionAddress);
				uint32 symbolRelativeAddress = (uint32)sym->symbolAddress - (uint32)symbolSection.virtualAddress;
				sym->symbolAddress = (symbolSectionMPTR + symbolRelativeAddress);
			}
		}
	}
	{
		if (symbolCount > 115) { // OE349o48f: s115 = symtabData+0x730 is OOB when count<116!
			// nsyskbd.rpl has 100 symbols -> heap garbage 0x9e8c7bc7 read into char* -> strlen() crash (3 boots, same PC).
			// swkbd (245 syms) passed; all other games never load swkbd -> MH3G-only crash.
			RPLFileSymtabEntry* s50 = (RPLFileSymtabEntry*)(symtabData + 50 * symbolEntrySize);
			RPLFileSymtabEntry* s115 = (RPLFileSymtabEntry*)(symtabData + 115 * symbolEntrySize);
			cemuLog_log(LogType::Force, "OE349g: final lm={} [50] {}={:08x} [115] {}={:08x}",
				linkMode, (char*)(strtabData + (uint32)s50->ukn00), (uint32)s50->symbolAddress,
				(char*)(strtabData + (uint32)s115->ukn00), (uint32)s115->symbolAddress);
		}
		if (symbolCount > 292191) { // OE349o48c: probe read 4.6MB past symtab on small modules (OOB)
			RPLFileSymtabEntry* sO13 = (RPLFileSymtabEntry*)(symtabData + 292191 * symbolEntrySize);
			cemuLog_log(LogType::Force, "OE349o13: sym[292191] lm={} secIdx={} addr={:08x} nameoff={:#x} info={:#x}", linkMode, (uint32)sO13->sectionIndex, (uint32)sO13->symbolAddress, (uint32)sO13->ukn00, (uint32)sO13->info);
		}
		void* oe13ImpPtr = rplLoaderContext->sectionAddressTable[10].ptr;
		cemuLog_log(LogType::Force, "OE349o13: impsec[10] ptr={} lm={}", (void*)oe13ImpPtr, linkMode);
		if (oe13ImpPtr)
		{
			uint32* oe13ImpU32 = (uint32*)oe13ImpPtr;
			cemuLog_log(LogType::Force, "OE349o13: impsec[10] u32[0..5]= {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}", oe13ImpU32[0], oe13ImpU32[1], oe13ImpU32[2], oe13ImpU32[3], oe13ImpU32[4], oe13ImpU32[5]);
		}
	}
	if (rplLoaderContext->hasError)
		return false;
	return true;
}

bool RPLLoader_ApplySingleReloc(RPLModule* rplLoaderContext, uint32 uknR3, uint8* relocTargetSectionAddress, uint32 relocType, bool isSymbolBinding2, uint32 relocOffset, uint32 relocAddend, uint32 symbolAddress, sint16 tlsModuleIndex)
{
	// OE349o4: never synthesize garbage relocations for unresolved symbols.
	// A real linker writes 0 for undefined weak references; a nonzero addend with
	// a null symbol base produced 0xffffc6ec-style composite garbage in MH3G.
	if (symbolAddress == 0 && relocAddend != 0 && relocType != R_PPC_DTPMOD32 && relocType != R_PPC_DTPREL32)
	{
		static int s_oe349o4SkipCount = 0;
		if (s_oe349o4SkipCount < 20)
		{
			s_oe349o4SkipCount++;
			cemuLog_log(LogType::Force, "OE349o4: reloc type={:02x} addend={:08x} to unresolved symbol skipped", (uint32)relocType, (uint32)relocAddend);
		}
		return true;
	}
	MPTR relocTargetSectionMPTR = memory_getVirtualOffsetFromPointer(relocTargetSectionAddress);
	MPTR relocAddrMPTR = relocTargetSectionMPTR + relocOffset;
	uint8* relocAddr = memory_getPointerFromVirtualOffset(relocAddrMPTR);

	if (relocType == RPL_RELOC_HA16)
	{
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 p = (relocDestAddr >> 16);
		p += (relocDestAddr >> 15) & 1;
		*(uint16be*)(relocAddr) = (uint16)p;
	}
	else if (relocType == RPL_RELOC_LO16)
	{
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 p = relocDestAddr;
		*(uint16be*)(relocAddr) = (uint16)p;
	}
	else if (relocType == RPL_RELOC_HI16)
	{
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 p = relocDestAddr>>16;
		*(uint16be*)(relocAddr) = (uint16)p;
	}
	else if (relocType == RPL_RELOC_REL24)
	{
		// todo - effect of isSymbolBinding2?
		uint32 opc = *(uint32be*)relocAddr;
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 relocInstructionAddr = memory_getVirtualOffsetFromPointer(relocAddr);
		if ((opc >> 26) != 18)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: REL24 relocation at 0x{:08x} targets a non-branch opcode 0x{:08x} (module={})", relocInstructionAddr, opc, rplLoaderContext->moduleName);
			return false;
		}
		if ((relocDestAddr & 3) != 0 || (relocInstructionAddr & 3) != 0)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: REL24 relocation has unaligned target/instruction (module={} callsite=0x{:08x} dest=0x{:08x})", rplLoaderContext->moduleName, relocInstructionAddr, relocDestAddr);
			return false;
		}
		sint32 jumpDistance;
		if (!rpl_calcRel24Offset(relocInstructionAddr, relocDestAddr, jumpDistance))
		{
			// can't reach with 24bit relative jump, allocate a veneer near this call site and branch to it
			MPTR trampolineAddr = _generateTrampolineFarJump(rplLoaderContext, relocDestAddr, relocInstructionAddr);
			if (trampolineAddr == MPTR_NULL)
				return false;
			sint32 trampolineDistance;
			if (!rpl_calcRel24Offset(relocInstructionAddr, trampolineAddr, trampolineDistance))
			{
				cemuLog_log(LogType::Force, "RPL-Loader: REL24 veneer unreachable (module={} callsite=0x{:08x} veneer=0x{:08x})", rplLoaderContext->moduleName, relocInstructionAddr, trampolineAddr);
				return false;
			}
			opc &= ~0x03FFFFFE; // clear LI and AA, preserve LK (b vs bl)
			opc |= ((uint32)trampolineDistance & 0x03FFFFFC);
			*(uint32be*)relocAddr = opc;
		}
		else
		{
			// within range, update jump opcode. A REL24 must encode a relative branch, so AA is cleared explicitly.
			opc &= ~0x03FFFFFE; // clear LI and AA, preserve LK (b vs bl)
			opc |= ((uint32)jumpDistance & 0x03FFFFFC);
			*(uint32be*)relocAddr = opc;
		}
	}
	else if (relocType == RPL_RELOC_REL14)
	{
		// seen in Your Shape: Fitness Evolved
		// todo - effect of isSymbolBinding2?
		uint32 opc = *(uint32be*)relocAddr;
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 jumpDistance = relocDestAddr - memory_getVirtualOffsetFromPointer(relocAddr);
		if ((jumpDistance & ~0x7fff) != 0xFFFF8000 && (jumpDistance & ~0x7fff) != 0x00000000)
		{
			cemu_assert_debug(false);
		}
		else
		{
			// within range, update jump opcode
			if ((jumpDistance & 3) != 0)
				cemuLog_log(LogType::Force, "RPL-Loader: Encountered unaligned RPL_RELOC_REL14");
			opc &= ~0xfffc;
			opc |= (jumpDistance & 0xfffc);
			*(uint32be*)relocAddr = opc;
		}
	}
	else if (relocType == RPL_RELOC_ADDR32)
	{
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 p = relocDestAddr;
		*(uint32be*)(relocAddr) = (uint32)p;
	}
	else if (relocType == R_PPC_DTPMOD32)
	{
		// patch tls_index.moduleIndex
		*(uint32be*)(relocAddr) = (uint32)(sint32)tlsModuleIndex;
	}
	else if (relocType == R_PPC_DTPREL32)
	{
		// patch tls_index.size
		*(uint32be*)(relocAddr) = (uint32)(sint32)(symbolAddress + relocAddend);
	}
	else if (relocType == R_PPC_REL16_HA)
	{
		// used by WUT
		uint32 relAddr = (symbolAddress + relocAddend) - relocAddrMPTR;
		uint32 p = (relAddr >> 16);
		p += (relAddr >> 15) & 1;
		*(uint16be*)(relocAddr) = (uint16)p;
	}
	else if (relocType == R_PPC_REL16_HI)
	{
		// used by WUT
		uint32 relAddr = (symbolAddress + relocAddend) - relocAddrMPTR;
		uint32 p = (relAddr >> 16);
		*(uint16be*)(relocAddr) = (uint16)p;
	}
	else if (relocType == R_PPC_REL16_LO)
	{
		// used by WUT
		uint32 relAddr = (symbolAddress + relocAddend) - relocAddrMPTR;
		uint32 p = (relAddr & 0xFFFF);
		*(uint16be*)(relocAddr) = (uint16)p;
	}
	else if (relocType == 0x6D) // SDATA reloc
	{
		uint32 opc = *(uint32be*)relocAddr;

		uint32 registerIndex = (opc >> 16) & 0x1F;
		uint32 destination = (symbolAddress + relocAddend);;

		if (registerIndex == 2)
		{
			uint32 offset = destination - rplLoader_sdata2Addr;
			uint32 newOpc = (opc & 0xffe00000) | (offset & 0xffff) | (registerIndex << 16);
			*(uint32be*)relocAddr = newOpc;
		}
		else if (registerIndex == 13)
		{
			uint32 offset = destination - rplLoader_sdataAddr;
			uint32 newOpc = (opc & 0xffe00000) | (offset & 0xffff) | (registerIndex << 16);
			*(uint32be*)relocAddr = newOpc;
		}
		else
		{
			cemuLog_log(LogType::Force, "RPLLoader: sdata reloc uses register other than r2/r13");
			cemu_assert(false);
		}
	}
	else if (relocType == 0xFB)
	{
		// relative offset - high
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 relativeOffset = relocDestAddr - relocAddrMPTR;
		uint16 prevValue = *(uint16be*)relocAddr;
		uint32 newImm = ((relativeOffset >> 16) + ((relativeOffset >> 15) & 0x1));
		newImm &= 0xFFFF;
		*(uint16be*)relocAddr = newImm;
		if (symbolAddress != 0)
		{
			cemu_assert_debug((uint32)prevValue == newImm);
		}
	}
	else if (relocType == 0xFD)
	{
		// relative offset - low
		uint32 relocDestAddr = symbolAddress + relocAddend;
		uint32 relativeOffset = relocDestAddr - relocAddrMPTR;
		uint16 prevValue = *(uint16be*)relocAddr;
		uint32 newImm = relativeOffset;
		newImm &= 0xFFFF;
		*(uint16be*)relocAddr = newImm;
		if (symbolAddress != 0)
		{
			cemu_assert_debug((uint32)prevValue == newImm);
		}
	}
	else
	{
		cemuLog_log(LogType::Force, "RPLLoader: Unsupported reloc type 0x{:02x}", relocType);
		cemu_assert_debug(false); // unknown reloc type
	}
	return true;
}

bool RPLLoader_ApplyRelocs(RPLModule* rplLoaderContext, sint32 relaSectionIndex, RPLFileSectionEntry* section, uint32 linkMode)
{
	uint32 relocTargetSectionIndex = section->relocTargetSectionIndex;
	if (relocTargetSectionIndex >= rplLoaderContext->sectionTable.size())
	{
		cemuLog_log(LogType::Force, "RPL-Loader: reloc target section index {} out of bounds (module={})", relocTargetSectionIndex, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	uint32 symtabSectionIndex = section->symtabSectionIndex;
	if (symtabSectionIndex >= rplLoaderContext->sectionTable.size())
	{
		cemuLog_log(LogType::Force, "RPL-Loader: symtab section index {} out of bounds (module={})", symtabSectionIndex, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	uint8* relocTargetSectionAddress = (uint8*)(rplLoaderContext->sectionAddressTable[relocTargetSectionIndex].ptr);
	if (relocTargetSectionAddress == nullptr)
	{
		cemuLog_log(LogType::Force, "RPL-Loader: reloc target section {} has no loaded address (module={})", relocTargetSectionIndex, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	// get symtab info
	RPLFileSectionEntry& symtabSection = rplLoaderContext->sectionTable[symtabSectionIndex];
	uint32 symtabSectionSize = symtabSection.sectionSize;
	uint32 symbolEntrySize = symtabSection.symbolEntrySize;
	if (symbolEntrySize == 0)
		symbolEntrySize = 0x10;
	if (symbolEntrySize != 0x10 || (symtabSectionSize % symbolEntrySize) != 0 || (symtabSectionSize / symbolEntrySize) < 2)
	{
		cemuLog_log(LogType::Force, "RPL-Loader: invalid symtab section {} (size=0x{:x}, entrySize=0x{:x}, module={})", symtabSectionIndex, symtabSectionSize, symbolEntrySize, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	uint32 symbolCount = symtabSectionSize / symbolEntrySize;
	uint8* symtabData = (uint8*)rplLoaderContext->sectionAddressTable[symtabSectionIndex].ptr;
	if (symtabData == nullptr)
	{
		cemuLog_log(LogType::Force, "RPL-Loader: symtab section {} has no loaded address (module={})", symtabSectionIndex, rplLoaderContext->moduleName);
		rplLoaderContext->hasError = true;
		return false;
	}
	// decompress reloc section if needed
	uint8* relocData;
	uint32 relocSize;
	if ((uint32)(section->flags) & SHF_RPL_COMPRESSED)
	{
		uint8* relocRawData = (uint8*)rplLoaderContext->sectionAddressTable[relaSectionIndex].ptr;
		if (relocRawData == nullptr || section->sectionSize < 4)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: compressed reloc section {} has invalid source (size=0x{:x}, module={})", relaSectionIndex, section->sectionSize, rplLoaderContext->moduleName);
			rplLoaderContext->hasError = true;
			return false;
		}
		uint32 relocUncompressedSize = *(uint32be*)relocRawData;
		if (relocUncompressedSize == 0 || relocUncompressedSize > 0x10000000)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: compressed reloc section {} has invalid uncompressed size 0x{:x} (module={})", relaSectionIndex, relocUncompressedSize, rplLoaderContext->moduleName);
			rplLoaderContext->hasError = true;
			return false;
		}
		relocData = (uint8*)malloc(relocUncompressedSize);
		if (relocData == nullptr)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: Failed to allocate 0x{:x} bytes for compressed reloc section {} (module={})", relocUncompressedSize, relaSectionIndex, rplLoaderContext->moduleName);
			rplLoaderContext->hasError = true;
			return false;
		}
		relocSize = relocUncompressedSize;
		// decompress
		int ret;
		z_stream strm;
		strm.zalloc = Z_NULL;
		strm.zfree = Z_NULL;
		strm.opaque = Z_NULL;
		ret = inflateInit(&strm);
		if (ret != Z_OK)
		{
			free(relocData);
			rplLoaderContext->hasError = true;
			return false;
		}
		strm.avail_in = (uint32)section->sectionSize - 4;
		strm.next_in = relocRawData + 4;
		strm.avail_out = relocUncompressedSize;
		strm.next_out = relocData;
		ret = inflate(&strm, Z_FULL_FLUSH);
		uint32 remainingIn = strm.avail_in;
		uint32 remainingOut = strm.avail_out;
		bool inflateOk = (ret == Z_OK || ret == Z_STREAM_END) && remainingIn == 0 && remainingOut == 0;
		inflateEnd(&strm);
		if (!inflateOk)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: Failed to decompress reloc section {} (ret={}, avail_in={}, avail_out={}, module={})", relaSectionIndex, ret, remainingIn, remainingOut, rplLoaderContext->moduleName);
			free(relocData);
			rplLoaderContext->hasError = true;
			return false;
		}
	}
	else
	{
		relocData = (uint8*)rplLoaderContext->sectionAddressTable[relaSectionIndex].ptr;
		relocSize = section->sectionSize;
	}
	// check CRC
	uint32 calcCRC = crc32_calc(0, relocData, relocSize);
	uint32 crc = rplLoaderContext->GetSectionCRC(relaSectionIndex);
	if (calcCRC != crc)
	{
		cemuLog_log(LogType::Force, "RPLLoader {} - Relocation section {} has CRC mismatch - Calc: {:08x} Actual: {:08x}", rplLoaderContext->moduleName.c_str(), relaSectionIndex, calcCRC, crc);
	}
	// process relocations
	sint32 relocCount = relocSize / sizeof(RPLFileRelocEntry);
	RPLFileRelocEntry* reloc = (RPLFileRelocEntry*)relocData;
	// OE349o13: evidence collection (RELA7 only)
	uint32 oe13Total = 0, oe13Type0 = 0, oe13SymOob = 0, oe13SecOob = 0, oe13ImportSkip = 0, oe13CdSkip = 0, oe13Applied = 0;
	bool oe13IsRela7 = (relaSectionIndex == 7);
	if (oe13IsRela7)
	{
		std::string oe13Hex;
		for (uint32 b = 0; b < 48 && b < relocSize; b++)
			oe13Hex += fmt::format("{:02x}", relocData[b]);
		cemuLog_log(LogType::Force, "OE349o13: RELA7 lm={} size={:08x} head48={}", linkMode, relocSize, oe13Hex);
	}
	for (sint32 i = 0; i < relocCount; i++)
	{
		oe13Total++;
		uint32 relocType = (uint32)reloc->symbolIndexAndType & 0xFF;
		uint32 relocSymbolIndex = (uint32)reloc->symbolIndexAndType >> 8;
		if (relocType == 0)
		{
			// next
			oe13Type0++;
			reloc++;
			continue;
		}
		if (relocSymbolIndex >= symbolCount)
		{
			cemuLog_logDebug(LogType::Force, "reloc with symbol index out of range 0x{:04x}", (uint32)relocSymbolIndex);
			oe13SymOob++;
			reloc++;
			continue;
		}
		// get symbol
		RPLFileSymtabEntry* sym = (RPLFileSymtabEntry*)(symtabData + symbolEntrySize*relocSymbolIndex);

		if ((uint32)sym->sectionIndex >= (uint32)rplLoaderContext->sectionTable.size())
		{
			cemuLog_logDebug(LogType::Force, "reloc with sectionIndex out of range 0x{:04x}", (uint32)sym->sectionIndex);
			oe13SecOob++;
			reloc++;
			continue;
		}
		// exclude symbols that arent ready yet
		if (linkMode == 0)
		{
			if ((uint32)rplLoaderContext->sectionTable[(uint32)sym->sectionIndex].type == SHT_RPL_IMPORTS)
			{
				oe13ImportSkip++;
				reloc++;
				continue;
			}
		}
		// OE349o13: trace the decisive reloc (raw offset field = VA-based 0x2C871E0)
		if (oe13IsRela7 && (uint32)reloc->relocOffset == 0x2C871E0)
		{
			cemuLog_log(LogType::Force, "OE349o13: HIT i={} off={:08x} type={:02x} sym={} symSecIdx={} symAddr={:08x} count={} lm={} tsec={}", i, (uint32)reloc->relocOffset, relocType, relocSymbolIndex, (uint32)sym->sectionIndex, (uint32)sym->symbolAddress, symbolCount, linkMode, relocTargetSectionIndex);
		}
		uint32 symbolAddress = sym->symbolAddress;
		uint8 symbolType = (sym->info >> 0) & 0xF;
		uint8 symbolBinding = (sym->info >> 4) & 0xF;
		if ((symbolAddress&0xFF000000) == 0xCD000000)
		{
			cemu_assert_unimplemented();
			// next
			oe13CdSkip++;
			reloc++;
			continue;
		}
		sint16 tlsModuleIndex = -1;
		if (relocType == R_PPC_DTPMOD32 || relocType == R_PPC_DTPREL32)
		{
			// TLS-relocation
			if (symbolType != 6)
				assert_dbg(); // not a TLS symbol
			if (rplLoaderContext->fileInfo.tlsModuleIndex == -1)
			{
				cemuLog_log(LogType::Force, "RPLLoader: TLS relocs applied to non-TLS module");
				cemu_assert_debug(false); // module not a TLS-module
			}
			tlsModuleIndex = rplLoaderContext->fileInfo.tlsModuleIndex;
		}
		cemu_assert(relocTargetSectionIndex < rplLoaderContext->sectionTable.size());
		uint32 relocTargetVA = (uint32)rplLoaderContext->sectionTable[relocTargetSectionIndex].virtualAddress;
		if ((uint32)reloc->relocOffset < relocTargetVA)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: reloc offset 0x{:08x} is before target section VA 0x{:08x} (module={})", (uint32)reloc->relocOffset, relocTargetVA, rplLoaderContext->moduleName);
			rplLoaderContext->hasError = true;
			if ((uint32)(section->flags) & SHF_RPL_COMPRESSED)
				free(relocData);
			return false;
		}
		uint32 relocOffset = (uint32)reloc->relocOffset - relocTargetVA;
		uint32 targetSectionSize = rplLoaderContext->sectionTable[relocTargetSectionIndex].sectionSize;
		uint32 relocWidth = 4;
		if (relocType == RPL_RELOC_HA16 || relocType == RPL_RELOC_LO16 || relocType == RPL_RELOC_HI16 ||
			relocType == R_PPC_REL16_HA || relocType == R_PPC_REL16_HI || relocType == R_PPC_REL16_LO ||
			relocType == 0xFB || relocType == 0xFD)
			relocWidth = 2;
		if ((uint64)relocOffset + relocWidth > (uint64)targetSectionSize)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: reloc offset 0x{:08x} (width {}) exceeds target section size 0x{:08x} (module={})", relocOffset, relocWidth, targetSectionSize, rplLoaderContext->moduleName);
			rplLoaderContext->hasError = true;
			if ((uint32)(section->flags) & SHF_RPL_COMPRESSED)
				free(relocData);
			return false;
		}
		if (!RPLLoader_ApplySingleReloc(rplLoaderContext, 0, relocTargetSectionAddress, relocType, symbolBinding == 2, relocOffset, reloc->relocAddend, symbolAddress, tlsModuleIndex))
		{
			cemuLog_log(LogType::Force, "RPL-Loader: Failed to apply reloc type=0x{:02x} offset=0x{:08x} at instruction 0x{:08x} (module={})", relocType, relocOffset, relocTargetSectionAddress ? memory_getVirtualOffsetFromPointer(relocTargetSectionAddress) + relocOffset : 0, rplLoaderContext->moduleName);
			rplLoaderContext->hasError = true;
			if ((uint32)(section->flags) & SHF_RPL_COMPRESSED)
				free(relocData);
			return false;
		}
		oe13Applied++;

		// next reloc
		reloc++;
	}
	// OE349o13: stats + final opcode check
	if (oe13IsRela7)
	{
		cemuLog_log(LogType::Force, "OE349o13: RELA7 stats lm={} total={} type0={} symOob={} secOob={} impSkip={} cdSkip={} applied={}", linkMode, oe13Total, oe13Type0, oe13SymOob, oe13SecOob, oe13ImportSkip, oe13CdSkip, oe13Applied);
		uint32 oe13Op = *(uint32be*)memory_getPointerFromVirtualOffset(0x02C871E0);
		cemuLog_log(LogType::Force, "OE349o13: opcode@02C871E0 after lm={} = {:08x}", linkMode, oe13Op);
		// OE349o15: full window dump to time the writer of 02C871E8
		{
			uint32* oe15w = (uint32*)memory_getPointerFromVirtualOffset(0x02C871DC);
			cemuLog_log(LogType::Force, "OE349o15: text[02C871DC..F0] after lm={} = {:08x} {:08x} {:08x} {:08x} {:08x}",
				linkMode, oe15w[0], oe15w[1], oe15w[2], oe15w[3], oe15w[4]);
		}
	}

	if ((uint32)(section->flags) & SHF_RPL_COMPRESSED)
		free(relocData);
	return true;
}

bool RPLLoader_HandleRelocs(RPLModule* rplLoaderContext, std::span<RPLSharedImportTracking> sharedImportTracking, uint32 linkMode)
{
	cemuLog_log(LogType::Force, "OE349g: HandleRelocs linkMode={} name={}", linkMode, rplLoaderContext->moduleName);
	// resolve relocs
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		if( sectionType != SHT_SYMTAB )
			continue;
		if (!RPLLoader_FixImportSymbols(rplLoaderContext, i, &section, sharedImportTracking, linkMode))
		{
			cemuLog_log(LogType::Force, "RPL-Loader: Module {} failed while fixing imports in section {}", rplLoaderContext->moduleName, i);
			rplLoaderContext->hasError = true;
			return false;
		}
	}

	// apply relocs again after we have fixed the import section
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		if (sectionType != SHT_RELA)
			continue;
		// OE349o13: log each RELA application
		cemuLog_log(LogType::Force, "OE349o13: ApplyRelocs sec={} target={} symtab={} lm={} size={:08x} flags={:08x}", i, (uint32)section.relocTargetSectionIndex, (uint32)section.symtabSectionIndex, linkMode, (uint32)section.sectionSize, (uint32)section.flags);
		if (!RPLLoader_ApplyRelocs(rplLoaderContext, i, &section, linkMode))
		{
			cemuLog_log(LogType::Force, "RPL-Loader: Module {} failed while applying relocation section {} (linkMode={})", rplLoaderContext->moduleName, i, linkMode);
			rplLoaderContext->hasError = true;
			return false;
		}
	}
	return !rplLoaderContext->hasError;
}

std::string _RPLLoader_ExtractModuleNameFromPath(std::string_view input)
{
	// scan to last '/'
	cemu_assert(!input.empty());
	size_t startIndex = input.size() - 1;
	while (startIndex > 0)
	{
		if (input[startIndex] == '/')
		{
			startIndex++;
			break;
		}
		startIndex--;
	}
	// cut off after '.'
	size_t endIndex = startIndex;
	while (endIndex < input.size())
	{
		if (input[endIndex] == '.')
			break;
		endIndex++;
	}
	size_t nameLen = endIndex - startIndex;
	cemu_assert(nameLen != 0);
	nameLen = std::min<size_t>(nameLen, RPL_MODULE_NAME_LENGTH-1);
	std::string output;
	output.append(input.data() + startIndex, nameLen);
	// convert to lower case
	std::for_each(output.begin(), output.end(), [](char& c) {c = _ansiToLower(c);});
	return output;
}

void RPLLoader_InitState()
{
	cemu_assert_debug(!rplLoaderHeap_lowerAreaCodeMem2.hasAllocations());
	cemu_assert_debug(!rplLoaderHeap_codeArea2.hasAllocations());
	cemu_assert_debug(!rplLoaderHeap_workarea.hasAllocations());
	rplLoaderHeap_lowerAreaCodeMem2.setHeapBase(memory_getPointerFromVirtualOffset(MEMORY_CODE_TRAMPOLINE_AREA_ADDR));
	rplLoaderHeap_codeArea2.setHeapBase(memory_getPointerFromVirtualOffset(MEMORY_CODEAREA_ADDR));
	rplLoaderHeap_workarea.setHeapBase(memory_getPointerFromVirtualOffset(MEMORY_RPLLOADER_AREA_ADDR));
	g_heapTrampolineArea.setBaseAllocator(&rplLoaderHeap_lowerAreaCodeMem2);
	PPCRecompiler_allocateRange(MEMORY_CODE_TRAMPOLINE_AREA_ADDR, MEMORY_CODE_TRAMPOLINE_AREA_SIZE);
	PPCRecompiler_allocateRange(MEMORY_CODECAVEAREA_ADDR, MEMORY_CODECAVEAREA_SIZE);
    RPLLoader_UnloadAll();
}

void RPLLoader_BeginCemuhookCRC(RPLModule* rpl)
{
	// calculate some values required for CRC
	sint32 sectionSymTableIndex = -1;
	sint32 sectionStrTableIndex = -1;
	for (size_t i = 0; i < rpl->sectionTable.size(); i++)
	{
		if (rpl->sectionTable[i].type == SHT_SYMTAB)
			sectionSymTableIndex = i;
		if (rpl->sectionTable[i].type == SHT_STRTAB && i != rpl->rplHeader.nameSectionIndex && sectionStrTableIndex == -1)
			sectionStrTableIndex = i;
	}
	// init patches CRC
	rpl->patchCRC = 0;
	static const uint8 rplMagic[4] = { 0x7F, 'R', 'P', 'X' };
	rpl->patchCRC = crc32_calc(rpl->patchCRC, rplMagic, sizeof(rplMagic));
	sint32 sectionCount = rpl->sectionTable.size();
	rpl->patchCRC = crc32_calc(rpl->patchCRC, &sectionCount, sizeof(sectionCount));
	rpl->patchCRC = crc32_calc(rpl->patchCRC, &sectionSymTableIndex, sizeof(sectionSymTableIndex));
	rpl->patchCRC = crc32_calc(rpl->patchCRC, &sectionStrTableIndex, sizeof(sectionStrTableIndex));
	sint32 sectionSectNameTableIndex = rpl->rplHeader.nameSectionIndex;
	rpl->patchCRC = crc32_calc(rpl->patchCRC, &sectionSectNameTableIndex, sizeof(sectionSectNameTableIndex));

	// sections
	for (size_t i = 0; i < rpl->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& sect = rpl->sectionTable[i];
		uint32 nameOffset = sect.nameOffset;
		uint32 shType = sect.type;
		uint32 flags = sect.flags;
		uint32 virtualAddress = sect.virtualAddress;
		uint32 alignment = sect.alignment;
		uint32 sectionFileOffset = sect.fileOffset;
		uint32 sectionCompressedSize = sect.sectionSize;
		uint32 rawSize = 0;
		bool memoryAllocated = false;
		void* rawData = nullptr;
		if (shType == SHT_NOBITS)
		{
			rawData = nullptr;
			rawSize = sectionCompressedSize;
		}
		else if ((flags&SHF_RPL_COMPRESSED) != 0)
		{
			uint32 decompressedSize = _swapEndianU32(*(uint32*)(rpl->RPLRawData.data() + sectionFileOffset));
			rawSize = decompressedSize;
			if (rawSize >= 1024*1024*1024)
			{
				cemuLog_logDebug(LogType::Force, "RPLLoader-CRC: Cannot load section {} which is too large ({} bytes)", i, decompressedSize);
				cemu_assert_debug(false);
				continue;
			}
			rawData = (uint8*)malloc(decompressedSize);
			if (rawData == nullptr)
			{
				cemuLog_logDebug(LogType::Force, "RPLLoader-CRC: Failed to allocate memory for uncompressed section {} ({} bytes)", i, decompressedSize);
				cemu_assert_debug(false);
				continue;
			}
			memoryAllocated = true;
			// decompress
			z_stream strm;
			strm.zalloc = Z_NULL;
			strm.zfree = Z_NULL;
			strm.opaque = Z_NULL;
			inflateInit(&strm);
			strm.avail_in = sectionCompressedSize - 4;
			strm.next_in = rpl->RPLRawData.data() + (uint32)sectionFileOffset + 4;
			strm.avail_out = decompressedSize;
			strm.next_out = (Bytef*)rawData;
			auto ret = inflate(&strm, Z_FULL_FLUSH);
			if (ret != Z_OK && ret != Z_STREAM_END || strm.avail_in != 0 || strm.avail_out != 0)
			{
				cemuLog_logDebug(LogType::Force, "RPLLoader-CRC: Unable to decompress section {}", i);
				cemuLog_logDebug(LogType::Force, "zRet {} availIn {} availOut {}", ret, (sint32)strm.avail_in, (sint32)strm.avail_out);
				cemu_assert_debug(false);
				free(rawData);
				inflateEnd(&strm);
				continue;
			}
			inflateEnd(&strm);
		}
		else
		{
			rawSize = sectionCompressedSize;
			rawData = rpl->RPLRawData.data() + sectionFileOffset;
		}

		rpl->patchCRC = crc32_calc(rpl->patchCRC, &nameOffset, sizeof(nameOffset));
		rpl->patchCRC = crc32_calc(rpl->patchCRC, &shType, sizeof(shType));
		rpl->patchCRC = crc32_calc(rpl->patchCRC, &flags, sizeof(flags));
		rpl->patchCRC = crc32_calc(rpl->patchCRC, &virtualAddress, sizeof(virtualAddress));
		rpl->patchCRC = crc32_calc(rpl->patchCRC, &rawSize, sizeof(rawSize));
		rpl->patchCRC = crc32_calc(rpl->patchCRC, &alignment, sizeof(alignment));

		if (rawData != nullptr && rawSize > 0)
		{
			rpl->patchCRC = crc32_calc(rpl->patchCRC, rawData, rawSize);
		}
		if (memoryAllocated && rawData)
			free(rawData);
	}
}

void RPLLoader_incrementModuleDependencyRefs(RPLModule* rpl)
{
	for (size_t i = 0; i < rpl->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rpl->sectionTable[i];
		if (section.type != (uint32be)SHT_RPL_IMPORTS)
			continue;
		char* libName = (char*)((uint8*)rpl->sectionAddressTable[i].ptr + 8);
		RPLLoader_AddDependency(libName);
	}
}

void RPLLoader_decrementModuleDependencyRefs(RPLModule* rpl)
{
	for (size_t i = 0; i < rpl->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rpl->sectionTable[i];
		if (section.type != (uint32be)SHT_RPL_IMPORTS)
			continue;
		char* libName = (char*)((uint8*)rpl->sectionAddressTable[i].ptr + 8);
		RPLLoader_RemoveDependency(libName);
	}
}

void RPLLoader_InitModuleAllocator(RPLModule* rpl)
{
	if (!rplLoader_applicationHasMemoryControl)
	{
		rpl->funcAlloc = 0;
		rpl->funcFree = 0;
		return;
	}
	coreinit::OSDynLoad_GetAllocator(&rpl->funcAlloc, &rpl->funcFree);
}

// map rpl into memory, but do not resolve relocs and imports yet
RPLModule* RPLLoader_LoadFromMemory(uint8* rplData, sint32 size, std::string_view name)
{
	std::string moduleName = _RPLLoader_ExtractModuleNameFromPath(name);
	// OE349f: dump raw decrypted rplData for offline ELF/import analysis (opt-in only)
	if (rplDebugDumpEnabled())
	{
		static bool oe349f_dumped = false;
		if (!oe349f_dumped && size > 0x100000)
		{
			oe349f_dumped = true;
			FILE* oe349f_f = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_rpx.bin", "wb");
			if (oe349f_f)
			{
				fwrite(rplData, 1, size, oe349f_f);
				fclose(oe349f_f);
				cemuLog_log(LogType::Force, "OE349f: dumped raw rpx size={:08x} name={}", (uint32)size, name);
			}
		}
	}

	RPLModule* rpl = nullptr;
	if (RPLLoader_ProcessHeaders(moduleName, rplData, size, &rpl) == false)
	{
		delete rpl;
		return nullptr;
	}
	RPLLoader_InitModuleAllocator(rpl);
	RPLLoader_BeginCemuhookCRC(rpl);
	rpl->dataUsedBumpAllocator = !rplLoader_applicationHasMemoryControl;
	rpl->dataBumpBeforeLoad = rplLoader_currentDataAllocatorAddr;
	if (RPLLoader_LoadSections(0, rpl) == false || rpl->hasError)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Failed to load sections for module {} (rolling back allocations)", rpl->moduleName);
		RPLLoader_DestroyFailedModule(rpl);
		return nullptr;
	}
	cemuLog_log(LogType::Force, "OE349o12: loaded {} textBase={:08x} textSize={:08x} textAllocSize={:08x}", name, rpl->regionMappingBase_text.GetMPTR(), rpl->regionSize_text, rpl->textAllocatedSize);
	// OE349e: dump module text region for offline disasm (opt-in only)
	if (rplDebugDumpEnabled())
	{
		static bool oe349e_dumped = false;
		if (!oe349e_dumped && rpl->textAllocatedSize > 0x100000)
		{
			oe349e_dumped = true;
			FILE* oe349e_f = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_text.bin", "wb");
			if (oe349e_f)
			{
				fwrite(memory_getPointerFromVirtualOffset(rpl->regionMappingBase_text.GetMPTR()), 1, rpl->textAllocatedSize, oe349e_f);
				if (rpl->regionMappingBase_data && rpl->regionSize_data)
				{
					FILE* oe349e_f2 = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_data.bin", "wb");
					if (oe349e_f2)
					{
						fwrite(memory_getPointerFromVirtualOffset(rpl->regionMappingBase_data), 1, rpl->regionSize_data, oe349e_f2);
						fclose(oe349e_f2);
						cemuLog_log(LogType::Force, "OE349e: dumped data base={:08x} size={:08x}", rpl->regionMappingBase_data, rpl->regionSize_data);
					}
				}
				fclose(oe349e_f);
				cemuLog_log(LogType::Force, "OE349e: dumped text base={:08x} size={:08x} name={}", rpl->regionMappingBase_text.GetMPTR(), rpl->textAllocatedSize, name);
			}
		}
	}
	// sdata (r2/r13)
	uint32 sdataBaseAddress = rpl->fileInfo.sdataBase1; // base + 0x8000
	uint32 sdataBaseAddress2 = rpl->fileInfo.sdataBase2; // base + 0x8000
	cemuLog_log(LogType::Force, "OE349c: {} sdataBase1={:08x} sdataBase2={:08x}", name, sdataBaseAddress, sdataBaseAddress2);
	for (size_t i = 0; i < rpl->sectionTable.size(); i++)
	{
		auto& section = rpl->sectionTable[i];
		if(section.sectionSize == 0)
			continue;
		uint32 sectionFlags = section.flags;
		uint32 sectionVirtualAddress = section.virtualAddress;
		uint32 sectionSize = section.sectionSize;
		if( (sectionFlags&4) != 0 )
			continue;
		if(sdataBaseAddress == 0x00008000 && sdataBaseAddress2 == 0x00008000)
			continue; // sdata not used (this workaround is needed for Wii U Party to boot)
		// sdata 1
		if ((sdataBaseAddress - 0x8000) >= (sectionVirtualAddress) &&
			(sdataBaseAddress - 0x8000) <= (sectionVirtualAddress + sectionSize))
		{
			uint32 rplLoader_sdataAddrNew = memory_getVirtualOffsetFromPointer(rpl->sectionAddressTable[i].ptr) + (sdataBaseAddress - sectionVirtualAddress);
			rplLoader_sdataAddr = rplLoader_sdataAddrNew;
		}
		// sdata 2
		if ((sdataBaseAddress2 - 0x8000) >= (sectionVirtualAddress) &&
			(sdataBaseAddress2 - 0x8000) <= (sectionVirtualAddress + sectionSize))
		{
			rplLoader_sdata2Addr = memory_getVirtualOffsetFromPointer(rpl->sectionAddressTable[i].ptr) + (sdataBaseAddress2 - sectionVirtualAddress);
		}

	}
	// OE349c: per-section match can miss (Bayonetta2 PRJ_010.rpx sdataBase1=0x110c48a0 falls
	// outside every matched section), leaving r13=0 for all threads -> guest writes to the
	// read-only NULL page fault 90s in. Fall back to a linear translation through the data
	// mapping region, which is mathematically equivalent to the per-section formula.
	if (rplLoader_sdataAddr == MPTR_NULL && sdataBaseAddress != 0x00008000 && rpl->regionOrigAddr_data != 0)
	{
		uint32 rplLoader_sdataAddrNew = (uint32)rpl->regionMappingBase_data + (sdataBaseAddress - rpl->regionOrigAddr_data);
		rplLoader_sdataAddr = rplLoader_sdataAddrNew;
		cemuLog_log(LogType::Force, "OE349c: {} sdata fallback -> {:08x}", name, rplLoader_sdataAddr);
	}
	cemuLog_log(LogType::Force, "OE349c: {} sections={} sdataAddr={:08x} sdata2Addr={:08x}", name, (int)rpl->sectionTable.size(), rplLoader_sdataAddr, rplLoader_sdata2Addr);
	// cancel if error
	if (rpl->hasError)
	{
		cemuLog_log(LogType::Force, "RPLLoader: Unable to load RPL {} due to errors (rolling back allocations)", rpl->moduleName);
		RPLLoader_DestroyFailedModule(rpl);
		return nullptr;
	}
	// find TLS section
	uint32 tlsStartAddress = 0xFFFFFFFF;
	uint32 tlsEndAddress = 0;
	for (size_t i = 0; i < rpl->sectionTable.size(); i++)
	{
		auto& section = rpl->sectionTable[i];
		if ( ((uint32)section.flags & SHF_TLS) == 0 )
			continue;
		uint32 sectionVirtualAddress = section.virtualAddress;
		uint32 sectionSize = section.sectionSize;
		tlsStartAddress = std::min(tlsStartAddress, sectionVirtualAddress);
		tlsEndAddress = std::max(tlsEndAddress, sectionVirtualAddress+sectionSize);
	}
	if (tlsStartAddress == 0xFFFFFFFF)
	{
		tlsStartAddress = 0;
		tlsEndAddress = 0;
	}
	rpl->tlsStartAddress = tlsStartAddress;
	rpl->tlsEndAddress = tlsEndAddress;

	// add to module list
	s_rplModuleList.push_back(rpl);

	// track dependencies
	RPLLoader_incrementModuleDependencyRefs(rpl);

	// calculate relocated entrypoint
	uint32 virtualEntrypoint = rpl->rplHeader.entrypoint;
	uint32 entrypoint = 0xFFFFFFFF;
	for (size_t i = 0; i < rpl->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rpl->sectionTable[i];
		uint32 sectionStartAddr = (uint32)section.virtualAddress;
		uint32 sectionEndAddr = (uint32)section.virtualAddress + (uint32)section.sectionSize;
		if (virtualEntrypoint >= sectionStartAddr && virtualEntrypoint < sectionEndAddr)
		{
			cemu_assert_debug(entrypoint == 0xFFFFFFFF);
			entrypoint = (virtualEntrypoint - sectionStartAddr + memory_getVirtualOffsetFromPointer(rpl->sectionAddressTable[i].ptr));
		}
	}
	cemu_assert(entrypoint != 0xFFFFFFFF);
	rpl->entrypoint = entrypoint;
	return rpl;
}

void RPLLoader_FlushMemory(RPLModule* rpl)
{
	// invalidate recompiler cache
	uint32 textAllocSize = rpl->textAllocatedSize ? rpl->textAllocatedSize : rpl->regionSize_text;
	if (rpl->regionMappingBase_text)
		PPCRecompiler_invalidateRange(rpl->regionMappingBase_text.GetMPTR(), rpl->regionMappingBase_text.GetMPTR() + textAllocSize);
	for (MPTR veneerAddr : rpl->veneerAllocations)
		PPCRecompiler_invalidateRange(veneerAddr, veneerAddr + 16);
	rpl->heapTrampolineArea.forEachBlock([](void* mem, uint32 size)
	{
		MEMPTR<void> memVirtual = mem;
		PPCRecompiler_invalidateRange(memVirtual.GetMPTR(), memVirtual.GetMPTR() + size);
	});
}

// resolve relocs and imports of all modules. Or resolve exports
bool RPLLoader_LinkSingleModule(RPLModule* rplLoaderContext, bool resolveOnlyExports)
{
	// setup shared import tracking
	std::vector<RPLSharedImportTracking> sharedImportTracking;
	sharedImportTracking.resize(rplLoaderContext->sectionTable.size() - 2);
	memset(sharedImportTracking.data(), 0, sizeof(RPLSharedImportTracking) * sharedImportTracking.size());

	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		auto& section = rplLoaderContext->sectionTable[i];
		if( section.type != (uint32be)SHT_RPL_IMPORTS )
			continue;
		cemu_assert(section.sectionSize >= 9);
		char* libName = (char*)((uint8*)rplLoaderContext->sectionAddressTable[i].ptr + 8);
		// make module name
		std::string importModuleName = _RPLLoader_ExtractModuleNameFromPath(libName);
		bool foundModule = false;
		for (auto& module : s_rplModuleList)
		{
			if (module->moduleName == importModuleName)
			{
				sharedImportTracking[i].rplLoaderContext = module;
				memset(sharedImportTracking[i].modulename, 0, sizeof(sharedImportTracking[i].modulename));
				strcpy_s(sharedImportTracking[i].modulename, importModuleName.c_str());
				foundModule = true;
				break;
			}
		}
		if( foundModule )
			continue;
		// if not found, we assume it's a HLE lib
		sharedImportTracking[i].rplLoaderContext = HLE_MODULE_PTR;
		sharedImportTracking[i].exportSection = nullptr;
		strcpy_s(sharedImportTracking[i].modulename, libName);
	}

	bool handleRelocsOk;
	if (resolveOnlyExports)
		handleRelocsOk = RPLLoader_HandleRelocs(rplLoaderContext, sharedImportTracking, 2);
	else
		handleRelocsOk = RPLLoader_HandleRelocs(rplLoaderContext, sharedImportTracking, 0);
	if (!handleRelocsOk)
	{
		rplLoaderContext->hasError = true;
		cemuLog_log(LogType::Force, "RPL-Loader: Module {} failed to link (resolveOnlyExports={})", rplLoaderContext->moduleName, resolveOnlyExports ? 1 : 0);
		return false;
	}

	RPLLoader_FlushMemory(rplLoaderContext);
	if (resolveOnlyExports)
	{
		if (rplDebugDumpEnabled())
		{
			uint32 dumpBase = rplLoaderContext->regionMappingBase_text.GetMPTR() + (uint32)rplLoaderContext->fileInfo.trampolineAdjustment;
			uint32 dumpSize = std::min<uint32>(rplLoaderContext->textAllocatedSize, 0x1712B70);
			cemuLog_log(LogType::Force, "OE349g: dump after-link base={:08x} size={:08x}", dumpBase, dumpSize);
			FILE* f = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/dump_after_link.bin", "wb");
			if (f) { fwrite(memory_getPointerFromVirtualOffset(dumpBase), 1, dumpSize, f); fclose(f); }
		}
	}
	return true;
}

void RPLLoader_LoadSectionDebugSymbols(RPLModule* rplLoaderContext, RPLFileSectionEntry* section, int symtabSectionIndex)
{
	uint32 sectionSize = section->sectionSize;
	uint32 symbolEntrySize = section->symbolEntrySize;
	if (symbolEntrySize == 0)
		symbolEntrySize = 0x10;
	cemu_assert(symbolEntrySize == 0x10);
	cemu_assert((sectionSize % symbolEntrySize) == 0);
	uint32 symbolCount = sectionSize / symbolEntrySize;
	cemu_assert(symbolCount >= 2);

	uint8* symtabData = (uint8*)rplLoaderContext->sectionAddressTable[symtabSectionIndex].ptr;

	uint32 strtabSectionIndex = section->symtabSectionIndex;
	uint8* strtabData = (uint8*)rplLoaderContext->sectionAddressTable[strtabSectionIndex].ptr;

	for (uint32 i = 0; i < symbolCount; i++)
	{
		RPLFileSymtabEntry* sym = (RPLFileSymtabEntry*)(symtabData + i * symbolEntrySize);

		uint16 symSectionIndex = sym->sectionIndex;
		if (symSectionIndex == 0 || symSectionIndex >= rplLoaderContext->sectionTable.size())
			continue;
		void* symbolSectionAddress = rplLoaderContext->sectionAddressTable[symSectionIndex].ptr;
		if (symbolSectionAddress == nullptr)
			continue;
		RPLFileSectionEntry& symbolSection = rplLoaderContext->sectionTable[symSectionIndex];
		if(symbolSection.type == SHT_RPL_EXPORTS || symbolSection.type == SHT_RPL_IMPORTS)
			continue; // exports and imports are handled separately
		if ((symbolSection.flags & SHF_EXECUTE) == 0)
			continue;

		uint32 symbolOffset = sym->symbolAddress - symbolSection.virtualAddress;

		uint32 nameOffset = sym->ukn00;
		if (nameOffset > 0)
		{
			char* symbolName = (char*)strtabData + nameOffset;
			uint8 symbolType = sym->info & 0xF;
			uint8 symbolBinding = sym->info >> 4;
			if (symbolType == 2 && symbolBinding <= 2)
			{
				rplSymbolStorage_store(rplLoaderContext->moduleName.c_str(), symbolName, sym->symbolAddress);
			}
		}
	}
}

void RPLLoader_LoadDebugSymbols(RPLModule* rplLoaderContext)
{
	for (size_t i = 0; i < rplLoaderContext->sectionTable.size(); i++)
	{
		RPLFileSectionEntry& section = rplLoaderContext->sectionTable[i];
		uint32 sectionType = section.type;
		if (sectionType != SHT_SYMTAB)
			continue;
		RPLLoader_LoadSectionDebugSymbols(rplLoaderContext, &section, i);
	}
}

void RPLLoader_UnloadModule(RPLDependency* rplDependency, bool skipPPCCalls)
{
	/*
	  A note:
	  Mario Party 10's mg0408.rpl (minigame Spike Ball Scramble) has a bug where it keeps running code (function 0x02086BCC for example) after RPL unload
	  It seems to rely on the RPL loader not zeroing released memory
	*/

	if (rplDependency->rplHLEModule)
	{
		cemu_assert_debug(!rplDependency->rplLoaderContext);
		// HLE module unload logic is handled by parent functions for now
		return;
	}
	RPLModule* rpl = rplDependency->rplLoaderContext;
	// decrease reference counters of all dependencies
	RPLLoader_decrementModuleDependencyRefs(rpl);
	// save module config for this module in the debugger
	g_debuggerDispatcher.NotifyModuleUnloaded(rpl);
	// call rpl_entry with reason unload
	if (!skipPPCCalls)
	{
		cemu_assert_debug(PPCInterpreter_getCurrentInstance()); // must be running on a CPU emulation thread
		if (rpl->entrypoint)
		{
			PPCCoreCallback(rpl->entrypoint, rplDependency->coreinitHandle, 2); // 2 -> unload
		}
	}
	// release on-demand REL24 veneers (allocated from the same code arena as module text)
	{
		std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
		for (MPTR veneerAddr : rpl->veneerAllocations)
		{
			// remove debugger jump-proxy symbols created for this veneer, otherwise
			// repeated load/unload cycles grow rplSymbolStorage without bound
			rplSymbolStorage_removeRange(veneerAddr, 16);
			if (veneerAddr >= MEMORY_CODEAREA_ADDR && (uint64)veneerAddr + 16 <= (uint64)MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE)
				rplLoaderHeap_codeArea2.free(memory_getPointerFromVirtualOffset(veneerAddr));
		}
		rpl->veneerAllocations.clear();
		rpl->trampolineMap.clear();
		// release memory
		if (rpl->regionMappingBase_text)
		{
			rplLoaderHeap_codeArea2.free(rpl->regionMappingBase_text.GetPtr());
			rpl->regionMappingBase_text = nullptr;
		}
		rpl->textAllocatedSize = 0;
		rpl->heapTrampolineArea.releaseAll();
	}

	// for some reason freeing the data allocations causes a crash in MP10 on boot
	if (!skipPPCCalls)
	{
		RPLLoader_FreeData(rpl, MEMPTR<void>(rpl->regionMappingBase_data).GetPtr());
		rpl->regionMappingBase_data = 0;
		RPLLoader_FreeData(rpl, MEMPTR<void>(rpl->regionMappingBase_loaderInfo).GetPtr());
		rpl->regionMappingBase_loaderInfo = 0;
	}

	// unload temp region
	if (rpl->tempRegionPtr)
	{
		RPLLoader_FreeWorkarea(rpl->tempRegionPtr);
		rpl->tempRegionPtr = nullptr;
		rpl->tempRegionAllocSize = 0;
	}

	// remove from rpl module list
	std::erase(s_rplModuleList, rpl);

	delete rpl;
}

void RPLLoader_FixModuleTLSIndex(RPLModule* rplLoaderContext)
{
	sint16 tlsModuleIndex = -1;
	for (auto& dep : s_rplDependencyList)
	{
		if (rplLoaderContext->moduleName == dep->moduleName)
		{
			tlsModuleIndex = dep->tlsModuleIndex;
			break;
		}
	}
	cemu_assert(tlsModuleIndex != -1);
	rplLoaderContext->fileInfo.tlsModuleIndex = tlsModuleIndex;
}

bool RPLLoader_Link()
{
	bool allOk = true;
	// A dependency whose RPL file exists but failed to parse/load is a hard link error.
	// Missing files remain eligible for the existing HLE fallback (e.g. vpadbase.rpl).
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->loadFailed)
		{
			cemuLog_log(LogType::Force, "RPL-Loader: dependency {} failed to load (file present but unloadable), Link fail-closed", dep->moduleName);
			allOk = false;
		}
	}
	// calculate TLS index
	for (auto& module : s_rplModuleList)
	{
		if (module->hasError)
		{
			allOk = false;
			continue;
		}
		if (module->isLinked)
			continue;
		RPLLoader_FixModuleTLSIndex(module);
	}
	// resolve relocs
	for (auto& module : s_rplModuleList)
	{
		if(module->isLinked || module->hasError)
			continue;
		if (!RPLLoader_LinkSingleModule(module, false))
		{
			module->hasError = true;
			allOk = false;
		}
	}
	// resolve imports and load debug symbols
	for (auto& module : s_rplModuleList)
	{
		if (module->isLinked || module->hasError)
			continue;
		if (!RPLLoader_LinkSingleModule(module, true))
		{
			module->hasError = true;
			allOk = false;
			continue; // leave unlinked and errored; never expose a half-linked module
		}
		RPLLoader_LoadDebugSymbols(module);
		module->isLinked = true; // mark as linked
		GraphicPack2::NotifyModuleLoaded(module);
		g_debuggerDispatcher.NotifyModuleLoaded(module);
	}
	// OE349o5: post-link baseline dump (FD TBL / FD DESC / allocator ctrl) - mh3g_cafe only
	{
		bool oe349o5IsMh3g = false;
		for (auto* oe349o5Mod : s_rplModuleList)
		{
			if (oe349o5Mod->moduleName == "mh3g_cafe")
			{
				oe349o5IsMh3g = true;
				break;
			}
		}
		if (oe349o5IsMh3g)
		{
			struct Oe349o5Region { uint32 va; const char* tag; uint32 bytes; };
			const Oe349o5Region oe349o5Regions[] = {
				{ 0x1033dbc0, "FDTBL", 0x100 },
				{ 0x1033b884, "FDDESC", 0x40 },
				{ 0x1033b69c, "CTRL", 0x80 },
			};
			for (const auto& oe349o5Region : oe349o5Regions)
			{
				for (uint32 oe349o5Off = 0; oe349o5Off < oe349o5Region.bytes; oe349o5Off += 32)
				{
					char oe349o5Line[256];
					int oe349o5Pos = snprintf(oe349o5Line, sizeof(oe349o5Line), "OE349o5: %s +%03x:", oe349o5Region.tag, oe349o5Off);
					const uint32* oe349o5Ptr = (const uint32*)(memory_getPointerFromVirtualOffset(oe349o5Region.va + oe349o5Off));
					for (uint32 oe349o5I = 0; oe349o5I < 8; oe349o5I++)
					{
						uint32 oe349o5V = oe349o5Ptr[oe349o5I];
						oe349o5Pos += snprintf(oe349o5Line + oe349o5Pos, sizeof(oe349o5Line) - oe349o5Pos, " %08x", oe349o5V);
					}
					cemuLog_log(LogType::Force, "{}", oe349o5Line);
				}
			}
			cemuLog_log(LogType::Force, "OE349o5: post-link baseline dump done");
		}
	}
	// return whether every loaded module is fully linked
	for (auto& module : s_rplModuleList)
	{
		if (module->hasError || !module->isLinked)
		{
			allOk = false;
			break;
		}
	}
	return allOk;
}

uint32 RPLLoader_GetModuleEntrypoint(RPLModule* rplLoaderContext)
{
	return rplLoaderContext->entrypoint;
}

// takes a module name without extension, returns true if the RPL module is a known Cafe OS module
bool RPLLoader_IsKnownCafeOSModule(std::string_view name)
{
	static std::unordered_set<std::string> s_systemModules556 = {
			"avm","camera","coreinit","dc","dmae","drmapp","erreula",
			"gx2","h264","lzma920","mic","nfc","nio_prof","nlibcurl",
			"nlibnss","nlibnss2","nn_ac","nn_acp","nn_act","nn_aoc","nn_boss",
			"nn_ccr","nn_cmpt","nn_dlp","nn_ec","nn_fp","nn_hai","nn_hpad",
			"nn_idbe","nn_ndm","nn_nets2","nn_nfp","nn_nim","nn_olv","nn_pdm",
			"nn_save","nn_sl","nn_spm","nn_temp","nn_uds","nn_vctl","nsysccr",
			"nsyshid","nsyskbd","nsysnet","nsysuhs","nsysuvd","ntag","padscore",
			"proc_ui","sndcore2","snduser2","snd_core","snd_user","swkbd","sysapp",
			"tcl","tve","uac","uac_rpl","usb_mic","uvc","uvd","vpad","vpadbase",
			"zlib125"};
	std::string nameLower{name};
	std::transform(nameLower.begin(), nameLower.end(), nameLower.begin(), _ansiToLower);
	return s_systemModules556.contains(nameLower);
}

COSModule* RPLLoader_GetHLECafeOSModule(std::string_view moduleName)
{
	std::span<COSModule*> cosModules = GetCOSModules();
	for (auto& module : cosModules)
	{
		if (module->GetName() == moduleName)
			return module;
	}
	return nullptr;
}

bool RPLLoader_CanUseNativeSwkbd()
{
	bool hasSwkbdPack = fsc_doesFileExist("vol/storage_mlc01/sys/title/0005001b/1004f000/content/00/swkbd/swkbd.pack");
	return hasSwkbdPack;
}

bool RPLLoader_CanUseNativeErrEula()
{
	bool hasErrEulaPack = fsc_doesFileExist("vol/storage_mlc01/sys/title/0005001b/10051000/content/00/erreula/erreula.pack");
	return hasErrEulaPack;
}

// increment reference counter for module
void RPLLoader_AddDependency(std::string_view name, bool isMainExecutable)
{
	cemuLog_log(LogType::Force, "OE349o48b: AddDependency '{}'", std::string(name).c_str());
	cemu_assert(!name.empty());
	std::string moduleName = _RPLLoader_ExtractModuleNameFromPath(name);
	// check if dependency already exists
	for (auto& dep : s_rplDependencyList)
	{
		if (moduleName == dep->moduleName)
		{
			dep->referenceCount++;
			return;
		}
	}
	// add new entry
	RPLDependency* newDependency = new RPLDependency();
	newDependency->isMainExecutable = isMainExecutable;
	newDependency->moduleName = moduleName;
	newDependency->referenceCount = 1;
	newDependency->coreinitHandle = rplLoader_currentHandleCounter;
	newDependency->tlsModuleIndex = rplLoader_currentTlsModuleIndex;
	newDependency->isCafeOSModule = RPLLoader_IsKnownCafeOSModule(moduleName);
	rplLoader_currentTlsModuleIndex++; // todo - delay handle and tls allocation until the module is actually loaded. It may not exist
	rplLoader_currentHandleCounter++;
	if (rplLoader_currentTlsModuleIndex == 0x7FFF)
		cemuLog_log(LogType::Force, "RPLLoader: Exhausted TLS module indices pool");
	if (moduleName.size() >= RPL_MODULE_PATH_LENGTH)
		cemuLog_log(LogType::Force, "RPLLoader_AddDependency(): RPL module name too long \"{}\"", moduleName);
	std::string fileName = moduleName;
	fileName.append(isMainExecutable ? ".rpx" : ".rpl");
	// load order:
	// 1) cafeLibs (Cemu specific)
	// 2) SLC /vol/system/title/00050010/1000400a/code (Cemu HLE modules)
	// 3) The game's code directory
	// note: Some games ship with copies of system RPLs which are never actually loaded since the SLC lookup takes precedence (Example games include MH3G which has erreula.rpl and swkbd.rpl, Disney Epic Mickey 2 which comes with erreula.rpl)
	const auto cafeLibsFilePath = ActiveSettings::GetUserDataPath("cafeLibs/{}", fileName);
	std::error_code ec;
	bool rplExistsInCafeLibs = fs::exists(cafeLibsFilePath, ec) && ActiveSettings::LoadSharedLibrariesEnabled(); // load from cafeLibs only if the option is enabled
	bool isBlacklisted = false;
	if (rplExistsInCafeLibs)
	{
		if (newDependency->moduleName == "swkbd" && !RPLLoader_CanUseNativeSwkbd())
			isBlacklisted = true;
		if (newDependency->moduleName == "erreula" && !RPLLoader_CanUseNativeErrEula())
			isBlacklisted = true;
	}
	if (isBlacklisted)
		cemuLog_log(LogType::Force, "Game tried to load {}.rpl from cafeLibs/ but the necessary MLC data files are not present. Using Cemu's implementation instead", moduleName);
	if (!rplExistsInCafeLibs || isBlacklisted)
		newDependency->rplHLEModule = RPLLoader_GetHLECafeOSModule(moduleName);
	cemuLog_log(LogType::Force, "RPL dependency {} (known={}, cafeLibs={}, hle={})", moduleName, newDependency->isCafeOSModule, rplExistsInCafeLibs, newDependency->rplHLEModule != nullptr);
	s_rplDependencyList.push_back(newDependency);
}

// decrement reference counter for dependency by module path
void RPLLoader_RemoveDependency(std::string_view name)
{
	cemu_assert_debug(!name.empty());
	if (name.empty())
		return;
	std::string moduleName = _RPLLoader_ExtractModuleNameFromPath(name);
	// find dependency and decrement ref count
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->moduleName == moduleName)
		{
			dep->referenceCount--;
			return;
		}
	}
}

bool RPLLoader_HasDependency(std::string_view name)
{
	if (name.empty())
		return false;
	std::string moduleName = _RPLLoader_ExtractModuleNameFromPath(name);
	for (const auto& dep : s_rplDependencyList)
	{
		if (dep->moduleName == moduleName)
			return true;
	}
	return false;
}

// decrement reference counter for dependency by module handle
void RPLLoader_RemoveDependency(uint32 handle)
{
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->coreinitHandle == handle)
		{
			cemu_assert_debug(dep->referenceCount != 0);
			if(dep->referenceCount > 0)
				dep->referenceCount--;
			return;
		}
	}
}

RPLDependency* RPLLoader_GetDependencyByRPLModule(RPLModule* rpl)
{
	cemu_assert_debug(rpl);
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->rplLoaderContext == rpl)
			return dep;
	}
	cemu_assert_suspicious(); // should never happen. Modules get loaded via dependency tracking so a dependency entry needs to exist
	return nullptr;
}

uint32 RPLLoader_GetHandleByModuleName(const char* name)
{
	std::string moduleName = _RPLLoader_ExtractModuleNameFromPath(name);
	// search for existing dependency
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->moduleName == moduleName)
		{
			cemu_assert_debug(dep->loadAttempted);
			if (!dep->isCafeOSModule && !dep->rplLoaderContext)
				return RPL_INVALID_HANDLE; // module not found
			if (dep->rplLoaderContext && dep->rplLoaderContext->hasError)
				return RPL_INVALID_HANDLE; // failed module must not be handed out as usable
			return dep->coreinitHandle;
		}
	}
	return RPL_INVALID_HANDLE;
}

const std::string RPLLoader_GetModuleNameByHandle(uint32 handle)
{
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->coreinitHandle == handle)
			return dep->moduleName;
	}
	return "";
}

uint32 RPLLoader_GetMaxTLSModuleIndex()
{
	return rplLoader_currentTlsModuleIndex - 1;
}

bool RPLLoader_GetTLSDataByTLSIndex(sint16 tlsModuleIndex, uint8** tlsData, sint32* tlsSize)
{
	RPLModule* rplLoaderContext = nullptr;
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->tlsModuleIndex == tlsModuleIndex)
		{
			rplLoaderContext = dep->rplLoaderContext;
			break;
		}
	}
	if (rplLoaderContext == nullptr)
		return false;
	cemu_assert(rplLoaderContext->tlsStartAddress != 0);
	uint32 tlsDataSize = rplLoaderContext->tlsEndAddress - rplLoaderContext->tlsStartAddress;
	cemu_assert_debug(tlsDataSize < 0x10000); // check for suspiciously large TLS area
	*tlsData = (uint8*)memory_getPointerFromVirtualOffset(rplLoaderContext->tlsStartAddress);
	*tlsSize = tlsDataSize;
	return true;
}

bool RPLLoader_LoadFromVirtualPath(RPLDependency* dependency, std::string_view filePath)
{
	uint32 rplSize = 0;
	uint8* rplData = fsc_extractFile(std::string(filePath).c_str(), &rplSize);
	if (rplData)
	{
		cemuLog_logDebug(LogType::Force, "Loading: {}", filePath);
		dependency->rplLoaderContext = RPLLoader_LoadFromMemory(rplData, rplSize, filePath);
		free(rplData);
		if (dependency->rplLoaderContext == nullptr)
			dependency->loadFailed = true;
		return dependency->rplLoaderContext != nullptr;
	}
	return false;
}

std::span<COSModule*> GetCOSModules();

void RPLLoader_LoadDependency(RPLDependency* dependency)
{
	// if its a HLE module then notify that it has been mapped
	if (dependency->rplHLEModule)
	{
		cemuLog_log(LogType::Force, "OE349o12: HLE mapped {} (deps={})", dependency->moduleName, dependency->rplHLEModule->GetDependencies().size());
		dependency->rplHLEModule->RPLMapped();
		// load chained dependencies
		// this is necessary for something like HLE GX2.rpl which uses TCL.rpl functions
		auto depList = dependency->rplHLEModule->GetDependencies();
		for (const auto& dep : depList)
			RPLLoader_AddDependency(dep);
		return;
	}
	// check if module is already loaded
	for (auto& module : s_rplModuleList)
	{
		if (module->moduleName != dependency->moduleName)
			continue;
		dependency->rplLoaderContext = module;
		return;
	}
	// attempt to load RPLs from Cemu's /cafeLibs/ directory first
	std::string rplFilename = dependency->moduleName;
	rplFilename.append(dependency->isMainExecutable ? ".rpx" : ".rpl");
	if (ActiveSettings::LoadSharedLibrariesEnabled() && !dependency->isMainExecutable)
	{
		const auto cafeLibsFilePath = ActiveSettings::GetUserDataPath("cafeLibs/{}", rplFilename);
		auto fileData = FileStream::LoadIntoMemory(cafeLibsFilePath);
		if (fileData)
		{
			cemuLog_log(LogType::Force, "Loading RPL: /cafeLibs/{}", rplFilename);
			dependency->rplLoaderContext = RPLLoader_LoadFromMemory(fileData->data(), fileData->size(), rplFilename);
			if (dependency->rplLoaderContext == nullptr)
			{
				dependency->loadFailed = true;
				cemuLog_log(LogType::Force, "RPL-Loader: existing cafeLibs file {} failed to parse/load (fail-closed)", rplFilename);
			}
			return;
		}
	}
	// attempt to load rpl from code directory of current title
	std::string rplPath = "/internal/current_title/code/";
	rplPath.append(rplFilename);
	if (RPLLoader_LoadFromVirtualPath(dependency, rplPath))
		return;
	cemuLog_log(LogType::Force, "OE349o12: FAILED to load dependency {}", rplFilename);
}

// loads and unloads modules based on the current dependency list
void RPLLoader_UpdateDependencies()
{
	bool repeat = true;
	while (repeat)
	{
		repeat = false;
		for(auto idx = 0; idx<s_rplDependencyList.size(); )
		{
			auto dependency = s_rplDependencyList[idx];
			// debug_printf("DEP 0x%02x %s\n", dependency->referenceCount, dependency->modulename);
			if(dependency->referenceCount == 0)
			{
				// unload RPLs
				// todo - should we let HLE modules know if they are being unloaded?
				if (dependency->rplLoaderContext)
				{
					RPLLoader_UnloadModule(dependency, false);
					dependency->rplLoaderContext = nullptr;
				}
				else if (dependency->rplHLEModule)
				{
					dependency->rplHLEModule->rpl_entry(dependency->coreinitHandle, coreinit::RplEntryReason::Unloaded);
					dependency->rplHLEModule->RPLUnmapped();
					// untrack chained dependencies
					auto depList = dependency->rplHLEModule->GetDependencies();
					for (const auto& dep : depList)
						RPLLoader_RemoveDependency(dep);
				}
				// remove from dependency list
				s_rplDependencyList.erase(s_rplDependencyList.begin()+idx);
				delete dependency;
				idx--;
				repeat = true; // unload can effect reference count of other dependencies
				break;
			}
			else if (!dependency->loadAttempted)
			{
				// load
				dependency->loadAttempted = true;
				RPLLoader_LoadDependency(dependency);
				repeat = true;
				idx++;
				break;
			}
			idx++;
		}
	}
	(void)RPLLoader_Link();
}

void RPLLoader_LoadCoreinit()
{
	RPLLoader_AddDependency("coreinit");
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->moduleName == "coreinit")
		{
			dep->loadAttempted = true;
			RPLLoader_LoadDependency(dep);
			return;
		}
	}
	cemu_assert_suspicious();
}

void RPLLoader_SetMainModule(RPLModule* rplLoaderContext)
{
	rplLoaderContext->entrypointCalled = true;
	rplLoader_mainModule = rplLoaderContext;
}

uint32 RPLLoader_GetMainModuleHandle()
{
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->rplLoaderContext == rplLoader_mainModule)
		{
			return dep->coreinitHandle;
		}
	}
	cemu_assert(false);
	return 0;
}

RPLModule* RPLLoader_FindModuleByCodeAddr(uint32 addr)
{
	for (auto& module : s_rplModuleList)
	{
		uint32 startAddr = module->regionMappingBase_text.GetMPTR();
		uint32 endAddr = module->regionMappingBase_text.GetMPTR() + module->regionSize_text;
		if (addr >= startAddr && addr < endAddr)
			return module;
	}
	return nullptr;
}

RPLModule* RPLLoader_FindModuleByDataAddr(uint32 addr)
{
	for (auto& module : s_rplModuleList)
	{
		// data
		uint32 startAddr = module->regionMappingBase_data;
		uint32 endAddr = module->regionMappingBase_data + module->regionSize_data;
		if (addr >= startAddr && addr < endAddr)
			return module;
		// loaderinfo
		startAddr = module->regionMappingBase_loaderInfo;
		endAddr = module->regionMappingBase_loaderInfo + module->regionSize_loaderInfo;
		if (addr >= startAddr && addr < endAddr)
			return module;
	}
	return nullptr;
}

RPLModule* RPLLoader_FindModuleByName(std::string moduleName)
{
	for (auto& module : s_rplModuleList)
	{
		if (module->moduleName == moduleName) return module;
	}
	return nullptr;
}

void RPLLoader_CallEntrypoints()
{
	cemuLog_log(LogType::Force, "OE349o48b: CallEntrypoints enter (modules=%d hleDeps=%d)", (int)s_rplModuleList.size(), (int)s_rplDependencyList.size());
	// for HLE modules we need to check the dependency list
	for (auto& dependency : s_rplDependencyList)
	{
		if (!dependency->rplHLEModule)
			continue;
		if (dependency->hleEntrypointCalled)
			continue;
		dependency->rplHLEModule->rpl_entry(dependency->coreinitHandle, coreinit::RplEntryReason::Loaded);
		dependency->hleEntrypointCalled = true;
	}
	// iterate loaded RPL modules
	for (size_t i = 0; i < s_rplModuleList.size(); i++)
	{
		RPLModule* module = s_rplModuleList[i];
		if (module->entrypointCalled || module->hasError || !module->isLinked)
			continue;
		uint32 moduleHandle = RPLLoader_GetHandleByModuleName(module->moduleName.c_str());
		MPTR entryPoint = RPLLoader_GetModuleEntrypoint(module);
		cemuLog_log(LogType::Force, "OE349o48b: call RPL entry '{}' ep=0x{:08x}", module->moduleName.c_str(), (uint32)entryPoint);
		PPCCoreCallback(entryPoint, moduleHandle, 1); // 1 -> load, 2 -> unload
		module->entrypointCalled = true;
	}
}

// calls the entrypoint of coreinit and marks it as called so that RPLLoader_CallEntrypoints() wont call it again later
void RPLLoader_CallCoreinitEntrypoint()
{
	// for HLE modules we need to check the dependency list
	for (auto& dependency : s_rplDependencyList)
	{
		if (dependency->moduleName != "coreinit")
			continue;
		if (!dependency->rplHLEModule)
			continue;
		if (dependency->hleEntrypointCalled)
			continue;
		dependency->rplHLEModule->rpl_entry(dependency->coreinitHandle, coreinit::RplEntryReason::Loaded);
		dependency->hleEntrypointCalled = true;
		return;
	}
	cemu_assert_unimplemented(); // coreinit.rpl present in cafelibs? We currently do not support native coreinit and no thread context exists yet to do a PPC call
}

void RPLLoader_NotifyControlPassedToApplication()
{
	rplLoader_applicationHasMemoryControl = true;
}

uint32 RPLLoader_FindModuleOrHLEExport(uint32 moduleHandle, bool isData, const char* exportName)
{
	// find dependency from handle
	RPLModule* rplLoaderContext = nullptr;
	RPLDependency* dependency = nullptr;
	for (auto& dep : s_rplDependencyList)
	{
		if (dep->coreinitHandle == moduleHandle)
		{
			rplLoaderContext = dep->rplLoaderContext;
			dependency = dep;
			break;
		}
	}

	uint32 exportResult = 0;
	if (rplLoaderContext)
	{
		exportResult = RPLLoader_FindModuleExport(rplLoaderContext, isData, exportName);
	}
	else
	{
		// attempt to find HLE export
		if (isData)
		{
			MPTR weakExportAddr = osLib_getPointer(dependency->moduleName.c_str(), exportName);
			cemu_assert_debug(weakExportAddr != 0xFFFFFFFF);
			exportResult = weakExportAddr;
		}
		else
		{
			exportResult = rpl_mapHLEImport(rplLoaderContext, dependency->moduleName.c_str(), exportName, true);
		}
	}

	return exportResult;
}

uint32 RPLLoader_GetSDA1Base()
{
	cemu_assert(!s_rplModuleList.empty()); // this should not be called before the main executable was loaded
	return rplLoader_sdataAddr;
}

uint32 RPLLoader_GetSDA2Base()
{
	cemu_assert(!s_rplModuleList.empty());
	return rplLoader_sdata2Addr;
}

std::span<RPLModule*> RPLLoader_GetModuleList()
{
	return s_rplModuleList;
}

RPLModule* RPLLoader_GetModuleByName(std::string_view name) 
{
	std::string normalizedName = _RPLLoader_ExtractModuleNameFromPath(name);
	for (auto& module : s_rplModuleList)
	{
		if (module->moduleName == normalizedName)
		{
			if (module->hasError)
				return nullptr;
			return module;
		}
	}
	return nullptr;
}

template<typename TAddr, typename TSize>
class SimpleHeap
{
	struct allocEntry_t
	{
		TAddr start;
		TAddr end;
		allocEntry_t(TAddr start, TAddr end) : start(start), end(end) {};
	};

public:
	SimpleHeap(TAddr baseAddress, TSize size) : m_base(baseAddress), m_size(size)
	{

	}

	TAddr alloc(TSize size, TSize alignment)
	{
		cemu_assert_debug(alignment != 0);
		TAddr allocBase = m_base;
		allocBase = (allocBase + alignment - 1)&~(alignment-1);
		while (true)
		{
			bool hasCollision = false;
			for (auto& itr : list_allocatedEntries)
			{
				if (allocBase < itr.end && (allocBase + size) >= itr.start)
				{
					allocBase = itr.end;
					allocBase = (allocBase + alignment - 1)&~(alignment - 1);
					hasCollision = true;
					break;
				}
			}
			if(hasCollision == false)
				break;
		}
		if ((allocBase + size) > (m_base + m_size))
			return 0;
		list_allocatedEntries.emplace_back(allocBase, allocBase + size);
		return allocBase;
	}

	void free(TAddr addr)
	{
		for (sint32 i = 0; i < list_allocatedEntries.size(); i++)
		{
			if (list_allocatedEntries[i].start == addr)
			{
				list_allocatedEntries.erase(list_allocatedEntries.begin() + i);
				return;
			}
		}
		cemu_assert(false);
		return;
	}

private:
	TAddr  m_base;
	TSize  m_size;
	std::vector<allocEntry_t> list_allocatedEntries;
};

SimpleHeap<uint32, uint32> heapCodeCaveArea(MEMORY_CODECAVEAREA_ADDR, MEMORY_CODECAVEAREA_SIZE);

MEMPTR<void> RPLLoader_AllocateCodeCaveMem(uint32 alignment, uint32 size)
{
	uint32 addr = heapCodeCaveArea.alloc(size, std::min<uint32>(alignment, 256));
	return MEMPTR<void>{addr};
}

// Allocate graphic-pack code cave memory in the code arena within reach of nearAddr.
// A single fixed cave address cannot be reached by relative branches from large modules
// (the text arena spans >64MiB), so place the cave next to the patched module instead.
MEMPTR<void> RPLLoader_AllocateCodeCaveMemNear(MPTR nearAddr, uint32 alignment, uint32 size)
{
	if (size == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0)
		return MEMPTR<void>{};
	std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
	uint32 targetOffset;
	if (nearAddr <= MEMORY_CODEAREA_ADDR)
		targetOffset = 0;
	else if (nearAddr >= MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE)
		targetOffset = MEMORY_CODEAREA_SIZE;
	else
		targetOffset = nearAddr - MEMORY_CODEAREA_ADDR;
	// Stay a little inside the architectural +/-32MiB S26 window so the cave itself
	// (size bytes) can also be reached by a relative branch from the patch site.
	uint32 maxDistance = 0x01FFF000;
	if (size > maxDistance)
		return MEMPTR<void>{};
	uint32 window = maxDistance - size;
	void* ptr = rplLoaderHeap_codeArea2.allocNear(targetOffset, window, size, alignment);
	if (!ptr)
		return MEMPTR<void>{};
	MPTR addr = memory_getVirtualOffsetFromPointer(ptr);
	rplLoader_maxCodeAddress = std::max(rplLoader_maxCodeAddress, addr + size);
	PPCRecompiler_allocateRange(addr, size);
	return MEMPTR<void>{addr};
}

void RPLLoader_ReleaseCodeCaveMem(MEMPTR<void> addr)
{
	if (!addr)
		return;
	MPTR mptr = addr.GetMPTR();
	if (mptr >= MEMORY_CODEAREA_ADDR && mptr < MEMORY_CODEAREA_ADDR + MEMORY_CODEAREA_SIZE)
	{
		std::lock_guard<std::recursive_mutex> arenaLock(g_rplArenaMutex);
		rplLoaderHeap_codeArea2.free(addr.GetPtr());
		return;
	}
	heapCodeCaveArea.free(mptr);
}

void RPLLoader_UnloadAll()
{
	// unload all RPL modules
	while (s_rplModuleList.size() > 0)
	{
		RPLDependency* dep = RPLLoader_GetDependencyByRPLModule(s_rplModuleList[0]);
		RPLLoader_UnloadModule(dep, true);
	}
	// notify every remaining HLE module its unloaded and unmapped
	// and do it in reverse order so that coreinit comes last
	RPLLoader_RemoveDependency("coreinit"); // undo manual ref count from RPLLoader_LoadCoreinit()
	for (sint32 i = (sint32)s_rplDependencyList.size()-1; i>=0; i--)
	{
		RPLDependency* dependency = s_rplDependencyList[i];
		cemu_assert_debug(dependency->referenceCount >= 0); // sanity check for ref count
		if (!dependency->rplHLEModule)
			continue;
		if (dependency->hleEntrypointCalled) // this can be false if Cemu is exited right after adding dependencies and before they are actually called
			dependency->rplHLEModule->rpl_entry(dependency->coreinitHandle, coreinit::RplEntryReason::Unloaded);
		dependency->rplHLEModule->RPLUnmapped();
	}
	for (auto* dependency : s_rplDependencyList)
		delete dependency;
	s_rplDependencyList.clear();
	// unload all remaining symbols
	rplSymbolStorage_unloadAll();
	// free all code imports
	g_heapTrampolineArea.releaseAll();
	list_mappedFunctionImports.clear();
	g_map_callableExports.clear();
	rplLoader_applicationHasMemoryControl = false;
	rplLoader_maxCodeAddress = 0;
	rplLoader_currentDataAllocatorAddr = 0x10000000;
	rplLoader_currentTLSModuleIndex = 1;
	rplLoader_sdataAddr = MPTR_NULL;
	rplLoader_sdata2Addr = MPTR_NULL;
	rplLoader_mainModule = nullptr;
}
