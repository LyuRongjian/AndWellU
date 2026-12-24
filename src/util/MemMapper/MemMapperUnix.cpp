#include "util/MemMapper/MemMapper.h"

#include <unistd.h>
#include <sys/mman.h>
#include <stdint.h>

extern "C" int WyLazyWatch_IsProcessEnabled();
extern "C" void WyLazyWatch_BeginMappingChange(uint64_t hostPtr, uint64_t size);
extern "C" void WyLazyWatch_EndMappingChange(uint64_t hostPtr, uint64_t size, int ok);
extern "C" void WyLazyWatch_NoteRangePermission(uint64_t hostPtr, uint64_t size, int writable);

namespace MemMapper
{
	const size_t sPageSize{ []()
		{
		return (size_t)getpagesize();
		}()
	};

	size_t GetPageSize()
	{
		return sPageSize;
	}

	static void NotePermissionPageAligned(void* baseAddr, size_t size, bool writable)
	{
		if (!baseAddr || size == 0)
			return;
		const uintptr_t lo = ((uintptr_t)baseAddr) & ~(uintptr_t)(sPageSize - 1);
		const uintptr_t hi = (((uintptr_t)baseAddr + size + sPageSize - 1)) & ~(uintptr_t)(sPageSize - 1);
		WyLazyWatch_NoteRangePermission((uint64_t)lo, (uint64_t)(hi - lo), writable ? 1 : 0);
	}

	int GetProt(PAGE_PERMISSION permissionFlags)
	{
		int  p = 0;
		if (HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_READ) && HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_WRITE) && HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_EXECUTE))
			p = PROT_READ | PROT_WRITE | PROT_EXEC;
		else if (HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_READ) && HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_WRITE) && !HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_EXECUTE))
			p = PROT_READ | PROT_WRITE;
		else if (HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_READ) && !HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_WRITE) && !HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_EXECUTE))
			p = PROT_READ;
		else
			cemu_assert_unimplemented();
		return p;
	}

	void* ReserveMemory(void* baseAddr, size_t size, PAGE_PERMISSION permissionFlags)
	{
		void* r = mmap(baseAddr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (r != MAP_FAILED && WyLazyWatch_IsProcessEnabled())
			NotePermissionPageAligned(r, size, false); // reserved hole is not writable until AllocateMemory(RW)
		return r;
	}

	void FreeReservation(void* baseAddr, size_t size)
	{
		const bool watchOn = WyLazyWatch_IsProcessEnabled() != 0;
		if (watchOn)
			WyLazyWatch_BeginMappingChange((uint64_t)(uintptr_t)baseAddr, (uint64_t)size);
		const int rc = munmap(baseAddr, size);
		if (watchOn)
		{
			if (rc == 0)
				NotePermissionPageAligned(baseAddr, size, false);
			WyLazyWatch_EndMappingChange((uint64_t)(uintptr_t)baseAddr, (uint64_t)size, rc == 0 ? 1 : 0);
		}
	}

	void* AllocateMemory(void* baseAddr, size_t size, PAGE_PERMISSION permissionFlags, bool fromReservation)
	{
		// C1 safe11: default-off path touches no watch atomics/mutex at all.
		const bool watchOn = WyLazyWatch_IsProcessEnabled() != 0;
		if (watchOn)
			WyLazyWatch_BeginMappingChange((uint64_t)(uintptr_t)baseAddr, (uint64_t)size);
		void* r;
		if(fromReservation)
		{
		    uint64 page_size = sysconf(_SC_PAGESIZE);
		    void* page = baseAddr;
		    if ( (uint64) baseAddr % page_size != 0 )
		        page = (void*) ((uint64)baseAddr & ~(page_size - 1));
			if( mprotect(page, size, GetProt(permissionFlags)) == 0 )
                r = baseAddr;
			else
                r = nullptr;
		}
		else
			r = mmap(baseAddr, size, GetProt(permissionFlags), MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		const bool ok = (r != nullptr) && (r != MAP_FAILED);
		if (watchOn)
		{
			if (ok)
			{
				const bool writable = HAS_FLAG(permissionFlags, PAGE_PERMISSION::P_WRITE);
				NotePermissionPageAligned(r, size, writable);
			}
			WyLazyWatch_EndMappingChange((uint64_t)(uintptr_t)baseAddr, (uint64_t)size, ok ? 1 : 0);
		}
		return r;
	}

	void FreeMemory(void* baseAddr, size_t size, bool fromReservation)
	{
		// C1 safe11: hold the arming gate over unmap/PROT_NONE; only succeed-path clears watch state,
		// failure-path restores the exact pre-change watched/protected state. Default-off is a no-op.
		const bool watchOn = WyLazyWatch_IsProcessEnabled() != 0;
		if (watchOn)
			WyLazyWatch_BeginMappingChange((uint64_t)(uintptr_t)baseAddr, (uint64_t)size);
		const int rc = fromReservation ? mprotect(baseAddr, size, PROT_NONE) : munmap(baseAddr, size);
		if (watchOn)
		{
			if (rc == 0)
				NotePermissionPageAligned(baseAddr, size, false);
			WyLazyWatch_EndMappingChange((uint64_t)(uintptr_t)baseAddr, (uint64_t)size, rc == 0 ? 1 : 0);
		}
	}

};