#include <signal.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <unistd.h>
#if !defined(__ANDROID__)
#include <execinfo.h>
#else
#include <unwind.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#endif
#include <string.h>
#include <string>
#include <exception>
#include <cstdlib>
#include <cxxabi.h>
#include "config/CemuConfig.h"
#include "util/helpers/StringHelpers.h"
#include "ExceptionHandler.h"
bool PPCRecompiler_debugFindFunctionByHostPC(void* hostPC, uint32* ppcAddrOut, uint32* hostOffsetOut);

#include "Cafe/HW/Espresso/Debugger/GDBStub.h"
#include "Cafe/HW/Espresso/Debugger/GDBBreakpoints.h"
#include "Cafe/HW/Espresso/PPCState.h" // OE349b
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h" // OE349b

#if defined(__ANDROID__)
struct AndroidBacktraceState { uintptr_t* current; uintptr_t* end; };
static _Unwind_Reason_Code AndroidBacktraceCallback(_Unwind_Context* context, void* arg) {
    auto* state = static_cast<AndroidBacktraceState*>(arg);
    uintptr_t pc = _Unwind_GetIP(context);
    if (pc) {
        if (state->current == state->end) return _URC_END_OF_STACK;
        *state->current++ = pc;
    }
    return _URC_NO_REASON;
}
static void AndroidPrintBacktrace() {
    uintptr_t buffer[128];
    AndroidBacktraceState state{buffer, buffer + 128};
    _Unwind_Backtrace(AndroidBacktraceCallback, &state);
    // snapshot /proc/self/maps once with raw syscalls (async-signal-safe)
    static char s_mapsBuf[16777216]; // OE349o48c: 2MB truncated before dlopen'd big libs -> '?' frames
    ssize_t mapsLen = 0;
    {
        int fd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
        if (fd >= 0)
        {
            while (mapsLen < (ssize_t)sizeof(s_mapsBuf) - 1)
            {
                ssize_t r = syscall(SYS_read, fd, s_mapsBuf + mapsLen, sizeof(s_mapsBuf) - 1 - mapsLen);
                if (r <= 0) break;
                mapsLen += r;
            }
            syscall(SYS_close, fd);
            s_mapsBuf[mapsLen] = 0;
        }
    }
    for (uintptr_t* p = buffer; p < state.current; ++p)
    {
        size_t __idx = (size_t)(p - buffer);
        const char* modName = "?";
        unsigned long modOff = 0;
        if (__idx >= 2)
        {
            uintptr_t __addr = *p;
            // OE349o48e: dladdr first (linker registry, works for dlopen'd libs)
            {
                Dl_info __dl{};
                if (dladdr((void*)__addr, &__dl) && __dl.dli_fbase)
                {
                    const char* __sl2 = __dl.dli_fname ? strrchr(__dl.dli_fname, '/') : nullptr;
                    const char* __mn = __sl2 ? __sl2 + 1 : (__dl.dli_fname ? __dl.dli_fname : "?");
                    fprintf(stderr, "#%03zu %p %s+0x%lx\n", __idx, (void*)*p, __mn, (unsigned long)(__addr - (uintptr_t)__dl.dli_fbase));
                    CrashLog_WriteLine(fmt::format("#{:03} {:p} {}+0x{:x}", __idx, (void*)*p, __mn, (unsigned long)(__addr - (uintptr_t)__dl.dli_fbase)));
                    continue;
                }
            }
            // parse maps lines manually: <start>-<end> ... <path>
            char* __line = s_mapsBuf;
            while (__line && *__line)
            {
                char* __eol = strchr(__line, 0x0a);
                if (__eol) *__eol = 0;
                char* __dash = strchr(__line, 0x2d);
                if (__dash)
                {
                    *__dash = 0;
                    uintptr_t __start = 0;
                    for (char* __s = __line; *__s; ++__s)
                    {
                        char __c = *__s;
                        __start = __start * 16 + (unsigned)(__c <= 0x39 ? __c - 0x30 : (__c | 0x20) - 0x61 + 10);
                    }
                    const char* __rest = __dash + 1;
                    uintptr_t __end = 0;
                    for (const char* __s = __rest; *__s >= 0x30; ++__s)
                    {
                        char __c = *__s;
                        if (__c == 0x20) break;
                        __end = __end * 16 + (unsigned)(__c <= 0x39 ? __c - 0x30 : (__c | 0x20) - 0x61 + 10);
                    }
                    if (__addr >= __start && __addr < __end)
                    {
                        const char* __lastSpace = strrchr(__rest, 0x20);
                        const char* __path = __lastSpace ? __lastSpace + 1 : nullptr;
                        if (__path && *__path == 0x2f)
                        {
                            const char* __slash = strrchr(__path, 0x2f);
                            modName = __slash + 1;
                            modOff = (unsigned long)(__addr - __start);
                        }
                        break;
                    }
                }
                __line = __eol ? __eol + 1 : nullptr;
            }
        }
    fprintf(stderr, "#%03zu %p %s+0x%lx\n", __idx, (void*)*p, modName, modOff);
        CrashLog_WriteLine(fmt::format("#{:03} {:p} {}+0x{:x}", __idx, (void*)*p, modName, modOff));
    }
}
#endif

#if BOOST_OS_LINUX && !BOOST_PLAT_ANDROID
#include "ELFSymbolTable.h"
#endif


#if BOOST_OS_LINUX && !BOOST_PLAT_ANDROID
void DemangleAndPrintBacktrace(char** backtrace, size_t size)
{
	ELFSymbolTable symTable;
	for (char** i = backtrace; i < backtrace + size; i++)
	{
		std::string_view traceLine{*i};

		// basic check to see if the backtrace line matches expected format
		size_t parenthesesOpen = traceLine.find_last_of('(');
		size_t parenthesesClose = traceLine.find_last_of(')');
		size_t offsetPlus = traceLine.find_last_of('+');
		if (!parenthesesOpen || !parenthesesClose || !offsetPlus ||
			 offsetPlus < parenthesesOpen || offsetPlus > parenthesesClose)
		{
			// fall back to default string
            CrashLog_WriteLine(traceLine);
			continue;
		}

		// attempt to resolve symbol from regular symbol table if missing from dynamic symbol table
		uint64 newOffset = -1;
		std::string_view symbolName = traceLine.substr(parenthesesOpen+1, offsetPlus-parenthesesOpen-1);
		if (symbolName.empty())
		{
			uint64 symbolOffset = StringHelpers::ToInt64(traceLine.substr(offsetPlus+1,offsetPlus+1-parenthesesClose-1));
			symbolName = symTable.OffsetToSymbol(symbolOffset, newOffset);
		}

        CrashLog_WriteLine(traceLine.substr(0, parenthesesOpen+1), false);

        {
            // demangle via libcxxabi (replaces boost::core::demangle)
            std::string mangled(symbolName.empty() ? "" : symbolName.data());
            int demangleStatus = 0;
            char* demangled = abi::__cxa_demangle(mangled.c_str(), nullptr, nullptr, &demangleStatus);
            if (demangleStatus == 0 && demangled)
            {
                std::string demangledStr(demangled);
                free(demangled);
                CrashLog_WriteLine(demangledStr, false);
            }
            else
                CrashLog_WriteLine(mangled, false);
        }

		// print relative or existing symbol offset.
        CrashLog_WriteLine("+", false);
		if (newOffset != -1)
		{
            CrashLog_WriteLine(fmt::format("0x{:x}", newOffset), false);
            CrashLog_WriteLine(traceLine.substr(parenthesesClose));
		}
		else
		{
            CrashLog_WriteLine(traceLine.substr(offsetPlus+1));
		}
	}
}
#endif

// handle signals that would dump core, print stacktrace and then dump depending on config
#include <sys/mman.h>
#include <atomic>
#include <mutex>
#include <new>
#include <algorithm>
#include <thread>
#include <vector>
#if defined(__ANDROID__)
#include <android/log.h>
#include <sys/system_properties.h>
#endif
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
// OE399 C1: process-wide config flag (fixed at first use; prop is set before process launch).
// fsc/recv check this so the default vtxlazyrec=0 path skips all host-write bracketing.
extern "C" int WyLazyWatch_IsProcessEnabled()
{
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxlazyrec", p) > 0 && p[0] == '1';
	}();
	return s_enabled ? 1 : 0;
#else
	return 0;
#endif
}
namespace ExceptionHandlerWatchM
{
	std::atomic<uint64_t> g_watchBase{ 0 };
	std::atomic<bool> g_watchActive{ false };
	std::atomic<int> g_watchCount{ 0 };
	std::atomic<int> g_watchLimit{ 0 };
}

void ExceptionHandler_StartWriterWatchM(uint64_t hostPageBase, int limit) // OE349m
{
	mprotect((void*)hostPageBase, 0x1000, PROT_READ);
	ExceptionHandlerWatchM::g_watchBase = hostPageBase;
	ExceptionHandlerWatchM::g_watchCount = 0;
	ExceptionHandlerWatchM::g_watchLimit = limit;
	ExceptionHandlerWatchM::g_watchActive = true;
}

int ExceptionHandler_ReArmWatchPageB() // OE349m: re-protect service-table page for persistent watch
{
	uint64_t baseB = ExceptionHandlerWatchM::g_watchBase.load(std::memory_order_relaxed);
	if (baseB == 0)
		return -1;
	if (!ExceptionHandlerWatchM::g_watchActive.load(std::memory_order_relaxed))
		return -2;
	if (ExceptionHandlerWatchM::g_watchCount.load(std::memory_order_relaxed) >= ExceptionHandlerWatchM::g_watchLimit.load(std::memory_order_relaxed))
		return -3;
	return mprotect((void*)baseB, 0x1000, PROT_READ);
}

// OE399 C1: guest-page write-watch table for display-list vertex snapshots.
// A watched host page is mprotect(PROT_READ) with state word = (epoch << 2) | PROT.
// The first write after protection faults; the handler bumps the epoch, restores PROT_READ|PROT_WRITE
// and returns so the store re-executes. Consumers only read atomics + compare epochs.
extern uint8* memory_base;
namespace WyLazyWatch
{
	constexpr uint64_t kGuestSpan = 0x100000000ULL;
	// word = (epoch << 3) | WATCHED | TRANSITION | PROT
	// WATCHED distinguishes armed pages from never-watched ones so a fault on an already-unprotected
	// watched page (concurrent writer racing the first handler) can safely retry instead of crashing.
	constexpr uint64_t kProt = 1ULL;
	constexpr uint64_t kTransition = 2ULL;
	constexpr uint64_t kWatched = 4ULL;
	// C1 safe18: retired pages carry kEpochDead and are never re-armed (prevents 32-bit snapshot epoch
	// wrap/ABA), but retirement is only published after the page is writable and never clears kWatched.
	// Keeping kWatched lets a concurrent legal late fault from an earlier protection complete via the
	// bounded late-fault path instead of being misreported as a genuine fault.
	constexpr uint64_t kEpochDead = 1ULL << 63;
	constexpr uint64_t kEpochMax = 0xFFFFFFFFULL;
	constexpr uint64_t kEpochMask = 0xFFFFFFFFULL; // snapshot-visible epoch bits (32 bits after >>3)
	constexpr uint32_t kMaxGuestPages = 0x100000; // 4KB pages in the 4GB guest window (table is indexed by shift)
	std::atomic<uint64_t>* g_table = nullptr;
	uint32_t g_pageShift = 12;
	std::atomic<uint32_t> g_protectOk{ 0 };
	std::atomic<uint32_t> g_protectFail{ 0 };
	std::atomic<uint32_t> g_faultCount{ 0 };
	inline uint64_t EpochOf(uint64_t s)
	{
		return (s >> 3) & kEpochMask;
	}
	inline uint64_t MakeState(uint64_t epoch, uint64_t flags)
	{
		return ((epoch & kEpochMask) << 3) | flags;
	}
	// C1 safe19: bounded late-fault budget lives in the page state word itself (bits 35..62), shared by
	// all threads. It is a 28-bit counter (max 268,435,455), larger than Linux's hard PID_MAX_LIMIT
	// (4,194,304 threads), so no physically possible number of concurrent real faulting threads can
	// falsely exhaust it; the cap remains finite so retry counts per page/epoch stay bounded.
	// The count is cleared whenever the page epoch advances, a mapping change succeeds, or an unprotect
	// rewrites the page state.
	constexpr uint64_t kLateRetryShift = 35;
	constexpr uint64_t kLateRetryMask = 0x0FFFFFFFULL << kLateRetryShift;
	constexpr uint32_t kLateFaultMax = (1u << 28) - 1;
	inline uint32_t LateRetryOf(uint64_t s)
	{
		return (uint32_t)((s & kLateRetryMask) >> kLateRetryShift);
	}
	inline uint64_t WithLateRetry(uint64_t s, uint32_t count)
	{
		return (s & ~kLateRetryMask) | ((uint64_t)count << kLateRetryShift);
	}
	// Host-kernel writes (FSA read, recv) into guest memory need the destination watched pages unprotected
	// and guaranteed not to be re-armed until the syscall returns. ProtectPage refuses to arm while
	// g_hostIoDepth != 0; BeginHostWrite waits for in-flight armings to finish before unprotecting.
	std::atomic<uint32_t> g_hostIoDepth{ 0 };
	std::atomic<uint32_t> g_armInFlight{ 0 };
	std::once_flag g_tableOnce;
	std::atomic<bool> g_ready{ false };

	// C1 safe11: only pages mapped through MemMapper with write permission are provably writable.
	// All other guest-window ranges (reserved PROT_NONE holes, OSMapMemory read-only mappings and
	// freed ranges) are kept as no-watch intervals; ProtectPage refuses them so a genuine fault on a
	// read-only/unmapped page can never be mistaken for a watched-page write and turned RW.
	struct WyNoWatchRange { uint64_t begin, end; };
	std::mutex g_noWatchMutex;
	WyNoWatchRange g_noWatchRanges[128] = {};
	uint32_t g_noWatchCount = 0;
	bool g_noWatchOverflow = false;

	bool IsPageWatchAllowed(uint64_t hostPage, uint64_t pageSize)
	{
		std::lock_guard<std::mutex> lk(g_noWatchMutex);
		if (g_noWatchOverflow)
			return false;
		const uint64_t pageEnd = hostPage + pageSize;
		for (uint32_t i = 0; i < g_noWatchCount; ++i)
		{
			if (hostPage < g_noWatchRanges[i].end && pageEnd > g_noWatchRanges[i].begin)
				return false;
		}
		return true;
	}

	void AddNoWatchRange(uint64_t begin, uint64_t end)
	{
		if (begin >= end)
			return;
		// merge with overlapping/adjacent intervals
		for (int i = 0; i < (int)g_noWatchCount; ++i)
		{
			if (g_noWatchRanges[i].end < begin || g_noWatchRanges[i].begin > end)
				continue;
			begin = std::min(begin, g_noWatchRanges[i].begin);
			end = std::max(end, g_noWatchRanges[i].end);
			g_noWatchRanges[i] = g_noWatchRanges[--g_noWatchCount];
			--i;
		}
		if (g_noWatchCount >= 128)
		{
			g_noWatchOverflow = true; // fail closed: no new page may be watched
			return;
		}
		g_noWatchRanges[g_noWatchCount++] = { begin, end };
	}

	void RemoveNoWatchRangeExact(uint64_t begin, uint64_t end)
	{
		if (begin >= end)
			return;
		for (uint32_t i = 0; i < g_noWatchCount; )
		{
			const WyNoWatchRange r = g_noWatchRanges[i];
			if (r.end <= begin || r.begin >= end)
			{
				++i;
				continue;
			}
			if (begin <= r.begin && end >= r.end)
			{
				g_noWatchRanges[i] = g_noWatchRanges[--g_noWatchCount];
				continue;
			}
			if (begin <= r.begin)
			{
				g_noWatchRanges[i].begin = end;
				++i;
				continue;
			}
			if (end >= r.end)
			{
				g_noWatchRanges[i].end = begin;
				++i;
				continue;
			}
			// split: keep head in place, append tail
			g_noWatchRanges[i].end = begin;
			if (g_noWatchCount >= 128)
			{
				g_noWatchOverflow = true;
				return;
			}
			g_noWatchRanges[g_noWatchCount++] = { end, r.end };
			++i;
		}
	}

	void NoteRangePermission(uint64_t hostPtr, uint64_t size, bool writable)
	{
		if (size == 0)
			return;
		uint64_t end = hostPtr + size;
		if (end < hostPtr)
			return;
		uint64_t start = hostPtr;
		// C1 safe13: MemMapper also backs non-guest allocations (PPCRecompiler instance data/jump table).
		// Recording those would fragment the 128-entry no-watch table and fail C1 closed; only guest
		// window permissions matter here (initial 4GB reservation happens before memory_base is set).
		const uint64_t guestBase = (uint64_t)memory_base;
		if (guestBase != 0)
		{
			const uint64_t guestEnd = guestBase + kGuestSpan;
			if (end <= guestBase || start >= guestEnd)
				return;
			if (start < guestBase)
				start = guestBase;
			if (end > guestEnd)
				end = guestEnd;
		}
		std::lock_guard<std::mutex> lk(g_noWatchMutex);
		if (writable)
			RemoveNoWatchRangeExact(start, end);
		else
			AddNoWatchRange(start, end);
	}

	bool EnsureTable()
	{
		std::call_once(g_tableOnce, []()
		{
			long ps = sysconf(_SC_PAGESIZE);
			uint32_t shift = 12;
			if (ps == 4096) shift = 12;
			else if (ps == 16384) shift = 14;
			else if (ps == 65536) shift = 16;
			else return;
			const size_t count = (size_t)(kGuestSpan >> shift);
			auto* table = new (std::nothrow) std::atomic<uint64_t>[count]();
			if (!table)
				return;
			g_pageShift = shift;
			g_table = table; // published only once fully constructed; readers gate on g_ready(acquire)
			g_ready.store(true, std::memory_order_release);
		});
		return g_ready.load(std::memory_order_acquire);
	}

	inline bool GuestPageIndex(uint64_t hostPage, size_t& idx)
	{
		const uint64_t base = (uint64_t)memory_base;
		if (!g_table || hostPage < base)
			return false;
		const uint64_t off = hostPage - base;
		if (off >= kGuestSpan || (off & ((1ULL << g_pageShift) - 1)))
			return false;
		idx = (size_t)(off >> g_pageShift);
		return true;
	}

	inline void SpinPause()
	{
#if defined(__aarch64__)
		__asm__ __volatile__("yield" ::: "memory");
#endif
	}

	bool ProtectPage(uint64_t hostPage, uint32_t& epochOut)
	{
		if (!EnsureTable())
			return false;
		size_t idx = 0;
		if (!GuestPageIndex(hostPage, idx))
			return false;
		auto& w = g_table[idx];
		uint64_t s = w.load(std::memory_order_acquire);
		for (;;)
		{
			if (s & kEpochDead)
				return false;
			if (s & kTransition)
			{
				// Another thread is arming, faulting or unprotecting this page. Do not report it as
				// protected until that transition finishes and mprotect has actually taken effect.
				SpinPause();
				s = w.load(std::memory_order_acquire);
				continue;
			}
			if (s & kProt)
			{
				if (!(s & kWatched))
				{
					if (!w.compare_exchange_weak(s, s | kWatched, std::memory_order_acq_rel))
						continue;
					s |= kWatched;
				}
				epochOut = (uint32_t)EpochOf(s);
				return true;
			}
			// Refuse to arm new pages while a host-kernel write (FSA/recv) may be in progress; otherwise
			// mprotect(PROT_READ) between the syscall's unprotect and its copy_to_user would cause EFAULT.
			if (g_hostIoDepth.load(std::memory_order_seq_cst) != 0)
				return false;
			g_armInFlight.fetch_add(1, std::memory_order_seq_cst);
			if (g_hostIoDepth.load(std::memory_order_seq_cst) != 0)
			{
				g_armInFlight.fetch_sub(1, std::memory_order_release);
				return false;
			}
			// C1 safe13: permission check must be inside the arm gate (after hostIoDepth == 0 is
			// confirmed while holding armInFlight). Otherwise a concurrent mapping change can complete
			// (mprotect PROT_NONE/read-only + NotePermission(false) + EndMappingChange) between the
			// check and the arming, and this thread would re-protect/mark a freed or read-only page.
			if (!IsPageWatchAllowed(hostPage, (uint64_t)1 << g_pageShift))
			{
				g_armInFlight.fetch_sub(1, std::memory_order_release);
				return false;
			}
			// C1 safe16: fail closed before 32-bit snapshot epoch can wrap/reuse an old value.
			// G-2B Round 11: hot dynamic pages (e.g. per-frame vertex ring buffers) fault immediately
			// after every mprotect(PROT_READ), causing ~200 mprotect + 200 SIGSEGV + 400 SMP TLB
			// shootdowns per frame. Once a host page has cycled >= 8 epochs (4+ faults), stop arming it
			// so WyArmLazyRecordWatch falls back cleanly to exact memcmp while static pages stay watched.
			const uint64_t curEpoch = EpochOf(s);
			if (curEpoch >= 8)
			{
				g_armInFlight.fetch_sub(1, std::memory_order_release);
				return false;
			}
			if (curEpoch >= kEpochMax - 1)
			{
				// C1 safe18: the page is already writable here (kProt is clear). Retire it without
				// clearing WATCHED so a pending legal late fault from an earlier protection can still
				// finish via OnFault's bounded late-fault path in the same round; clearing WATCHED or
				// publishing retirement before RW would reject that concurrent fault (Copilot blocker).
				const uint64_t deadState = s | kEpochDead;
				if (!w.compare_exchange_weak(s, deadState, std::memory_order_acq_rel))
				{
					g_armInFlight.fetch_sub(1, std::memory_order_release);
					continue;
				}
				g_protectFail.fetch_add(1, std::memory_order_relaxed);
				g_armInFlight.fetch_sub(1, std::memory_order_release);
				return false;
			}
			// Claim the arming transition while keeping PROT clear, and advance the page epoch so an epoch
			// observed from a previous mapping generation can never match a re-armed page (no epoch ABA).
			// C1 safe17: remember whether this page had already been watched. If this re-arm's mprotect
			// fails, keep kWatched for a previously watched page so a delayed legal late fault from the
			// previous epoch is not misreported; only a first-ever arm failure clears kWatched
			// (Copilot re-arm failure blocker + earlier first-arm-failure blocker).
			const uint64_t prevWatched = s & kWatched;
			const uint64_t arming = MakeState(curEpoch + 1, kWatched | kTransition);
			if (!w.compare_exchange_weak(s, arming, std::memory_order_acq_rel))
			{
				g_armInFlight.fetch_sub(1, std::memory_order_release);
				continue;
			}
			if (mprotect((void*)hostPage, (size_t)1 << g_pageShift, PROT_READ) != 0)
			{
				w.store(MakeState(curEpoch + 1, prevWatched), std::memory_order_release);
				g_protectFail.fetch_add(1, std::memory_order_relaxed);
				g_armInFlight.fetch_sub(1, std::memory_order_release);
				return false;
			}
			const uint64_t done = (arming & ~kTransition) | kProt;
			w.store(done, std::memory_order_release);
			g_protectOk.fetch_add(1, std::memory_order_relaxed);
			epochOut = (uint32_t)EpochOf(done);
			g_armInFlight.fetch_sub(1, std::memory_order_release);
			return true;
		}
	}

	// G-2B Round 11: 4KB L1-cached 4MB-chunk mutation sequence table so ArePagesClean fast-paths
	// static vertex buffers in 2 L1 loads instead of scanning the 8MB g_table with LDAR barriers.
	static constexpr uint32_t kChunkShift = 22; // 4MB per chunk -> 1024 chunks cover 4GB guest space
	static constexpr size_t kChunkCount = (size_t)(kGuestSpan >> kChunkShift);
	static std::atomic<uint32_t> g_chunkMutSeq[kChunkCount]{};

	static inline void BumpChunkSeq(uint64_t hostPage)
	{
		const uint64_t base = (uint64_t)memory_base;
		if (hostPage >= base)
		{
			const uint64_t off = hostPage - base;
			if (off < kGuestSpan)
				g_chunkMutSeq[(size_t)(off >> kChunkShift)].fetch_add(1, std::memory_order_acq_rel);
		}
	}

	inline bool IsClean(uint64_t hostPage, uint32_t epoch)
	{
		if (!g_ready.load(std::memory_order_acquire))
			return false;
		size_t idx = 0;
		if (!GuestPageIndex(hostPage, idx))
			return false;
		const uint64_t s = g_table[idx].load(std::memory_order_acquire);
		return !(s & kEpochDead) && (s & kProt) != 0 && (s & kTransition) == 0 && (uint32_t)EpochOf(s) == epoch;
	}

	inline bool ArePagesClean(uint64_t hostBase, uint32_t pageSize, const uint32_t* epochs, size_t count)
	{
		if (!g_ready.load(std::memory_order_acquire) || !g_table || !epochs || count == 0)
			return false;
		if (pageSize != ((uint32_t)1u << g_pageShift))
			return false;
		size_t idx0 = 0;
		if (!GuestPageIndex(hostBase, idx0))
			return false;
		const size_t totalPages = (size_t)(kGuestSpan >> g_pageShift);
		if (count > totalPages || idx0 > totalPages - count)
			return false;
		for (size_t j = 0; j < count; ++j)
		{
			const uint64_t s = g_table[idx0 + j].load(std::memory_order_relaxed);
			if ((s & kEpochDead) || (s & kProt) == 0 || (s & kTransition) != 0 || (uint32_t)EpochOf(s) != epochs[j])
				return false;
		}
		std::atomic_thread_fence(std::memory_order_acquire);
		return true;
	}

	inline bool GetChunkSeqs(uint64_t hostBase, uint32_t size, uint32_t& seq0, uint32_t& seq1)
	{
		if (!g_ready.load(std::memory_order_relaxed) || size == 0)
			return false;
		const uint64_t base = (uint64_t)memory_base;
		if (hostBase < base)
			return false;
		const uint64_t off0 = hostBase - base;
		const uint64_t off1 = off0 + (uint64_t)size - 1ull;
		if (off1 >= kGuestSpan)
			return false;
		const size_t c0 = (size_t)(off0 >> kChunkShift);
		const size_t c1 = (size_t)(off1 >> kChunkShift);
		if (c1 > c0 + 1)
			return false;
		seq0 = g_chunkMutSeq[c0].load(std::memory_order_acquire);
		seq1 = (c1 == c0) ? seq0 : g_chunkMutSeq[c1].load(std::memory_order_acquire);
		return true;
	}

	// Called from the SIGSEGV handler. Must stay lock-free and async-signal-safe (atomics + mprotect only).
	// Ordering: bump the epoch (while TRANSITION stays set) BEFORE mprotect(PROT_READ|PROT_WRITE), and only
	// clear TRANSITION after mprotect succeeded, so no replay can observe a writable page as clean.
	// Requires SEGV_ACCERR on an armed page; never swallows SEGV_MAPERR or faults on never-watched pages.
	// C1 safe20: a fault whose faulting PC lies inside the watched data page is an instruction-fetch
	// abort (e.g. executing from an NX page that was PROT_READ), not a write-watch fault. mprotect(RW)
	// cannot make such a fetch succeed, so retrying it would loop forever. Reject it up front so the
	// real fault is reported immediately; all legal data-write faults have PC in host code, not in the
	// watched guest-data page. This deliberately runs before any state mutation or transition spin.
	inline bool OnFault(uint64_t faultAddr, int siCode, uint64_t faultPc)
	{
		// Observed on Odin/Adreno 630: a store into a PROT_READ watched page can be delivered with
		// either SEGV_ACCERR or SEGV_MAPERR (both mean the page is currently not writable for our watched
		// page; see state checks below). Any other si_code is never ours.
		if (siCode != SEGV_ACCERR && siCode != SEGV_MAPERR)
			return false;
		const uint64_t base = (uint64_t)memory_base;
		if (!g_ready.load(std::memory_order_acquire) || !g_table || faultAddr < base)
			return false;
		const uint64_t off = faultAddr - base;
		if (off >= kGuestSpan)
			return false;
		const size_t idx = (size_t)(off >> g_pageShift);
		const uint64_t hostPage = base + ((uint64_t)idx << g_pageShift);
		const size_t pageBytes = (size_t)1 << g_pageShift;
		if (faultPc >= hostPage && faultPc < hostPage + pageBytes)
			return false; // instruction fetch from the watched data page cannot be a write-watch fault
		auto& w = g_table[idx];
		uint64_t s = w.load(std::memory_order_acquire);
		if (!(s & kWatched) || ((s & kEpochDead) && (s & kProt)))
			return false; // genuine fault on a never-watched page, or impossible dead+read-only state
		uint64_t spin = 0;
		for (;;)
		{
			if (!(s & kWatched) || ((s & kEpochDead) && (s & kProt)))
				return false; // never-armed page, invalid state, mapping torn down, or genuine fault
			if (s & kTransition)
			{
				// Another handler/armer/unprotector owns this page (e.g. a second writer racing the first
				// fault). Wait for it to finish mprotect instead of returning early and re-faulting in a storm.
				// C1 safe20: under 18-way real fault contention a pure userspace spin can starve the
				// transition owner for >2 seconds (observed D-state in mprotect), eventually hitting the
				// fail-safe bound and falsely rejecting a legal fault. Periodically yield the CPU via the
				// async-signal-safe raw syscall; keep the finite bound for genuine transition deadlock.
				SpinPause();
				if ((spin & 0xFFFu) == 0)
					syscall(SYS_sched_yield);
				if ((++spin & 0xFFFFu) == 0)
				{
					// Extremely long transition: fail safe by letting the crash handler report it.
					if (spin > (1ULL << 28))
						return false;
				}
				s = w.load(std::memory_order_acquire);
				continue;
			}
			if (!(s & kProt))
			{
				// Already unprotected. A delayed second fault from the same write burst (another core) is
				// normally SEGV_ACCERR; this kernel also reports SEGV_MAPERR for our PROT_READ watched pages.
				// C1 safe9: claim kTransition before touching the page so a concurrent ProtectPage cannot
				// re-arm PROT_READ and publish PROT=1 while our mprotect(RW) silently disables it. The CAS
				// fail/retry loop above already handles TRANSITION/PROT changes.
				const uint64_t lateBase = s;
				// C1 safe18: a late fault never advances the epoch. Even at kEpochMax or on a retired
				// page it is still a legal fault from an already-unprotected (writable) page. The bounded
				// retry budget is stored in the page state word, so arbitrary address sequences and
				// concurrent handlers share one per-page/epoch budget and cannot reset it by eviction.
				const uint64_t lateClaim = lateBase | kTransition;
				if (!w.compare_exchange_weak(s, lateClaim, std::memory_order_acq_rel, std::memory_order_acquire))
					continue; // s reloaded; re-evaluate TRANSITION/PROT
				const int mp = mprotect((void*)hostPage, pageBytes, PROT_READ | PROT_WRITE);
				if (mp != 0)
				{
					w.store(lateBase, std::memory_order_release); // restore exact state, clear TRANSITION
					return false; // not mapped/writable -> genuine fault, report it
				}
				const uint32_t retries = LateRetryOf(lateBase);
				if (retries >= kLateFaultMax)
				{
					w.store(WithLateRetry(lateBase & ~kTransition, kLateFaultMax), std::memory_order_release);
					return false;
				}
				w.store(WithLateRetry(lateBase & ~kTransition, retries + 1), std::memory_order_release);
				return true;
			}
			const uint64_t curEpoch = EpochOf(s);
			if (curEpoch >= kEpochMax)
			{
				// C1 safe18: claim only TRANSITION while keeping WATCHED and PROT published so a
				// concurrent legal fault waits instead of observing a premature dead/non-writable state.
				// Only after mprotect(RW) succeeds do we retire the page, and retirement keeps WATCHED
				// with PROT clear so any other already-delivered fault still completes via the bounded
				// late-fault path above instead of being rejected as dead (Copilot concurrency blocker).
				const uint64_t prev = s;
				const uint64_t claim = prev | kTransition;
				if (!w.compare_exchange_weak(s, claim, std::memory_order_acq_rel, std::memory_order_acquire))
					continue; // s reloaded; re-evaluate TRANSITION/PROT
				BumpChunkSeq(hostPage);
				if (mprotect((void*)hostPage, pageBytes, PROT_READ | PROT_WRITE) != 0)
				{
					w.store(prev, std::memory_order_release); // restore prior protected/read-only state
					g_protectFail.fetch_add(1, std::memory_order_relaxed);
					return false;
				}
				const uint64_t retired = MakeState(kEpochMax, kWatched) | kEpochDead;
				w.store(retired, std::memory_order_release);
				g_faultCount.fetch_add(1, std::memory_order_relaxed);
				return true;
			}
			const uint64_t claimed = MakeState(curEpoch, kWatched | kTransition);
			if (!w.compare_exchange_weak(s, claimed, std::memory_order_acq_rel, std::memory_order_acquire))
				continue; // s reloaded; re-evaluate TRANSITION/PROT
			const uint64_t bumped = MakeState(curEpoch + 1, kWatched | kTransition);
			w.store(bumped, std::memory_order_release);
			BumpChunkSeq(hostPage);
			if (mprotect((void*)hostPage, pageBytes, PROT_READ | PROT_WRITE) != 0)
			{
				// mprotect failed: page is still read-only. Restore the pre-fault protected state (with the
				// bumped epoch already published) and refuse to swallow the fault so it is reported.
				w.store((bumped & ~kTransition) | kProt, std::memory_order_release);
				g_protectFail.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			w.store(bumped & ~kTransition, std::memory_order_release);
			g_faultCount.fetch_add(1, std::memory_order_relaxed);
			return true;
		}
	}

	// Non-signal context only. Marks every watched page intersecting [hostPtr, hostPtr+size) dirty
	// (epoch+1 under TRANSITION), restores PROT_READ|PROT_WRITE and clears TRANSITION after mprotect.
	// Used when watch ownership is dropped and before host-kernel writes (read()/FSA) into guest memory,
	// because Linux kernel copy_to_user does not raise SIGSEGV on a PROT_READ page (it returns EFAULT).
	bool UnprotectRange(uint64_t hostPtr, uint64_t size)
	{
		if (!g_ready.load(std::memory_order_acquire) || !g_table || !memory_base || size == 0)
			return true;
		bool allOk = true;
		const uint64_t base = (uint64_t)memory_base;
		const uint64_t pageSize = (uint64_t)1 << g_pageShift;
		if (hostPtr >= base + kGuestSpan)
			return true;
		uint64_t start = hostPtr < base ? base : hostPtr;
		uint64_t end = hostPtr + size;
		if (end < hostPtr || end > base + kGuestSpan)
			end = base + kGuestSpan;
		if (start >= end)
			return true;
		uint64_t p = start & ~(pageSize - 1);
		const uint64_t endPage = (end + pageSize - 1) & ~(pageSize - 1);
		for (; p < endPage; p += pageSize)
		{
			size_t idx = 0;
			if (!GuestPageIndex(p, idx))
				continue;
			auto& w = g_table[idx];
			uint64_t s = w.load(std::memory_order_acquire);
			for (;;)
			{
				if (s & kEpochDead)
					break; // expired page: never arm/watch again
				if (s & kTransition)
				{
					SpinPause();
					s = w.load(std::memory_order_acquire);
					continue;
				}
				if (!(s & kWatched) || !(s & kProt))
					break; // never watched or already unprotected/dirty
				const uint64_t curEpoch = EpochOf(s);
				// C1 safe17: at kEpochMax do not wrap, but still unprotect the page (keeping the same
				// epoch and clearing PROT only after mprotect succeeds). Never mark dead while the page
				// is still PROT_READ; on mprotect failure restore kProt so a retry cannot falsely report
				// success while the kernel would still EFAULT (Copilot UnprotectRange blocker).
				const uint64_t nextEpoch = curEpoch >= kEpochMax ? curEpoch : (curEpoch + 1);
				const uint64_t claimed = MakeState(nextEpoch, kWatched | kTransition);
				if (!w.compare_exchange_weak(s, claimed, std::memory_order_acq_rel, std::memory_order_acquire))
					continue;
				BumpChunkSeq(p);
				if (mprotect((void*)p, pageSize, PROT_READ | PROT_WRITE) != 0)
				{
					w.store((claimed & ~kTransition) | kProt, std::memory_order_release);
					g_protectFail.fetch_add(1, std::memory_order_relaxed);
					allOk = false;
				}
				else
				{
					w.store(claimed & ~kTransition, std::memory_order_release);
				}
				break;
			}
		}
		return allOk;
	}

	// Host-kernel write bracket (non-signal context): block new page arming, drain in-flight armings,
	// then unprotect the destination range. EndHostWrite re-enables arming. Return false if any page
	// could not be unprotected; caller must then avoid passing the buffer to a kernel syscall.
	bool BeginHostWrite(uint64_t hostPtr, uint64_t size)
	{
		g_hostIoDepth.fetch_add(1, std::memory_order_seq_cst);
		if (!g_ready.load(std::memory_order_acquire))
			return true; // lazy watch never initialized -> nothing is protected; avoid allocating table from fsc
		while (g_armInFlight.load(std::memory_order_seq_cst) != 0)
			SpinPause();
		if (!UnprotectRange(hostPtr, size))
		{
			// C1 safe8: failure is self-balancing. Callers return an error without calling
			// EndHostWrite (the destination is still PROT_READ); release our depth here so
			// subsequent arming is not permanently blocked.
			g_hostIoDepth.fetch_sub(1, std::memory_order_release);
			return false;
		}
		return true;
	}

	// Non-signal context. Used around any unmap / PROT_NONE forget / remap of guest mappings.
	// Blocks new page arming for the duration (same gate as host writes), drains in-flight armings,
	// then puts each watched page into a mapping-change TRANSITION while PRESERVING its previous state
	// bits (including PROT, epoch, retirement and late-retry budget) inside the word. If the mapping operation succeeds,
	// EndMappingChange(ok=true) clears all watch flags (including retirement/retry) but KEEPS the epoch, so a fault handler
	// that raced the change sees kWatched=0 and reports the real fault. If the mapping operation fails,
	// EndMappingChange(ok=false) only clears TRANSITION, restoring the exact pre-change state.
	void BeginMappingChange(uint64_t hostPtr, uint64_t size)
	{
		g_hostIoDepth.fetch_add(1, std::memory_order_seq_cst);
		while (g_armInFlight.load(std::memory_order_seq_cst) != 0)
			SpinPause();
		if (!g_ready.load(std::memory_order_acquire) || !g_table || !memory_base || size == 0)
			return;
		const uint64_t base = (uint64_t)memory_base;
		const uint64_t pageSize = (uint64_t)1 << g_pageShift;
		if (hostPtr >= base + kGuestSpan)
			return;
		uint64_t start = hostPtr < base ? base : hostPtr;
		uint64_t end = hostPtr + size;
		if (end < hostPtr || end > base + kGuestSpan)
			end = base + kGuestSpan;
		if (start >= end)
			return;
		uint64_t p = start & ~(pageSize - 1);
		const uint64_t endPage = (end + pageSize - 1) & ~(pageSize - 1);
		for (; p < endPage; p += pageSize)
		{
			size_t idx = 0;
			if (!GuestPageIndex(p, idx))
				continue;
			auto& w = g_table[idx];
			uint64_t s = w.load(std::memory_order_acquire);
			for (;;)
			{
				if (s & kTransition)
				{
					SpinPause();
					s = w.load(std::memory_order_acquire);
					continue;
				}
				if (!(s & (kWatched | kProt)))
					break; // never watched (or already retired clean): leave as-is
				const uint64_t claimed = s | kTransition; // keep prior state bits for exact restore
				if (!w.compare_exchange_weak(s, claimed, std::memory_order_acq_rel, std::memory_order_acquire))
					continue;
				BumpChunkSeq(p);
				break;
			}
		}
	}

	void EndMappingChange(uint64_t hostPtr, uint64_t size, bool ok)
	{
		if (g_ready.load(std::memory_order_acquire) && g_table && memory_base && size != 0)
		{
			const uint64_t base = (uint64_t)memory_base;
			const uint64_t pageSize = (uint64_t)1 << g_pageShift;
			if (hostPtr < base + kGuestSpan)
			{
				uint64_t start = hostPtr < base ? base : hostPtr;
				uint64_t end = hostPtr + size;
				if (end < hostPtr || end > base + kGuestSpan)
					end = base + kGuestSpan;
				if (start < end)
				{
					uint64_t p = start & ~(pageSize - 1);
					const uint64_t endPage = (end + pageSize - 1) & ~(pageSize - 1);
					for (; p < endPage; p += pageSize)
					{
						size_t idx = 0;
						if (!GuestPageIndex(p, idx))
							continue;
						auto& w = g_table[idx];
						uint64_t s = w.load(std::memory_order_acquire);
						for (;;)
						{
							if (!(s & kTransition))
								break;
							// ok: forget mapping-scoped watch state (including retirement and late-retry budget) but keep epoch so
							// generations never repeat; failed: restore exact pre-change state by clearing TRANSITION.
							const uint64_t next = ok ? MakeState(EpochOf(s), 0) : (s & ~kTransition);
							if (!w.compare_exchange_weak(s, next, std::memory_order_acq_rel, std::memory_order_acquire))
								continue;
							break;
						}
					}
				}
			}
		}
		g_hostIoDepth.fetch_sub(1, std::memory_order_release);
	}

	void EndHostWrite()
	{
		g_hostIoDepth.fetch_sub(1, std::memory_order_release);
	}

}

extern "C" bool WyLazyWatch_ProtectPage(uint64_t hostPage, uint32_t* epochOut)
{
	uint32_t e = 0;
	if (!WyLazyWatch::ProtectPage(hostPage, e))
		return false;
	if (epochOut)
		*epochOut = e;
	return true;
}

extern "C" bool WyLazyWatch_IsClean(uint64_t hostPage, uint32_t epoch)
{
	return WyLazyWatch::IsClean(hostPage, epoch);
}

extern "C" bool WyLazyWatch_ArePagesClean(uint64_t hostBase, uint32_t pageSize, const uint32_t* epochs, size_t count)
{
	return WyLazyWatch::ArePagesClean(hostBase, pageSize, epochs, count);
}

extern "C" bool WyLazyWatch_GetChunkSeqs(uint64_t hostBase, uint32_t size, uint32_t* seq0Out, uint32_t* seq1Out)
{
	uint32_t s0 = 0, s1 = 0;
	if (!WyLazyWatch::GetChunkSeqs(hostBase, size, s0, s1))
		return false;
	if (seq0Out) *seq0Out = s0;
	if (seq1Out) *seq1Out = s1;
	return true;
}

extern "C" int WyLazyWatch_BeginHostWrite(uint64_t hostPtr, uint64_t size)
{
	return WyLazyWatch::BeginHostWrite(hostPtr, size) ? 1 : 0;
}

extern "C" void WyLazyWatch_EndHostWrite()
{
	WyLazyWatch::EndHostWrite();
}

extern "C" void WyLazyWatch_BeginMappingChange(uint64_t hostPtr, uint64_t size)
{
	WyLazyWatch::BeginMappingChange(hostPtr, size);
}

extern "C" void WyLazyWatch_EndMappingChange(uint64_t hostPtr, uint64_t size, int ok)
{
	WyLazyWatch::EndMappingChange(hostPtr, size, ok != 0);
}

extern "C" void WyLazyWatch_NoteRangePermission(uint64_t hostPtr, uint64_t size, int writable)
{
	if (!WyLazyWatch_IsProcessEnabled())
		return;
	WyLazyWatch::NoteRangePermission(hostPtr, size, writable != 0);
}

extern "C" bool WyLazyWatch_UnprotectRange(uint64_t hostPtr, uint64_t size)
{
	return WyLazyWatch::UnprotectRange(hostPtr, size);
}

extern "C" uint32_t WyLazyWatch_GetHostPageShift()
{
	return WyLazyWatch::EnsureTable() ? WyLazyWatch::g_pageShift : 0;
}

extern "C" void WyLazyWatch_GetStats(uint32_t* protectOk, uint32_t* protectFail, uint32_t* faults)
{
	if (protectOk) *protectOk = WyLazyWatch::g_protectOk.load(std::memory_order_relaxed);
	if (protectFail) *protectFail = WyLazyWatch::g_protectFail.load(std::memory_order_relaxed);
	if (faults) *faults = WyLazyWatch::g_faultCount.load(std::memory_order_relaxed);
}

void handlerDumpingSignal(int sig, siginfo_t *info, void *context)
{
	// OE399 C1: lazy vertex-snapshot page write-watch (atomically loses protection + bumps epoch)
	if (sig == SIGSEGV && WyLazyWatch::g_ready.load(std::memory_order_acquire))
	{
		uint64_t faultPc = 0;
#if defined(__aarch64__)
		faultPc = (uint64_t)((ucontext_t*)context)->uc_mcontext.pc;
#endif
		if (WyLazyWatch::OnFault((uint64_t)info->si_addr, info->si_code, faultPc))
			return;
	}
	// OE349m: writer-watch interception (must be first)
	#if defined(__aarch64__)
	if (sig == SIGSEGV && ExceptionHandlerWatchM::g_watchActive.load(std::memory_order_relaxed))
	{
		uint64_t fa = (uint64_t)info->si_addr;
		uint64_t base = ExceptionHandlerWatchM::g_watchBase.load(std::memory_order_relaxed);
		if (base != 0 && fa >= base && fa < base + 0x1000)
		{
			ucontext_t* ucw = (ucontext_t*)context;
			uint32 jfn = 0, joff = 0;
			bool jitFound = PPCRecompiler_debugFindFunctionByHostPC((void*)ucw->uc_mcontext.pc, &jfn, &joff);
			CrashLog_WriteLine(fmt::format("OE349m WATCH: cnt={} fa={:p} guestVA={:#x} hostPC={:p} jit={}",
				ExceptionHandlerWatchM::g_watchCount.load(), (void*)fa, fa - (uint64_t)memory_base,
				(void*)ucw->uc_mcontext.pc, jitFound ? fmt::format("ppc={:08x} off={:#x}", jfn, joff) : std::string("none")));
			auto* hCPUw = PPCInterpreter_getCurrentInstance();
			if (hCPUw)
			{
				CrashLog_WriteLine(fmt::format("OE349m WATCH gpr r0..r7: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
					(uint32)hCPUw->gpr[0], (uint32)hCPUw->gpr[1], (uint32)hCPUw->gpr[2], (uint32)hCPUw->gpr[3],
					(uint32)hCPUw->gpr[4], (uint32)hCPUw->gpr[5], (uint32)hCPUw->gpr[6], (uint32)hCPUw->gpr[7]));
				CrashLog_WriteLine(fmt::format("OE349m WATCH gpr r8..r15: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
					(uint32)hCPUw->gpr[8], (uint32)hCPUw->gpr[9], (uint32)hCPUw->gpr[10], (uint32)hCPUw->gpr[11],
					(uint32)hCPUw->gpr[12], (uint32)hCPUw->gpr[13], (uint32)hCPUw->gpr[14], (uint32)hCPUw->gpr[15]));
				CrashLog_WriteLine(fmt::format("OE349m WATCH gpr r24..r31: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
					(uint32)hCPUw->gpr[24], (uint32)hCPUw->gpr[25], (uint32)hCPUw->gpr[26], (uint32)hCPUw->gpr[27],
					(uint32)hCPUw->gpr[28], (uint32)hCPUw->gpr[29], (uint32)hCPUw->gpr[30], (uint32)hCPUw->gpr[31]));
				CrashLog_WriteLine(fmt::format("OE349m WATCH ip={:08x} lr={:08x}", (uint32)hCPUw->instructionPointer, (uint32)hCPUw->spr.LR));
			}
			mprotect((void*)base, 0x1000, PROT_READ | PROT_WRITE);
			int c = ExceptionHandlerWatchM::g_watchCount.fetch_add(1) + 1;
			if (c >= ExceptionHandlerWatchM::g_watchLimit.load(std::memory_order_relaxed))
			{
				ExceptionHandlerWatchM::g_watchActive = false;
				CrashLog_WriteLine("OE349m WATCH: limit reached, watch off");
			}
			return; // re-execute the faulting store
		}
	}
	#endif // __aarch64__
#if defined(ARCH_X86_64) && BOOST_OS_LINUX
	// Check for hardware breakpoints
	if (info->si_signo == SIGTRAP && info->si_code == TRAP_HWBKPT)
	{
		uint64 dr6 = _ReadDR6();
		g_gdbstub->HandleAccessException(dr6);
		return;
	}
#endif

    if(!CrashLog_Create())
        return; // give up if crashlog was already created
    fflush(nullptr); // OE349o48c: flush pre-crash stdio logs so probe points are not lost

    CrashLog_WriteLine(fmt::format("Fault: addr={:p} code={} tid={}", info->si_addr, info->si_code, (long)syscall(SYS_gettid)));
#if defined(__ANDROID__)
    {
        char comm[64] = {};
        char path[96];
        snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", (long)syscall(SYS_gettid));
        FILE* f = fopen(path, "r");
        if (f)
        {
            if (fgets(comm, sizeof(comm), f))
                comm[strcspn(comm, "\r\n")] = 0;
            fclose(f);
        }
        CrashLog_WriteLine(fmt::format("Thread: {}", comm));
    }
#endif

    char* sigName = strsignal(sig);
	if (sigName)
	{
		printf("%s!\n", sigName);
		CrashLog_WriteLine(fmt::format("Error: signal {}:", sigName));
	}
	else
	{
		// should never be the case
		printf("Unknown core dumping signal!\n");
		CrashLog_WriteLine(fmt::format("Error: signal {}:", sig));
	}

#if BOOST_PLAT_ANDROID
    {
        ucontext_t* uc = (ucontext_t*)context;
#if defined(__aarch64__)
        CrashLog_WriteLine(fmt::format("PC: {:p} LR: {:p} SP: {:p}", (void*)uc->uc_mcontext.pc, (void*)uc->uc_mcontext.regs[30], (void*)uc->uc_mcontext.sp));
        // OE349d: translate fault address into guest VA
        CrashLog_WriteLine(fmt::format("FAULT: host={:p} memory_base={:p} guestVA={:#x} si_code={}", (void*)uc->uc_mcontext.pc, (void*)memory_base, (uint64)info->si_addr - (uint64)memory_base, (int)info->si_code));
        for (int gi = 0; gi < 31; gi += 4)
        {
            CrashLog_WriteLine(fmt::format("REGS x{:02d}: {:016x} {:016x} {:016x} {:016x}", gi,
                (uint64)uc->uc_mcontext.regs[gi], (uint64)uc->uc_mcontext.regs[gi+1],
                (uint64)uc->uc_mcontext.regs[gi+2], (uint64)uc->uc_mcontext.regs[gi+3]));
        }
        {
            Dl_info dl{};
            if (dladdr((void*)uc->uc_mcontext.pc, &dl) && dl.dli_fbase)
                CrashLog_WriteLine(fmt::format("PCMOD: {} base={:p} off=0x{:x}", dl.dli_fname ? dl.dli_fname : "?", (void*)dl.dli_fbase, (uintptr_t)uc->uc_mcontext.pc - (uintptr_t)dl.dli_fbase));
        }
        {
            Dl_info dl{};
            uintptr_t lr = (uintptr_t)uc->uc_mcontext.regs[30];
            if (dladdr((void*)lr, &dl) && dl.dli_fbase)
                CrashLog_WriteLine(fmt::format("LRMOD: {} base={:p} off=0x{:x}", dl.dli_fname ? dl.dli_fname : "?", (void*)dl.dli_fbase, lr - (uintptr_t)dl.dli_fbase));
        }
        {
            uint32 jfn = 0, joff = 0;
            if (PPCRecompiler_debugFindFunctionByHostPC((void*)uc->uc_mcontext.pc, &jfn, &joff))
                CrashLog_WriteLine(fmt::format("OE349g: JIT func ppc={:08x} hostOff={:#x}", jfn, joff));
            else
                CrashLog_WriteLine("OE349g: JIT func not found for host PC");
        }
        // OE349b: dump emulated PPC state for guest-side crash diagnosis
        {
            auto* hCPU = PPCInterpreter_getCurrentInstance();
            if (hCPU)
            {
                CrashLog_WriteLine("GUEST: hCPU present");
                for (int gi = 0; gi < 32; gi += 4)
                {
                    CrashLog_WriteLine(fmt::format("GUEST gpr r{:02d}: {:08x} {:08x} {:08x} {:08x}", gi,
                        (uint32)hCPU->gpr[gi], (uint32)hCPU->gpr[gi+1],
                        (uint32)hCPU->gpr[gi+2], (uint32)hCPU->gpr[gi+3]));
                }
                CrashLog_WriteLine(fmt::format("GUEST ip: {:08x} lr: {:08x} remainingCycles: {} core: {}",
                    (uint32)hCPU->instructionPointer, (uint32)hCPU->spr.LR, (sint64)hCPU->remainingCycles, (uint32)hCPU->spr.UPIR));
                auto* curThread = coreinit::OSGetCurrentThread();
                if (curThread)
                {
                    const char* tname = curThread->threadName ? curThread->threadName.GetPtr() : "(null)";
                    CrashLog_WriteLine(fmt::format("GUEST thread: {:08x} entry: {:08x} state: {} name: {}",
                        (uint32)memory_getVirtualOffsetFromPointer(curThread), (uint32)curThread->entrypoint.GetMPTR(), (int)curThread->state.value(), tname ? tname : "(null)"));
                }
                else
                    CrashLog_WriteLine("GUEST thread: none");
                // OE349g: dump guest memory at r31 (PSQ event element, OE349h crash) / r23 (list owner) / r3
                for (int gr : {31, 23, 3})
                {
                    uint32 va = (uint32)hCPU->gpr[gr];
                    if (va < 0x1000)
                        continue;
                    uint32 dumpLen = 0x40;
                    if (gr == 31)
                    {
                        // dump from previous element (stride 0x48) through current element region
                        va -= 0x48;
                        dumpLen = 0xC0;
                    }
                    uint8* p = (uint8*)memory_getPointerFromVirtualOffset(va);
                    if (!p)
                        continue;
                    std::string hx;
                    for (uint32 b = 0; b < dumpLen; b++)
                        hx += fmt::format("{:02x}", p[b]);
                    CrashLog_WriteLine(fmt::format("OE349g: guest r{}={:08x} mem[0:{}]={}", gr, va, dumpLen, hx));
                }
                // OE349m: dump service table + descriptor + guest stack
                {
                    auto dumpVaM = [&](uint32 vaM, uint32 lenM, const char* tag) {
                        uint8* pM = (uint8*)memory_getPointerFromVirtualOffset(vaM);
                        if (!pM) { CrashLog_WriteLine(fmt::format("OE349m FD {}: va={:08x} unmapped", tag, vaM)); return; }
                        std::string hxM;
                        for (uint32 b = 0; b < lenM; b++) hxM += fmt::format("{:02x}", pM[b]);
                        CrashLog_WriteLine(fmt::format("OE349m FD {}: va={:08x} len={:x} {}", tag, vaM, lenM, hxM));
                    };
                    dumpVaM(0x1033DBC0, 0x100, "TBL");
                    dumpVaM(0x1033B884, 0x40, "DESC");
                    dumpVaM((uint32)hCPU->gpr[1], 0x80, "STACK");
                    // OE349m: vtable of r3 object + jump target page
                    {
                        uint32 r3 = (uint32)hCPU->gpr[3];
                        if (r3)
                        {
                            uint32 vt = *(uint32*)memory_getPointerFromVirtualOffset(r3);
                            CrashLog_WriteLine(fmt::format("OE349m FD r3={:08x} vptr={:08x}", r3, vt));
                            dumpVaM(vt, 0x100, "VT");
                        }
                        dumpVaM(0x00100000, 0x40, "TARGET");
                    }
                }
            }
            else
                CrashLog_WriteLine("GUEST: no hCPU on this thread");
        }
#elif defined(__x86_64__)
        CrashLog_WriteLine(fmt::format("PC: {:p} RSP: {:p}", (void*)uc->uc_mcontext.gregs[REG_RIP], (void*)uc->uc_mcontext.gregs[REG_RSP]));
#endif
    }
    AndroidPrintBacktrace();
#else
	void* backtraceArray[128];
	size_t size;

	// get void*'s for all entries on the stack
	size = backtrace(backtraceArray, 128);
    // replace the deepest entry with the actual crash address
#if defined(ARCH_X86_64) && BOOST_OS_LINUX > 0
    ucontext_t *uc = (ucontext_t *)context;
    backtraceArray[0] = (void *)uc->uc_mcontext.gregs[REG_RIP];
#endif

#if BOOST_OS_LINUX
	char** symbol_trace = backtrace_symbols(backtraceArray, size);

	if (symbol_trace)
	{
        DemangleAndPrintBacktrace(symbol_trace, size);
		free(symbol_trace);
	}
	else
	{
        CrashLog_WriteLine("Failed to read backtrace");
	}
#else
	backtrace_symbols_fd(backtraceArray, size, STDERR_FILENO);
#endif
#endif

    std::cerr << fmt::format("\nStacktrace and additional info written to:") << std::endl;
    std::cerr << cemuLog_GetLogFilePath().generic_string() << std::endl;

    CrashLog_SetOutputChannels(false, true);
    ExceptionHandler_LogGeneralInfo();
    CrashLog_SetOutputChannels(true, true);

	if (GetConfig().crash_dump == CrashDump::Enabled)
	{
		// reset signal handler to default and re-raise signal to dump core
		signal(sig, SIG_DFL);
		raise(sig);
		return;
	}
	// exit process ignoring all issues
	_Exit(1);
}

void handler_SIGINT(int sig)
{
	/*
	 * Received when pressing CTRL + C in a console
	 * Ideally should be exiting cleanly after saving settings but currently
	 * there's no clean exit pathway (at least on linux) and exiting the app
	 * by any mean ends up with a SIGABRT from the standard library destroying
	 * threads.
	 */
	_Exit(0);
}

// OE347diag: std::terminate handler - uncaught C++ exceptions abort with no visible
// message on Android (stderr is /dev/null); dump exception info into the crash log
static void handlerTerminate()
{
	if (CrashLog_Create())
	{
		if (std::current_exception())
		{
			try
			{
				std::rethrow_exception(std::current_exception());
			}
			catch (const std::exception& e)
			{
				CrashLog_WriteLine(fmt::format("Terminate: exception what={}", e.what()));
			}
			catch (...)
			{
				CrashLog_WriteLine("Terminate: non-standard exception");
			}
		}
		else
			CrashLog_WriteLine("Terminate: no active exception (direct abort)");
		AndroidPrintBacktrace();
	}
	std::abort();
}


void ExceptionHandler_Init()
{
	struct sigaction action;
	action.sa_flags = 0;
	sigfillset(&action.sa_mask); // don't allow signals to be interrupted

	action.sa_handler = handler_SIGINT;
	sigaction(SIGINT, &action, nullptr);
	sigaction(SIGTERM, &action, nullptr);

    action.sa_flags = SA_SIGINFO;
    action.sa_handler = nullptr;
	action.sa_sigaction = handlerDumpingSignal;
	sigaction(SIGABRT, &action, nullptr);
	sigaction(SIGBUS, &action, nullptr);
	sigaction(SIGFPE, &action, nullptr);
	sigaction(SIGILL, &action, nullptr);
	sigaction(SIGIOT, &action, nullptr);
	sigaction(SIGQUIT, &action, nullptr);
	sigaction(SIGSEGV, &action, nullptr);
	sigaction(SIGSYS, &action, nullptr);
	sigaction(SIGTRAP, &action, nullptr);
	// OE347diag: log uncaught C++ exceptions (stderr is lost on Android)
	std::set_terminate(handlerTerminate);
}
