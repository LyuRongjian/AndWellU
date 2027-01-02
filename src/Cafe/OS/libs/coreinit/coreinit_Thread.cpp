#if defined(__ANDROID__)
#include <sys/system_properties.h>
#include "util/helpers/HostCpuAffinity.h" // OE368
#endif
#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/HW/Espresso/PPCCpuProf.h" // OE363: [C] guest CPU 归因
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/RPL/rpl_structs.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Scheduler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_GHS.h"
#include "Cafe/OS/libs/snd_core/ax.h"
#include "Cafe/HW/Espresso/Debugger/GDBStub.h"
#include "Cafe/HW/Espresso/Interpreter/PPCInterpreterInternal.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/CafeSystem.h" // OE349o6
#include "util/crypto/crc32.h" // OE349o6
#include <cstdio> // OE349o6
#include <chrono> // OE349p16
#include <atomic> // OE349p16
#include "config/ActiveSettings.h"

#include "util/helpers/Semaphore.h"
#include "util/helpers/ConcurrentQueue.h"
#include "util/Fiber/Fiber.h"

#include "util/helpers/helpers.h"

#ifdef __arm64__
#if defined(__clang__)
#include <arm_acle.h>
#elif defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

static void ConfigureHostFloatingPointEnvironment()
{
#if defined(ARCH_X86_64)
	_mm_setcsr(_mm_getcsr() | 0x8000);
#elif defined(__arm64__)
	// enable flush-to-zero and preserve NaN signs and payloads (FZ=1, DN=0)
#if defined(__clang__)
	__arm_wsr64("fpcr", (__arm_rsr64("fpcr") | (1 << 24)) & ~(1 << 25));
#elif defined(__GNUC__)
	__builtin_aarch64_set_fpcr((__builtin_aarch64_get_fpcr() | (1 << 24)) & ~(1 << 25));
#elif defined(_MSC_VER)
	_WriteStatusReg(ARM64_FPCR, (_ReadStatusReg(ARM64_FPCR) | (1 << 24)) & ~(1 << 25));
#endif
#endif
}

SlimRWLock s_activeThreadListSRWLock;
std::vector<OSThread_t*> s_activeThreads;

void nnNfp_update();

namespace coreinit
{
#ifdef __arm64__
	void __OSFiberThreadEntry(uint32, uint32);
#else
	void __OSFiberThreadEntry(void* thread);
#endif
	void __OSAddReadyThreadToRunQueue(OSThread_t* thread);
	void __OSRemoveThreadFromRunQueues(OSThread_t* thread);
};

namespace coreinit
{
	// scheduler state
	std::atomic<bool> sSchedulerActive;
	std::vector<std::thread> sSchedulerThreads;
	std::mutex sSchedulerStateMtx;

	CafeStaticVar<OSThreadQueue> g_activeThreadQueue{coreinit::g_coreinitStaticData}; // list of all threads (can include non-detached inactive threads)

	// OE349o27: sleep/yield diagnostics
	std::atomic<uint32> g_o27_sleepTicksCalls{0};
	std::atomic<uint32> g_o27_sleepThreadCalls{0};
	std::atomic<uint32> g_o27_yieldCalls{0};

	CafeStaticVar<OSThreadQueue, 3> g_coreRunQueue{coreinit::g_coreinitStaticData};
	CounterSemaphore g_coreRunQueueThreadCount[3];

	bool g_isMulticoreMode;

	thread_local uint32 t_assignedCoreIndex;
	thread_local Fiber* t_schedulerFiber;

	struct OSHostThread
	{
		OSHostThread(OSThread_t* thread) : m_thread(thread), m_fiber((void(*)(void*))__OSFiberThreadEntry, this, this)
		{
		}

		~OSHostThread() = default;

		OSThread_t* m_thread;
		Fiber m_fiber;
		// padding (used as stack memory in recompiler)
		uint8  padding[1024 * 128];
		PPCInterpreter_t ppcInstance;
		uint32 selectedCore;
	};

	void SuspendActiveThreads()
	{
		std::vector<OSThread_t*> threads;
		s_activeThreadListSRWLock.LockRead();
		threads = s_activeThreads;
		s_activeThreadListSRWLock.UnlockRead();

		if (threads.empty())
			return;

		__OSLockScheduler();

		for (auto* thread : threads)
			__OSSuspendThreadNolock(thread);

		__OSUnlockScheduler();
	}

	void ResumeActiveThreads()
	{
		std::vector<OSThread_t*> threads;
		s_activeThreadListSRWLock.LockRead();
		threads = s_activeThreads;
		s_activeThreadListSRWLock.UnlockRead();

		if (threads.empty())
			return;

		__OSLockScheduler();

		for (auto* thread : threads)
			__OSResumeThreadInternal(thread, 1);

		__OSUnlockScheduler();
	}

	std::unordered_map<OSThread_t*, OSHostThread*> s_threadToFiber;

	bool __CemuIsMulticoreMode()
	{
		return g_isMulticoreMode;
	}

	// create host thread (fiber) that will be used to run the PPC instance
	// note that host threads are fibers and not actual threads
	void __OSCreateHostThread(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		cemu_assert_debug(s_threadToFiber.find(thread) == s_threadToFiber.end());

		OSHostThread* hostThread = new OSHostThread(thread);
		s_threadToFiber.emplace(thread, hostThread);
	}

	// delete host thread
	void __OSDeleteHostThread(OSThread_t* thread)
	{
		static OSHostThread* _deleteQueue = nullptr;
		cemu_assert_debug(__OSHasSchedulerLock());

		if (_deleteQueue)
		{
			delete _deleteQueue;
			_deleteQueue = nullptr;
		}

		// delete with a delay (using queue of length 1)
		// since the fiber might still be in use right now we have to delay the deletion

		auto hostThread = s_threadToFiber[thread];
		s_threadToFiber.erase(thread);
		_deleteQueue = hostThread;
	}

	// add thread to active queue
	void __OSActivateThread(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());

		g_activeThreadQueue->addThread(thread, &thread->activeThreadChain); // todo - check if thread already in queue

		s_activeThreadListSRWLock.LockWrite();
		cemu_assert_debug(std::find(s_activeThreads.begin(), s_activeThreads.end(), thread) == s_activeThreads.end()); // thread should not be in list already
		s_activeThreads.push_back(thread);
		__OSCreateHostThread(thread);

		s_activeThreadListSRWLock.UnlockWrite();
	}

	// remove thread from active queue. Reset id and state
	void __OSDeactivateThread(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());

		// remove thread from active thread list
		s_activeThreadListSRWLock.LockWrite();
		auto it = std::find(s_activeThreads.begin(), s_activeThreads.end(), thread);
		cemu_assert(it != s_activeThreads.end());
		s_activeThreads.erase(it);
		s_activeThreadListSRWLock.UnlockWrite();
		
		g_activeThreadQueue->removeThread(thread, &thread->activeThreadChain); // todo - check if thread in queue
		
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_NONE);
		thread->id = 0x8000;

		__OSTLSFreeForThread(thread);
		__OSDeleteHostThread(thread);
	}

	bool __OSIsThreadActive(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		s_activeThreadListSRWLock.LockWrite();
		bool isInActiveList = std::find(s_activeThreads.begin(), s_activeThreads.end(), thread) != s_activeThreads.end();
		s_activeThreadListSRWLock.UnlockWrite();
		return isInActiveList;
	}

	// thread
	OSThread_t* __currentCoreThread[3] = {};

	void OSSetCurrentThread(uint32 coreIndex, OSThread_t* thread)
	{
		if (coreIndex < 3)
			__currentCoreThread[coreIndex] = thread;
	}

	OSThread_t* OSGetCurrentThread()
	{
		PPCInterpreter_t* currentInstance = PPCInterpreter_getCurrentInstance();
		if (currentInstance == nullptr)
			return nullptr;
		return __currentCoreThread[currentInstance->spr.UPIR];
	}

	void threadEntry(PPCInterpreter_t* hCPU)
	{
		OSThread_t* currentThread = coreinit::OSGetCurrentThread();
		uint32 r3 = hCPU->gpr[3];
		uint32 r4 = hCPU->gpr[4];
		uint32 lr = hCPU->spr.LR;

		// cpp exception init callback
		//const uint32 im = OSDisableInterrupts(); -> on an actual Wii U interrupts are disabled for this callback, but there are games that yield the thread in the callback (see Angry Birds Star Wars)
		if (gCoreinitData->__cpp_exception_init_ptr != MPTR_NULL)
		{
			PPCCoreCallback(_swapEndianU32(gCoreinitData->__cpp_exception_init_ptr), &currentThread->crt.eh_globals);
		}
		//OSRestoreInterrupts(im);
		// forward to thread entrypoint
		hCPU->spr.LR = lr;
		hCPU->gpr[3] = r3;
		hCPU->gpr[4] = r4;
		hCPU->instructionPointer = currentThread->entrypoint.GetMPTR();
	}

	void coreinitExport_OSExitThreadDepr(PPCInterpreter_t* hCPU);

	void __OSInitContext(OSContext_t* ctx, MEMPTR<void> initialIP, MEMPTR<void> initialStackPointer)
	{
		ctx->SetContextMagic();
		ctx->gpr[0] = 0; // r0 is left uninitialized on console?
		for(auto& it : ctx->gpr)
			it = 0;
		ctx->gpr[1] = _swapEndianU32(initialStackPointer.GetMPTR());
		ctx->gpr[2] = _swapEndianU32(RPLLoader_GetSDA2Base());
		ctx->gpr[13] = _swapEndianU32(RPLLoader_GetSDA1Base());
		ctx->srr0 = initialIP.GetMPTR();
		ctx->cr = 0;
		ctx->ukn0A8 = 0;
		ctx->ukn0AC = 0;
		ctx->gqr[0] = 0;
		ctx->gqr[1] = 0;
		ctx->gqr[2] = 0;
		ctx->gqr[3] = 0;
		ctx->gqr[4] = 0;
		ctx->gqr[5] = 0;
		ctx->gqr[6] = 0;
		ctx->gqr[7] = 0;
		ctx->dsi_dar = 0;
		ctx->srr1 = 0x9032;
		ctx->xer = 0;
		ctx->dsi_dsisr = 0;
		ctx->upir = 0;
		ctx->boostCount = 0;
		ctx->state = 0;
		for(auto& it : ctx->coretime)
			it = 0;
		ctx->starttime = 0;
		ctx->ghs_errno = 0;
		ctx->upmc1 = 0;
		ctx->upmc2 = 0;
		ctx->upmc3 = 0;
		ctx->upmc4 = 0;
		ctx->ummcr0 = 0;
		ctx->ummcr1 = 0;
	}

	void __OSThreadInit(OSThread_t* thread, MEMPTR<void> entrypoint, uint32 argInt, MEMPTR<void> argPtr, MEMPTR<void> stackTop, uint32 stackSize, sint32 priority, uint32 upirCoreIndex, OSThread_t::THREAD_TYPE threadType)
	{
		thread->effectivePriority = priority;
		thread->type = threadType;
		thread->basePriority = priority;
		thread->SetThreadMagic();
		thread->id = 0x8000;
		thread->waitAlarm = nullptr;
		thread->entrypoint = entrypoint;
		thread->quantumTicks = 0;
		if(entrypoint)
		{
			thread->state = OSThread_t::THREAD_STATE::STATE_READY;
			thread->suspendCounter = 1;
		}
		else
		{
			thread->state = OSThread_t::THREAD_STATE::STATE_NONE;
			thread->suspendCounter = 0;
		}
		thread->exitValue = (uint32)-1;
		thread->requestFlags = OSThread_t::REQUEST_FLAG_BIT::REQUEST_FLAG_NONE;
		thread->pendingSuspend = 0;
		thread->suspendResult = 0xFFFFFFFF;
		thread->coretimeSumQuantumStart = 0;
		thread->deallocatorFunc = nullptr;
		thread->cleanupCallback = nullptr;
		thread->waitingForFastMutex = nullptr;
		thread->stateFlags = 0;
		thread->waitingForMutex = nullptr;
		memset(&thread->crt, 0, sizeof(thread->crt));
		static_assert(sizeof(thread->crt) == 0x1D8);
		thread->tlsBlocks = nullptr;
		thread->numAllocatedTLSBlocks = 0;
		thread->tlsStatus = 0;
		OSInitThreadQueueEx(&thread->joinQueue, thread);
		OSInitThreadQueueEx(&thread->suspendQueue, thread);
		thread->mutexQueue.ukn08 = thread;
		thread->mutexQueue.ukn0C = 0;
		thread->mutexQueue.tail = nullptr;
		thread->mutexQueue.head = nullptr;
		thread->ownedFastMutex.next = nullptr;
		thread->ownedFastMutex.prev = nullptr;
		thread->contendedFastMutex.next = nullptr;
		thread->contendedFastMutex.prev = nullptr;

		MEMPTR<void> alignedStackTop{MEMPTR<void>(stackTop).GetMPTR() & 0xFFFFFFF8};
		MEMPTR<uint32be> alignedStackTop32{alignedStackTop};
		alignedStackTop32[-1] = 0;
		alignedStackTop32[-2] = 0;

		__OSInitContext(&thread->context, MEMPTR<void>(PPCInterpreter_makeCallableExportDepr(threadEntry)), (void*)(alignedStackTop32.GetPtr() - 2));
		thread->stackBase = stackTop; // without alignment
		thread->stackEnd = ((uint8*)stackTop.GetPtr() - stackSize);
		thread->context.upir = upirCoreIndex;
		thread->context.lr = _swapEndianU32(PPCInterpreter_makeCallableExportDepr(coreinitExport_OSExitThreadDepr));
		thread->context.gpr[3] = _swapEndianU32(argInt);
		thread->context.gpr[4] = _swapEndianU32(argPtr.GetMPTR());

		*(uint32be*)((uint8*)stackTop.GetPtr() - stackSize) = 0xDEADBABE;
		thread->alarmRelatedUkn = 0;
		for(auto& it : thread->specificArray)
			it = nullptr;
		thread->context.fpscr.fpscr = 4;
		for(sint32 i=0; i<32; i++)
		{
			thread->context.fp_ps0[i] = 0.0;
			thread->context.fp_ps1[i] = 0.0;
		}
		thread->context.gqr[2] = 0x40004;
		thread->context.gqr[3] = 0x50005;
		thread->context.gqr[4] = 0x60006;
		thread->context.gqr[5] = 0x70007;

		for(sint32 i=0; i<Espresso::CORE_COUNT; i++)
			thread->context.coretime[i] = 0;

		// currentRunQueue and waitQueueLink is not initialized by COS and instead overwritten without validation
		// since we already have integrity checks in other functions, lets initialize it here
		for(sint32 i=0; i<Espresso::CORE_COUNT; i++)
			thread->currentRunQueue[i] = nullptr;
		thread->waitQueueLink.prev = nullptr;
		thread->waitQueueLink.next = nullptr;

		thread->wakeTimeRelatedUkn2 = 0;
		thread->wakeUpCount = 0;
		thread->wakeUpTime = 0;
		thread->wakeTimeRelatedUkn1 = 0x7FFFFFFFFFFFFFFF;
		thread->quantumTicks = 0;
		thread->coretimeSumQuantumStart = 0;
		thread->totalCycles = 0;

		for(auto& it : thread->padding68C)
			it = 0;
	}

	void SetThreadAffinityToCore(OSThread_t* thread, uint32 coreIndex)
	{
		cemu_assert_debug(coreIndex < 3);
		thread->attr &= ~(OSThread_t::ATTR_BIT::ATTR_AFFINITY_CORE0 | OSThread_t::ATTR_BIT::ATTR_AFFINITY_CORE1 | OSThread_t::ATTR_BIT::ATTR_AFFINITY_CORE2 | OSThread_t::ATTR_BIT::ATTR_UKN_010);
		thread->context.affinity &= 0xFFFFFFF8;
		if (coreIndex == 0)
		{
			thread->attr |= OSThread_t::ATTR_BIT::ATTR_AFFINITY_CORE0;
			thread->context.affinity |= (1<<0);
		}
		else if (coreIndex == 1)
		{
			thread->attr |= OSThread_t::ATTR_BIT::ATTR_AFFINITY_CORE1;
			thread->context.affinity |= (1<<1);
		}
		else // if (coreIndex == 2)
		{
			thread->attr |= OSThread_t::ATTR_BIT::ATTR_AFFINITY_CORE2;
			thread->context.affinity |= (1<<2);
		}
	}

	void __OSCreateThreadOnActiveThreadWorkaround(OSThread_t* thread)
	{
		__OSLockScheduler();
		bool isThreadStillActive = __OSIsThreadActive(thread);
		if (isThreadStillActive)
		{
			// workaround for games that restart threads before they correctly entered stopped/moribund state
			// seen in Fast Racing Neo at boot (0x020617BC OSCreateThread)
			cemuLog_log(LogType::Force, "Game attempting to re-initialize existing thread");
			while ((thread->state == OSThread_t::THREAD_STATE::STATE_READY || thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING) && thread->suspendCounter == 0)
			{
				// wait for thread to finish
				__OSUnlockScheduler();
				OSSleepTicks(ESPRESSO_TIMER_CLOCK / 2000); // sleep 0.5ms
				__OSLockScheduler();
			}
			if (__OSIsThreadActive(thread) && thread->state == OSThread_t::THREAD_STATE::STATE_MORIBUND)
			{
				cemuLog_log(LogType::Force, "Calling OSCreateThread() on thread which is still active (Thread exited without detached flag). Forcing OSDetachThread()...");
				__OSUnlockScheduler();
				OSDetachThread(thread);
				__OSLockScheduler();
			}

		}
		cemu_assert_debug(__OSIsThreadActive(thread) == false);
		__OSUnlockScheduler();
	}

	bool __OSCreateThreadInternal2(OSThread_t* thread, MEMPTR<void> entrypoint, uint32 argInt, MEMPTR<void> argPtr, MEMPTR<void> stackBase, uint32 stackSize, sint32 priority, uint32 attrBits, OSThread_t::THREAD_TYPE threadType)
	{
		cemuLog_log(LogType::Force, "OSCreateThreadInternal2 thread={} entry={:08x} stack={:08x} size={:x} prio={} attr={:x} type={}", (void*)thread, entrypoint.GetMPTR(), stackBase.GetMPTR(), stackSize, priority, attrBits, (uint32)threadType);
		__OSCreateThreadOnActiveThreadWorkaround(thread);
		OSThread_t* currentThread = OSGetCurrentThread();
		if (priority < 0 || priority >= 32)
		{
			cemuLog_log(LogType::Force, "OSCreateThreadInternal2 FAIL priority {}", priority);
			cemuLog_log(LogType::APIErrors, "OSCreateThreadInternal: Thread priority must be in range 0-31");
			return false;
		}
		if (threadType == OSThread_t::THREAD_TYPE::TYPE_IO)
		{
			priority = priority + 0x20;
		}
		else if (threadType == OSThread_t::THREAD_TYPE::TYPE_APP)
		{
			priority = priority + 0x40;
		}
		if(attrBits >= 0x20 || stackBase == nullptr || stackSize == 0)
		{
			cemuLog_log(LogType::Force, "OSCreateThreadInternal2 FAIL attr={:x} stack={:08x} size={:x}", attrBits, stackBase.GetMPTR(), stackSize);
			cemuLog_logDebug(LogType::APIErrors, "OSCreateThreadInternal: Invalid attributes, stack base or size");
			return false;
		}
		uint32 im = OSDisableInterrupts();
		__OSLockScheduler(thread);

		uint32 coreIndex = PPCInterpreter_getCurrentInstance() ? OSGetCoreId() : 1;
		__OSThreadInit(thread, entrypoint, argInt, argPtr, stackBase, stackSize, priority, coreIndex, threadType);
		thread->threadName = nullptr;
		thread->context.affinity = attrBits & 7;
		thread->attr = attrBits;
		if ((attrBits & 7) == 0) // if no explicit affinity is given, use the current core
			SetThreadAffinityToCore(thread, OSGetCoreId());
		if(currentThread)
		{
			for(sint32 i=0; i<Espresso::CORE_COUNT; i++)
			{
				thread->dsiCallback[i] = currentThread->dsiCallback[i];
				thread->isiCallback[i] = currentThread->isiCallback[i];
				thread->programCallback[i] = currentThread->programCallback[i];
				thread->perfMonCallback[i] = currentThread->perfMonCallback[i];
				thread->alignmentExceptionCallback[i] = currentThread->alignmentExceptionCallback[i];
			}
			thread->context.srr1 = thread->context.srr1 | (currentThread->context.srr1 & 0x900);
			thread->context.fpscr.fpscr = thread->context.fpscr.fpscr | (currentThread->context.fpscr.fpscr & 0xF8);
		}
		else
		{
			for(sint32 i=0; i<Espresso::CORE_COUNT; i++)
			{
				thread->dsiCallback[i] = 0;
				thread->isiCallback[i] = 0;
				thread->programCallback[i] = 0;
				thread->perfMonCallback[i] = 0;
				thread->alignmentExceptionCallback[i] = nullptr;
			}
		}
		if (entrypoint)
		{
			thread->id = 0x8000;
			__OSActivateThread(thread); // also handles adding the thread to g_activeThreadQueue
		}
		__OSUnlockScheduler(thread);
		OSRestoreInterrupts(im);
		// recompile entry point function
		if (entrypoint)
			PPCRecompiler_recompileIfUnvisited(entrypoint.GetMPTR());
		return true;
	}

	bool OSCreateThreadType(OSThread_t* thread, MPTR entryPoint, sint32 numParam, void* ptrParam, void* stackTop, sint32 stackSize, sint32 priority, uint32 attr, OSThread_t::THREAD_TYPE threadType)
	{
		if(threadType != OSThread_t::THREAD_TYPE::TYPE_APP && threadType != OSThread_t::THREAD_TYPE::TYPE_IO)
		{
			cemuLog_logDebug(LogType::APIErrors, "OSCreateThreadType: Invalid thread type");
			cemu_assert_suspicious();
			return false;
		}
		return __OSCreateThreadInternal2(thread, MEMPTR<void>(entryPoint), numParam, ptrParam, stackTop, stackSize, priority, attr, threadType);
	}

	bool OSCreateThread(OSThread_t* thread, MPTR entryPoint, sint32 numParam, void* ptrParam, void* stackTop, sint32 stackSize, sint32 priority, uint32 attr)
	{
		return __OSCreateThreadInternal2(thread, MEMPTR<void>(entryPoint), numParam, ptrParam, stackTop, stackSize, priority, attr, OSThread_t::THREAD_TYPE::TYPE_APP);
	}

	// similar to OSCreateThreadType, but can be used to create any type of thread
	bool __OSCreateThreadType(OSThread_t* thread, MPTR entryPoint, sint32 numParam, void* ptrParam, void* stackTop, sint32 stackSize, sint32 priority, uint32 attr, OSThread_t::THREAD_TYPE threadType)
	{
		return __OSCreateThreadInternal2(thread, MEMPTR<void>(entryPoint), numParam, ptrParam, stackTop, stackSize, priority, attr, threadType);
	}

	bool OSRunThread(OSThread_t* thread, MPTR funcAddress, sint32 numParam, void* ptrParam)
	{
		__OSLockScheduler();

		cemu_assert_debug(PPCInterpreter_getCurrentInstance() == nullptr || OSGetCurrentThread() != thread); // called on self, what should this function do?

		if (thread->state != OSThread_t::THREAD_STATE::STATE_NONE && thread->state != OSThread_t::THREAD_STATE::STATE_MORIBUND)
		{
			// unsure about this case
			cemuLog_logDebug(LogType::Force, "OSRunThread called on thread which cannot be ran");
			__OSUnlockScheduler();
			return false;
		}

		if (thread->state == OSThread_t::THREAD_STATE::STATE_MORIBUND)
		{
			thread->state = OSThread_t::THREAD_STATE::STATE_NONE;
			coreinit::__OSDeactivateThread(thread);
			coreinit::__OSRemoveThreadFromRunQueues(thread);
		}

		// set thread state
		// todo - this should fully reinitialize the thread?

		thread->entrypoint = funcAddress;
		thread->context.srr0 = PPCInterpreter_makeCallableExportDepr(threadEntry);
		thread->context.lr = _swapEndianU32(PPCInterpreter_makeCallableExportDepr(coreinitExport_OSExitThreadDepr));
		thread->context.gpr[3] = _swapEndianU32(numParam);
		thread->context.gpr[4] = _swapEndianU32(memory_getVirtualOffsetFromPointer(ptrParam));
		thread->suspendCounter = 0;	// verify

		MPTR threadMPTR = memory_getVirtualOffsetFromPointer(thread);

		coreinit::__OSActivateThread(thread);
		thread->state = OSThread_t::THREAD_STATE::STATE_READY;

		__OSAddReadyThreadToRunQueue(thread);

		__OSUnlockScheduler();

		return true;
	}

	void OSExitThread(sint32 exitValue)
	{
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		hCPU->gpr[3] = exitValue;
		OSThread_t* currentThread = coreinit::OSGetCurrentThread();

		// thread cleanup callback
		if (currentThread->cleanupCallback)
		{
			currentThread->stateFlags = _swapEndianU32(_swapEndianU32(currentThread->stateFlags) | 0x00000001);
			PPCCoreCallback(currentThread->cleanupCallback.GetMPTR(), currentThread, currentThread->stackEnd);
		}
		// cpp exception cleanup
		if (gCoreinitData->__cpp_exception_cleanup_ptr != 0 && currentThread->crt.eh_globals != nullptr)
		{
			PPCCoreCallback(_swapEndianU32(gCoreinitData->__cpp_exception_cleanup_ptr), &currentThread->crt.eh_globals);
			currentThread->crt.eh_globals = nullptr;
		}
		// set exit code
		currentThread->exitValue = exitValue;

		__OSLockScheduler();

		// release held synchronization primitives
		if (!currentThread->mutexQueue.isEmpty())
		{
			cemuLog_log(LogType::Force, "OSExitThread: Thread is holding mutexes");
			while (true)
			{
				OSMutex* mutex = currentThread->mutexQueue.getFirst();
				if (!mutex)
					break;
				if (mutex->owner != currentThread)
				{
					cemuLog_log(LogType::Force, "OSExitThread: Thread is holding mutex which it doesn't own");
					currentThread->mutexQueue.removeMutex(mutex);
					continue;
				}
				coreinit::OSUnlockMutexInternal(mutex);
			}
		}
		// todo - release all fast mutexes

		// handle join queue
		if (!currentThread->joinQueue.isEmpty())
			currentThread->joinQueue.wakeupEntireWaitQueue(false);
	
		if ((currentThread->attr & 8) != 0)
		{
			// deactivate thread since it is detached
			currentThread->state = OSThread_t::THREAD_STATE::STATE_NONE;
			coreinit::__OSDeactivateThread(currentThread);
			// queue call to thread deallocator if set
			if (!currentThread->deallocatorFunc.IsNull())
				__OSQueueThreadDeallocation(currentThread);
		}
		else
		{
			// non-detached threads remain active
			currentThread->state = OSThread_t::THREAD_STATE::STATE_MORIBUND;
		}
		PPCCore_switchToSchedulerWithLock();
	}

	void OSSetThreadSpecific(uint32 index, void* value)
	{
		OSThread_t* currentThread = OSGetCurrentThread();
		if (index >= (uint32)currentThread->specificArray.size())
			return;
		currentThread->specificArray[index] = value;
	}

	void* OSGetThreadSpecific(uint32 index)
	{
		OSThread_t* currentThread = OSGetCurrentThread();
		if (index >= (uint32)currentThread->specificArray.size())
			return nullptr;
		return currentThread->specificArray[index].GetPtr();
	}

	void OSSetThreadName(OSThread_t* thread, const char* name)
	{
		thread->threadName = name;
	}

	const char* OSGetThreadName(OSThread_t* thread)
	{
		return thread->threadName.GetPtr();
	}

	void coreinitExport_OSExitThreadDepr(PPCInterpreter_t* hCPU)
	{
		ppcDefineParamU32(exitCode, 0);
		OSExitThread(exitCode);
	}

	void OSYieldThread()
	{
		g_o27_yieldCalls.fetch_add(1);
		PPCCore_switchToScheduler();
	}


// OE349o36: high-frequency throttled-sleep collapse (e.g. MH3G gfc loader coroutines
// sleeping ~40ms per element via a shared ticker). Detect per-LR sleep frequency;
// once a LR sleeps >240x/s with sizeable ticks, collapse its sleeps so loading
// proceeds at normal pace. Normal low-frequency sleeps (animation, waits) untouched.
namespace oe349o36 {
	struct SleepLrRec
	{
		std::atomic<uint32> lr{ 0 };
		std::atomic<uint32> cnt{ 0 };
		std::atomic<uint64> winStart{ 0 };
		std::atomic<uint32> shrunk{ 0 };
		std::atomic<int> state{ 0 }; // 0=observing, 1=confirmed throttle
	};
	static SleepLrRec s_recs[8];
	static std::atomic<uint32> s_confirmedCount{ 0 };

	static constexpr uint64 kWindowTicks = 15539062ull;   // ~1s at ESPRESSO_TIMER_CLOCK
	static constexpr uint32 kRateThreshold = 24;         // sleeps per second
	static constexpr uint64 kMinTicks = 0x4000;           // ~1.6ms; shorter sleeps ignored
	static constexpr uint32 kLogEvery = 4096;

	// OE349o37: capture guest ctx at known throttle LRs (dead-loop hunt)
	static std::atomic<uint32> s_o37_cnt{ 0 };
	static std::atomic<bool> s_o41_done{ false };
	static void oe349o41_DumpStubs()
	{
		bool exp = false;
		if (!s_o41_done.compare_exchange_strong(exp, true))
			return;
		const uint32 stubs[] = { 0x02ae8010, 0x02ae7ee0, 0x02ab2888, 0x02ab4320, 0x03a00b40 };
		for (uint32 sa : stubs)
		{
			cemuLog_log(LogType::Force, "OE349o41: code {:08x}:", sa);
			for (uint32 i = 0; i < 0x40; i += 4)
				cemuLog_log(LogType::Force, "OE349o41:  {:08x}: {:08x}", sa + i, memory_readU32(sa + i));
		}
		cemuLog_log(LogType::Force, "OE349o41: obj 100a7cb8:");
		for (uint32 i = 0; i < 0x30; i += 4)
			cemuLog_log(LogType::Force, "OE349o41:  {:08x}: {:08x}", 0x100a7cb8 + i, memory_readU32(0x100a7cb8 + i));
	}
	static void oe349o37_DumpCtx(uint32 lr, uint64 ticks)
	{
		// OE349o47fix: probe disabled - the stack-walk ASCII probe below reads raw guest
		// pointers that may be unmapped (e.g. guestVA 0x5ce3a8d0) and faults in
		// memory_readU8 -> SIGSEGV kills the title during gfc load. Re-enable only
		// with a mapped-address guard.
		if (true) return;
		uint32 c = s_o37_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
		if ((c % 3000) != 1)
			return;
		if (lr == 0x02b15b90 || lr == 0x02ae803c)
		{
			oe349o41_DumpStubs();
			PPCInterpreter_t* hC = PPCInterpreter_getCurrentInstance();
			uint32 r30 = hC->gpr[30];
			if (r30 >= 0x10000000)
			{
				for (uint32 off = 0x30; off <= 0x50; off += 4)
					cemuLog_log(LogType::Force, "OE349o41: r30obj {:03x}: {:08x}", off, memory_readU32(r30 + off));
			}
		}
		PPCInterpreter_t* hCPU = PPCInterpreter_getCurrentInstance();
		if (!hCPU)
			return;
		std::string regs = "";
		for (int i = 2; i <= 12; i++)
			regs += fmt::format("r{}={:08x} ", i, hCPU->gpr[i]);
		cemuLog_log(LogType::Force, "OE349o37: lr={:08x} ticks={:08x} iter={} {}", lr, (uint32)ticks, c, regs);
		if (c <= 3 && lr == 0x02ae803c && hCPU->gpr[7] >= 0x10000000)
		{
			uint32 obj = hCPU->gpr[7];
			for (int i = 0; i < 0x80; i += 4)
				cemuLog_log(LogType::Force, "OE349o37: obj[{:02x}] {:08x}", i, memory_readU32(obj + i));
		}
		// dump guest stack around r1 (caller frames hold ExecuteMethodR args)
		uint32 r1 = hCPU->gpr[1];
		if (r1 > 0x400 && r1 < 0x7FFF0000)
		{
			for (int i = 0; i < 0x800; i += 4)
			{
				uint32 addr = r1 - 0x200 + i;
				uint32 v = memory_readU32(addr);
				cemuLog_log(LogType::Force, "OE349o37: stk {:08x}: {:08x}", addr, v);
				if (v >= 0x10000000 && v < 0x7F000000 && (v & 3) == 0)
				{
					// try to read ASCII at v+8 (gfc HString: vtable,len,ptr... probe +0..+0x20)
					for (uint32 off = 0; off <= 0x10; off += 4)
					{
						uint32 sp = memory_readU32(v + off);
						if (sp >= 0x10000000 && sp < 0x7F000000)
						{
							char tmp[25];
							int L = 0;
							for (; L < 24; L++)
							{
								uint8 ch = memory_readU8(sp + L);
								if (ch < 0x20 || ch > 0x7e) break;
								tmp[L] = (char)ch;
							}
							tmp[L] = 0;
							if (L >= 4)
								cemuLog_log(LogType::Force, "OE349o37:   str@{:08x}+{}: \"{}\"", v, off, tmp);
						}
					}
				}
			}
		}
	}

	uint64 MaybeShrinkSleep(uint64 ticks, uint32 lr)
	{
		// OE349o86: wait-queue object dump for the gfc loader threads. Their wait queue
		// (0x38A71EF8/0x38A71F48 pair, 0x38A6BF48) never touches OSEvent/OSSleepThread
		// APIs, so dump the bytes around it while queued to identify the object type.
		static uint32 s_qdumpCount = 0;
		static uint32 s_qdumpMatch = 0;
		if (lr != 0 && cemuLog_spam() && s_qdumpCount < 5)
		{
			OSThread_t* o86t = OSGetCurrentThread();
			if (o86t)
			{
				uint32 tptr = MEMPTR<void>(o86t).GetMPTR();
				if (tptr == 0x28ABFCC0 || tptr == 0x28AC00E0)
				{
					if (s_qdumpMatch < 3)
					{
						s_qdumpMatch++;
						cemuLog_log(LogType::Force, "OE349o86: match thr={:08x} wq={:08x} ticks={:08x} lr={:08x}", tptr, o86t->currentWaitQueue.GetBEValue(), (uint32)ticks, lr);
					}
					uint32 wq = o86t->currentWaitQueue.GetBEValue();
					if (wq >= 0x10000000 && wq < 0x7F000000)
					{
						s_qdumpCount++;
						cemuLog_log(LogType::Force, "OE349o86: loader waitQ={:08x} thr={:08x} ticks={:08x} lr={:08x} n={}", wq, tptr, (uint32)ticks, lr, s_qdumpCount);
						for (int off = -0x30; off < 0x30; off += 32)
						{
							uint32 base = wq + off;
							cemuLog_log(LogType::Force, "OE349o86: qdump {:08x}: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
								base, memory_readU32(base), memory_readU32(base+4), memory_readU32(base+8), memory_readU32(base+12),
								memory_readU32(base+16), memory_readU32(base+20), memory_readU32(base+24), memory_readU32(base+28));
						}
					}
				}
			}
		}
		// OE349o86: [S2] probe - guest sleeps in the 3.2-160ms band (movie gfc loader
		// crawls at 40ms/element; H264DECExecute frame-wait polls at exactly 10ms =
		// 6215620 ticks, previously invisible above the old 48ms cutoff).
		// [S3] tag9 catches sub-3.2ms sleeps: during the 34s freeze the loader thread
		// stops sleeping in the tag6 band entirely, so check if it switched to tiny
		// sleeps or busy-waiting (a: ticks, b: LR, c: thread ptr).
		// OE349o86: [P] tag10 - register snapshot at the movie player's 100ms poll
		// sleep (lr 0x2C8D2E0). The thread polls an in-memory condition 343x/34.3s
		// during the CG freeze; register deltas across samples reveal what it waits on.
		// (Must run before the band checks below: its ticks fall inside the tag6 band.)
		if (ticks == 6215625 && lr == 46694016)
		{
			auto ppcInst = PPCInterpreter_getCurrentInstance();
			if (ppcInst)
				FPSTrace_VideoEvent(10, (uint32)ppcInst->gpr[3], (uint32)ppcInst->gpr[4], (uint32)ppcInst->gpr[5]);
			FPSTrace_VideoEvent(6, (uint32)ticks, lr, MEMPTR<void>(OSGetCurrentThread()).GetMPTR());
		}
		else if (false && ticks >= 200000 && ticks <= 10000000 && lr != 0)
			FPSTrace_VideoEvent(6, (uint32)ticks, lr, MEMPTR<void>(OSGetCurrentThread()).GetMPTR()); // disabled: trace spam
		// OE349p14: movie ctx diff probe. The 10ms poll wrapper sleeps with
		// return LR 0x295E740 and preserves the main loop's r31 = movie context
		// pointer. Snapshot-diff ctx[0x000..0x0D40] every 10th sleep (~100ms) so
		// fields advancing at clock/audio rate (the A/V sync variable) stand out
		// as consistently-changing words. tag14 a=ctx offset, b=old, c=new.
		// NOTE: must run BEFORE the generic tag28 movie-region branch below.
		else if (lr == 0x295E740)
		{
			auto ppcInst = PPCInterpreter_getCurrentInstance();
			if (ppcInst && cemuLog_spam())
			{
				uint32 ctxAddr = (uint32)ppcInst->gpr[31];
				static uint32 s_ctxBase = 0;
				static std::vector<uint32> s_prev;
				static uint32 s_count = 0;
				if (s_ctxBase != ctxAddr || s_prev.empty())
				{
					s_ctxBase = ctxAddr;
					s_prev.assign(848, 0);
					s_count = 0;
					FPSTrace_VideoEvent(14, 0xF0000001, ctxAddr, 0);
				}
				const uint32* mem = (const uint32*)memory_getPointerFromVirtualOffset(ctxAddr);
				if ((s_count++ % 10) == 0)
				{
					for (uint32 i = 0; i < 848; i++)
					{
						if (mem[i] != s_prev[i])
						{
							FPSTrace_VideoEvent(14, i * 4, s_prev[i], mem[i]);
							s_prev[i] = mem[i];
						}
					}
				}
				// OE349p15: log the movie playback clock (ctx+0x2EC, ~1/1024s units,
				// discovered by the diff above) at EVERY 10ms poll — measures whether
				// the game's media time advances smoothly or in audio-burst jumps.
				FPSTrace_VideoEvent(15, 0x2EC, _swapEndianU32(mem[0x2EC / 4]), s_count);
			}
		}
		// OE349p10b: movie player thread wait probe - LR inside the MH3G movie
		// player module (0x2950000-0x2960000, where the gfc loader/poll loop and
		// the frame callback 0x295C260 live). Logs every sleep from that code so
		// the stall windows show exactly which wait the player thread sits in.
		else if (false && lr >= 0x2950000 && lr < 0x2960000 && lr != 0)
			FPSTrace_VideoEvent(28, (uint32)ticks, lr, MEMPTR<void>(OSGetCurrentThread()).GetMPTR()); // disabled: trace spam
		else if (ticks == 62156 && lr == 43378924)
		{
			// OE354: this is the movie player's 1ms poll. Measure how long the poll
			// actually took: if the sleep overshoots to tens of ms while the process is
			// demonstrably running, the player thread is being held up by something we
			// do not have a probe on yet, and every one of those overshoots is a stall
			// in what the game presents.
			{
				static thread_local int64_t s_lastPollMs = 0;
				int64_t nowMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
				if (s_lastPollMs != 0)
				{
					int64_t dtPoll = nowMs - s_lastPollMs;
					if (dtPoll > 15)
						FPSTrace_VideoEvent(33, (uint32)dtPoll, (uint32)(dtPoll > 0xFFFFFFFF ? 0xFFFFFFFF : dtPoll), 0);
				}
				s_lastPollMs = nowMs;
			}
			auto ppcInst = PPCInterpreter_getCurrentInstance();
			if (ppcInst)
			{
				FPSTrace_VideoEvent(11, (uint32)ppcInst->gpr[3], (uint32)ppcInst->gpr[4], (uint32)ppcInst->gpr[5]);
				FPSTrace_VideoEvent(12, (uint32)ppcInst->gpr[6], (uint32)ppcInst->gpr[7], (uint32)ppcInst->gpr[8]);
				// OE349o86: [STACK] the gfc loader crawls here during the CG freeze with
				// ~19ms of unaccounted work per iteration and no FS reads. Dump the guest
				// stack (caller frames) + remaining GPRs once per second while the loader
				// is in this state to identify the loop it is stuck in.
				static uint32 s_loaderStackLastMs = 0;
				uint32 loaderThr = MEMPTR<void>(OSGetCurrentThread()).GetMPTR();
				if ((loaderThr == 0x28ABFCC0 || loaderThr == 0x28AC00E0) && cemuLog_spam())
				{
					uint32 nowMs = (uint32)(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
					if (nowMs - s_loaderStackLastMs > 1000)
					{
						s_loaderStackLastMs = nowMs;
						cemuLog_log(LogType::Force, "OE349o86: ldstack thr={:08x} gpr1={:08x} r3={:08x} r4={:08x} r5={:08x} r6={:08x} r7={:08x} r8={:08x} r9={:08x} r10={:08x} r11={:08x} r12={:08x}",
							loaderThr, (uint32)ppcInst->gpr[1], (uint32)ppcInst->gpr[3], (uint32)ppcInst->gpr[4], (uint32)ppcInst->gpr[5],
							(uint32)ppcInst->gpr[6], (uint32)ppcInst->gpr[7], (uint32)ppcInst->gpr[8], (uint32)ppcInst->gpr[9],
							(uint32)ppcInst->gpr[10], (uint32)ppcInst->gpr[11], (uint32)ppcInst->gpr[12]);
						uint32 r1 = (uint32)ppcInst->gpr[1];
						if (r1 > 0x10000000 && r1 < 0x7F000000)
						{
							for (uint32 off = 0; off < 0x180; off += 32)
							{
								uint32 base = r1 + off;
								cemuLog_log(LogType::Force, "OE349o86: lstk {:08x}: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
									base, memory_readU32(base), memory_readU32(base+4), memory_readU32(base+8), memory_readU32(base+12),
									memory_readU32(base+16), memory_readU32(base+20), memory_readU32(base+24), memory_readU32(base+28));
							}
						}
					}
				}
				// sample the wait queue only while the loader thread is actually queued
				// on a sync object (wq != 0); 5 samples spread over the session
				static uint32 s_qdumpCount = 0;
				if (s_qdumpCount < 5 && cemuLog_spam())
				{
					OSThread_t* o86t = OSGetCurrentThread();
					uint32 wq = o86t->currentWaitQueue.GetBEValue();
					if (wq != 0)
					{
						s_qdumpCount++;
						cemuLog_log(LogType::Force, "OE349o86: loader waitQ={:08x} thr={:08x} n={}", wq, MEMPTR<void>(o86t).GetMPTR(), s_qdumpCount);
						if (wq >= 0x10000000 && wq < 0x7F000000)
						{
							for (int off = -0x30; off < 0x30; off += 32)
							{
								uint32 base = wq + off;
								cemuLog_log(LogType::Force, "OE349o86: qdump {:08x}: {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}",
									base, memory_readU32(base), memory_readU32(base+4), memory_readU32(base+8), memory_readU32(base+12),
									memory_readU32(base+16), memory_readU32(base+20), memory_readU32(base+24), memory_readU32(base+28));
							}
						}
					}
				}
			}
		}
		else if (ticks >= 4000 && ticks < 200000 && lr != 0 && WyPerf_FPSTraceSleepEnabled())
			FPSTrace_SleepEvent((uint32)ticks, lr, MEMPTR<void>(OSGetCurrentThread()).GetMPTR());
#if defined(__ANDROID__)
		// OE349o86: A/B kill switch - setprop debug.andwellu.o36 0 (restart required)
		// disables sleep collapsing entirely, restoring vanilla sleep pacing.
		static const bool s_o36Enabled = []()
		{
			char v[PROP_VALUE_MAX]{};
			if (__system_property_get("debug.andwellu.o36", v) > 0)
				return atoi(v) != 0;
			return true;
		}();
		if (!s_o36Enabled)
			return ticks;
#endif
		if (ticks < kMinTicks || lr == 0)
			return ticks;
		SleepLrRec* rec = nullptr;
		SleepLrRec* freeSlot = nullptr;
		for (auto& r : s_recs)
		{
			uint32 exp = r.lr.load(std::memory_order_relaxed);
			if (exp == lr)
			{
				rec = &r;
				break;
			}
			if (exp == 0 && !freeSlot)
				freeSlot = &r;
		}
		if (!rec)
		{
			if (freeSlot)
			{
				uint32 exp2 = 0;
				if (freeSlot->lr.compare_exchange_strong(exp2, lr, std::memory_order_relaxed))
					rec = freeSlot;
			}
			else
				return ticks; // table full
		}
		if (rec->state.load(std::memory_order_relaxed) == 1)
		{
			uint64 shrunk = ticks / 64;
			if (shrunk < 128)
				shrunk = 128;
			uint32 sc = rec->shrunk.fetch_add(1, std::memory_order_relaxed) + 1;
			if ((sc % kLogEvery) == 1)
				if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o36: throttled LR={:08x} shrunk {:08x}->{:08x} (total shrunk={})", lr, (uint32)ticks, (uint32)shrunk, s_confirmedCount.load());
			if (lr == 0x02ae803c || lr == 0x02b15b90 || lr == 0x02ae8038)
				oe349o37_DumpCtx(lr, ticks);
			return shrunk;
		}
		// observing
		uint32 c = rec->cnt.fetch_add(1, std::memory_order_relaxed) + 1;
		uint64 ws = rec->winStart.load(std::memory_order_relaxed);
		uint64 now = OSGetTime();
		if (ws == 0)
		{
			rec->winStart.compare_exchange_strong(ws, now);
			return ticks;
		}
		uint64 elapsed = now - ws;
		if (elapsed >= kWindowTicks)
		{
			// evaluate rate
			uint32 rate = (uint32)((uint64)c * kWindowTicks / elapsed);
			uint32 c0 = c;
			rec->cnt.store(0, std::memory_order_relaxed);
			rec->winStart.store(now, std::memory_order_relaxed);
			if (rate >= kRateThreshold && (uint64)rate * ticks >= kWindowTicks / 2)
			{
				int st = 0;
				if (rec->state.compare_exchange_strong(st, 1))
				{
					s_confirmedCount.fetch_add(1);
					if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o36: confirmed throttle LR={:08x} rate={}/s lastTicks={:08x} (confirmed={})", lr, rate, (uint32)ticks, s_confirmedCount.load());
				}
			}
		}
		return ticks;
	}

	uint32 oe349o36_GetConfirmed()
	{
		return s_confirmedCount.load(std::memory_order_relaxed);
	}

	uint32 oe349o36_GetShrunk()
	{
		uint32 total = 0;
		for (auto& r : s_recs)
			total += r.shrunk.load(std::memory_order_relaxed);
		return total;
	}
} // namespace oe349o36

	void _OSSleepTicks_alarmHandler(uint64 currentTick, void* context)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		OSThreadQueue* threadQueue = (OSThreadQueue*)context;
		threadQueue->wakeupEntireWaitQueue(false);
	}

	void OSSleepTicks(uint64 ticks)
	{
		uint32 o36lr = 0;
		if (PPCInterpreter_getCurrentInstance())
			o36lr = PPCInterpreter_getCurrentInstance()->spr.LR;
		ticks = oe349o36::MaybeShrinkSleep(ticks, o36lr);

		g_o27_sleepTicksCalls.fetch_add(1);
		if ((g_o27_sleepTicksCalls.load() % 200) == 1)
		{
			uint32 o28lr = 0;
			if (PPCInterpreter_getCurrentInstance())
				o28lr = PPCInterpreter_getCurrentInstance()->spr.LR;
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o27: OSSleepTicks #{} ticks={:016x} core={} lr={:08x}", g_o27_sleepTicksCalls.load(), ticks, PPCInterpreter_getCurrentCoreIndex(), o28lr);
		}
		cemu_assert_debug(__OSHasSchedulerLock() == false);
		StackAllocator<OSThreadQueue> _threadQueue;
		OSInitThreadQueue(_threadQueue.GetPointer());
		__OSLockScheduler();
		OSHostAlarm* hostAlarm = OSHostAlarmCreate(OSGetTime() + ticks, 0, _OSSleepTicks_alarmHandler, _threadQueue.GetPointer());
		_threadQueue.GetPointer()->queueAndWait(OSGetCurrentThread());
		OSHostAlarmDestroy(hostAlarm);
		__OSUnlockScheduler();
	}

	void OSDetachThread(OSThread_t* thread)
	{
		__OSLockScheduler();
		thread->attr |= OSThread_t::ATTR_BIT::ATTR_DETACHED;
		if (thread->state == OSThread_t::THREAD_STATE::STATE_MORIBUND)
		{
			// exit thread
			// ?

			// todo -> call deallocator
			thread->state = OSThread_t::THREAD_STATE::STATE_NONE;
			thread->id = 0x8000;
			coreinit::__OSDeactivateThread(thread);
			if (!thread->joinQueue.isEmpty())
			{
				// handle join queue
				thread->joinQueue.wakeupEntireWaitQueue(true);
			}
		}
		__OSUnlockScheduler();
	}

	bool OSJoinThread(OSThread_t* thread, uint32be* exitValue)
	{
		__OSLockScheduler();

		if ((thread->attr & OSThread_t::ATTR_DETACHED) == 0 && thread->state != OSThread_t::THREAD_STATE::STATE_MORIBUND)
		{
			cemu_assert_debug(thread->joinQueue.isEmpty());
			// thread still running, wait in join queue
			thread->joinQueue.queueAndWait(OSGetCurrentThread());
		}
		else if (thread->state != OSThread_t::THREAD_STATE::STATE_MORIBUND)
		{
			// cannot join detached and active threads
			cemuLog_logDebug(LogType::Force, "Cannot join detached active thread");
			__OSUnlockScheduler();
			return false;
		}

		// thread already ended and is still attached, get return value
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_MORIBUND);
		cemu_assert_debug((thread->attr & OSThread_t::ATTR_DETACHED) == 0);
		if (exitValue)
			*exitValue = thread->exitValue;
		// end thread
		thread->state = OSThread_t::THREAD_STATE::STATE_NONE;
		__OSDeactivateThread(thread);
		coreinit::__OSRemoveThreadFromRunQueues(thread);
		thread->id = 0x8000;

		if (!thread->deallocatorFunc.IsNull())
		{
			__OSQueueThreadDeallocation(thread);
			PPCCore_switchToSchedulerWithLock(); // make sure the deallocation function runs before we return
		}

		__OSUnlockScheduler();

		return true;
	}

	// adds the thread to each core's run queue if in runable state
	void __OSAddReadyThreadToRunQueue(OSThread_t* thread)
	{
        cemu_assert_debug(MMU_IsInPPCMemorySpace(thread));
        cemu_assert_debug(thread->IsValidMagic());
		cemu_assert_debug(__OSHasSchedulerLock());

		if (thread->state != OSThread_t::THREAD_STATE::STATE_READY)
			return;
		if (thread->suspendCounter != 0)
			return;
		for (sint32 i = 0; i < PPC_CORE_COUNT; i++)
		{
			if (thread->currentRunQueue[i] != nullptr)
				continue; // already on the queue
			// check affinity
			if(!thread->context.hasCoreAffinitySet(i))
				continue;
			g_coreRunQueue.GetPtr()[i].addThread(thread, thread->linkRun + i);
			thread->currentRunQueue[i] = (g_coreRunQueue.GetPtr() + i);
			g_coreRunQueueThreadCount[i].increment();
		}
	}

	void __OSRemoveThreadFromRunQueues(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		for (sint32 i = 0; i < PPC_CORE_COUNT; i++)
		{
			if(thread->currentRunQueue[i] == nullptr)
				continue;
			g_coreRunQueue.GetPtr()[i].removeThread(thread, thread->linkRun + i);
			thread->currentRunQueue[i] = nullptr;
			g_coreRunQueueThreadCount[i].decrement();
		}
	}

	// returns true if thread runs on same core and has higher priority
	bool __OSCoreShouldSwitchToThread(OSThread_t* currentThread, OSThread_t* newThread, bool sharedPriorityAndAffinityWorkaround)
	{
		uint32 coreIndex = OSGetCoreId();
		if (!newThread->context.hasCoreAffinitySet(coreIndex))
			return false;
		// special case: if current and new thread are running only on the same core then reschedule even if priority is equal
		// this resolves a deadlock in Just Dance 2019 where one thread would always reacquire the same mutex within it's timeslice, blocking another thread on the same core from acquiring it
		if (sharedPriorityAndAffinityWorkaround && (1<<coreIndex) == newThread->context.affinity && currentThread->context.affinity == newThread->context.affinity && currentThread->effectivePriority == newThread->effectivePriority)
			return true;
		// otherwise reschedule if new thread has higher priority
		return newThread->effectivePriority < currentThread->effectivePriority;
	}

	sint32 __OSResumeThreadInternal(OSThread_t* thread, sint32 resumeCount)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		sint32 previousSuspendCount = thread->suspendCounter;
		cemu_assert_debug(previousSuspendCount >= 0);
		if (previousSuspendCount == 0)
		{
			cemuLog_log(LogType::APIErrors, "OSResumeThread: Resuming thread 0x{:08x} which isn't suspended", MEMPTR<OSThread_t>(thread).GetMPTR());
			return 0;
		}
		thread->suspendCounter = previousSuspendCount - resumeCount;
		if (thread->suspendCounter < 0)
			thread->suspendCounter = 0;
		if (thread->suspendCounter == 0)
		{
			__OSAddReadyThreadToRunQueue(thread);
			// set awakened time if thread is ready
			// todo - only set this once?
			thread->wakeUpTime = PPCInterpreter_getMainCoreCycleCounter();
			// reschedule if thread has higher priority
			if (PPCInterpreter_getCurrentInstance() && __OSCoreShouldSwitchToThread(coreinit::OSGetCurrentThread(), thread, false))
				PPCCore_switchToSchedulerWithLock();
		}
		return previousSuspendCount;
	}

	sint32 OSResumeThread(OSThread_t* thread)
	{
		__OSLockScheduler();
		sint32 previousSuspendCount = __OSResumeThreadInternal(thread, 1);
		__OSUnlockScheduler();
		return previousSuspendCount;
	}

	void OSContinueThread(OSThread_t* thread)
	{
		__OSLockScheduler();
		__OSResumeThreadInternal(thread, thread->suspendCounter);
		__OSUnlockScheduler();
	}

	void __OSSuspendThreadInternal(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		cemu_assert_debug(thread->state != OSThread_t::THREAD_STATE::STATE_NONE && thread->state != OSThread_t::THREAD_STATE::STATE_MORIBUND); // how to handle these?

		sint32 previousSuspendCount = thread->suspendCounter;
		thread->suspendCounter = thread->suspendCounter + 1;

		if (OSGetCurrentThread() == thread)
		{
			if (thread->waitingForMutex)
				wyMutexOnThreadUnavailable(thread);
			PPCCore_switchToSchedulerWithLock();
		}
		else
		{
			if (previousSuspendCount == 0)
			{
				__OSRemoveThreadFromRunQueues(thread);
				// todo - if thread is still running find a way to cancel it's timeslice immediately
			}
			// If this thread had already been woken for an ownerless mutex but is suspended before
			// claiming it, hand the wakeup to the next runnable waiter.
			if (thread->waitingForMutex)
				wyMutexOnThreadUnavailable(thread);
		}
	}

	void OSSuspendThread(OSThread_t* thread)
	{
		__OSLockScheduler();
		__OSSuspendThreadInternal(thread);
		__OSUnlockScheduler();
	}

    void __OSSuspendThreadNolock(OSThread_t* thread)
    {
        __OSSuspendThreadInternal(thread);
    }

	void OSSleepThread(OSThreadQueue* threadQueue)
	{
		// OE349o86: [Q] tag14/15 - the gfc loader waits via OSSleepThread on custom
		// queues 0x38A71EF8/0x38A71F48 (double-buffer event pair) and 0x38A6BF48;
		// these never touch OSEvent APIs so event probes never saw them.
		{
			uint32 qAddr = memory_getVirtualOffsetFromPointer(threadQueue);
			if (qAddr == 0x38A71EF8 || qAddr == 0x38A71F48 || qAddr == 0x38A6BF48)
			{
				uint32 q14lr = PPCInterpreter_getCurrentInstance() ? PPCInterpreter_getCurrentInstance()->spr.LR : 0;
				FPSTrace_VideoEvent(14, qAddr, q14lr, MEMPTR<void>(OSGetCurrentThread()).GetMPTR());
			}
		}
		g_o27_sleepThreadCalls.fetch_add(1);
		if ((g_o27_sleepThreadCalls.load() % 500) == 1)
		{
			uint32 o28lr2 = 0;
			if (PPCInterpreter_getCurrentInstance())
				o28lr2 = PPCInterpreter_getCurrentInstance()->spr.LR;
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o27: OSSleepThread #{} queue={:08x} core={} lr={:08x}", g_o27_sleepThreadCalls.load(), memory_getVirtualOffsetFromPointer(threadQueue), PPCInterpreter_getCurrentCoreIndex(), o28lr2);
		}
		__OSLockScheduler();
		threadQueue->queueAndWait(OSGetCurrentThread());
		__OSUnlockScheduler();
	}

	void OSWakeupThread(OSThreadQueue* threadQueue)
	{
		// OE349o86: [Q] tag16 - signal side of the loader's custom queue pair
		{
			uint32 qAddr = memory_getVirtualOffsetFromPointer(threadQueue);
			if (qAddr == 0x38A71EF8 || qAddr == 0x38A71F48 || qAddr == 0x38A6BF48)
			{
				uint32 q16lr = PPCInterpreter_getCurrentInstance() ? PPCInterpreter_getCurrentInstance()->spr.LR : 0;
				FPSTrace_VideoEvent(16, qAddr, q16lr, 0);
			}
		}
		__OSLockScheduler();
		threadQueue->wakeupEntireWaitQueue(true);
		__OSUnlockScheduler();
	}

	bool OSSetThreadAffinity(OSThread_t* thread, uint32 affinityMask)
	{
		cemu_assert_debug((affinityMask & ~7) == 0);
		__OSLockScheduler();
		uint32 prevAffinityMask = thread->context.getAffinity();
		if (thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING)
		{
			thread->attr = (thread->attr & ~7) | (affinityMask & 7);
			thread->context.setAffinity(affinityMask);
			// should this reschedule the thread?
		}
		else if (prevAffinityMask != affinityMask)
		{
            if(thread->state != OSThread_t::THREAD_STATE::STATE_NONE)
            {
                __OSRemoveThreadFromRunQueues(thread);
                thread->attr = (thread->attr & ~7) | (affinityMask & 7);
                thread->context.setAffinity(affinityMask);
                __OSAddReadyThreadToRunQueue(thread);
            }
            else
            {
                thread->attr = (thread->attr & ~7) | (affinityMask & 7);
                thread->context.setAffinity(affinityMask);
            }
		}
		__OSUnlockScheduler();
		return true;
	}

	uint32 OSGetThreadAffinity(OSThread_t* thread)
	{
		auto affinityMask = thread->context.getAffinity();
		cemu_assert_debug((affinityMask & ~7) == 0);
		return affinityMask;
	}

	void* OSSetThreadDeallocator(OSThread_t* thread, void* newDeallocatorFunc)
	{
		__OSLockScheduler();
		void* previousFunc = thread->deallocatorFunc.GetPtr();
		thread->deallocatorFunc = newDeallocatorFunc;
		__OSUnlockScheduler();
		return previousFunc;
	}

	void* OSSetThreadCleanupCallback(OSThread_t* thread, void* cleanupCallback)
	{
		__OSLockScheduler();
		void* previousFunc = thread->cleanupCallback.GetPtr();
		thread->cleanupCallback = cleanupCallback;
		__OSUnlockScheduler();
		return previousFunc;
	}

	void __OSSetThreadBasePriority(OSThread_t* thread, sint32 newPriority)
	{
		cemu_assert_debug(newPriority >= 0 && newPriority < 32);
		newPriority += OSThread_t::GetTypePriorityBase(thread->type);
		thread->basePriority = newPriority;
	}

	void __OSUpdateThreadEffectivePriority(OSThread_t* thread)
	{
		if (thread->context.boostCount != 0)
		{
			// temporarily boosted threads have their priority set to 0 (maximum)
			thread->effectivePriority = 0;
			return;
		}
		thread->effectivePriority = thread->basePriority;
	}

	bool OSSetThreadPriority(OSThread_t* thread, sint32 newPriority)
	{
		if (newPriority < 0 || newPriority >= 0x20)
		{
			cemuLog_log(LogType::APIErrors, "OSSetThreadPriority: Thread priority must be in range 0-31");
			return false; // invalid priority value
		}
		__OSLockScheduler();
		__OSSetThreadBasePriority(thread, newPriority);
		__OSUpdateThreadEffectivePriority(thread);
		// reschedule if needed
		OSThread_t* currentThread = OSGetCurrentThread();
		if (currentThread && currentThread != thread)
		{
			if (__OSCoreShouldSwitchToThread(currentThread, thread, false))
				PPCCore_switchToSchedulerWithLock();
		}
		__OSUnlockScheduler();
		return true;
	}

	sint32 OSGetThreadPriority(OSThread_t* thread)
	{
		sint32 threadPriority = thread->basePriority;
		OSThread_t::THREAD_TYPE threadType = thread->type;
		threadPriority -= OSThread_t::GetTypePriorityBase(threadType);
		cemu_assert_debug(threadPriority >= 0 && threadPriority < 32);
		return threadPriority;
	}

	bool OSIsThreadTerminated(OSThread_t* thread)
	{
		__OSLockScheduler();
		bool isTerminated = false;
		if (thread->state == OSThread_t::THREAD_STATE::STATE_MORIBUND || thread->state == OSThread_t::THREAD_STATE::STATE_NONE)
			isTerminated = true;
		__OSUnlockScheduler();
		return isTerminated;
	}

	bool OSIsThreadSuspended(OSThread_t* thread)
	{
		__OSLockScheduler();
		sint32 suspendCounter = thread->suspendCounter;
		__OSUnlockScheduler();
		return suspendCounter > 0;
	}

    bool OSIsThreadRunningNoLock(OSThread_t* thread)
    {
        cemu_assert_debug(__OSHasSchedulerLock());
        return thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING;
    }

    bool OSIsThreadRunning(OSThread_t* thread)
    {
        bool isRunning = false;
        __OSLockScheduler();
        isRunning = OSIsThreadRunningNoLock(thread);
        __OSUnlockScheduler();
        return isRunning;
    }

    void OSCancelThread(OSThread_t* thread)
	{
		__OSLockScheduler();
		cemu_assert_debug(thread->requestFlags == 0 || thread->requestFlags == OSThread_t::REQUEST_FLAG_CANCEL); // todo - how to handle cases where other flags are already set?
		thread->requestFlags = OSThread_t::REQUEST_FLAG_CANCEL;
		// A cancelled woken waiter may never claim an ownerless mutex; keep the queue moving.
		if (thread->waitingForMutex)
			wyMutexOnThreadUnavailable(thread);
		__OSUnlockScheduler();
		// if the canceled thread is self, then exit immediately
		if (thread == OSGetCurrentThread())
			OSExitThread(-1);
	}

	void OSTestThreadCancelInternal()
	{
		// also handles suspend request ?
		cemu_assert_debug(__OSHasSchedulerLock());
		OSThread_t* thread = OSGetCurrentThread();
		if (thread->requestFlags == OSThread_t::REQUEST_FLAG_CANCEL)
		{
			__OSUnlockScheduler();
			OSExitThread(-1);
		}
	}

	void OSTestThreadCancel()
	{
		__OSLockScheduler();
		OSTestThreadCancelInternal();
		__OSUnlockScheduler();
	}

	void __OSSwitchToThreadFiber(OSThread_t* thread, uint32 coreIndex)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		cemu_assert_debug(s_threadToFiber.find(thread) != s_threadToFiber.end());

		OSHostThread* hostThread = s_threadToFiber.find(thread)->second;
		hostThread->selectedCore = coreIndex;
		Fiber::Switch(hostThread->m_fiber);
	}

	void __OSThreadLoadContext(PPCInterpreter_t* hCPU, OSThread_t* thread)
	{
		// load GPR
		for (uint32 i = 0; i < 32; i++)
			hCPU->gpr[i] = _swapEndianU32(thread->context.gpr[i]);

		// load SPR cr, lr, ctr, xer
		ppc_setCR(hCPU, thread->context.cr);
		hCPU->spr.LR = _swapEndianU32(thread->context.lr);
		hCPU->spr.CTR = thread->context.ctr;
		PPCInterpreter_setXER(hCPU, thread->context.xer);

		hCPU->fpscr = thread->context.fpscr.fpscr;

		// store floating point and Gekko registers
		for (uint32 i = 0; i < 32; i++)
		{
			hCPU->fpr[i].fp0int = thread->context.fp_ps0[i];
			hCPU->fpr[i].fp1int = thread->context.fp_ps1[i];
		}

		for (uint32 i = 0; i < 8; i++)
		{
			hCPU->spr.UGQR[0 + i] = thread->context.gqr[i];
		}

		hCPU->instructionPointer = thread->context.srr0;
	}

	void __OSThreadStoreContext(PPCInterpreter_t* hCPU, OSThread_t* thread)
	{
		// store GPR
		for (uint32 i = 0; i < 32; i++)
			thread->context.gpr[i] = _swapEndianU32(hCPU->gpr[i]);
		// store SPRs
		thread->context.cr = ppc_getCR(hCPU);
		thread->context.lr = _swapEndianU32(hCPU->spr.LR);
		thread->context.ctr = hCPU->spr.CTR;
		thread->context.xer = PPCInterpreter_getXER(hCPU);

		thread->context.fpscr.fpscr = hCPU->fpscr;
		thread->context.fpscr.padding = 0;

		// store floating point and Gekko registers
		for (uint32 i = 0; i < 32; i++)
		{
			thread->context.fp_ps0[i] = hCPU->fpr[i].fp0int;
			thread->context.fp_ps1[i] = hCPU->fpr[i].fp1int;
		}

		for (uint32 i = 0; i < 8; i++)
		{
			thread->context.gqr[i] = hCPU->spr.UGQR[0 + i];
		}

		thread->context.srr0 = hCPU->instructionPointer;
	}

	// OE349p16: A/B gate + hold-time probe for the OE349j driver atomic timeslice.
	// Hypothesis: OE349j (commit 1bb55f95, inside the OE345-OE349 window) hands every
	// thread with basePriority < 32 a near-infinite timeslice; while such a thread holds
	// the core the quantum scheduler cannot schedule ANY newly-ready thread, including the
	// MH3G movie polling thread -> periodic frame delivery displacement (CG opening judder).
	// debug.andwellu.atomicdrv: unset or "1" -> OE349j behavior; "0" -> pre-OE349j quantum scheduling.
	static std::atomic<int> s_atomicDrvMode{ -1 };
	static bool AtomicDrvEnabled()
	{
		int cached = s_atomicDrvMode.load(std::memory_order_relaxed);
		if (cached < 0)
		{
			cached = 1;
#if defined(__ANDROID__)
			char propVal[PROP_VALUE_MAX];
			if (__system_property_get("debug.andwellu.atomicdrv", propVal) > 0 && propVal[0] == '0')
				cached = 0;
#endif
			s_atomicDrvMode.store(cached, std::memory_order_relaxed);
			cemuLog_log(LogType::Force, "OE349p16: atomicdrv mode={} (restart app after setprop)", cached);
		}
		return cached != 0;
	}
	// per-core grant bookkeeping: wall-clock tick of the most recent atomic grant + granted thread
	static std::atomic<uint64> s_atomicGrantTickUs[PPC_CORE_COUNT]{};
	static OSThread_t* s_atomicGrantThread[PPC_CORE_COUNT]{};
	static uint64 OeP16NowUs()
	{
		return (uint64)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	void __OSStoreThread(OSThread_t* thread, PPCInterpreter_t* hCPU)
	{
		if (thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING)
		{
			thread->state = OSThread_t::THREAD_STATE::STATE_READY;
			__OSAddReadyThreadToRunQueue(thread);
		}
		else if (thread->state == OSThread_t::THREAD_STATE::STATE_MORIBUND || thread->state == OSThread_t::THREAD_STATE::STATE_NONE || thread->state == OSThread_t::THREAD_STATE::STATE_WAITING)
		{
			// thread exited or suspending/waiting
		}
		else
		{
			cemu_assert_debug(false);
		}

		thread->requestFlags = (OSThread_t::REQUEST_FLAG_BIT)(thread->requestFlags & OSThread_t::REQUEST_FLAG_CANCEL); // remove all flags except cancel flag

		// update total cycles
		sint64 executedCycles = (sint64)thread->quantumTicks - (sint64)hCPU->remainingCycles;
		executedCycles = std::max<sint64>(executedCycles, 0);
		if (executedCycles < (sint64)hCPU->skippedCycles)
			executedCycles = 0;
		else
			executedCycles -= hCPU->skippedCycles;
		thread->totalCycles += (uint64)executedCycles;
		// OE349p16: measure how long a driver-atomic timeslice actually held the core
		{
			uint32 coreIdxStore = OSGetCoreId();
			if (s_atomicGrantThread[coreIdxStore] == thread && s_atomicGrantTickUs[coreIdxStore].load(std::memory_order_relaxed) != 0)
			{
				uint64 holdUs = OeP16NowUs() - s_atomicGrantTickUs[coreIdxStore].load(std::memory_order_relaxed);
				s_atomicGrantTickUs[coreIdxStore].store(0, std::memory_order_relaxed);
				s_atomicGrantThread[coreIdxStore] = nullptr;
				static std::atomic<uint32> s_p16HoldCount{ 0 };
				uint32 hc = s_p16HoldCount.fetch_add(1);
				if (holdUs > 4000)
				{
					const char* tname = thread->threadName ? thread->threadName.GetPtr() : "(null)";
					cemuLog_log(LogType::Force, "OE349p16: atomic hold name={} core={} pri={} holdUs={} idx={}",
						tname ? tname : "(null)", coreIdxStore, (int)thread->basePriority, holdUs, hc);
				}
				if (cemuLog_spam() && (hc % 2000) == 0)
					cemuLog_log(LogType::Force, "OE349p16: atomic grant stats grants={} lastHoldUs={}", hc + 1, holdUs);
			}
		}
		// store context and set current thread to null
		__OSThreadStoreContext(hCPU, thread);
		OSSetCurrentThread(OSGetCoreId(), nullptr);
		PPCInterpreter_setCurrentInstance(nullptr);
	}

	void __OSLoadThread(OSThread_t* thread, PPCInterpreter_t* hCPU, uint32 coreIndex)
	{
		hCPU->LSQE = 1;
		hCPU->PSE = 1;
		hCPU->reservedMemAddr = MPTR_NULL;
		hCPU->reservedMemValue = 0;
		hCPU->spr.UPIR = coreIndex;
		hCPU->coreInterruptMask = 1;
		PPCInterpreter_setCurrentInstance(hCPU);
		OSSetCurrentThread(OSGetCoreId(), thread);
		__OSThreadLoadContext(hCPU, thread);
		if (hCPU->gpr[13] == 0) // OE349b: detect polluted r13 before it can fault
		{
			const char* tname = thread->threadName ? thread->threadName.GetPtr() : "(null)";
			cemuLog_log(LogType::Force, "OE349b: r13=0 on LOAD thread={:08x} entry={:08x} srr0={:08x} state={} name={} core={} wakeUpCount={}",
				memory_getVirtualOffsetFromPointer(thread), thread->entrypoint.GetMPTR(), thread->context.srr0, (int)thread->state.value(), tname ? tname : "(null)", coreIndex, thread->wakeUpCount);
		}
		thread->context.upir = coreIndex;
		thread->quantumTicks = ppcThreadQuantum;
		// statistics
		thread->wakeUpTime = PPCInterpreter_getMainCoreCycleCounter();
		thread->wakeUpCount = thread->wakeUpCount + 1;
	}

	uint32 s_lehmer_lcg[PPC_CORE_COUNT] = { 0 };


	void __OSThreadStartTimeslice(OSThread_t* thread, PPCInterpreter_t* hCPU)
	{
		uint32 coreIndex = PPCInterpreter_getCoreIndex(hCPU);
		// run one timeslice
		hCPU->remainingCycles = ppcThreadQuantum;
		hCPU->skippedCycles = 0;
		// OE349j: driver-frame atomic timeslice - TYPE_DRIVER threads (basePriority < 32, e.g. the
		// AX IST at priority 14) must complete their current frame without being preempted by the
		// quantum scheduler. Games rely on the per-frame parameter/ramp table update performed in
		// the driver frame callback being atomic (Bayonetta 2 AK::EventManager read of a half-
		// written table crashed with a NULL deref). The driver thread yields by itself once its
		// frame is done (it waits on the next frame message), so this cannot starve other threads.
		if (AtomicDrvEnabled() && (sint32)thread->basePriority < 32)
		{
			// OE349j: near-infinite timeslice for driver-priority threads
			hCPU->remainingCycles += 0x40000000;
			// OE349p16: remember grant so __OSStoreThread can measure the real hold time
			s_atomicGrantTickUs[coreIndex].store(OeP16NowUs(), std::memory_order_relaxed);
			s_atomicGrantThread[coreIndex] = thread;
		}
		// we add a slight randomized variance to the thread quantum to avoid getting stuck in repeated code sequences where one or multiple threads always unload inside a lock
		// this was seen in Mario Party 10 during early boot where several OSLockMutex operations would align in such a way that one thread would never successfully acquire the lock
		if (s_lehmer_lcg[coreIndex] == 0)
			s_lehmer_lcg[coreIndex] = 12345;
		hCPU->remainingCycles += (s_lehmer_lcg[coreIndex] & 0x7F);
		s_lehmer_lcg[coreIndex] = (uint32)((uint64)s_lehmer_lcg[coreIndex] * 279470273ull % 0xfffffffbull);
	}

	OSThread_t* __OSGetNextRunableThread(uint32 coreIndex)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		// pick thread, then remove from run queue
		OSThreadQueue* runQueue = g_coreRunQueue.GetPtr() + coreIndex;

		// OE349j: guard against corrupted run-queue links. DSP-bridge truncated-pointer
		// writes (e.g. guest value 0x01000000) can clobber heap-adjacent OSThread link
		// fields; walking such a link faults in the scheduler host thread. Treat any
		// link below the valid guest pointer base (0x02000000) as end-of-queue.
		auto oe349jLinkValid = [](OSThread_t* t) -> bool {
			return t != nullptr && memory_getVirtualOffsetFromPointer(t) >= 0x02000000;
		};
		OSThread_t* threadItr = runQueue->head.GetPtr();
		if (!oe349jLinkValid(threadItr))
		{
			if (threadItr)
				cemuLog_log(LogType::Force, "OE349j: runQueue head corrupt core={} head={:08x}", coreIndex, memory_getVirtualOffsetFromPointer(threadItr));
			return nullptr;
		}
		OSThread_t* selectedThread = threadItr;

		static int oe349jBadLinkLogs = 0;
		while (threadItr)
		{
			if (threadItr->effectivePriority < selectedThread->effectivePriority)
				selectedThread = threadItr;
			OSThread_t* nextItr = threadItr->linkRun[coreIndex].next.GetPtr();
			if (nextItr && !oe349jLinkValid(nextItr))
			{
				if (oe349jBadLinkLogs < 8)
				{
					const char* tn = threadItr->threadName ? threadItr->threadName.GetPtr() : "(null)";
					cemuLog_log(LogType::Force, "OE349j: corrupt run-queue link core={} thread={:08x}({}) next={:08x}", coreIndex, memory_getVirtualOffsetFromPointer(threadItr), tn ? tn : "(null)", memory_getVirtualOffsetFromPointer(nextItr));
					oe349jBadLinkLogs++;
				}
				nextItr = nullptr;
			}
			threadItr = nextItr;
		}

		cemu_assert_debug(selectedThread->state == OSThread_t::THREAD_STATE::STATE_READY);

		__OSRemoveThreadFromRunQueues(selectedThread);
		selectedThread->state = OSThread_t::THREAD_STATE::STATE_RUNNING;

		return selectedThread;
	}

    void __OSDeleteAllActivePPCThreads()
    {
        __OSLockScheduler();
		while(!s_activeThreads.empty())
        {
			OSThread_t* thread = s_activeThreads[0];
            thread->state = OSThread_t::THREAD_STATE::STATE_NONE;
            __OSDeactivateThread(thread);
        }
        __OSUnlockScheduler();
    }

	void __OSCheckSystemEvents()
	{
		// AX update
		snd_core::AXOut_update();
		// alarm update
		coreinit::alarm_update();
		// nfp update
		nnNfp_update();
	}

	// OE349o55: idle-pump throttle window in microseconds. 0 restores the legacy
	// busy spin. Set with: adb shell setprop debug.andwellu.idlewait <us>, then restart.
	static uint32 oe349o55_QueryIdleWaitUs()
	{
#if defined(__ANDROID__)
		char value[PROP_VALUE_MAX]{};
		if (__system_property_get("debug.andwellu.idlewait", value) > 0)
		{
			sint32 v = (sint32)atoi(value);
			if (v < 0)
				return 0; // legacy spin
			if (v > 200000)
				return 200000;
			return (uint32)v;
		}
		return 250; // default: throttled
#else
		return 0; // desktop Cemu behaviour unchanged
#endif
	}
	static const uint32 s_oe349o55IdleWaitUs = oe349o55_QueryIdleWaitUs();
// OE349o55d-idle: deadline-aware idle sleep (default on). debug.andwellu.idlealarm=0 -> off.
static bool oe349o55d_QueryIdleAlarm()
{
#if defined(__ANDROID__)
	char value[PROP_VALUE_MAX]{};
	if (__system_property_get("debug.andwellu.idlealarm", value) > 0)
		return atoi(value) != 0;
	return true;
#else
	return false;
#endif
}
static const bool s_oe349o55dIdleAlarm = oe349o55d_QueryIdleAlarm();

	Fiber* g_idleLoopFiber[3]{};

	// idle fiber per core if no thread is runnable
	// this is necessary since we can't block in __OSThreadSwitchToNext() (__OSStoreThread + thread switch must happen inside same scheduler lock)
	void __OSThreadCoreIdle(void* unusedParam)
	{
		bool isMainCore = g_isMulticoreMode == false || t_assignedCoreIndex == 1;
		sint32 coreIndex = t_assignedCoreIndex;
		__OSUnlockScheduler();
		while (true)
		{
			if (!g_coreRunQueueThreadCount[coreIndex].isZero()) // avoid hammering the lock on the main core if there is no runable thread
			{
				__OSLockScheduler();
				OSThread_t* nextThread = __OSGetNextRunableThread(coreIndex);
				if (nextThread)
				{
					cemu_assert_debug(nextThread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
					__OSSwitchToThreadFiber(nextThread, coreIndex);
				}
				__OSUnlockScheduler();
			}
			if (isMainCore)
			{
				__OSCheckSystemEvents();
				if(g_isMulticoreMode == false)
					coreIndex = (coreIndex + 1) % 3;
				// OE349o55: the main core services AX/alarm/NFP from this loop. It used to
				// re-run the whole pump as fast as possible whenever no thread was runnable
				// (simpleperf on MH3G模加村: AXOut_update 20% + alarm_update 20% of the
				// OSSched[core=1] host thread, i.e. ~0.4 of a core doing housekeeping, and
				// every pass re-read the PPCTimer through a global spinlock + 128bit divide).
				// Wait on this core's run-queue semaphore instead: a thread becoming runnable
				// wakes us immediately, and the pump is bounded to ~1/timeout.
				// A/B override: setprop debug.andwellu.idlewait <us>  (0 = legacy spin).
				if (s_oe349o55IdleWaitUs != 0 && g_isMulticoreMode)
				{
					// OE349o55d-idle: the fixed window bounds the pump rate, but it also delays
					// guest alarms by up to that window (A/B: 1000us cut core=1 further yet dropped
					// the title-menu scenario from 33.8 to 29.7-30.9fps because alarm/system-event
					// latency grew). Bound the sleep by the earliest pending alarm instead: the
					// cap only ever *shortens* the wait, so alarm latency can get better but
					// never worse than the plain window. Kill switch:
					//   adb shell setprop debug.andwellu.idlealarm 0   (restart required)
					uint32 waitUs = s_oe349o55IdleWaitUs;
					if (s_oe349o55dIdleAlarm)
					{
						const uint64 nextAlarm = coreinit::OSGetNextAlarmTick();
						if (nextAlarm != ~0ull)
						{
							const uint64 now = coreinit::OSGetTime();
							if (now >= nextAlarm)
								waitUs = 0; // due right now -> service it on this pass
							else
							{
								// timebase = ESPRESSO_CORE_CLOCK / 20 = 62156250 Hz
								uint64 us = ((nextAlarm - now) * 1000000ull) / 62156250ull;
								if (us < 20)
									us = 20; // floor: sub-20us cv waits are a busy spin anyway
								if (us < waitUs)
									waitUs = (uint32)us;
							}
						}
					}
					if (waitUs != 0)
					{
						const bool wyOn = WyPerf_WaitProfEnabled() || WyPerf_FrameCorrEnabled();
						const uint64 wyT0 = wyOn ? PPCTimer_getRawTsc() : 0;
						g_coreRunQueueThreadCount[coreIndex].waitUntilNonZeroWithTimeoutUs(waitUs);
						if (wyOn)
							WyPerf_WaitProfRecordInterval(6, wyT0, PPCTimer_getRawTsc(), (uint32)coreIndex);
					}
				}
			}
			else
			{
				// wait for semaphore (only in multicore mode)
				{
					const bool wyOn = WyPerf_WaitProfEnabled() || WyPerf_FrameCorrEnabled();
					const uint64 wyT0 = wyOn ? PPCTimer_getRawTsc() : 0;
					g_coreRunQueueThreadCount[t_assignedCoreIndex].waitUntilNonZero();
					if (wyOn)
						WyPerf_WaitProfRecordInterval(7, wyT0, PPCTimer_getRawTsc(), (uint32)t_assignedCoreIndex);
				}
				if (!sSchedulerActive.load(std::memory_order::relaxed))
					Fiber::Switch(*t_schedulerFiber); // switch back to original thread to exit
			}
		}
	}

	void __OSThreadSwitchToNext()
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		// OE363: 从这里开始进入调度/切换/等待阶段（idle fiber、信号量等待都算 SCHED）
		PPCCpuProf_OnSchedulerSwitch();

		// OE349o6: track runtime evolution of the mh3g allocator/FD regions. Per OE349o5
		// the regions are all zero at link time; crash-time values are runtime-written.
		// CRC every 16384 scheduler switches; full dump on the first 3 changes.
		if (CafeSystem::GetForegroundTitleId() == 0x0005000010104d00)
		{
			static uint32 oe349o6SwCount = 0;
			static uint32 oe349o6CrcFdtbl = 0;
			static uint32 oe349o6CrcFddesc = 0;
			static bool oe349o6Init = false;
			static uint32 oe349o6FullDumps = 0;
			oe349o6SwCount++;
			if ((oe349o6SwCount & 0x3FFF) == 0)
			{
				const uint32* oe349o6Pfdtbl = (const uint32*)memory_getPointerFromVirtualOffset(0x1033dbc0);
				const uint32* oe349o6Pfddesc = (const uint32*)memory_getPointerFromVirtualOffset(0x1033b884);
				uint32 oe349o6NewCrcF = crc32_calc(oe349o6Pfdtbl, 0x200);
				uint32 oe349o6NewCrcD = crc32_calc(oe349o6Pfddesc, 0x40);
				if (!oe349o6Init || oe349o6NewCrcF != oe349o6CrcFdtbl || oe349o6NewCrcD != oe349o6CrcFddesc)
				{
					if (!oe349o6Init || oe349o6FullDumps < 3)
					{
						oe349o6FullDumps++;
						cemuLog_log(LogType::Force, "OE349o6: FD change full dump #{} at switch#{} crcF={:08x} crcD={:08x}", oe349o6FullDumps, oe349o6SwCount, oe349o6NewCrcF, oe349o6NewCrcD);
						for (uint32 oe349o6Off = 0; oe349o6Off < 0x100; oe349o6Off += 32)
						{
							char oe349o6Line[256];
							int oe349o6Pos = snprintf(oe349o6Line, sizeof(oe349o6Line), "OE349o6: FDTBL +%03x:", oe349o6Off);
							for (uint32 oe349o6I = 0; oe349o6I < 8; oe349o6I++)
								oe349o6Pos += snprintf(oe349o6Line + oe349o6Pos, sizeof(oe349o6Line) - oe349o6Pos, " %08x", oe349o6Pfdtbl[(oe349o6Off >> 2) + oe349o6I]);
							cemuLog_log(LogType::Force, "{}", oe349o6Line);
						}
						for (uint32 oe349o6Off = 0; oe349o6Off < 0x40; oe349o6Off += 32)
						{
							char oe349o6Line[256];
							int oe349o6Pos = snprintf(oe349o6Line, sizeof(oe349o6Line), "OE349o6: FDDESC +%03x:", oe349o6Off);
							for (uint32 oe349o6I = 0; oe349o6I < 8; oe349o6I++)
								oe349o6Pos += snprintf(oe349o6Line + oe349o6Pos, sizeof(oe349o6Line) - oe349o6Pos, " %08x", oe349o6Pfddesc[(oe349o6Off >> 2) + oe349o6I]);
							cemuLog_log(LogType::Force, "{}", oe349o6Line);
						}
					}
					else
					{
						cemuLog_log(LogType::Force, "OE349o6: FD change at switch#{} crcF={:08x} crcD={:08x}", oe349o6SwCount, oe349o6NewCrcF, oe349o6NewCrcD);
					}
					oe349o6CrcFdtbl = oe349o6NewCrcF;
					oe349o6CrcFddesc = oe349o6NewCrcD;
					oe349o6Init = true;
				}
			}
		}

		OSHostThread* hostThread = (OSHostThread*)Fiber::GetFiberPrivateData();
        cemu_assert_debug(hostThread);

		//if (ppcInterpreterCurrentInstance)
		//	debug_printf("Core %d store thread %08x (t = %d)\n", hostThread->ppcInstance.sprNew.UPIR, memory_getVirtualOffsetFromPointer(hostThread->thread), t_assignedCoreIndex);

		// store context of current thread
		__OSStoreThread(OSGetCurrentThread(), &hostThread->ppcInstance);
		cemu_assert_debug(PPCInterpreter_getCurrentInstance() == nullptr);

		if (!sSchedulerActive.load(std::memory_order::relaxed))
		{
			__OSUnlockScheduler();
			Fiber::Switch(*t_schedulerFiber); // switch back to original thread entry for it to exit
		}
		// choose core
		static uint32 _coreCounter = 0;

		sint32 coreIndex;
		if (g_isMulticoreMode)
			coreIndex = t_assignedCoreIndex;
		else
		{
			coreIndex = _coreCounter;
			_coreCounter = (_coreCounter + 1) % 3;
		}

		// if main thread then dont forget to do update checks
		bool isMainThread = g_isMulticoreMode == false || t_assignedCoreIndex == 1;

		// find next thread to run
		// for main thread we force switching to the idle loop since it calls __OSCheckSystemEvents()
		if(isMainThread)
			Fiber::Switch(*g_idleLoopFiber[t_assignedCoreIndex]);
		else if (OSThread_t* nextThread = __OSGetNextRunableThread(coreIndex))
		{
			cemu_assert_debug(nextThread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
			__OSSwitchToThreadFiber(nextThread, coreIndex);
		}
		else
		{
			Fiber::Switch(*g_idleLoopFiber[t_assignedCoreIndex]);
		}

		cemu_assert_debug(__OSHasSchedulerLock());	
		cemu_assert_debug(g_isMulticoreMode == false || hostThread->selectedCore == t_assignedCoreIndex);

		// received next time slice, load self again
		__OSLoadThread(hostThread->m_thread, &hostThread->ppcInstance, hostThread->selectedCore);
		__OSThreadStartTimeslice(hostThread->m_thread, &hostThread->ppcInstance);
	}

#ifdef __arm64__
	void __OSFiberThreadEntry(uint32 _high, uint32 _low)
	{
		uint64 _thread = (uint64) _high << 32 | _low;
#else
	void __OSFiberThreadEntry(void* _thread)
	{
#endif
		OSHostThread* hostThread = (OSHostThread*)_thread;

		ConfigureHostFloatingPointEnvironment();

		PPCInterpreter_t* hCPU = &hostThread->ppcInstance;
		__OSLoadThread(hostThread->m_thread, hCPU, hostThread->selectedCore);
		__OSThreadStartTimeslice(hostThread->m_thread, &hostThread->ppcInstance);
		__OSUnlockScheduler(); // lock is always held when switching to a fiber, so we need to unlock it here
		while (true)
		{
			// OE349p4: never fetch/enter outside the code area (runaway bctr target, e.g.
			// 0xFFFFC6EC from a clobbered import FD). Skip the interpreter quantum entirely
			// and just reschedule; the old position of the guard (after the quantum) was
			// too late because the first fetch already faults.
			if (hCPU->instructionPointer >= PPC_REC_CODE_AREA_END)
			{
				static uint32 s_oe349p4Count = 0;
				if (s_oe349p4Count < 12)
				{
					s_oe349p4Count++;
					cemuLog_log(LogType::Force, "OE349p4: runaway ip={:08x} lr={:08x} ctr={:08x} core={}",
						hCPU->instructionPointer, hCPU->spr.LR, hCPU->spr.CTR, hCPU->spr.UPIR);
					// OE349o6: extended field dump to locate the clobbered import FD read path
					cemuLog_log(LogType::Force, "OE349o6: runaway regs r1={:08x} r3={:08x} r12={:08x} r16={:08x} r17={:08x} r28={:08x} r31={:08x}",
						hCPU->gpr[1], hCPU->gpr[3], hCPU->gpr[12], hCPU->gpr[16], hCPU->gpr[17], hCPU->gpr[28], hCPU->gpr[31]);
				}
				hCPU->remainingCycles = 0;
			}
			else if (hCPU->remainingCycles > 0)
			{
				// OE363: 先按 JIT 计；attemptEnter 未进入 JIT 时下面会切到 INTERP
				PPCCpuProf_SetPhase(PPC_PROF_PHASE_JIT);
				// try to enter recompiler immediately
				PPCRecompiler_attemptEnterWithoutRecompile(hCPU, hCPU->instructionPointer);
				// OE349p4b: the attempt may have ended with a runaway bctr routed through
				// the unvisited leave trampoline, which already stored the bogus guest IP
				// (e.g. 0xFFFFC6EC). Re-check before the interpreter fetches from it.
				if (hCPU->instructionPointer >= PPC_REC_CODE_AREA_END)
				{
					static uint32 s_oe349p4bCount = 0;
					if (s_oe349p4bCount < 12)
					{
						s_oe349p4bCount++;
						cemuLog_log(LogType::Force, "OE349p4b: runaway after enter ip={:08x} lr={:08x} ctr={:08x} core={}",
							hCPU->instructionPointer, hCPU->spr.LR, hCPU->spr.CTR, hCPU->spr.UPIR);
						// OE349o6: extended field dump to locate the clobbered import FD read path
						cemuLog_log(LogType::Force, "OE349o6: runaway-after-enter regs r1={:08x} r3={:08x} r12={:08x} r16={:08x} r17={:08x} r28={:08x} r31={:08x}",
							hCPU->gpr[1], hCPU->gpr[3], hCPU->gpr[12], hCPU->gpr[16], hCPU->gpr[17], hCPU->gpr[28], hCPU->gpr[31]);
					}
					hCPU->remainingCycles = 0;
				}
				else
				{
					PPCCpuProf_SetPhase(PPC_PROF_PHASE_INTERP);
					// keep executing as long as there are cycles left
					while ((--hCPU->remainingCycles) >= 0)
						PPCInterpreterSlim_executeInstruction(hCPU);
				}
			}

			// reset reservation
			hCPU->reservedMemAddr = 0;
			hCPU->reservedMemValue = 0;

			// reschedule
			PPCCpuProf_SetPhase(PPC_PROF_PHASE_SCHED);
			__OSLockScheduler();
			__OSThreadSwitchToNext();
			__OSUnlockScheduler();
		}
	}

#if BOOST_OS_LINUX
	#include <unistd.h>
	#include <sys/prctl.h>
#if defined(__ANDROID__)
	#include <sys/resource.h>
	#include <sys/system_properties.h>
#endif

	std::vector<pid_t> g_schedulerThreadIds;
	std::mutex g_schedulerThreadIdsLock;

	std::vector<pid_t>& OSGetSchedulerThreadIds()
	{
		std::lock_guard schedulerThreadIdsLockGuard(g_schedulerThreadIdsLock);
		return g_schedulerThreadIds;
	}
#endif

	void OSSchedulerCoreEmulationThread(void* _assignedCoreIndex)
	{
		SetThreadName(fmt::format("OSSched[core={}]", (uintptr_t)_assignedCoreIndex).c_str());
#if defined(__ANDROID__)
		WyHostAffinity::PinCurrentThreadToBigCores((int)(uintptr_t)_assignedCoreIndex); // OE368
		{
			char l_pp[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.ppcprio", l_pp) > 0)
			{
				const int l_prio = atoi(l_pp);
				if (l_prio < 0 && l_prio >= -10)
				{
					setpriority(PRIO_PROCESS, 0, l_prio);
					cemuLog_log(LogType::Force, "AndWellU: OSSched[core={}] setpriority nice={}", (uintptr_t)_assignedCoreIndex, l_prio);
				}
			}
		}
#endif
		t_assignedCoreIndex = (sint32)(uintptr_t)_assignedCoreIndex;
		// OE363: [C] guest CPU 归因（debug.andwellu.cpuprof=1），绑定本 OSSched 线程的统计桶
		PPCCpuProf_Init();
		PPCCpuProf_SetCoreBucket((uint32)t_assignedCoreIndex);
		PPCCpuProf_SetPhase(PPC_PROF_PHASE_SCHED);

		ConfigureHostFloatingPointEnvironment();

#if BOOST_OS_LINUX
		if (g_gdbstub)
		{
			// need to allow the GDBStub to attach to our thread
			prctl(PR_SET_DUMPABLE, (unsigned long)1);
			prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY);
		}

		pid_t tid = gettid();
		{
			std::lock_guard schedulerThreadIdsLockGuard(g_schedulerThreadIdsLock);
			g_schedulerThreadIds.emplace_back(tid);
		}
#endif

		t_schedulerFiber = Fiber::PrepareCurrentThread();

		// create scheduler idle fiber and switch to it
		g_idleLoopFiber[t_assignedCoreIndex] = new Fiber(__OSThreadCoreIdle, nullptr, nullptr);
		cemu_assert_debug(PPCInterpreter_getCurrentInstance() == nullptr);
		__OSLockScheduler();
		Fiber::Switch(*g_idleLoopFiber[t_assignedCoreIndex]);
		// returned from scheduler loop, exit thread
		cemu_assert_debug(!__OSHasSchedulerLock());
	}

	std::vector<std::thread::native_handle_type> g_schedulerThreadHandles;

	std::vector<std::thread::native_handle_type>& OSGetSchedulerThreads()
	{
		return g_schedulerThreadHandles;
	}

	// starts PPC core emulation
	void OSSchedulerBegin(sint32 numCPUEmulationThreads)
	{
		std::unique_lock _lock(sSchedulerStateMtx);
		if (sSchedulerActive.exchange(true))
			return;
		cemu_assert_debug(numCPUEmulationThreads == 1 || numCPUEmulationThreads == 3);
		g_isMulticoreMode = numCPUEmulationThreads > 1;
		if (numCPUEmulationThreads == 1)
			sSchedulerThreads.emplace_back(OSSchedulerCoreEmulationThread, (void*)0);
		else if (numCPUEmulationThreads == 3)
		{
			for (size_t i = 0; i < 3; i++)
				sSchedulerThreads.emplace_back(OSSchedulerCoreEmulationThread, (void*)i);
		}
		else
			cemu_assert_debug(false);
		for (auto& it : sSchedulerThreads)
			g_schedulerThreadHandles.emplace_back(it.native_handle());
	}

    // shuts down all scheduler host threads and deletes all fibers and ppc threads
	void OSSchedulerEnd()
	{
		std::unique_lock _lock(sSchedulerStateMtx);
		sSchedulerActive.store(false);
		for (size_t i = 0; i < Espresso::CORE_COUNT; i++)
			g_coreRunQueueThreadCount[i].increment(); // make sure to wake up cores if they are paused and waiting for runnable threads
		// wait for threads to stop execution
		for (auto& threadItr : sSchedulerThreads)
			threadItr.join();
		sSchedulerThreads.clear();
		g_schedulerThreadHandles.clear();
#if BOOST_OS_LINUX
		{
			std::lock_guard schedulerThreadIdsLockGuard(g_schedulerThreadIdsLock);
			g_schedulerThreadIds.clear();
		}
#endif
		// clean up all fibers
		for (auto& it : g_idleLoopFiber)
		{
			delete it;
			it = nullptr;
		}
		for (auto& it : s_threadToFiber)
		{
			OSHostThread* hostThread = it.second;
			delete hostThread;
		}
		s_threadToFiber.clear();
	}

	bool OSIsSchedulerActive()
	{
		return sSchedulerActive;
	}

	CafeStaticVar<OSThread_t, PPC_CORE_COUNT> s_defaultThreads{coreinit::g_coreinitStaticData};
	CafeStaticVar<uint8, PPC_CORE_COUNT * 1024 * 1024> s_stack{coreinit::g_coreinitStaticData};

	OSThread_t* OSGetDefaultThread(sint32 coreIndex)
	{
		if (coreIndex < 0 || coreIndex >= PPC_CORE_COUNT)
			return nullptr;
		return s_defaultThreads.GetPtr() + coreIndex;
	}

	void* OSGetDefaultThreadStack(sint32 coreIndex, uint32& size)
	{
		if (coreIndex < 0 || coreIndex >= PPC_CORE_COUNT)
			return nullptr;
		size = 1024 * 1024;
		return s_stack.GetPtr() + coreIndex * size;
	}

	void OSInitThreadQueue(OSThreadQueue* threadQueue)
	{
		threadQueue->head = nullptr;
		threadQueue->tail = nullptr;
		threadQueue->userData = nullptr;
		threadQueue->ukn0C = 0;
	}
	
	void OSInitThreadQueueEx(OSThreadQueue* threadQueue, void* userData)
	{
		threadQueue->head = nullptr;
		threadQueue->tail = nullptr;
		threadQueue->userData = userData;
		threadQueue->ukn0C = 0;
	}
	
	/* Thread terminator threads (for calling thread deallocators) */
	struct TerminatorThread 
	{
		struct DeallocatorQueueEntry
		{
			DeallocatorQueueEntry() = default;
			DeallocatorQueueEntry(OSThread_t* thread, MEMPTR<void> stack, MEMPTR<void> deallocatorFunc) : thread(thread), stack(stack), deallocatorFunc(deallocatorFunc) {};

			OSThread_t* thread{};
			MEMPTR<void> stack;
			MEMPTR<void> deallocatorFunc;
		};

		CafeStaticVar<OSThread_t> terminatorThread{coreinit::g_coreinitStaticData};
		CafeStaticVar<uint8, 16 * 1024> threadStack{coreinit::g_coreinitStaticData};
		CafeStaticVar<char, 64> threadName{coreinit::g_coreinitStaticData};
		CafeStaticVar<OSSemaphore> semaphoreQueuedDeallocators{coreinit::g_coreinitStaticData};
		ConcurrentQueue<DeallocatorQueueEntry> queueDeallocators;
	};

	TerminatorThread s_terminatorThreads[PPC_CORE_COUNT];

	void __OSTerminatorThreadFunc(PPCInterpreter_t* hCPU)
	{
		uint32 coreIndex = OSGetCoreId();
		while (OSWaitSemaphore(s_terminatorThreads[coreIndex].semaphoreQueuedDeallocators.GetPtr()))
		{
			TerminatorThread::DeallocatorQueueEntry queueEntry;
			s_terminatorThreads[coreIndex].queueDeallocators.pop(queueEntry);
			PPCCoreCallback(queueEntry.deallocatorFunc, queueEntry.thread, queueEntry.stack);
		}
		osLib_returnFromFunction(hCPU, 0);
	}

	// queue thread deallocation to run after current thread finishes
	// the termination threads run at a higher priority on the same core
	void __OSQueueThreadDeallocation(OSThread_t* thread)
	{
		uint32 coreIndex = OSGetCoreId();
		TerminatorThread::DeallocatorQueueEntry queueEntry(thread, thread->stackEnd, thread->deallocatorFunc);
		s_terminatorThreads[coreIndex].queueDeallocators.push(queueEntry);
		OSSignalSemaphoreInternal(s_terminatorThreads[coreIndex].semaphoreQueuedDeallocators.GetPtr(), false); // do not reschedule here! Current thread must not be interrupted otherwise deallocator will run too early
	}

	void __OSInitTerminatorThreads()
	{
		for (sint32 i = 0; i < PPC_CORE_COUNT; i++)
		{
			s_terminatorThreads[i].queueDeallocators.clear();
			OSInitSemaphore(s_terminatorThreads[i].semaphoreQueuedDeallocators.GetPtr(), 0);
			sprintf(s_terminatorThreads[i].threadName.GetPtr(), "{SYS Thread Terminator Core %d}", i);
			OSCreateThreadType(s_terminatorThreads[i].terminatorThread.GetPtr(), PPCInterpreter_makeCallableExportDepr(__OSTerminatorThreadFunc), 0, nullptr, (uint8*)s_terminatorThreads[i].threadStack.GetPtr() + s_terminatorThreads[i].threadStack.GetByteSize(), (sint32)s_terminatorThreads[i].threadStack.GetByteSize(), 0, 1 << i, OSThread_t::THREAD_TYPE::TYPE_IO);
			OSSetThreadName(s_terminatorThreads[i].terminatorThread.GetPtr(), s_terminatorThreads[i].threadName.GetPtr());
			OSResumeThread(s_terminatorThreads[i].terminatorThread.GetPtr());
		}
	}

	CafeStaticVar<std::array<char, 64>, PPC_CORE_COUNT> _defaultThreadName{coreinit::g_coreinitStaticData};

	void __OSInitDefaultThreads()
	{
		for (sint32 i = 0; i < PPC_CORE_COUNT; i++)
		{
			sprintf(_defaultThreadName[i].data(), "Default Core %d", i);
			OSThread_t* coreDefaultThread = coreinit::OSGetDefaultThread(i);
			uint32 stackSize;
			void* stackBase = coreinit::OSGetDefaultThreadStack(i, stackSize);
			coreinit::OSCreateThreadType(coreDefaultThread, MPTR_NULL, 0, nullptr, (uint8*)stackBase + stackSize, stackSize, 16, 1 << i, OSThread_t::THREAD_TYPE::TYPE_APP);
			coreinit::OSSetThreadName(coreDefaultThread, _defaultThreadName[i].data());
		}
	}

	std::span<OSThread_t*> OSLockActiveThreadList()
	{
		s_activeThreadListSRWLock.LockWrite();
		return s_activeThreads;
	}

	bool OSTryLockActiveThreadList(std::span<OSThread_t*>& threadList)
	{
		if (!s_activeThreadListSRWLock.TryLockWrite())
			return false;
		threadList = s_activeThreads;
		return true;
	}

	void OSUnlockActiveThreadList()
	{
		s_activeThreadListSRWLock.UnlockWrite();
	}

	void MapThreadExports()
	{
		s_activeThreads.clear();

		cafeExportRegister("coreinit", OSCreateThreadType, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSCreateThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", __OSCreateThreadType, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSExitThread, LogType::CoreinitThread);

		cafeExportRegister("coreinit", OSGetCurrentThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSetThreadSpecific, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSGetThreadSpecific, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSetThreadName, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSGetThreadName, LogType::CoreinitThread);

		cafeExportRegister("coreinit", OSRunThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSDetachThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSJoinThread, LogType::CoreinitThread);

		cafeExportRegister("coreinit", OSResumeThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSContinueThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSuspendThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", __OSSuspendThreadNolock, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSleepThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSWakeupThread, LogType::CoreinitThread);

		cafeExportRegister("coreinit", OSYieldThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSleepTicks, LogType::CoreinitThread);

		cafeExportRegister("coreinit", OSSetThreadDeallocator, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSetThreadCleanupCallback, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSetThreadPriority, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSGetThreadPriority, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSSetThreadAffinity, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSGetThreadAffinity, LogType::CoreinitThread);

		cafeExportRegister("coreinit", OSIsThreadTerminated, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSIsThreadSuspended, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSCancelThread, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSTestThreadCancel, LogType::CoreinitThread);

		cafeExportRegister("coreinit", OSGetDefaultThread, LogType::CoreinitThread);

		// OSThreadQueue
		cafeExportRegister("coreinit", OSInitThreadQueue, LogType::CoreinitThread);
		cafeExportRegister("coreinit", OSInitThreadQueueEx, LogType::CoreinitThread);
    }

	void InitializeThread()
	{
		OSInitThreadQueue(g_activeThreadQueue.GetPtr());
		for (sint32 i = 0; i < Espresso::CORE_COUNT; i++)
		{
			g_coreRunQueueThreadCount[i].reset();
			OSInitThreadQueue(g_coreRunQueue.GetPtr() + i);
		}
		for (sint32 i = 0; i < Espresso::CORE_COUNT; i++)
			__currentCoreThread[i] = nullptr;
		__OSInitDefaultThreads();
		__OSInitTerminatorThreads();
	}
}


// OE349o27: dump all active guest threads (called from ProfDump)
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"

namespace GX2
{
	extern std::atomic<uint32> g_o27_vsyncQueueAddr;
	extern std::atomic<uint32> g_o27_flipQueueAddr;
}

void oe349o27_DumpThreadsAndCounters()
{
	namespace ci = coreinit;
	if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o27: sleepTicks={} sleepThread={} yield={}",
		ci::g_o27_sleepTicksCalls.load(), ci::g_o27_sleepThreadCalls.load(), ci::g_o27_yieldCalls.load());
	if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o27: vsyncQueue={:08x} flipQueue={:08x}",
		GX2::g_o27_vsyncQueueAddr.load(), GX2::g_o27_flipQueueAddr.load());
	ci::OSThreadQueueInternal* q = (ci::OSThreadQueueInternal*)ci::g_activeThreadQueue.GetPtr();
	if (!q)
		return;
	if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o27: activeThreadQueue head={:08x} tail={:08x}",
		q->head.GetBEValue(), q->tail.GetBEValue());
	uint32 cur = q->head.GetBEValue();
	uint32 prev = 0;
	int n = 0;
	while (cur != 0 && n < 40 && cur != prev)
	{
		n++;
		OSThread_t* t = MEMPTR<OSThread_t>(cur).GetPtr();
		if (!t)
			break;
		const char* nm = "?";
		{
			MEMPTR<const char> tn = t->threadName;
			if (tn.GetBEValue() != 0 && tn.GetPtr())
				nm = tn.GetPtr();
		}
		cemuLog_log(LogType::Force,
			"o27thr t={:08x} st={} prio={}/{} type={} entry={:08x} name={} waitQ={:08x} wMutex={:08x}",
			cur, static_cast<int>(t->state.value()), t->effectivePriority.value(), t->basePriority.value(),
			static_cast<int>(t->type.value()), t->entrypoint.GetBEValue(), nm,
			t->currentWaitQueue.GetBEValue(), t->waitingForMutex.GetBEValue());
		// o27c: resolve mutex owner and wait queue contents
		uint32 wq = t->currentWaitQueue.GetBEValue();
		if (wq != 0)
		{
			coreinit::OSThreadQueueInternal* wqp = MEMPTR<coreinit::OSThreadQueueInternal>(wq).GetPtr();
			if (wqp)
				cemuLog_log(LogType::Force, "o27wq  t={:08x} waitQhead={:08x} waitQtail={:08x}", cur, wqp->head.GetBEValue(), wqp->tail.GetBEValue());
		}
		uint32 wm = t->waitingForMutex.GetBEValue();
		if (wm != 0)
		{
			coreinit::OSMutex* mp = MEMPTR<coreinit::OSMutex>(wm).GetPtr();
			if (mp)
			{
				uint32 ow = mp->owner.GetBEValue();
				cemuLog_log(LogType::Force, "o27mx  t={:08x} mutex={:08x} owner={:08x} lockCnt={}", cur, wm, ow, mp->lockCount.value());
				if (ow != 0)
				{
					OSThread_t* owT = MEMPTR<OSThread_t>(ow).GetPtr();
					if (owT)
						cemuLog_log(LogType::Force, "o27own owner t={:08x} st={} prio={} entry={:08x} name={}", ow, static_cast<int>(owT->state.value()), owT->basePriority.value(), owT->entrypoint.GetBEValue(), owT->threadName.GetBEValue() != 0 && owT->threadName.GetPtr() ? owT->threadName.GetPtr() : "?");
				}
			}
		}
		prev = cur;
		cur = t->activeThreadChain.next.GetBEValue();
	}
	if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE349o27: dumped {} threads", n);
}


// OE349o33: forced wake experiment for MH3G freeze diagnosis
#include "Cafe/OS/libs/coreinit/coreinit_Scheduler.h"

void oe349o33_ForceWakeCheck()
{
	static int o33round = 0;
	o33round++;
	if (o33round < 9) // start after ~90s
		return;
	if (o33round > 30)
		return;
	OSThread_t* mainT = MEMPTR<OSThread_t>(0x0e07f6c0u).GetPtr();
	if (!mainT)
		return;
	if (static_cast<int>(mainT->state.value()) != 4) // not WAITING
		return;
	uint32 wq = mainT->currentWaitQueue.GetBEValue();
	if (wq != 0x2d0dd080)
		return;
	cemuLog_log(LogType::Force, "OE349o33: FORCING WAKE of main thread 0e07f6c0 (round {})", o33round);
	__OSLockScheduler();
	coreinit::OSThreadQueueInternal* qp = MEMPTR<coreinit::OSThreadQueueInternal>(0x2d0dd080u).GetPtr();
	if (qp)
		qp->cancelWait(mainT);
	__OSUnlockScheduler();
	cemuLog_log(LogType::Force, "OE349o33: wake done, state now {}", static_cast<int>(mainT->state.value()));
}

