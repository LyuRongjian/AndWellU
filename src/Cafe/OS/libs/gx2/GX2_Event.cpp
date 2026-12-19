#include "Cafe/OS/common/OSCommon.h"
#include <chrono>
#include "Cafe/OS/libs/h264_avc/H264DecInternal.h" // OE349p9 CG stall probe
void FPSTrace_VideoEvent(uint32 tag, uint32 a, uint32 b, uint32 c); // OE349p9

#include "GX2_Command.h"
#include "GX2_Event.h"
#include "Cafe/HW/Latte/Core/LattePM4.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "GX2.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "config/ActiveSettings.h"
#include "util/helpers/ConcurrentQueue.h"
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace GX2
{
	CafeStaticVar<coreinit::OSThreadQueue> g_vsyncThreadQueue{s_gx2StaticData};
	CafeStaticVar<coreinit::OSThreadQueue> g_flipThreadQueue{s_gx2StaticData};

	void GX2SetGPUFence(uint32be* fencePtr, uint32 mask, uint32 compareOp, uint32 compareValue)
	{
		GX2ReserveCmdSpace(7);
		uint8 compareOpTable[] = { 0x7,0x1,0x3,0x2,0x6,0x4,0x5,0x0 };
		gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_WAIT_REG_MEM, 6));
		gx2WriteGather_submitU32AsBE((uint32)(compareOpTable[compareOp & 7]) | 0x10); // compare operand + memory select (0x10)
		gx2WriteGather_submitU32AsBE(memory_virtualToPhysical(memory_getVirtualOffsetFromPointer(fencePtr)) | 2); // physical address + type size flag(?)
		gx2WriteGather_submitU32AsBE(0); // ukn, always set to 0
		gx2WriteGather_submitU32AsBE(compareValue); // fence value
		gx2WriteGather_submitU32AsBE(mask); // fence mask
		gx2WriteGather_submitU32AsBE(0xA); // unknown purpose
	}

	enum class GX2PipeEventType : uint32
	{
		TOP = 0,
		BOTTOM = 1,
		BOTTOM_AFTER_FLUSH = 2
	};

	void GX2SubmitUserTimeStamp(uint64* timestampOut, uint64 value, GX2PipeEventType eventType, uint32 triggerInterrupt)
	{
		GX2ReserveCmdSpace(11);

		MPTR physTimestampAddr = memory_virtualToPhysical(memory_getVirtualOffsetFromPointer(timestampOut));
		uint32 valHigh = (uint32)(value >> 32);
		uint32 valLow = (uint32)(value & 0xffffffff);

		if (eventType == GX2PipeEventType::TOP)
		{
			// write when on top of pipe
			gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_MEM_WRITE, 4));
			gx2WriteGather_submitU32AsBE(physTimestampAddr | 0x2);
			gx2WriteGather_submitU32AsBE(0); // 0x40000 -> 32bit write, 0x0 -> 64bit write?
			gx2WriteGather_submitU32AsBE(valLow); // low
			gx2WriteGather_submitU32AsBE(valHigh); // high
			if (triggerInterrupt != 0)
			{
				// top callback
				gx2WriteGather_submitU32AsBE(0x0000304A);
				gx2WriteGather_submitU32AsBE(0x40000000);
			}
		}
		else if (eventType == GX2PipeEventType::BOTTOM_AFTER_FLUSH)
		{
			// write when on bottom of pipe
			gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_MEM_WRITE, 4));
			gx2WriteGather_submitU32AsBE(physTimestampAddr | 0x2);
			gx2WriteGather_submitU32AsBE(0); // 0x40000 -> 32bit write, 0x0 -> 64bit write?
			gx2WriteGather_submitU32AsBE(valLow); // low
			gx2WriteGather_submitU32AsBE(valHigh); // high
			// trigger CB
			if (triggerInterrupt != 0)
			{
				// bottom callback
				// todo -> Fix this
				gx2WriteGather_submitU32AsBE(0x0000304B); // hax -> This event is handled differently and uses a different packet?
				gx2WriteGather_submitU32AsBE(0x40000000);
				// trigger bottom of pipe callback
				// used by Mario & Sonic Rio
				gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_HLE_BOTTOM_OF_PIPE_CB, 3));
				gx2WriteGather_submitU32AsBE(physTimestampAddr);
				gx2WriteGather_submitU32AsBE(valLow); // low
				gx2WriteGather_submitU32AsBE(valHigh); // high
			}
		}
		else if (eventType == GX2PipeEventType::BOTTOM)
		{
			// fix this
			// write timestamp when on bottom of pipe
			if (triggerInterrupt != 0)
			{
				// write value and trigger CB
				// todo: Use correct packet
				gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_HLE_BOTTOM_OF_PIPE_CB, 3));
				gx2WriteGather_submitU32AsBE(physTimestampAddr);
				gx2WriteGather_submitU32AsBE(valLow); // low
				gx2WriteGather_submitU32AsBE(valHigh); // high
			}
			else
			{
				// write value but don't trigger CB
				gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_MEM_WRITE, 4));
				gx2WriteGather_submitU32AsBE(physTimestampAddr | 0x2);
				gx2WriteGather_submitU32AsBE(0); // 0x40000 -> 32bit write, 0x0 -> 64bit write?
				gx2WriteGather_submitU32AsBE(valLow); // low
				gx2WriteGather_submitU32AsBE(valHigh); // high
			}
		}
		else
		{
			cemu_assert_debug(false);
		}
	}

	struct GX2EventFunc
	{
		MEMPTR<void> callbackFuncPtr;
		MEMPTR<void> userData;
	}s_eventCallback[GX2CallbackEventTypeCount]{};

	void GX2SetEventCallback(GX2CallbackEventType eventType, void* callbackFuncPtr, void* userData)
	{
		if ((size_t)eventType >= GX2CallbackEventTypeCount)
		{
			cemuLog_log(LogType::Force, "GX2SetEventCallback(): Unknown eventType");
			return;
		}
		s_eventCallback[(size_t)eventType].callbackFuncPtr = callbackFuncPtr;
		s_eventCallback[(size_t)eventType].userData = userData;
	}

	void GX2GetEventCallback(GX2CallbackEventType eventType, MEMPTR<void>* callbackFuncPtrOut, MEMPTR<void>* userDataOut)
	{
		if ((size_t)eventType >= GX2CallbackEventTypeCount)
		{
			cemuLog_log(LogType::Force, "GX2GetEventCallback(): Unknown eventType");
			return;
		}
		if (callbackFuncPtrOut)
			*callbackFuncPtrOut = s_eventCallback[(size_t)eventType].callbackFuncPtr;
		if (userDataOut)
			*userDataOut = s_eventCallback[(size_t)eventType].userData;
	}

	// event callback thread
	bool s_callbackThreadLaunched{};
	CafeStaticVar<OSThread_t> s_eventCallbackThread{s_gx2StaticData};
	CafeStaticVar<uint8, 0x2000> s_eventCallbackThreadStack{s_gx2StaticData};
	CafeStaticVar<char, 64> s_eventCallbackThreadName{s_gx2StaticData};
	// event callback queue
	struct GX2EventQueueEntry
	{
		GX2EventQueueEntry() {};
		GX2EventQueueEntry(GX2CallbackEventType eventType) : eventType(eventType) {};
		GX2CallbackEventType eventType{(GX2CallbackEventType)-1};
	};

	CafeStaticVar<coreinit::OSSemaphore> s_eventCbQueueSemaphore{s_gx2StaticData};
	ConcurrentQueue<GX2EventQueueEntry> s_eventCbQueue;

	void __GX2NotifyEvent(GX2CallbackEventType eventType)
	{
		if (!g_vsyncThreadQueue.IsAllocated())
			return;
		if ((size_t)eventType >= GX2CallbackEventTypeCount)
		{
			cemu_assert_debug(false);
			return;
		}
		if (s_eventCallback[(size_t)eventType].callbackFuncPtr)
		{
			s_eventCbQueue.push(eventType);
			coreinit::OSSignalSemaphore(s_eventCbQueueSemaphore);
		}
		// wake up threads that are waiting for VSYNC or FLIP event
		if (eventType == GX2CallbackEventType::VSYNC)
		{
			__OSLockScheduler();
			g_vsyncThreadQueue->wakeupEntireWaitQueue(false);
			__OSUnlockScheduler();
		}
		else if (eventType == GX2CallbackEventType::FLIP)
		{
			__OSLockScheduler();
			g_flipThreadQueue->wakeupEntireWaitQueue(false);
			__OSUnlockScheduler();
		}
	}

	void __GX2CallbackThread(PPCInterpreter_t* hCPU)
	{
		while (coreinit::OSWaitSemaphore(s_eventCbQueueSemaphore))
		{
			GX2EventQueueEntry entry;
			if (!s_eventCbQueue.try_pop(entry))
				continue;
			if(!s_eventCallback[(size_t)entry.eventType].callbackFuncPtr)
				continue;
			PPCCoreCallback(s_eventCallback[(size_t)entry.eventType].callbackFuncPtr, (sint32)entry.eventType, s_eventCallback[(size_t)entry.eventType].userData);
		}
		osLib_returnFromFunction(hCPU, 0);
	}

	void GX2WaitForVsync()
	{
		// OE366c (诊断/实验): debug.andwellu.novsync=1 时跳过 60Hz vsync 对齐等待，用于验证
		// "GPU/CPU 单帧 50ms 但被 60Hz tick 量化到 66.7ms(15fps)" 的帧步进浪费。默认关闭。
#ifdef __ANDROID__
		{
			char l_p[8] = { 0 };
			if (__system_property_get("debug.andwellu.novsync", l_p) > 0 && l_p[0] == '1')
				return;
		}
#endif
		__OSLockScheduler();
		g_vsyncThreadQueue.GetPtr()->queueAndWait(coreinit::OSGetCurrentThread());
		__OSUnlockScheduler();
	}

	void GX2WaitForFlip()
	{
		// OE349p9: CG-side stall probe (tag23 a=funcId, b=durationMs, c=msSincePrevCall)
		int64_t _p8t0 = 0, _p8prev = 0;
		bool _p8movie = false;
		{
			int64_t nowMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
			_p8movie = nowMs < H264::g_movieExecuteUntilMs.load(std::memory_order_relaxed);
			if (_p8movie)
			{
				_p8t0 = nowMs;
				static thread_local int64_t s_lastCallMs = 0;
				_p8prev = s_lastCallMs ? (nowMs - s_lastCallMs) : 0;
				s_lastCallMs = nowMs;
			}
		}
		if ((sint32)(_swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE) == _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE)))
		{
			if (_p8movie) FPSTrace_VideoEvent(23, 2, (uint32)((int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - _p8t0), (uint32)_p8prev);
			return; // dont wait if no flip is requested
		}
		static std::atomic<uint32> s_flipWaitLog{0};
		uint32 idx = s_flipWaitLog.fetch_add(1);
		if (idx < 20 || (idx % 500) == 0)
			cemuLog_log(LogType::Force, "GX2WaitForFlip: wait #{}", idx);
		__OSLockScheduler();
		g_flipThreadQueue.GetPtr()->queueAndWait(coreinit::OSGetCurrentThread());
		__OSUnlockScheduler();
		if (_p8movie) FPSTrace_VideoEvent(23, 2, (uint32)((int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - _p8t0), (uint32)_p8prev);
		if (idx < 20 || (idx % 500) == 0)
			cemuLog_log(LogType::Force, "GX2WaitForFlip: woke #{}", idx);
	}

	bool GX2DrawDone()
	{
		// OE349p9: CG-side stall probe (tag23 funcId 1)
		int64_t _p8t0 = 0, _p8prev = 0;
		bool _p8movie = false;
		{
			int64_t nowMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
			_p8movie = nowMs < H264::g_movieExecuteUntilMs.load(std::memory_order_relaxed);
			if (_p8movie)
			{
				_p8t0 = nowMs;
				static thread_local int64_t s_lastCallMs = 0;
				_p8prev = s_lastCallMs ? (nowMs - s_lastCallMs) : 0;
				s_lastCallMs = nowMs;
			}
		}
		static std::atomic<uint32> s_drawDoneLog{0};
		uint32 ddIdx = s_drawDoneLog.fetch_add(1);
		bool ddLog = ddIdx < 20 || (ddIdx % 100) == 0;
		if (ddLog)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "GX2DrawDone: enter #{}", ddIdx);
		// optional force full sync (texture readback and occlusion queries)
		bool forceFullSync = false;
		if (g_renderer && g_renderer->GetType() == RendererAPI::Vulkan)
			forceFullSync = true;
		if (forceFullSync || ActiveSettings::WaitForGX2DrawDoneEnabled())
		{
			GX2ReserveCmdSpace(2);
			// write PM4 command
			gx2WriteGather_submitU32AsBE(pm4HeaderType3(IT_HLE_SYNC_ASYNC_OPERATIONS, 1));
			gx2WriteGather_submitU32AsBE(0x00000000); // unused
		}
		// flush pipeline
		GX2Command_Flush(0x100, true);

		uint64 ts = GX2GetLastSubmittedTimeStamp();
		if (ddLog)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "GX2DrawDone: waiting ts={} #{}", ts, ddIdx);
		bool result = GX2WaitTimeStamp(ts);
		if (_p8movie) FPSTrace_VideoEvent(23, 1, (uint32)((int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - _p8t0), (uint32)_p8prev);
		if (ddLog)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "GX2DrawDone: done result={} #{}", result, ddIdx);
		return result;
	}

	void GX2Init_event()
	{
		// clear queue

		// launch event callback thread
		if (s_callbackThreadLaunched)
			return;
		s_callbackThreadLaunched = true;
		strcpy(s_eventCallbackThreadName.GetPtr(), "GX2 event callback");
		coreinit::OSCreateThreadType(s_eventCallbackThread, PPCInterpreter_makeCallableExportDepr(__GX2CallbackThread), 0, nullptr, (uint8*)s_eventCallbackThreadStack.GetPtr() + s_eventCallbackThreadStack.GetByteSize(), (sint32)s_eventCallbackThreadStack.GetByteSize(), 16, OSThread_t::ATTR_DETACHED, OSThread_t::THREAD_TYPE::TYPE_IO);
		coreinit::OSSetThreadName(s_eventCallbackThread, s_eventCallbackThreadName);
		coreinit::OSResumeThread(s_eventCallbackThread);
	}

	std::atomic<uint32> g_o27_vsyncQueueAddr{0};
	std::atomic<uint32> g_o27_flipQueueAddr{0};

	void GX2EventInit()
	{
		cafeExportRegister("gx2", GX2SetGPUFence, LogType::GX2);
		cafeExportRegister("gx2", GX2SubmitUserTimeStamp, LogType::GX2);

		cafeExportRegister("gx2", GX2SetEventCallback, LogType::GX2);
		cafeExportRegister("gx2", GX2GetEventCallback, LogType::GX2);

		cafeExportRegister("gx2", GX2WaitForVsync, LogType::GX2);
		cafeExportRegister("gx2", GX2WaitForFlip, LogType::GX2);
		cafeExportRegister("gx2", GX2DrawDone, LogType::GX2);

		coreinit::OSInitThreadQueue(g_vsyncThreadQueue.GetPtr());
		coreinit::OSInitThreadQueue(g_flipThreadQueue.GetPtr());

		coreinit::OSInitSemaphore(s_eventCbQueueSemaphore, 0);

		g_o27_vsyncQueueAddr.store(memory_getVirtualOffsetFromPointer(g_vsyncThreadQueue.GetPtr()));
		g_o27_flipQueueAddr.store(memory_getVirtualOffsetFromPointer(g_flipThreadQueue.GetPtr()));
	}

    void GX2EventResetToDefaultState()
    {
        s_eventCbQueue.clear();
        s_callbackThreadLaunched = false;
        for(auto& it : s_eventCallback)
        {
            it.callbackFuncPtr = nullptr;
            it.userData = nullptr;
        }
    }
}
