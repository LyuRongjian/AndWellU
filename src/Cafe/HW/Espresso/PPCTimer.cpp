#include "Cafe/HW/Espresso/Const.h"
#include "config/ActiveSettings.h"
#include "util/helpers/fspinlock.h"
#include "util/highresolutiontimer/HighResolutionTimer.h"
#include "Common/cpu_features.h"

#if defined(ARCH_X86_64)
#include <immintrin.h>
#pragma intrinsic(__rdtsc)
#endif

uint64 _rdtscLastMeasure = 0;
uint64 _rdtscFrequency = 0;

struct uint128_t
{
	uint64 low;
	uint64 high;
};

static_assert(sizeof(uint128_t) == 16);

uint128_t _rdtscAcc{};

uint64 muldiv64(uint64 a, uint64 b, uint64 d)
{
	uint64 diva = a / d;
	uint64 moda = a % d;
	uint64 divb = b / d;
	uint64 modb = b % d;
	return diva * b + moda * divb + moda * modb / d;
}

uint64 PPCTimer_estimateRDTSCFrequency()
{
    #if defined(ARCH_X86_64)
	if (!g_CPUFeatures.x86.invariant_tsc)
		cemuLog_log(LogType::Force, "Invariant TSC not supported");
    #endif

	_mm_mfence();
	uint64 tscStart = __rdtsc();
	unsigned int startTime = GetTickCount();
	HRTick startTick = HighResolutionTimer::now().getTick();
	// wait roughly 3 seconds
	while (true)
	{
		if ((GetTickCount() - startTime) >= 3000)
			break;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	_mm_mfence();
	HRTick stopTick = HighResolutionTimer::now().getTick();
	uint64 tscEnd = __rdtsc();
	// derive frequency approximation from measured time difference
	uint64 tsc_diff = tscEnd - tscStart;
	uint64 hrtFreq = 0;
	uint64 hrtDiff = HighResolutionTimer::getTimeDiffEx(startTick, stopTick, hrtFreq);
	uint64 tsc_freq = muldiv64(tsc_diff, hrtFreq, hrtDiff);

	// uint64 freqMultiplier = tsc_freq / hrtFreq;
	//cemuLog_log(LogType::Force, "RDTSC measurement test:");
	//cemuLog_log(LogType::Force, "TSC-diff:   0x{:016x}", tsc_diff);
	//cemuLog_log(LogType::Force, "TSC-freq:   0x{:016x}", tsc_freq);
	//cemuLog_log(LogType::Force, "HPC-diff:   0x{:016x}", qpc_diff);
	//cemuLog_log(LogType::Force, "HPC-freq:   0x{:016x}", (uint64)qpc_freq.QuadPart);
	//cemuLog_log(LogType::Force, "Multiplier: 0x{:016x}", freqMultiplier);

	return tsc_freq;
}

int PPCTimer_initThread()
{
	_rdtscFrequency = PPCTimer_estimateRDTSCFrequency();
	return 0;
}

void PPCTimer_init()
{
	std::thread t(PPCTimer_initThread);
	t.detach();
	_rdtscLastMeasure = __rdtsc();
}

uint64 _tickSummary = 0;

void PPCTimer_start()
{
	_rdtscLastMeasure = __rdtsc();
	_tickSummary = 0;
}

uint64 PPCTimer_getRawTsc()
{
	return __rdtsc();
}

uint64 PPCTimer_microsecondsToTsc(uint64 us)
{
	return (us * _rdtscFrequency) / 1000000ULL;
}

uint64 PPCTimer_tscToMicroseconds(uint64 us)
{
	uint128_t r{};
	r.low = _umul128(us, 1000000ULL, &r.high);

	uint64 remainder;
	const uint64 microseconds = _udiv128(r.high, r.low, _rdtscFrequency, &remainder);

	return microseconds;
}

bool PPCTimer_isReady()
{
	return _rdtscFrequency != 0;
}

void PPCTimer_waitForInit()
{
	while (!PPCTimer_isReady()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// OE349o55d-timer: PPCTimer_getFromRDTSC() used to accumulate (delta * CORE_CLOCK) in a
// 128bit temp and divide it by _rdtscFrequency on every call. On arm64 a 128/64 divide has no
// instruction, so it lowers to the __udivmodti4 helper - and this function sits underneath
// OSGetTime, which the idle pump / alarm / audio paths call ~12k times per second per core
// (simpleperf MH3G village: PPCTimer_getFromRDTSC 10.84% of OSSched[core=1], _udivmodti4 also
// visible on its own). Replace it with a Q32 fixed-point reciprocal: one 128bit multiply, a
// shift and a mask. The sub-tick remainder stays carried in the low 32 bits, so the accumulated
// rate still matches the exact division (MULT rounding is ~1e-10 relative).
static uint64 s_oe349o55d_mult = 0;      // round(CORE_CLOCK * 2^32 / freq)
static uint64 s_oe349o55d_multFreq = 0;  // freq s_oe349o55d_mult was derived from
static uint32 s_oe349o55d_frac = 0;      // carried remainder, units of 1/2^32 tick

// recompute the reciprocal whenever the async RDTSC estimate lands / changes
static void oe349o55d_refreshScale()
{
	const uint64 freq = _rdtscFrequency;
	if (freq == 0 || freq == s_oe349o55d_multFreq)
		return;
	s_oe349o55d_mult = (uint64)(((__uint128_t)Espresso::CORE_CLOCK << 32) / freq);
	s_oe349o55d_multFreq = freq;
}


FSpinlock sTimerSpinlock;

// thread safe
// thread safe
uint64 PPCTimer_getFromRDTSC()
{
	// OE349o55d-timer: also dropped the _mm_mfence() - on arm64 it compiled to a full seq_cst
	// fence, but cntvct_el0 is monotonic and coherent across cores, and every shared variable
	// below is already protected by sTimerSpinlock.
	sTimerSpinlock.lock();
	oe349o55d_refreshScale();
	if (s_oe349o55d_multFreq == 0)
	{
		// frequency not estimated yet (the old path would have divided by zero here)
		const uint64 summary = _tickSummary;
		sTimerSpinlock.unlock();
		return summary;
	}

	uint64 rdtscCurrentMeasure = __rdtsc();
	uint64 rdtscDif = rdtscCurrentMeasure - _rdtscLastMeasure;
	// optimized max(rdtscDif, 0) without conditionals
	rdtscDif = rdtscDif & ~(uint64)((sint64)rdtscDif >> 63);
	if (rdtscCurrentMeasure > _rdtscLastMeasure)
		_rdtscLastMeasure = rdtscCurrentMeasure; // only travel forward in time

	// elapsed = rdtscDif * (CORE_CLOCK / freq), Q32, remainder carried across calls
	const __uint128_t acc = ((__uint128_t)rdtscDif * s_oe349o55d_mult) + s_oe349o55d_frac;
	uint64 elapsedTick = (uint64)(acc >> 32);
	s_oe349o55d_frac = (uint32)acc;

	// timer scaling
	elapsedTick <<= 3ull; // *8
	uint8 timerShiftFactor = ActiveSettings::GetTimerShiftFactor();
	elapsedTick >>= timerShiftFactor;

	_tickSummary += elapsedTick;
	const uint64 result = _tickSummary;

	sTimerSpinlock.unlock();
	return result;
}
