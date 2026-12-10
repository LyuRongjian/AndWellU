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

void handlerDumpingSignal(int sig, siginfo_t *info, void *context)
{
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
