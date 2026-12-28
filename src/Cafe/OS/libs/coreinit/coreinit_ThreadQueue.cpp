#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/HW/MMU/MMU.h"
#include <atomic>

// OE349o29: lock-free wait-queue census (heap-resident queues only) - global scope
struct O29WaitRec29
{
	std::atomic<uint32> qAddr{0};
	std::atomic<uint32> lr{0};
	std::atomic<uint32> cnt{0};
};
O29WaitRec29 g_o29WaitRecs[8];
std::atomic<uint32> g_o29WaitTotal{0};
std::atomic<uint32> g_o29WaitDistinct{0};
// OE349o30: wakeup census
O29WaitRec29 g_o30WakeRecs[8];
std::atomic<uint32> g_o30WakeTotal{0};
static void oe349o30_RecordWake(uint32 qAddr)
{
	g_o30WakeTotal.fetch_add(1, std::memory_order_relaxed);
	for (int i = 0; i < 8; i++)
	{
		uint32 cur = g_o30WakeRecs[i].qAddr.load(std::memory_order_relaxed);
		if (cur == qAddr)
		{
			g_o30WakeRecs[i].cnt.fetch_add(1, std::memory_order_relaxed);
			return;
		}
	}
	for (int i = 0; i < 8; i++)
	{
		uint32 exp = 0;
		if (g_o30WakeRecs[i].qAddr.compare_exchange_strong(exp, qAddr, std::memory_order_relaxed))
		{
			g_o30WakeRecs[i].lr.store(PPCInterpreter_getCurrentInstance() ? PPCInterpreter_getCurrentInstance()->spr.LR : 0, std::memory_order_relaxed);
			g_o30WakeRecs[i].cnt.store(1, std::memory_order_relaxed);
			return;
		}
	}
}

static void oe349o29_RecordWait(uint32 qAddr)
{
	g_o29WaitTotal.fetch_add(1, std::memory_order_relaxed);
	for (int i = 0; i < 8; i++)
	{
		uint32 cur = g_o29WaitRecs[i].qAddr.load(std::memory_order_relaxed);
		if (cur == qAddr)
		{
			g_o29WaitRecs[i].cnt.fetch_add(1, std::memory_order_relaxed);
			return;
		}
	}
	for (int i = 0; i < 8; i++)
	{
		uint32 exp = 0;
		if (g_o29WaitRecs[i].qAddr.compare_exchange_strong(exp, qAddr, std::memory_order_relaxed))
		{
			g_o29WaitRecs[i].lr.store(PPCInterpreter_getCurrentInstance() ? PPCInterpreter_getCurrentInstance()->spr.LR : 0, std::memory_order_relaxed);
			g_o29WaitRecs[i].cnt.store(1, std::memory_order_relaxed);
			g_o29WaitDistinct.fetch_add(1, std::memory_order_relaxed);
			return;
		}
	}
}

namespace coreinit
{

	// puts the thread on the waiting queue and changes state to WAITING
	// relinquishes timeslice
	// always uses thread->waitQueueLink
	void OSThreadQueueInternal::queueAndWait(OSThread_t* thread)
	{
		// OE349o29: census heap queues only (skip stacks ~0x38xxxxxx and MEM1 static <0x11000000)
		{
			uint32 o29q = memory_getVirtualOffsetFromPointer(this);
			if (o29q >= 0x11000000 && o29q < 0x30000000)
				oe349o29_RecordWait(o29q);
		}
		cemu_assert_debug(__OSHasSchedulerLock());
		cemu_assert_debug(thread->waitQueueLink.next == nullptr && thread->waitQueueLink.prev == nullptr);
		thread->currentWaitQueue = this;
		this->addThreadByPriority(thread, &thread->waitQueueLink);
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
		thread->state = OSThread_t::THREAD_STATE::STATE_WAITING;
		PPCCore_switchToSchedulerWithLock();
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
	}

	void OSThreadQueueInternal::queueOnly(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		cemu_assert_debug(thread->waitQueueLink.next == nullptr && thread->waitQueueLink.prev == nullptr);
		thread->currentWaitQueue = this;
		this->addThreadByPriority(thread, &thread->waitQueueLink);
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
		thread->state = OSThread_t::THREAD_STATE::STATE_WAITING;
	}

	// remove thread from wait queue and wake it up
	void OSThreadQueueInternal::cancelWait(OSThread_t* thread)
	{
		{
			uint32 o30q = memory_getVirtualOffsetFromPointer(this);
			if (o30q >= 0x11000000 && o30q < 0x30000000)
				oe349o30_RecordWake(o30q);
		}
		cemu_assert_debug(__OSHasSchedulerLock());
		this->removeThread(thread, &thread->waitQueueLink);
		thread->state = OSThread_t::THREAD_STATE::STATE_READY;
		thread->currentWaitQueue = nullptr;
		coreinit::__OSAddReadyThreadToRunQueue(thread);
		// todo - if waking up a thread on the same core with higher priority, reschedule
	}

	void OSThreadQueueInternal::addThread(OSThread_t* thread, OSThreadLink* threadLink)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		size_t linkOffset = getLinkOffset(thread, threadLink);
		// insert after tail
		if (tail.IsNull())
		{
			threadLink->next = nullptr;
			threadLink->prev = nullptr;
			head = thread;
			tail = thread;
		}
		else
		{
			threadLink->next = nullptr;
			threadLink->prev = tail;
			_getThreadLink(tail.GetPtr(), linkOffset)->next = thread;
			tail = thread;
		}
		_debugCheckChain(thread, threadLink);
	}

	void OSThreadQueueInternal::addThreadByPriority(OSThread_t* thread, OSThreadLink* threadLink)
	{
		cemu_assert_debug(tail.IsNull() == head.IsNull()); // either must be set or none at all
		cemu_assert_debug(__OSHasSchedulerLock());
		size_t linkOffset = getLinkOffset(thread, threadLink);
		if (tail.IsNull())
		{
			threadLink->next = nullptr;
			threadLink->prev = nullptr;
			head = thread;
			tail = thread;
		}
		else
		{
			// insert towards tail based on priority
			OSThread_t* threadItr = tail.GetPtr();
			while (threadItr && threadItr->effectivePriority > thread->effectivePriority)
				threadItr = _getThreadLink(threadItr, linkOffset)->prev.GetPtr();
			if (threadItr == nullptr)
			{
				// insert in front
				threadLink->next = head;
				threadLink->prev = nullptr;
				_getThreadLink(head.GetPtr(), linkOffset)->prev = thread;
				head = thread;
			}
			else
			{
				threadLink->prev = threadItr;
				threadLink->next = _getThreadLink(threadItr, linkOffset)->next;
				if (_getThreadLink(threadItr, linkOffset)->next)
				{
					OSThread_t* threadAfterItr = _getThreadLink(threadItr, linkOffset)->next.GetPtr();
					_getThreadLink(threadAfterItr, linkOffset)->prev = thread;
					_getThreadLink(threadItr, linkOffset)->next = thread;
				}
				else
				{
					tail = thread;
					_getThreadLink(threadItr, linkOffset)->next = thread;
				}
			}
		}
		_debugCheckChain(thread, threadLink);
	}

	void OSThreadQueueInternal::removeThread(OSThread_t* thread, OSThreadLink* threadLink)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		size_t linkOffset = getLinkOffset(thread, threadLink);
		_debugCheckChain(thread, threadLink);
		if (threadLink->prev)
			_getThreadLink(threadLink->prev.GetPtr(), linkOffset)->next = threadLink->next;
		else
			head = threadLink->next;
		if (threadLink->next)
			_getThreadLink(threadLink->next.GetPtr(), linkOffset)->prev = threadLink->prev;
		else
			tail = threadLink->prev;

		threadLink->next = nullptr;
		threadLink->prev = nullptr;
	}

	// counterpart for queueAndWait
	// if reschedule is true then scheduler will switch to woken up thread (if it is runnable on the same core)
	// sharedPriorityAndAffinityWorkaround is currently a hack/placeholder for some special cases. A proper fix likely involves handling all the nuances of thread effective priority
	void OSThreadQueueInternal::wakeupEntireWaitQueue(bool reschedule, bool sharedPriorityAndAffinityWorkaround)
	{
		{
			uint32 o30q = memory_getVirtualOffsetFromPointer(this);
			if (o30q >= 0x11000000 && o30q < 0x30000000)
				oe349o30_RecordWake(o30q);
		}
		cemu_assert_debug(__OSHasSchedulerLock());
		bool shouldReschedule = false;
		while (OSThread_t* thread = takeFirstFromQueue(offsetof(OSThread_t, waitQueueLink)))
		{
			cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_WAITING);
			//cemu_assert_debug(thread->suspendCounter == 0);
			thread->state = OSThread_t::THREAD_STATE::STATE_READY;
			thread->currentWaitQueue = nullptr;
			coreinit::__OSAddReadyThreadToRunQueue(thread);
			if (reschedule && thread->suspendCounter == 0 && PPCInterpreter_getCurrentInstance() && __OSCoreShouldSwitchToThread(coreinit::OSGetCurrentThread(), thread, sharedPriorityAndAffinityWorkaround))
				shouldReschedule = true;
		}
		if (shouldReschedule)
			PPCCore_switchToSchedulerWithLock();
	}

	// counterpart for queueAndWait
	// if reschedule is true then scheduler will switch to woken up thread (if it is runnable on the same core)
	void OSThreadQueueInternal::wakeupSingleThreadWaitQueue(bool reschedule, bool sharedPriorityAndAffinityWorkaround)
	{
		{
			uint32 o30q = memory_getVirtualOffsetFromPointer(this);
			if (o30q >= 0x11000000 && o30q < 0x30000000)
				oe349o30_RecordWake(o30q);
		}
		cemu_assert_debug(__OSHasSchedulerLock());
		OSThread_t* thread = takeFirstFromQueue(offsetof(OSThread_t, waitQueueLink));
		cemu_assert_debug(thread);
		bool shouldReschedule = false;
		if (thread)
		{
			thread->state = OSThread_t::THREAD_STATE::STATE_READY;
			thread->currentWaitQueue = nullptr;
			coreinit::__OSAddReadyThreadToRunQueue(thread);
			if (reschedule && thread->suspendCounter == 0 && PPCInterpreter_getCurrentInstance() && __OSCoreShouldSwitchToThread(coreinit::OSGetCurrentThread(), thread, sharedPriorityAndAffinityWorkaround))
				shouldReschedule = true;
		}
		if (shouldReschedule)
			PPCCore_switchToSchedulerWithLock();
	}

	OSThread_t* OSThreadQueueInternal::wakeupFirstThreadWaitQueueNoReschedule()
	{
		{
			uint32 o30q = memory_getVirtualOffsetFromPointer(this);
			if (o30q >= 0x11000000 && o30q < 0x30000000)
				oe349o30_RecordWake(o30q);
		}
		cemu_assert_debug(__OSHasSchedulerLock());
		OSThread_t* thread = takeFirstFromQueue(offsetof(OSThread_t, waitQueueLink));
		if (thread)
		{
			cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_WAITING);
			thread->state = OSThread_t::THREAD_STATE::STATE_READY;
			thread->currentWaitQueue = nullptr;
			coreinit::__OSAddReadyThreadToRunQueue(thread);
		}
		return thread;
	}

	OSThread_t* OSThreadQueueInternal::wakeupNextRunnableThreadWaitQueueNoReschedule()
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		OSThread_t* thread = head.GetPtr();
		while (thread)
		{
			OSThreadLink* link = &thread->waitQueueLink;
			OSThread_t* next = link->next.GetPtr();
			if (thread->suspendCounter == 0 && thread->requestFlags != OSThread_t::REQUEST_FLAG_CANCEL)
			{
				removeThread(thread, link);
				cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_WAITING);
				thread->state = OSThread_t::THREAD_STATE::STATE_READY;
				thread->currentWaitQueue = nullptr;
				coreinit::__OSAddReadyThreadToRunQueue(thread);
				return thread;
			}
			thread = next;
		}
		// All remaining waiters are suspended or being cancelled. Wake the head anyway so it
		// can claim the mutex as soon as it is resumed/cancelled, instead of sleeping forever.
		return wakeupFirstThreadWaitQueueNoReschedule();
	}

}
