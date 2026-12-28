#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include <atomic>
#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/libs/coreinit/coreinit.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "util/helpers/fspinlock.h"
#define LR_GET \
	uint32 o44lr = 0; \
	if (PPCInterpreter_getCurrentInstance()) o44lr = PPCInterpreter_getCurrentInstance()->spr.LR;

#include <atomic>
#include <array>
#include <chrono>
#include <cstring>
#include <thread>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

// OE349o31: semaphore signal census (global scope)
struct O31SemRec
{
	std::atomic<uint32> semAddr{0};
	std::atomic<uint32> lr{0};
	std::atomic<uint32> cnt{0};
};
O31SemRec g_o31SigRecs[8];
std::atomic<uint32> g_o31SigTotal{0};
static void oe349o31_RecordSignal(uint32 semAddr)
{
	g_o31SigTotal.fetch_add(1, std::memory_order_relaxed);
	for (int i = 0; i < 8; i++)
	{
		uint32 cur = g_o31SigRecs[i].semAddr.load(std::memory_order_relaxed);
		if (cur == semAddr)
		{
			g_o31SigRecs[i].cnt.fetch_add(1, std::memory_order_relaxed);
			return;
		}
	}
	for (int i = 0; i < 8; i++)
	{
		uint32 exp = 0;
		if (g_o31SigRecs[i].semAddr.compare_exchange_strong(exp, semAddr, std::memory_order_relaxed))
		{
			g_o31SigRecs[i].lr.store(PPCInterpreter_getCurrentInstance() ? PPCInterpreter_getCurrentInstance()->spr.LR : 0, std::memory_order_relaxed);
			g_o31SigRecs[i].cnt.store(1, std::memory_order_relaxed);
			return;
		}
	}
}

namespace coreinit
{
	static std::array<std::atomic<uint32>, 4> g_watchedSemaphores{};
	static std::atomic<uint32> g_watchedSemaphoreNext{0};
	static std::atomic<uint32> g_unityPreloadEvent{0};

	static bool _isSyncDiagThread(const char* name)
	{
		if (!name)
			return false;
		return strcmp(name, "UnityPreload") == 0 ||
			strcmp(name, "AsyncReadManager") == 0 ||
			strcmp(name, "UnityGfxDeviceWorker") == 0 ||
			strcmp(name, "BatchDeleteObjects") == 0;
	}

	static bool _watchSemaphore(OSSemaphore* semaphore)
	{
		uint32 addr = memory_getVirtualOffsetFromPointer(semaphore);
		for (auto& entry : g_watchedSemaphores)
		{
			if (entry.load() == addr)
				return false;
		}
		uint32 index = g_watchedSemaphoreNext.fetch_add(1) % g_watchedSemaphores.size();
		g_watchedSemaphores[index].store(addr);
		return true;
	}

	static bool _isWatchedSemaphore(OSSemaphore* semaphore)
	{
		uint32 addr = memory_getVirtualOffsetFromPointer(semaphore);
		for (auto& entry : g_watchedSemaphores)
		{
			if (entry.load() == addr)
				return true;
		}
		return false;
	}

	/************* OSEvent ************/

	void OSInitEvent(OSEvent* event, OSEvent::EVENT_STATE initialState, OSEvent::EVENT_MODE mode)
	{
		event->magic = 'eVnT';
		cemu_assert_debug(event->magic == 0x65566e54);
		event->userData = nullptr;
		event->ukn08 = 0;
		event->state = initialState;
		event->mode = mode;
		OSInitThreadQueueEx(&event->threadQueue, event);
	}

	void OSInitEventEx(OSEvent* event, OSEvent::EVENT_STATE initialState, OSEvent::EVENT_MODE mode, void* userData)
	{
		OSInitEvent(event, initialState, mode);
		event->userData = userData;
	}

	void OSResetEvent(OSEvent* event)
	{
		__OSLockScheduler();
		if (event->state == OSEvent::EVENT_STATE::STATE_SIGNALED)
			event->state = OSEvent::EVENT_STATE::STATE_NOT_SIGNALED;
		__OSUnlockScheduler();
	}

	void OSWaitEventInternal(OSEvent* event)
	{
		if (event->state == OSEvent::EVENT_STATE::STATE_SIGNALED)
		{
			if (event->mode == OSEvent::EVENT_MODE::MODE_AUTO)
				event->state = OSEvent::EVENT_STATE::STATE_NOT_SIGNALED;
		}
		else
		{
			// enter wait queue
			event->threadQueue.queueAndWait(OSGetCurrentThread());
		}
	}

	void OSWaitEvent(OSEvent* event)
	{
		__OSLockScheduler();
		if (event->state != OSEvent::EVENT_STATE::STATE_SIGNALED)
		{
			// OE349o86: [E] probe - guest thread blocking on an event wait. Events were
			// the one wait primitive without instrumentation; the CG movie loader thread
			// goes silent during the 34s freeze windows, so log where event waits happen.
			// c = current guest thread ptr so waits can be correlated across probes.
			LR_GET
			OSThread_t* o86thr = OSGetCurrentThread();
			// disabled: trace spam FPSTrace_VideoEvent(7, memory_getVirtualOffsetFromPointer(event), o44lr, MEMPTR<void>(o86thr).GetMPTR());
			// sampled name log (gated by logspam toggle) to identify spinning waiters
			static std::atomic<uint32> g_o86n{0};
			uint32 o86n = g_o86n.fetch_add(1);
			if ((o86n % 200) == 1 && cemuLog_spam())
			{
				const char* o86tn = OSGetThreadName(o86thr);
				if (!o86tn) o86tn = "?";
				cemuLog_log(LogType::Force, "OE349o86: EVWAIT thr={:08x} tname={} ev={:08x} state={} mode={} lr={:08x} n={}", MEMPTR<void>(o86thr).GetMPTR(), o86tn, memory_getVirtualOffsetFromPointer(event), event->state.value(), event->mode.value(), o44lr, o86n);
			}
		}
		OSWaitEventInternal(event);
		__OSUnlockScheduler();
	}

	struct WaitEventWithTimeoutData
	{
		OSThread_t* thread;
		OSThreadQueue* threadQueue;
		std::atomic_bool hasTimeout;
	};

	void _OSWaitEventWithTimeoutHandler(uint64 currentTick, void* context)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		WaitEventWithTimeoutData* data = (WaitEventWithTimeoutData*)context;
		if (data->thread->state == OSThread_t::THREAD_STATE::STATE_WAITING)
		{
			data->hasTimeout = true;
			data->threadQueue->cancelWait(data->thread);
		}
	}

	bool OSWaitEventWithTimeout(OSEvent* event, uint64 timeout)
	{
		__OSLockScheduler();
		// OE349o86: [E] probe tag8 - timed event wait. A thread was seen polling an
		// event ~50x/s (~20ms cadence) during the 34s CG freeze; log LR + timeout so
		// the polling thread can be identified and the wait traced.
		LR_GET
		FPSTrace_VideoEvent(8, memory_getVirtualOffsetFromPointer(event), o44lr, (uint32)timeout);
		const char* waitingThreadName = OSGetThreadName(OSGetCurrentThread());
		if (waitingThreadName && strcmp(waitingThreadName, "UnityPreload") == 0)
		{
			uint32 eventAddr = memory_getVirtualOffsetFromPointer(event);
			g_unityPreloadEvent.store(eventAddr);
			cemuLog_log(LogType::Force, "EVWAIT UnityPreload event={:08x} state={} mode={} timeout={}", eventAddr, event->state.value(), event->mode.value(), timeout);
		}
		if (event->state == OSEvent::EVENT_STATE::STATE_SIGNALED)
		{
			if (event->mode == OSEvent::EVENT_MODE::MODE_AUTO)
				event->state = OSEvent::EVENT_STATE::STATE_NOT_SIGNALED;
		}
		else
		{
			if (timeout == 0)
			{
				// fail immediately
				__OSUnlockScheduler();
				return false;
			}
			// wait and set timeout

			// workaround for a bad implementation in some Unity games (like Qube Directors Cut, see FEventWiiU::Wait)
			// where the the return value of OSWaitEventWithTimeout is ignored and instead the game measures the elapsed time to determine if a timeout occurred
			if (timeout < 0x00FFFFFFFFFFFFFFULL)
				timeout = timeout * 98ULL / 100ULL; // 98% (we want the function to return slightly before the actual timeout)

			WaitEventWithTimeoutData data;
			data.thread = OSGetCurrentThread();
			data.threadQueue = &event->threadQueue;
			data.hasTimeout = false;
			auto hostAlarm = coreinit::OSHostAlarmCreate(OSGetTime() + coreinit::EspressoTime::ConvertNsToTimerTicks(timeout), 0, _OSWaitEventWithTimeoutHandler, &data);
			event->threadQueue.queueAndWait(OSGetCurrentThread());
			coreinit::OSHostAlarmDestroy(hostAlarm);
			if (data.hasTimeout)
			{
				__OSUnlockScheduler();
				return false;
			}
		}
		__OSUnlockScheduler();
		return true;
	}

	void OSSignalEventInternal(OSEvent* event)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		uint32 eventAddr = memory_getVirtualOffsetFromPointer(event);
		// OE349o86: [E] probe tag13 - signal-side trace of the gfc loader's event pair.
		// The loader threads (0x28ABFCC0/0x28AC00E0) wait on OSThreadQueues at
		// 0x38A71EF8/0x38A71F48 (events at -0x10) and 0x38A6BF48, but NOT via
		// OSWaitEvent, so the wait side is invisible. Signals to these three events
		// reveal who drives the loader pipeline and whether the stream stalls here.
		if (eventAddr == 0x38A71F38 || eventAddr == 0x38A71EE8 || eventAddr == 0x38A6BF38)
		{
			LR_GET
			FPSTrace_VideoEvent(13, eventAddr, o44lr, static_cast<uint32>(event->state.value()));
		}
		uint32 eventAddr2 = eventAddr;
		if (eventAddr2 == g_unityPreloadEvent.load())
			cemuLog_log(LogType::Force, "EVSIGNAL event={:08x} by={} state={} waiters={}", eventAddr, OSGetThreadName(OSGetCurrentThread()), event->state.value(), event->threadQueue.isEmpty() ? 0 : 1);
		if (event->state == OSEvent::EVENT_STATE::STATE_SIGNALED)
		{
			return;
		}
		if (event->mode == OSEvent::EVENT_MODE::MODE_AUTO)
		{
			// in auto mode wake up one thread or if there is none then set signaled
			if (event->threadQueue.isEmpty())
				event->state = OSEvent::EVENT_STATE::STATE_SIGNALED;
			else
				event->threadQueue.wakeupSingleThreadWaitQueue(true);
		}
		else
		{
			// in manual mode wake up all threads and set to signaled
			event->state = OSEvent::EVENT_STATE::STATE_SIGNALED;
			event->threadQueue.wakeupEntireWaitQueue(true);
		}
	}

	void OSSignalEvent(OSEvent* event)
	{
		__OSLockScheduler();
		OSSignalEventInternal(event);
		__OSUnlockScheduler();
	}

	void OSSignalEventAllInternal(OSEvent* event)
	{
		if (event->state == OSEvent::EVENT_STATE::STATE_SIGNALED)
		{
			return;
		}
		if (event->mode == OSEvent::EVENT_MODE::MODE_AUTO)
		{
			// in auto mode wake up one thread or if there is none then set signaled
			if (event->threadQueue.isEmpty())
				event->state = OSEvent::EVENT_STATE::STATE_SIGNALED;
			else
				event->threadQueue.wakeupEntireWaitQueue(true);
		}
		else
		{
			// in manual mode wake up all threads and set to signaled
			event->state = OSEvent::EVENT_STATE::STATE_SIGNALED;
			event->threadQueue.wakeupEntireWaitQueue(true);
		}
	}

	void OSSignalEventAll(OSEvent* event)
	{
		__OSLockScheduler();
		OSSignalEventAllInternal(event);
		__OSUnlockScheduler();
	}

	/************* OSRendezvous ************/

	CafeStaticVar<OSEvent> g_rendezvousEvent{coreinit::g_coreinitStaticData};

	void OSInitRendezvous(OSRendezvous* rendezvous)
	{
		__OSLockScheduler();
		rendezvous->userData = rendezvous;
		for (sint32 i = 0; i < PPC_CORE_COUNT; i++)
			rendezvous->coreHit[i] = 0;
		__OSUnlockScheduler();
	}

	bool OSWaitRendezvous(OSRendezvous* rendezvous, uint32 coreMask)
	{
		__OSLockScheduler();
		rendezvous->coreHit[OSGetCoreId()] = 1;
		OSSignalEventAllInternal(g_rendezvousEvent.GetPtr());
		while (true)
		{
			bool metAll = true;
			for(sint32 i=0; i<PPC_CORE_COUNT; i++)
			{ 
				if( (coreMask & (1<<i)) == 0 )
					continue; // core not required by core mask
				if (rendezvous->coreHit[i] == 0)
				{
					metAll = false;
					break;
				}
			}
			if (metAll)
				break;
			OSWaitEventInternal(g_rendezvousEvent.GetPtr());
		}
		__OSUnlockScheduler();
		return true;
	}

	/************* OSMutex ************/

	// Generic cross-core OSMutex starvation protection:
	// On fast multi-core hosts, a tight lock/unlock loop on one core can repeatedly re-acquire
	// a released OSMutex before a woken waiter on another core wakes from its host futex and
	// acquires the scheduler lock. When a waiter fails repeated wakeups, briefly reserve the
	// next unlock for that woken waiter while the contender yields the scheduler lock.
	struct WyMutexFairEntry
	{
		OSMutex* mutex = nullptr;
		OSThread_t* waiter = nullptr;
		uint64 reservedUntilNs = 0;
	};
	static constexpr uint32 kWyMutexFairSlots = 16;
	static WyMutexFairEntry s_wyMutexFair[kWyMutexFairSlots];
	static uint32 s_wyMutexFairActive = 0;

	// A/B kill switch for the cross-core mutex starvation protection:
	//   adb shell setprop debug.andwellu.mutexfair 0   (restart required)
	static bool wyMutexFairEnabled()
	{
#if defined(__ANDROID__)
		static const bool s_enabled = []() {
			char l_val[PROP_VALUE_MAX] = { 0 };
			int l_len = __system_property_get("debug.andwellu.mutexfair", l_val);
			return l_len <= 0 || l_val[0] != '0';
		}();
		return s_enabled;
#else
		return true;
#endif
	}

	static uint64 wyMutexFairNowNs()
	{
		return (uint64)std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	static void wyMutexFairClearAll(OSMutex* mutex)
	{
		if (s_wyMutexFairActive == 0 || !wyMutexFairEnabled())
			return;
		for (uint32 i = 0; i < kWyMutexFairSlots; ++i)
		{
			if (s_wyMutexFair[i].mutex == mutex)
			{
				s_wyMutexFair[i] = {};
				s_wyMutexFairActive--;
			}
		}
	}

	static void wyMutexFairClearThread(OSMutex* mutex, OSThread_t* thread)
	{
		if (s_wyMutexFairActive == 0 || !wyMutexFairEnabled())
			return;
		for (uint32 i = 0; i < kWyMutexFairSlots; ++i)
		{
			if (s_wyMutexFair[i].mutex == mutex && s_wyMutexFair[i].waiter == thread)
			{
				s_wyMutexFair[i] = {};
				s_wyMutexFairActive--;
			}
		}
	}

	static void wyMutexFairMarkStarving(OSMutex* mutex, OSThread_t* thread)
	{
		if (!wyMutexFairEnabled())
			return;
		sint32 freeIdx = -1;
		for (uint32 i = 0; i < kWyMutexFairSlots; ++i)
		{
			if (s_wyMutexFair[i].mutex == mutex && s_wyMutexFair[i].waiter == thread)
				return;
			if (freeIdx < 0 && s_wyMutexFair[i].mutex == nullptr)
				freeIdx = (sint32)i;
		}
		if (freeIdx < 0)
		{
			// Reclaim any stale slot whose waiter is no longer waiting on its mutex
			for (uint32 i = 0; i < kWyMutexFairSlots; ++i)
			{
				auto* w = s_wyMutexFair[i].waiter;
				if (!w || (w->waitingForMutex.GetPtr() != s_wyMutexFair[i].mutex && w->state != OSThread_t::THREAD_STATE::STATE_READY))
				{
					s_wyMutexFair[i] = {};
					s_wyMutexFairActive--;
					if (freeIdx < 0)
						freeIdx = (sint32)i;
				}
			}
		}
		if (freeIdx >= 0)
		{
			s_wyMutexFair[freeIdx].mutex = mutex;
			s_wyMutexFair[freeIdx].waiter = thread;
			s_wyMutexFair[freeIdx].reservedUntilNs = 0;
			s_wyMutexFairActive++;
		}
	}

	static void wyMutexFairReserveOnWake(OSMutex* mutex, OSThread_t* wokenThread)
	{
		if (s_wyMutexFairActive == 0 || !wyMutexFairEnabled() || !wokenThread || wokenThread->suspendCounter != 0)
			return;
		for (uint32 i = 0; i < kWyMutexFairSlots; ++i)
		{
			if (s_wyMutexFair[i].mutex == mutex && s_wyMutexFair[i].waiter == wokenThread)
			{
				s_wyMutexFair[i].reservedUntilNs = wyMutexFairNowNs() + 5000000ULL; // 5ms handoff window
				return;
			}
		}
	}

	static void wyMutexFairReserveAnyInQueue(OSMutex* mutex)
	{
		if (s_wyMutexFairActive == 0 || !wyMutexFairEnabled())
			return;
		uint64 nowNs = 0;
		for (uint32 i = 0; i < kWyMutexFairSlots; ++i)
		{
			auto& e = s_wyMutexFair[i];
			if (e.mutex == mutex && e.waiter && e.waiter->suspendCounter == 0 && e.waiter->waitingForMutex.GetPtr() == mutex)
			{
				if (nowNs == 0)
					nowNs = wyMutexFairNowNs();
				e.reservedUntilNs = nowNs + 5000000ULL;
			}
		}
	}

	static bool wyMutexFairIsReservedForOther(OSMutex* mutex, OSThread_t* currentThread)
	{
		if (s_wyMutexFairActive == 0 || !wyMutexFairEnabled())
			return false;
		uint64 nowNs = 0;
		for (uint32 i = 0; i < kWyMutexFairSlots; ++i)
		{
			auto& e = s_wyMutexFair[i];
			if (e.mutex == mutex && e.reservedUntilNs != 0)
			{
				if (e.waiter == currentThread)
					return false;
				if (nowNs == 0)
					nowNs = wyMutexFairNowNs();
				if (nowNs < e.reservedUntilNs && e.waiter && e.waiter->suspendCounter == 0 && e.waiter->state == OSThread_t::THREAD_STATE::STATE_READY && e.waiter->requestFlags != OSThread_t::REQUEST_FLAG_CANCEL)
					return true;
				// Expired or waiter no longer ready: clear stale slot
				e = {};
				s_wyMutexFairActive--;
			}
		}
		return false;
	}

	void OSInitMutexEx(OSMutex* mutex, void* userData)
	{
		const bool l_lockScheduler = !__OSHasSchedulerLock();
		if (l_lockScheduler)
			__OSLockScheduler();
		wyMutexFairClearAll(mutex);
		mutex->magic = 'mUtX';
		mutex->userData = userData;
		mutex->ukn08 = 0;
		mutex->owner = nullptr;
		mutex->lockCount = 0;
		OSInitThreadQueueEx(&mutex->threadQueue, mutex);
		if (l_lockScheduler)
			__OSUnlockScheduler();
	}

	void OSInitMutex(OSMutex* mutex)
	{
		OSInitMutexEx(mutex, nullptr);
	}

	// While holding the scheduler lock, release a direct-handoff ownership reservation
		// (owner set, lockCount still 0) if the woken thread is about to be cancelled.
		static void wyMutexReleaseUnclaimedHandoffIfCancelling(OSMutex* mutex, OSThread_t* thread)
		{
			if (!thread || thread->requestFlags != OSThread_t::REQUEST_FLAG_CANCEL)
				return;
			if (mutex->owner != thread || mutex->lockCount != 0)
				return;
			mutex->owner = nullptr;
			if (!mutex->threadQueue.isEmpty())
			{
				if (s_wyMutexFairActive != 0)
					wyMutexFairReserveAnyInQueue(mutex);
				mutex->threadQueue.wakeupEntireWaitQueue(false);
			}
		}

	// Scheduler-lock-held fallback for the narrow window where the woken head and backup waiters
	// are suspended/cancelled before they can claim an ownerless mutex.
	void wyMutexOnThreadUnavailable(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		if (!thread)
			return;
		OSMutex* mutex = thread->waitingForMutex.GetPtr();
		if (!mutex || mutex->owner != nullptr || mutex->threadQueue.isEmpty())
			return;
		if (s_wyMutexFairActive != 0)
			wyMutexFairReserveAnyInQueue(mutex);
		mutex->threadQueue.wakeupNextRunnableThreadWaitQueueNoReschedule();
	}

	void OSLockMutexInternal(OSMutex* mutex)
	{
		OSThread_t* currentThread = OSGetCurrentThread();
		int_fast32_t failedAttempts = 0;
		while (true)
		{
			if (mutex->owner == nullptr)
			{
				if (s_wyMutexFairActive != 0 && wyMutexFairIsReservedForOther(mutex, currentThread))
				{
					// Let a woken waiter on this same emulated core run instead of busy-sleeping the host
					// thread while holding the scheduler lock (which starved same-core waiters for the
					// whole 5ms fairness window). Yield the guest timeslice first, then briefly release
					// the scheduler lock so a waiter on another host core can acquire the mutex.
					PPCCore_switchToSchedulerWithLock();
					__OSUnlockScheduler();
					std::this_thread::yield();
					// Bounded host wait when no same-core waiter is runnable (switch returned immediately),
					// so this loop cannot become an unbounded busy-spin while still letting other host cores run.
					std::this_thread::sleep_for(std::chrono::microseconds(50));
					__OSLockScheduler();
					continue;
				}
				// acquire lock
				mutex->owner = currentThread;
				cemu_assert_debug(mutex->lockCount == 0);
				mutex->lockCount = 1;
				// cemu_assert_debug(mutex->next == nullptr && mutex->prev == nullptr); -> not zero initialized
				currentThread->mutexQueue.addMutex(mutex);
				if (s_wyMutexFairActive != 0)
					wyMutexFairClearThread(mutex, currentThread);
				// Chain-wake one more waiter when a free mutex is claimed while waiters remain queued.
				// This guarantees the queue cannot be stranded when the originally woken head and
				// backup are both suspended/cancelled before they claim ownership.
				if (!mutex->threadQueue.isEmpty())
					mutex->threadQueue.wakeupNextRunnableThreadWaitQueueNoReschedule();
				break;
			}
			else if (mutex->owner == currentThread)
			{
				if (mutex->lockCount == 0)
				{
					// Ownership was handed off by OSUnlockMutex while this thread was waking up
					currentThread->mutexQueue.addMutex(mutex);
					if (s_wyMutexFairActive != 0)
						wyMutexFairClearThread(mutex, currentThread);
				}
				mutex->lockCount = mutex->lockCount + 1;
				break;
			}
			else
			{
				if (failedAttempts >= 4)
					wyMutexFairMarkStarving(mutex, currentThread);
				if (failedAttempts >= 0x800)
					cemuLog_log(LogType::Force, "Detected long-term contested OSLockMutex");
				{
					static std::atomic<uint32> g_o44_mx{0};
					uint32 o44n = g_o44_mx.fetch_add(1);
					if ((o44n % 400) == 1)
					{
						LR_GET
						const char* o44tn = OSGetThreadName(OSGetCurrentThread());
						if (!o44tn) o44tn = "?";
						if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE44WAIT mx thr={:08x} tname={} mtx={:08x} owner={:08x} lr={:08x} n={}", MEMPTR<void>(OSGetCurrentThread()).GetMPTR(), o44tn, memory_getVirtualOffsetFromPointer(mutex), MEMPTR<void>(mutex->owner.GetPtr()).GetMPTR(), o44lr, o44n);
					}
				}
				currentThread->waitingForMutex = mutex;
				mutex->threadQueue.queueAndWait(currentThread);
				currentThread->waitingForMutex = nullptr;
				failedAttempts++;
			}
		}
	}

	void OSLockMutex(OSMutex* mutex)
	{
		__OSLockScheduler();
		wyMutexReleaseUnclaimedHandoffIfCancelling(mutex, OSGetCurrentThread());
		OSTestThreadCancelInternal();
		OSLockMutexInternal(mutex);
		__OSUnlockScheduler();
	}

	bool OSTryLockMutex(OSMutex* mutex)
	{
		OSThread_t* currentThread = OSGetCurrentThread();
		__OSLockScheduler();
		wyMutexReleaseUnclaimedHandoffIfCancelling(mutex, currentThread);
		OSTestThreadCancelInternal();
		if (mutex->owner == nullptr)
		{
			if (s_wyMutexFairActive != 0 && wyMutexFairIsReservedForOther(mutex, currentThread))
			{
				__OSUnlockScheduler();
				return false;
			}
			// acquire lock
			mutex->owner = currentThread;
			cemu_assert_debug(mutex->lockCount == 0);
			mutex->lockCount = 1;
			// cemu_assert_debug(mutex->next == nullptr && mutex->prev == nullptr); -> not zero initialized
			currentThread->mutexQueue.addMutex(mutex);
			if (s_wyMutexFairActive != 0)
				wyMutexFairClearThread(mutex, currentThread);
			if (!mutex->threadQueue.isEmpty())
				mutex->threadQueue.wakeupNextRunnableThreadWaitQueueNoReschedule();
			// currentThread->cancelState = currentThread->cancelState | 0x10000;
		}
		else if (mutex->owner == currentThread)
		{
			if (mutex->lockCount == 0)
			{
				currentThread->mutexQueue.addMutex(mutex);
				if (s_wyMutexFairActive != 0)
					wyMutexFairClearThread(mutex, currentThread);
			}
			mutex->lockCount = mutex->lockCount + 1;
		}
		else
		{
			__OSUnlockScheduler();
			return false;
		}
		__OSUnlockScheduler();
		return true;
	}

	void OSUnlockMutexInternal(OSMutex* mutex)
	{
		OSThread_t* currentThread = OSGetCurrentThread();
		if (mutex->lockCount == 0)
		{
			cemuLog_log(LogType::APIErrors, "OSUnlockMutex called on a mutex which is not locked");
			return;
		}
		if (mutex->owner != currentThread)
		{
			cemuLog_log(LogType::APIErrors, "OSUnlockMutex called by a different thread than the one owning it (owner=0x{:08x} currentThread=0x{:08x})", mutex->owner.GetMPTR(), MEMPTR<void>(currentThread).GetMPTR());
			return;
		}
		mutex->lockCount = mutex->lockCount - 1;
		if (mutex->lockCount == 0)
		{
			currentThread->mutexQueue.removeMutex(mutex);
			if (!mutex->threadQueue.isEmpty())
			{
				OSThread_t* headWaiter = mutex->threadQueue.head.GetPtr();
				const bool l_canHandoff = headWaiter && headWaiter->suspendCounter == 0 &&
					headWaiter->requestFlags != OSThread_t::REQUEST_FLAG_CANCEL;
				mutex->owner = nullptr;
				if (s_wyMutexFairActive != 0)
					wyMutexFairClearAll(mutex);
				if (l_canHandoff)
				{
					// Wake the reserved head waiter and one backup instead of the whole queue.
					// The backup keeps the mutex recoverable if the head is suspended/cancelled
					// before claiming it, while avoiding a thundering herd on every unlock.
					wyMutexFairMarkStarving(mutex, headWaiter);
					wyMutexFairReserveOnWake(mutex, headWaiter);
					mutex->threadQueue.wakeupFirstThreadWaitQueueNoReschedule();
					if (!mutex->threadQueue.isEmpty())
						mutex->threadQueue.wakeupNextRunnableThreadWaitQueueNoReschedule();
				}
				else
				{
					if (s_wyMutexFairActive != 0)
						wyMutexFairReserveAnyInQueue(mutex);
					mutex->threadQueue.wakeupEntireWaitQueue(false);
				}
			}
			else
			{
				mutex->owner = nullptr;
			}
		}
		// currentThread->cancelState = currentThread->cancelState & ~0x10000;
	}

	void OSUnlockMutex(OSMutex* mutex)
	{
		__OSLockScheduler();
		OSUnlockMutexInternal(mutex);
		__OSUnlockScheduler();
	}

	/************* OSCond ************/

	void OSInitCond(OSCond* cond)
	{
		cond->magic = 0x634e6456;
		cond->userData = nullptr;
		cond->ukn08 = 0;
		OSInitThreadQueueEx(&cond->threadQueue, cond);
	}

	void OSInitCondEx(OSCond* cond, void* userData)
	{
		OSInitCond(cond);
		cond->userData = userData;
	}

	void OSSignalCond(OSCond* cond)
	{
		OSWakeupThread(&cond->threadQueue);
	}

	void OSWaitCond(OSCond* cond, OSMutex* mutex)
	{
		// seen in Bayonetta 2
		// releases the mutex while waiting for the condition to be signaled
		{
			static std::atomic<uint32> g_o44_cond{0};
			uint32 o44n = g_o44_cond.fetch_add(1);
			if ((o44n % 400) == 1)
			{
				LR_GET
				const char* o44tn = OSGetThreadName(OSGetCurrentThread());
				if (!o44tn) o44tn = "?";
				if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE44WAIT cond thr={:08x} tname={} cond={:08x} mtx={:08x} lr={:08x} n={}", MEMPTR<void>(OSGetCurrentThread()).GetMPTR(), o44tn, memory_getVirtualOffsetFromPointer(cond), memory_getVirtualOffsetFromPointer(mutex), o44lr, o44n);
			}
		}
		__OSLockScheduler();
		OSThread_t* currentThread = OSGetCurrentThread();
		cemu_assert_debug(mutex->owner == currentThread);
		sint32 prevLockCount = mutex->lockCount;
		// unlock mutex
		mutex->lockCount = 0;
		currentThread->mutexQueue.removeMutex(mutex);
		mutex->owner = nullptr;
		if (!mutex->threadQueue.isEmpty())
		{
			if (s_wyMutexFairActive != 0)
				wyMutexFairReserveAnyInQueue(mutex);
			mutex->threadQueue.wakeupEntireWaitQueue(false);
		}
		// wait on condition
		cond->threadQueue.queueAndWait(currentThread);
		// reacquire mutex
		OSLockMutexInternal(mutex);
		mutex->lockCount = prevLockCount;
		__OSUnlockScheduler();
	}

	/************* OSSemaphore ************/

	void OSInitSemaphoreEx(OSSemaphore* semaphore, sint32 initialCount, void* userData)
	{
		__OSLockScheduler();
		semaphore->magic = 0x73506852;
		semaphore->userData = userData;
		semaphore->ukn08 = 0;
		semaphore->count = initialCount;
		OSInitThreadQueueEx(&semaphore->threadQueue, semaphore);
		__OSUnlockScheduler();
	}

	void OSInitSemaphore(OSSemaphore* semaphore, sint32 initialCount)
	{
		OSInitSemaphoreEx(semaphore, initialCount, nullptr);
	}

	sint32 OSWaitSemaphoreInternal(OSSemaphore* semaphore)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		while (true)
		{
			sint32 prevCount = semaphore->count;
			if (prevCount > 0)
			{
				semaphore->count = prevCount - 1;
				return prevCount;
			}
			const char* waitingThreadName = OSGetThreadName(OSGetCurrentThread());
			if (_isSyncDiagThread(waitingThreadName) && _watchSemaphore(semaphore))
			{
				uint32 semAddr = memory_getVirtualOffsetFromPointer(semaphore);
				cemuLog_log(LogType::Force, "SEMWAIT {} sem={:08x} count={} waiters={}", waitingThreadName, semAddr, prevCount, semaphore->threadQueue.isEmpty() ? 0 : 1);
			}
			{
				static std::atomic<uint32> g_o44_sem{0};
				uint32 o44n = g_o44_sem.fetch_add(1);
				if ((o44n % 400) == 1)
				{
					LR_GET
					const char* o44tn = OSGetThreadName(OSGetCurrentThread());
					if (!o44tn) o44tn = "?";
					if (cemuLog_spam()) cemuLog_log(LogType::Force, "OE44WAIT sem thr={:08x} tname={} sem={:08x} count={} lr={:08x} n={}", MEMPTR<void>(OSGetCurrentThread()).GetMPTR(), o44tn, memory_getVirtualOffsetFromPointer(semaphore), prevCount, o44lr, o44n);
				}
			}
			semaphore->threadQueue.queueAndWait(OSGetCurrentThread());
		}
	}

	sint32 OSWaitSemaphore(OSSemaphore* semaphore)
	{
		__OSLockScheduler();
		sint32 r = OSWaitSemaphoreInternal(semaphore);
		__OSUnlockScheduler();
		return r;
	}

	sint32 OSTryWaitSemaphore(OSSemaphore* semaphore)
	{
		__OSLockScheduler();
		sint32 prevCount = semaphore->count;
		if (prevCount > 0)
		{
			semaphore->count = prevCount - 1;
		}
		__OSUnlockScheduler();
		return prevCount;
	}

	sint32 OSSignalSemaphoreInternal(OSSemaphore* semaphore, bool reschedule)
	{
		oe349o31_RecordSignal(memory_getVirtualOffsetFromPointer(semaphore));
		cemu_assert_debug(__OSHasSchedulerLock());
		sint32 prevCount = semaphore->count;
		if (_isWatchedSemaphore(semaphore))
		{
			uint32 semAddr = memory_getVirtualOffsetFromPointer(semaphore);
			cemuLog_log(LogType::Force, "SEMSIGNAL sem={:08x} by={} countBefore={} waiters={}", semAddr, OSGetThreadName(OSGetCurrentThread()), prevCount, semaphore->threadQueue.isEmpty() ? 0 : 1);
		}
		semaphore->count = prevCount + 1;
		semaphore->threadQueue.wakeupEntireWaitQueue(reschedule);
		return prevCount;
	}

	sint32 OSSignalSemaphore(OSSemaphore* semaphore)
	{
		__OSLockScheduler();
		sint32 r = OSSignalSemaphoreInternal(semaphore, true);
		__OSUnlockScheduler();
		return r;
	}

	sint32 OSGetSemaphoreCount(OSSemaphore* semaphore)
	{
		// seen in Assassin's Creed 4
		__OSLockScheduler();
		sint32 currentCount = semaphore->count;
		__OSUnlockScheduler();
		return currentCount;
	}

	/************* OSFastMutex ************/

	void OSFastMutex_Init(OSFastMutex* fastMutex, void* userData)
	{
		fastMutex->magic = 0x664d7458;
		fastMutex->userData = userData;
		fastMutex->owner = nullptr;
		fastMutex->lockCount = 0;
		fastMutex->contendedState = 0;
		fastMutex->threadQueueSmall.head = nullptr;
		fastMutex->threadQueueSmall.tail = nullptr;
		fastMutex->ownedLink.next = nullptr;
		fastMutex->ownedLink.prev = nullptr;
		fastMutex->contendedLink.next = nullptr;
		fastMutex->contendedLink.prev = nullptr;
	}

	FSpinlock g_fastMutexSpinlock;

	void _OSFastMutex_AcquireContention(OSFastMutex* fastMutex)
	{
		g_fastMutexSpinlock.lock();
	}

	void _OSFastMutex_ReleaseContention(OSFastMutex* fastMutex)
	{
		g_fastMutexSpinlock.unlock();
	}

	void OSFastMutex_LockInternal(OSFastMutex* fastMutex)
	{
		cemu_assert_debug(!__OSHasSchedulerLock());
		OSThread_t* currentThread = OSGetCurrentThread();
		_OSFastMutex_AcquireContention(fastMutex);
		while (true)
		{
			if (fastMutex->owner.atomic_compare_exchange(nullptr, currentThread))//(fastMutex->owner == nullptr)
			{
				// acquire lock
				cemu_assert_debug(fastMutex->owner == currentThread);
				cemu_assert_debug(fastMutex->lockCount == 0);
				fastMutex->lockCount = 1;

				// todo - add to thread owned fast mutex queue
				break;
			}
			else if (fastMutex->owner == currentThread)
			{
				fastMutex->lockCount = fastMutex->lockCount + 1;
				break;
			}
			else
			{
				currentThread->waitingForFastMutex = fastMutex;
				__OSLockScheduler();
				fastMutex->threadQueueSmall.queueOnly(currentThread);
				_OSFastMutex_ReleaseContention(fastMutex);
				PPCCore_switchToSchedulerWithLock();
				currentThread->waitingForFastMutex = nullptr;
				__OSUnlockScheduler();
				_OSFastMutex_AcquireContention(fastMutex);
				continue;
			}
		}
		_OSFastMutex_ReleaseContention(fastMutex);
	}

	void OSFastMutex_Lock(OSFastMutex* fastMutex)
	{
		OSFastMutex_LockInternal(fastMutex);
	}

	bool OSFastMutex_TryLock(OSFastMutex* fastMutex)
	{
		OSThread_t* currentThread = OSGetCurrentThread();
		_OSFastMutex_AcquireContention(fastMutex);
		if (fastMutex->owner.atomic_compare_exchange(nullptr, currentThread))
		{
			// acquire lock
			cemu_assert_debug(fastMutex->owner == currentThread);
			cemu_assert_debug(fastMutex->lockCount == 0);
			fastMutex->lockCount = 1;

			// todo - add to thread owned fast mutex queue
		}
		else if (fastMutex->owner == currentThread)
		{
			fastMutex->lockCount = fastMutex->lockCount + 1;
		}
		else
		{
			_OSFastMutex_ReleaseContention(fastMutex);
			return false;
		}
		_OSFastMutex_ReleaseContention(fastMutex);
		return true;
	}

	void OSFastMutex_UnlockInternal(OSFastMutex* fastMutex)
	{
		cemu_assert_debug(!__OSHasSchedulerLock());
		OSThread_t* currentThread = OSGetCurrentThread();
		_OSFastMutex_AcquireContention(fastMutex);
		if (fastMutex->owner != currentThread)
		{
			// seen in Paper Mario Color Splash
			//cemuLog_log(LogType::Force, "OSFastMutex_Unlock() called on mutex which is not owned by current thread");
			_OSFastMutex_ReleaseContention(fastMutex);
			return;
		}
		cemu_assert_debug(fastMutex->lockCount > 0);
		fastMutex->lockCount = fastMutex->lockCount - 1;
		if (fastMutex->lockCount == 0)
		{
			// set owner to null
			if (!fastMutex->owner.atomic_compare_exchange(currentThread, nullptr))
			{
				cemu_assert_debug(false); // should never happen
			}
			if (!fastMutex->threadQueueSmall.isEmpty())
			{
				__OSLockScheduler();
				fastMutex->threadQueueSmall.wakeupSingleThreadWaitQueue(false);
				__OSUnlockScheduler();
			}
		}
		_OSFastMutex_ReleaseContention(fastMutex);
	}

	void OSFastMutex_Unlock(OSFastMutex* fastMutex)
	{
		//__OSLockScheduler();
		OSFastMutex_UnlockInternal(fastMutex);
		//__OSUnlockScheduler();
	}

	/************* OSFastCond ************/

	void OSFastCond_Init(OSFastCond* fastCond, void* userData)
	{
		fastCond->magic = 0x664e6456;
		fastCond->userData = userData;
		fastCond->ukn08 = 0;
		OSInitThreadQueueEx(&fastCond->threadQueue, fastCond);
	}

	void OSFastCond_Wait(OSFastCond* fastCond, OSFastMutex* fastMutex)
	{
		// releases the mutex while waiting for the condition to be signaled
		__OSLockScheduler();
		cemu_assert_debug(fastMutex->owner == OSGetCurrentThread());
		sint32 prevLockCount = fastMutex->lockCount;
		// unlock mutex
		fastMutex->lockCount = 0;
		fastMutex->owner = nullptr;
		if (!fastMutex->threadQueueSmall.isEmpty())
			fastMutex->threadQueueSmall.wakeupEntireWaitQueue(false);
		// wait on condition
		fastCond->threadQueue.queueAndWait(OSGetCurrentThread());
		// reacquire mutex
		__OSUnlockScheduler();
		OSFastMutex_LockInternal(fastMutex);
		fastMutex->lockCount = prevLockCount;
	}

	void OSFastCond_Signal(OSFastCond* fastCond)
	{
		OSWakeupThread(&fastCond->threadQueue);
	}

	/************* init ************/

	void InitializeConcurrency()
	{
		OSInitEvent(g_rendezvousEvent.GetPtr(), OSEvent::EVENT_STATE::STATE_NOT_SIGNALED, OSEvent::EVENT_MODE::MODE_AUTO);

		// OSEvent
		cafeExportRegister("coreinit", OSInitEvent, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSInitEventEx, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSResetEvent, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSWaitEvent, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSWaitEventWithTimeout, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSSignalEvent, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSSignalEventAll, LogType::CoreinitThreadSync);

		// OSRendezvous
		cafeExportRegister("coreinit", OSInitRendezvous, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSWaitRendezvous, LogType::CoreinitThreadSync);

		// OSMutex
		cafeExportRegister("coreinit", OSInitMutex, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSInitMutexEx, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSLockMutex, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSTryLockMutex, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSUnlockMutex, LogType::CoreinitThreadSync);

		// OSCond
		cafeExportRegister("coreinit", OSInitCond, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSInitCondEx, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSSignalCond, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSWaitCond, LogType::CoreinitThreadSync);

		// OSSemaphore
		cafeExportRegister("coreinit", OSInitSemaphore, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSInitSemaphoreEx, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSWaitSemaphore, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSTryWaitSemaphore, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSSignalSemaphore, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSGetSemaphoreCount, LogType::CoreinitThreadSync);

		// OSFastMutex
		cafeExportRegister("coreinit", OSFastMutex_Init, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSFastMutex_Lock, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSFastMutex_TryLock, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSFastMutex_Unlock, LogType::CoreinitThreadSync);

		// OSFastCond
		cafeExportRegister("coreinit", OSFastCond_Init, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSFastCond_Wait, LogType::CoreinitThreadSync);
		cafeExportRegister("coreinit", OSFastCond_Signal, LogType::CoreinitThreadSync);
	}

};
