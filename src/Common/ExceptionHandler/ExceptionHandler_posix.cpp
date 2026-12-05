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
#include "config/CemuConfig.h"
#include "util/helpers/StringHelpers.h"
#include "ExceptionHandler.h"
bool PPCRecompiler_debugFindFunctionByHostPC(void* hostPC, uint32* ppcAddrOut, uint32* hostOffsetOut);

#include "Cafe/HW/Espresso/Debugger/GDBStub.h"
#include "Cafe/HW/Espresso/Debugger/GDBBreakpoints.h"
#include "Cafe/HW/Espresso/PPCState.h" // OE349b
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h" // OE349b
namespace coreinit { extern ::OSThread_t* __currentCoreThread[3]; } // OE349j
#include <vector>
#include <algorithm>
extern std::vector<::OSThread_t*> s_activeThreads; extern ::SlimRWLock s_activeThreadListSRWLock; // OE349j
struct OE349JSwitchRec { uint64_t tsUs; int32_t core; void* from; void* to; uint32_t fromSrr0; }; // OE349j round6 (layout mirror)
struct OE349JBaseBSample { uint64_t tsUs; uint32_t val; }; // OE349j round8 (layout mirror)
extern OE349JBaseBSample g_basebRing[512]; extern uint32_t g_basebCount; // OE349j round8
extern OE349JSwitchRec g_switchHistRing[128]; extern uint32_t g_switchHistCount; // OE349j round5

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
    static char s_mapsBuf[2097152];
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
            // parse maps lines manually: <start>-<end> ... <path>
            uintptr_t __addr = *p;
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

        CrashLog_WriteLine(boost::core::demangle(symbolName.empty() ? "" : symbolName.data()), false);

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

// OE349j r24: writer-watch - page guard to identify the instruction writing
// elem+0xc. Handler logs, restores RW, returns; the store then re-executes.
namespace ExceptionHandlerWatch
{
	std::atomic<uint64_t> g_watchBase{ 0 };
	std::atomic<uint64_t> g_watchBase2{ 0 }; // OE349j r31: low window page
	std::atomic<uint64_t> g_watchBase3{ 0 }; // OE349j r31: MEM1 window page
	std::atomic<uint64_t> g_watchBase4{ 0 }; // OE349j r40: AK obj page
	std::atomic<bool> g_watchActive{ false };
	std::atomic<int> g_watchCount{ 0 };
	std::atomic<int> g_watchLimit{ 0 };
	std::atomic<int> g_watchCount4{ 0 }; // OE349j r43: page4 persistent watch
	std::atomic<int> g_watchLimit4{ 64 }; // OE349j r43
}

#include <sys/mman.h>
#include <atomic>

void ExceptionHandler_StartWriterWatch(uint64_t hostPageBase, int limit)
{
	mprotect((void*)hostPageBase, 0x1000, PROT_READ);
	ExceptionHandlerWatch::g_watchBase = hostPageBase;
	ExceptionHandlerWatch::g_watchCount = 0;
	ExceptionHandlerWatch::g_watchLimit = limit;
	ExceptionHandlerWatch::g_watchActive = true;
}

void ExceptionHandler_StartWriterWatchExtra(uint64_t hostPageBase2, uint64_t hostPageBase3, uint64_t hostPageBase4) // OE349j r31/r40
{
	if (hostPageBase2)
	{
		mprotect((void*)hostPageBase2, 0x1000, PROT_READ);
		ExceptionHandlerWatch::g_watchBase2 = hostPageBase2;
	}
	if (hostPageBase3)
	{
		mprotect((void*)hostPageBase3, 0x1000, PROT_READ);
		ExceptionHandlerWatch::g_watchBase3 = hostPageBase3;
	}
	if (hostPageBase4)
	{
		mprotect((void*)hostPageBase4, 0x1000, PROT_READ);
		ExceptionHandlerWatch::g_watchBase4 = hostPageBase4;
	}
}

int ExceptionHandler_ReArmWatchPage4() // OE349j r44: re-protect AK obj page for persistent writer watch
{
	uint64_t base4 = ExceptionHandlerWatch::g_watchBase4.load(std::memory_order_relaxed);
	if (base4 == 0)
		return -1;
	if (!ExceptionHandlerWatch::g_watchActive.load(std::memory_order_relaxed))
		return -2;
	if (ExceptionHandlerWatch::g_watchCount4.load(std::memory_order_relaxed) >= ExceptionHandlerWatch::g_watchLimit4.load(std::memory_order_relaxed))
		return -3;
	return mprotect((void*)base4, 0x1000, PROT_READ);
}

// handle signals that would dump core, print stacktrace and then dump depending on config
void handlerDumpingSignal(int sig, siginfo_t *info, void *context)
{
	// OE349j r24: writer-watch interception (must be first)
	#if defined(__aarch64__)
	if (sig == SIGSEGV && ExceptionHandlerWatch::g_watchActive.load(std::memory_order_relaxed))
	{
		uint64_t fa = (uint64_t)info->si_addr;
		int pageIdx = 0; // OE349j r31: multi-page watch
		uint64_t base = ExceptionHandlerWatch::g_watchBase.load(std::memory_order_relaxed);
		if (base != 0 && fa >= base && fa < base + 0x1000)
			pageIdx = 1;
		uint64_t base2 = ExceptionHandlerWatch::g_watchBase2.load(std::memory_order_relaxed);
		if (pageIdx == 0 && base2 != 0 && fa >= base2 && fa < base2 + 0x1000)
			pageIdx = 2;
		uint64_t base3 = ExceptionHandlerWatch::g_watchBase3.load(std::memory_order_relaxed);
		if (pageIdx == 0 && base3 != 0 && fa >= base3 && fa < base3 + 0x1000)
			pageIdx = 3;
		uint64_t base4 = ExceptionHandlerWatch::g_watchBase4.load(std::memory_order_relaxed);
		if (pageIdx == 0 && base4 != 0 && fa >= base4 && fa < base4 + 0x1000)
			pageIdx = 4;
		if (pageIdx != 0)
		{
			if (pageIdx == 2)
				base = base2;
			else if (pageIdx == 3)
				base = base3;
			else if (pageIdx == 4)
				base = base4;
			ucontext_t* ucw = (ucontext_t*)context;
			uint32 jfn = 0, joff = 0;
			bool jitFound = PPCRecompiler_debugFindFunctionByHostPC((void*)ucw->uc_mcontext.pc, &jfn, &joff);
			CrashLog_WriteLine(fmt::format("OE349j WATCH: page={} cnt={} fa={:p} guestVA={:#x} hostPC={:p} jit={}",
				pageIdx, ExceptionHandlerWatch::g_watchCount.load(), (void*)fa, fa - (uint64_t)memory_base,
				(void*)ucw->uc_mcontext.pc, jitFound ? fmt::format("ppc={:08x} off={:#x}", jfn, joff) : std::string("none")));
			auto* hCPUw = PPCInterpreter_getCurrentInstance();
			if (hCPUw)
			{
				CrashLog_WriteLine(fmt::format("OE349j WATCH gpr r0..r7: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
					(uint32)hCPUw->gpr[0], (uint32)hCPUw->gpr[1], (uint32)hCPUw->gpr[2], (uint32)hCPUw->gpr[3],
					(uint32)hCPUw->gpr[4], (uint32)hCPUw->gpr[5], (uint32)hCPUw->gpr[6], (uint32)hCPUw->gpr[7]));
				CrashLog_WriteLine(fmt::format("OE349j WATCH gpr r24..r31: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
					(uint32)hCPUw->gpr[24], (uint32)hCPUw->gpr[25], (uint32)hCPUw->gpr[26], (uint32)hCPUw->gpr[27],
					(uint32)hCPUw->gpr[28], (uint32)hCPUw->gpr[29], (uint32)hCPUw->gpr[30], (uint32)hCPUw->gpr[31]));
				CrashLog_WriteLine(fmt::format("OE349j WATCH gpr r8..r15: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}", // OE349j r41
					(uint32)hCPUw->gpr[8], (uint32)hCPUw->gpr[9], (uint32)hCPUw->gpr[10], (uint32)hCPUw->gpr[11],
					(uint32)hCPUw->gpr[12], (uint32)hCPUw->gpr[13], (uint32)hCPUw->gpr[14], (uint32)hCPUw->gpr[15]));
				CrashLog_WriteLine(fmt::format("OE349j WATCH gpr r16..r23: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}", // OE349j r41
					(uint32)hCPUw->gpr[16], (uint32)hCPUw->gpr[17], (uint32)hCPUw->gpr[18], (uint32)hCPUw->gpr[19],
					(uint32)hCPUw->gpr[20], (uint32)hCPUw->gpr[21], (uint32)hCPUw->gpr[22], (uint32)hCPUw->gpr[23]));
				CrashLog_WriteLine(fmt::format("OE349j WATCH ip={:08x} lr={:08x}", (uint32)hCPUw->instructionPointer, (uint32)hCPUw->spr.LR));
			}
			mprotect((void*)base, 0x1000, PROT_READ | PROT_WRITE);
			if (pageIdx == 4)
			{
				int c4 = ExceptionHandlerWatch::g_watchCount4.fetch_add(1) + 1;
				if (c4 >= ExceptionHandlerWatch::g_watchLimit4.load(std::memory_order_relaxed))
				{
					ExceptionHandlerWatch::g_watchBase4.store(0); // stop further re-arm
					CrashLog_WriteLine("OE349j r43: page4 watch exhausted, re-arm off");
				}
			}
			else
			{
				int c = ExceptionHandlerWatch::g_watchCount.fetch_add(1) + 1;
				if (c >= ExceptionHandlerWatch::g_watchLimit.load(std::memory_order_relaxed))
				{
					ExceptionHandlerWatch::g_watchActive = false;
					CrashLog_WriteLine("OE349j WATCH: limit reached, watch off");
				}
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
                // OE349i: array head validation for 034ec760 crash
                // r30 = this->[0x80] (array base, loop-invariant so snapshot is reliable), r21 = index
                {
                    uint32 r23v = (uint32)hCPU->gpr[23];
                    uint32 r30v = (uint32)hCPU->gpr[30];
                    uint32 r21v = (uint32)hCPU->gpr[21];
                    uint32 r31v = (uint32)hCPU->gpr[31];
                    CrashLog_WriteLine(fmt::format("OE349i: r21={:08x} r30(arrBase)={:08x} r31snap={:08x} r31snap-r30={:08x} idxCheck={}",
                        r21v, r30v, r31v, r31v - r30v, r30v ? (uint32)((r31v - r30v) / 0x48) : 0));
                    if (r23v >= 0x1000)
                    {
                        uint8* p23 = (uint8*)memory_getPointerFromVirtualOffset(r23v);
                        if (p23)
                            CrashLog_WriteLine(fmt::format("OE349i: this[80]={:08x} this[84]={:08x}",
                                *(uint32*)(p23 + 0x80), *(uint32*)(p23 + 0x84)));
                    }
                    if (r30v >= 0x1000)
                    {
                        uint8* pArr = (uint8*)memory_getPointerFromVirtualOffset(r30v);
                        if (pArr)
                        {
                            // OE349i round3: full array region dump to find pattern transition point
                            for (uint32 seg = 0; seg < 3; seg++)
                            {
                                std::string hx2;
                                for (uint32 b = seg * 0x300; b < (seg + 1) * 0x300; b++)
                                    hx2 += fmt::format("{:02x}", pArr[b]);
                                CrashLog_WriteLine(fmt::format("OE349i: arr+{:#x} mem={}", seg * 0x300, hx2));
                            }
                        }
                    }
                }
                // OE349j: identify concurrent writer - dump per-core current guest threads
                {
                    for (uint32 ci = 0; ci < 3; ci++)
                    {
                        ::OSThread_t* t = coreinit::__currentCoreThread[ci];
                        if (!t)
                        {
                            CrashLog_WriteLine(fmt::format("OE349j: core{} current=null", ci));
                            continue;
                        }
                        const char* tname = t->threadName ? t->threadName.GetPtr() : "(null)";
                        CrashLog_WriteLine(fmt::format("OE349j: core{} thread={:08x} state={} name={} srr0={:08x} entry={:08x}",
                            ci, memory_getVirtualOffsetFromPointer(t), (int)t->state.value(), tname ? tname : "(null)", t->context.srr0, t->entrypoint.GetMPTR()));
                    }
                }
                // OE349j round4b: dump READY threads (recently preempted - writer candidates)
                {
                    s_activeThreadListSRWLock.LockRead();
                    std::vector<::OSThread_t*> threads = s_activeThreads;
                    s_activeThreadListSRWLock.UnlockRead();
                    for (auto* t : threads)
                    {
                        if (!t || t->state.value() != ::OSThread_t::THREAD_STATE::STATE_READY)
                            continue;
                        const char* tname = t->threadName ? t->threadName.GetPtr() : "(null)";
                        CrashLog_WriteLine(fmt::format("OE349j: READY thread={:08x} name={} srr0={:08x} entry={:08x} affinity={:08x} basePriority={}",
                            memory_getVirtualOffsetFromPointer(t), tname ? tname : "(null)", t->context.srr0, t->entrypoint.GetMPTR(), (uint32)t->context.affinity, (int)t->basePriority));
                    }
                }
                // OE349j round4c: dump WAITING threads (writer likely asleep after writing)
                {
                    s_activeThreadListSRWLock.LockRead();
                    std::vector<::OSThread_t*> threads = s_activeThreads;
                    s_activeThreadListSRWLock.UnlockRead();
                    for (auto* t : threads)
                    {
                        if (!t || t->state.value() != ::OSThread_t::THREAD_STATE::STATE_WAITING)
                            continue;
                        const char* tname = t->threadName ? t->threadName.GetPtr() : "(null)";
                        CrashLog_WriteLine(fmt::format("OE349j: WAITING thread={:08x} name={} srr0={:08x} entry={:08x} affinity={:08x} basePriority={}",
                            memory_getVirtualOffsetFromPointer(t), tname ? tname : "(null)", t->context.srr0, t->entrypoint.GetMPTR(), (uint32)t->context.affinity, (int)t->basePriority));
                    }
                }
                // OE349j round5: dump recent switch history (writer identification)
                {
                    uint32 cnt = g_switchHistCount;
                    auto nameOf = [](void* p) -> const char*
                    {
                        if (!p) return "(null)";
                        ::OSThread_t* t = (::OSThread_t*)p;
                        return t->threadName ? t->threadName.GetPtr() : "(null)";
                    };
                    auto isAk = [](void* p) -> bool
                    {
                        if (!p) return false;
                        ::OSThread_t* t = (::OSThread_t*)p;
                        const char* n = t->threadName ? t->threadName.GetPtr() : nullptr;
                        if (t->entrypoint.GetMPTR() == 0x03599250 || t->entrypoint.GetMPTR() == 0x0353a4e8 || t->entrypoint.GetMPTR() == 0x035e044c || t->entrypoint.GetMPTR() == 0x0368a49c)
                            return true;
                        return n && (strncmp(n, "AK::", 4) == 0 || strcmp(n, "MainSound") == 0);
                    };
                    for (uint32 k = 0; k < 4096 && k < cnt; k++)
                    {
                        uint32 idx = (cnt - 1 - k) % 4096;
                        const OE349JSwitchRec& r = g_switchHistRing[idx];
                        if (!isAk(r.from) && !isAk(r.to))
                            continue;
                        CrashLog_WriteLine(fmt::format("OE349j: SW{} core={} {}({:08x},srr0={:08x}) -> {}({:08x}) ts={}",
                            k, r.core, nameOf(r.from), r.from ? memory_getVirtualOffsetFromPointer(r.from) : 0, r.fromSrr0, nameOf(r.to), r.to ? memory_getVirtualOffsetFromPointer(r.to) : 0, (uint64)r.tsUs));
                    }
                }
                // OE349j round8: dump baseB value-change sequence
                {
                    uint32 bcnt = g_basebCount;
                    uint32 last = 0xFFFFFFFFu;
                    uint32 printed = 0;
                    for (uint32 k = 0; k < 512 && k < bcnt && printed < 64; k++)
                    {
                        uint32 idx = (bcnt - 1 - k) % 512;
                        const OE349JBaseBSample& s = g_basebRing[idx];
                        if (s.val != last)
                        {
                            CrashLog_WriteLine(fmt::format("OE349j: B8[-{}] ts={} baseB={:08x}", k, (uint64)s.tsUs, s.val));
                            last = s.val;
                            printed++;
                        }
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
