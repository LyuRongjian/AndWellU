#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/OS/libs/gx2/GX2_Event.h"
#ifdef ENABLE_VULKAN
#include "Cafe/HW/Latte/Renderer/Vulkan/VsyncDriver.h"
#endif
#include "util/highresolutiontimer/HighResolutionTimer.h"
#include "config/CemuConfig.h"
#include "Cafe/CafeSystem.h"
#include "Cemu/Logging/CemuLogging.h"
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdlib>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

sint32 s_customVsyncFrequency = -1;

void LatteTiming_NotifyHostVSync();

// calculate time between vsync events in timer units
// standard rate on Wii U is 59.94, however to prevent tearing and microstutter on ~60Hz displays it is better if we slightly overshoot 60 Hz
// can be modified by graphic packs
HRTick LatteTime_CalculateTimeBetweenVSync()
{
	// 59.94 -> 60 * 0.999

	HRTick tick = HighResolutionTimer::getFrequency();
	if (s_customVsyncFrequency > 0)
	{
		tick /= (uint64)s_customVsyncFrequency;
	}
	else
	{
		tick *= 1000ull;
		tick /= 1002ull;
		tick /= 60ull;
	}
	return tick;
}

void LatteTiming_setCustomVsyncFrequency(sint32 frequency)
{
	s_customVsyncFrequency = frequency;
}

void LatteTiming_disableCustomVsyncFrequency()
{
	s_customVsyncFrequency = -1;
}

bool LatteTiming_getCustomVsyncFrequency(sint32& customFrequency)
{
	sint32 t = s_customVsyncFrequency;
	if (t <= 0)
		return false;
	customFrequency = t;
	return true;
}

bool s_usingHostDrivenVSync = false;

void LatteTiming_EnableHostDrivenVSync()
{
	if (s_usingHostDrivenVSync)
		return;
	#ifdef ENABLE_VULKAN
	VsyncDriver_startThread(LatteTiming_NotifyHostVSync);
	s_usingHostDrivenVSync = true;
	#endif
}

bool LatteTiming_IsUsingHostDrivenVSync()
{
	return s_usingHostDrivenVSync;
}

// OE349o55e-vsyncpacer: the virtual 60Hz vsync is normally serviced only from inside the
// LatteThread command loop (LatteCommandProcessor.cpp calls LatteTiming_HandleTimedVsync only in
// its wait/idle branches). While the LatteThread is busy parsing a frame no VSYNC/FLIP event is
// delivered at all, so the guest cannot queue the next frame and CPU/GPU ping-pong. Measured in
// MH3G village: 59ms frame = 32ms in-frame + 27ms inter-frame, and wall time anti-correlates with
// in-frame time (ft 16-23ms -> wall 62.6ms, ft 48-55ms -> wall 41.0ms) - the signature of a
// handshake, not of exhausted throughput. debug.andwellu.vsyncpacer=1 moves the signalling onto its
// own free-running thread so the guest always sees a 60Hz grid; the query/readback bookkeeping
// stays on the LatteThread because it records Vulkan commands.
static std::atomic<bool> s_wyVsyncPacerActive{false};
static std::atomic<bool> s_wyVsyncPacerStop{false};
static std::thread s_wyVsyncPacerThread;

void LatteTiming_signalVsync();

// OE350p26: display-locked vsync driver. On Android the guest vsync can be
// serviced by Java Choreographer frame callbacks (EmulationActivity ->
// NativeEmulation.notifyDisplayVsync -> LatteTiming_NotifyHostVSync), which
// aligns the guest flip grid exactly to the real display refresh and removes
// the 0.12Hz beat between the wall-clock pacer (60.12Hz) and a 60.000Hz panel.
// Gated by prop debug.andwellu.vsyncdriver=1 for A/B testing.
void LatteTiming_EnableDisplayLockedVSync()
{
#if defined(__ANDROID__)
	static int cached = -1;
	if (cached < 0)
	{
		char propVal[PROP_VALUE_MAX];
		cached = 0;
		if (__system_property_get("debug.andwellu.vsyncdriver", propVal) > 0)
			cached = (std::atoi(propVal) != 0) ? 1 : 0;
	}
	if (cached)
		LatteTiming_EnableHostDrivenVSync();
#endif
}

static bool WyVsyncPacerEnabled()
{
#if defined(__ANDROID__)
	static int cached = -1;
	if (cached < 0)
	{
		char propVal[PROP_VALUE_MAX];
		// OE350p25: default ON. Cross-platform panel comparison (PC Cemu ddagrab vs Android
		// screenrecord, same 60fps diff pipeline) showed the realtime sections of the MH3G
		// opening present at irregular cadence on Android (content changes 40+/s, 1v up to
		// 38-58% in 2s bins) while PC stays at a clean 30fps/2v everywhere - the guest vsync
		// grid is only serviced from LatteThread idle branches on Android, so heavy frames
		// starve FLIP/VSYNC events and the game's present phase wanders. The free-running
		// pacer pins the guest grid to wall-clock 60.12Hz independent of LatteThread load;
		// A/B on device collapsed every burst window to PC level (1v 2-12%, chg/s <= 30.3).
		// The prop can still force it off for diagnostics.
		cached = 1;
		if (__system_property_get("debug.andwellu.vsyncpacer", propVal) > 0 && propVal[0] != '\0')
			cached = (std::atoi(propVal) != 0) ? 1 : 0;
	}
	return cached != 0;
#else
	return false;
#endif
}

static void WyVsyncPacerLoop()
{
	const uint64 freq = HighResolutionTimer::getFrequency();
	const uint64 period = LatteTime_CalculateTimeBetweenVSync();
	uint64 next = HighResolutionTimer::now().getTick() + period;
	while (!s_wyVsyncPacerStop.load(std::memory_order_relaxed))
	{
		const uint64 nowTick = HighResolutionTimer::now().getTick();
		if (nowTick < next)
		{
			const uint64 remainUs = (next - nowTick) * 1000000ull / freq;
			if (remainUs > 3000)
				std::this_thread::sleep_for(std::chrono::microseconds((long)(remainUs - 1500)));
			else
				std::this_thread::yield();
			continue;
		}
		if (LatteGPUState.gx2InitCalled)
		{
			// OE350p26: when the display-locked host vsync driver (Android
			// Choreographer) is active it already signals at the real refresh
			// rate; the wall-clock pacer must stay silent to avoid a double grid.
			if (!LatteTiming_IsUsingHostDrivenVSync())
				LatteTiming_signalVsync();
		}
		next += period;
		// never build up a backlog after a long stall
		const uint64 late = HighResolutionTimer::now().getTick();
		if (next < late)
			next = late + period / 4;
	}
}

void LatteTiming_StartVsyncPacerIfEnabled()
{
	if (!WyVsyncPacerEnabled())
		return;
	if (s_wyVsyncPacerThread.joinable())
		return;
	s_wyVsyncPacerStop.store(false);
	s_wyVsyncPacerThread = std::thread(WyVsyncPacerLoop);
	s_wyVsyncPacerActive.store(true);
	cemuLog_log(LogType::Force, "[o55e] free-running vsync pacer started");
}

void LatteTiming_StopVsyncPacer()
{
	if (!s_wyVsyncPacerThread.joinable())
		return;
	s_wyVsyncPacerStop.store(true);
	s_wyVsyncPacerThread.join();
	s_wyVsyncPacerActive.store(false);
}

void LatteTiming_Init()
{
	LatteGPUState.timer_frequency = HighResolutionTimer::getFrequency();
	LatteGPUState.timer_bootUp = HighResolutionTimer::now().getTick();
	LatteGPUState.timer_nextVSync = LatteGPUState.timer_bootUp + LatteTime_CalculateTimeBetweenVSync();
	LatteTiming_StartVsyncPacerIfEnabled();
}

void LatteTiming_signalVsync()
{
	static uint32 s_vsyncIntervalCounter = 0;

	if (!LatteGPUState.gx2InitCalled)
		return;
	s_vsyncIntervalCounter++;
	uint32 swapInterval = 1;
	if (LatteGPUState.sharedArea)
		swapInterval = LatteGPUState.sharedArea->swapInterval;

	// flip
	if (s_vsyncIntervalCounter >= swapInterval)
	{
		bool l_didFlip = false;
		if (LatteGPUState.sharedArea)
		{
			// hack/workaround - only execute flip if GX2SwapScanBuffers() isn't lagging behind
			uint64 currentTitleId = CafeSystem::GetForegroundTitleId();
			if (currentTitleId == 0x00050000101c9500 || currentTitleId == 0x00050000101c9400 || currentTitleId == 0x0005000e101c9300)
			{
				uint32 currentFlipRequestCount = _swapEndianU32(LatteGPUState.sharedArea->flipRequestCountBE);
				uint32 currentFlipExecuteCount = _swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE);

				if ((currentFlipRequestCount >= currentFlipExecuteCount) || (currentFlipExecuteCount - currentFlipRequestCount < 4))
				{
					LatteGPUState.sharedArea->flipExecuteCountBE = _swapEndianU32(_swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE) + 1);
				}

				LatteGPUState.flipCounter++;
				l_didFlip = true;
			}
			else
			{
				// old code for all other games
				// OE367: 与 CP 侧的立即 flip 完成共享 flipRequestCount，必须 CAS 领取，避免
				// 检查与递减之间被 CP 取走后下溢成 UINT32_MAX
				uint64 l_pending = LatteGPUState.flipRequestCount.load(std::memory_order_acquire);
				while (l_pending > 0)
				{
					if (LatteGPUState.flipRequestCount.compare_exchange_weak(l_pending, l_pending - 1, std::memory_order_acq_rel))
					{
						LatteGPUState.sharedArea->flipExecuteCountBE = _swapEndianU32(_swapEndianU32(LatteGPUState.sharedArea->flipExecuteCountBE) + 1);
						l_didFlip = true;
						break;
					}
				}

			}
		}
		static const bool s_wyFlipHold = []() {
#if defined(__ANDROID__)
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.fliphold", p) > 0 && p[0] == '0')
				return false;
			return true;
#else
			return false;
#endif
		}();
		if (!s_wyFlipHold || l_didFlip)
		{
			GX2::__GX2NotifyEvent(GX2::GX2CallbackEventType::FLIP);
			GX2::__GX2NotifyVsyncHostWake();
			s_vsyncIntervalCounter = 0;
		}
		else
		{
			// Hardware-accurate swapInterval: at least swapInterval VSyncs elapsed since the last
			// actual flip; hold readiness until a pending flip request is consumed on the next VSync
			// instead of discarding the interval and forcing an extra full swapInterval (33.3ms) stall.
			s_vsyncIntervalCounter = swapInterval;
		}
	}
	// vsync
	GX2::__GX2NotifyEvent(GX2::GX2CallbackEventType::VSYNC);
	GX2::__GX2NotifyVsyncHostWake();
}

HRTick s_lastHostVsync = 0;

// notify when host vsync event is triggered (on renderer canvas)
void LatteTiming_NotifyHostVSync()
{
	if (!LatteTiming_IsUsingHostDrivenVSync())
		return;
	auto nowTimePoint = HighResolutionTimer::now().getTick();
	auto dif = nowTimePoint - s_lastHostVsync;
	auto vsyncPeriod = LatteTime_CalculateTimeBetweenVSync();


	if (dif < vsyncPeriod)
	{
		// skip
		return;
	}
	uint64 elapsedPeriods = dif / vsyncPeriod;
	if (elapsedPeriods >= 10)
	{
		s_lastHostVsync = nowTimePoint;
	}
	else
		s_lastHostVsync += vsyncPeriod;

	LatteTiming_signalVsync();
}

// handle timed vsync event
void LatteTiming_HandleTimedVsync()
{
	// simulate VSync
	uint64 currentTimer = HighResolutionTimer::now().getTick();
	if( currentTimer >= LatteGPUState.timer_nextVSync )
	{
		// OE349o55e: when the free-running pacer owns the grid, the LatteThread must not also signal
		if(!LatteTiming_IsUsingHostDrivenVSync() && !s_wyVsyncPacerActive.load(std::memory_order_relaxed))
			LatteTiming_signalVsync();
		// even if vsync is delegated to the host device, we still use this virtual vsync timer to check finished states
		LatteQuery_UpdateFinishedQueries();
		LatteTextureReadback_UpdateFinishedTransfers(false);
		// update vsync timer
		uint64 vsyncTime = LatteTime_CalculateTimeBetweenVSync();
		uint64 missedVsyncCount = (currentTimer - LatteGPUState.timer_nextVSync) / vsyncTime;
		if (missedVsyncCount >= 2)
		{
			LatteGPUState.timer_nextVSync += vsyncTime*(missedVsyncCount+1ULL);
		}
		else	
			LatteGPUState.timer_nextVSync += vsyncTime;
	}
}