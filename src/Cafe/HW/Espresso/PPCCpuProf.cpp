#include "Cafe/HW/Espresso/PPCCpuProf.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "Cafe/OS/common/OSCommon.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

void WyPerf_FPSTracePrintf(const char* fmt, ...);
bool WyPerf_FPSTraceEnabled();

namespace
{
	constexpr uint32_t kCoreCount = 3;
	// 0x0000..0x3FFF 是有效 HLEIDX（HLE_TABLE_CAPACITY = 0x4000），0x4000 留给 other/0xFFD0
	constexpr uint32_t kHleOtherSlot = 0x4000;
	constexpr uint32_t kHleSlots = kHleOtherSlot + 1;
	constexpr uint32_t kTopN = 4;

	bool g_enabled = false;
	std::once_flag g_initOnce;

	// 每个 core 桶只由对应 OSSched 线程写入（其上的多个 fiber 共享同一宿主线程），打印线程只做 exchange(0)
	std::atomic<uint64_t> g_phaseTsc[kCoreCount][PPC_PROF_PHASE_COUNT]{};
	std::atomic<uint64_t> g_switchCnt[kCoreCount]{};

	// HLE 单次调用耗时（含嵌套/让出等待，即 inclusive）与调用次数，按 funcId 分槽
	std::atomic<uint64_t> g_hleTsc[kHleSlots]{};
	std::atomic<uint32_t> g_hleCnt[kHleSlots]{};
	std::atomic<int8_t> g_hleClass[kHleSlots]{}; // 0=未分类 1=gx2.* 2=其他
	std::atomic<uint64_t> g_gx2Tsc{};
	std::atomic<uint32_t> g_gx2Cnt{};

	struct PpcProfThreadState
	{
		int32_t coreBucket = -1;
		uint32_t phase = PPC_PROF_PHASE_SCHED;
		uint64_t lastTsc = 0;
		bool active = false;
	};
	thread_local PpcProfThreadState t_profState;

	inline double tscToMs(uint64_t tsc)
	{
		return (double)PPCTimer_tscToMicroseconds(tsc) / 1000.0;
	}

	inline const char* hleSlotName(uint32_t slot)
	{
		if (slot == kHleOtherSlot)
			return "other";
		return osLib_getHleName((sint32)slot);
	}
}

bool PPCCpuProf_IsEnabled()
{
	return g_enabled;
}

void PPCCpuProf_Init()
{
	std::call_once(g_initOnce, []()
	{
		bool en = false;
#if defined(__ANDROID__)
		char pv[PROP_VALUE_MAX]{};
		if (__system_property_get("debug.andwellu.cpuprof", pv) > 0 && atoi(pv) != 0)
			en = true;
#endif
		g_enabled = en;
	});
}

void PPCCpuProf_SetCoreBucket(uint32_t coreIndex)
{
	PPCCpuProf_Init();
	if (coreIndex >= kCoreCount)
		coreIndex = kCoreCount - 1;
	t_profState.coreBucket = (int32_t)coreIndex;
	t_profState.active = false;
}

uint32_t PPCCpuProf_GetPhase()
{
	return t_profState.phase;
}

void PPCCpuProf_SetPhase(uint32_t phase)
{
	if (!g_enabled)
		return;
	PpcProfThreadState& st = t_profState;
	if (st.coreBucket < 0)
		return;
	const uint64_t now = PPCTimer_getRawTsc();
	if (st.active)
	{
		const uint64_t delta = now - st.lastTsc;
		g_phaseTsc[st.coreBucket][st.phase].fetch_add(delta, std::memory_order_relaxed);
	}
	st.phase = phase;
	st.lastTsc = now;
	st.active = true;
}

void PPCCpuProf_OnSchedulerSwitch()
{
	if (!g_enabled)
		return;
	PPCCpuProf_SetPhase(PPC_PROF_PHASE_SCHED);
	PpcProfThreadState& st = t_profState;
	if (st.coreBucket >= 0)
		g_switchCnt[st.coreBucket].fetch_add(1, std::memory_order_relaxed);
}

uint64_t PPCCpuProf_Now()
{
	return PPCTimer_getRawTsc();
}

void PPCCpuProf_RecordHle(uint32_t funcId, uint64_t tscDelta)
{
	if (!g_enabled)
		return;
	const uint32_t slot = (funcId < kHleOtherSlot) ? funcId : kHleOtherSlot;
	g_hleTsc[slot].fetch_add(tscDelta, std::memory_order_relaxed);
	g_hleCnt[slot].fetch_add(1, std::memory_order_relaxed);
	int8_t cls = g_hleClass[slot].load(std::memory_order_relaxed);
	if (cls == 0)
	{
		const char* name = hleSlotName(slot);
		cls = (name && std::strncmp(name, "gx2.", 4) == 0) ? 1 : 2;
		g_hleClass[slot].store(cls, std::memory_order_relaxed);
	}
	if (cls == 1)
	{
		g_gx2Tsc.fetch_add(tscDelta, std::memory_order_relaxed);
		g_gx2Cnt.fetch_add(1, std::memory_order_relaxed);
	}
}

void PPCCpuProf_PrintSecond(const char* timebuf)
{
	PPCCpuProf_Init();
	if (!g_enabled)
		return;

	double phaseMs[kCoreCount][PPC_PROF_PHASE_COUNT];
	uint64_t switchCnt[kCoreCount];
	for (uint32_t c = 0; c < kCoreCount; c++)
	{
		for (uint32_t p = 0; p < PPC_PROF_PHASE_COUNT; p++)
			phaseMs[c][p] = tscToMs(g_phaseTsc[c][p].exchange(0, std::memory_order_relaxed));
		switchCnt[c] = g_switchCnt[c].exchange(0, std::memory_order_relaxed);
	}
	const uint64_t gx2Tsc = g_gx2Tsc.exchange(0, std::memory_order_relaxed);
	const uint32_t gx2Cnt = g_gx2Cnt.exchange(0, std::memory_order_relaxed);

	uint32_t topTimeIdx[kTopN];
	uint64_t topTimeVal[kTopN]{};
	uint32_t topTimeCnt[kTopN]{};
	uint32_t topCntIdx[kTopN];
	uint32_t topCntVal[kTopN]{};
	uint64_t topCntTsc[kTopN]{};
	for (uint32_t j = 0; j < kTopN; j++)
	{
		topTimeIdx[j] = UINT32_MAX;
		topCntIdx[j] = UINT32_MAX;
	}
	uint64_t hleInclTsc = 0;
	uint64_t hleTotalCnt = 0;
	for (uint32_t i = 0; i < kHleSlots; i++)
	{
		const uint64_t t = g_hleTsc[i].exchange(0, std::memory_order_relaxed);
		const uint32_t n = g_hleCnt[i].exchange(0, std::memory_order_relaxed);
		if (t == 0 && n == 0)
			continue;
		hleInclTsc += t;
		hleTotalCnt += n;
		if (t != 0)
		{
			for (uint32_t j = 0; j < kTopN; j++)
			{
				if (t > topTimeVal[j])
				{
					for (uint32_t k = kTopN - 1; k > j; k--)
					{
						topTimeVal[k] = topTimeVal[k - 1];
						topTimeIdx[k] = topTimeIdx[k - 1];
						topTimeCnt[k] = topTimeCnt[k - 1];
					}
					topTimeVal[j] = t;
					topTimeIdx[j] = i;
					topTimeCnt[j] = n;
					break;
				}
			}
		}
		if (n != 0)
		{
			for (uint32_t j = 0; j < kTopN; j++)
			{
				if (n > topCntVal[j])
				{
					for (uint32_t k = kTopN - 1; k > j; k--)
					{
						topCntVal[k] = topCntVal[k - 1];
						topCntIdx[k] = topCntIdx[k - 1];
						topCntTsc[k] = topCntTsc[k - 1];
					}
					topCntVal[j] = n;
					topCntIdx[j] = i;
					topCntTsc[j] = t;
					break;
				}
			}
		}
	}

	char topTimeBuf[512];
	topTimeBuf[0] = 0;
	{
		int pos = 0;
		for (uint32_t j = 0; j < kTopN; j++)
		{
			if (topTimeIdx[j] == UINT32_MAX)
				break;
			pos += snprintf(topTimeBuf + pos, sizeof(topTimeBuf) - pos, "%s0x%x:%s:%.1fms/%u",
				(j ? "," : ""), topTimeIdx[j], hleSlotName(topTimeIdx[j]), tscToMs(topTimeVal[j]), topTimeCnt[j]);
			if (pos >= (int)sizeof(topTimeBuf) - 1)
				break;
		}
	}
	char topCntBuf[384];
	topCntBuf[0] = 0;
	{
		int pos = 0;
		for (uint32_t j = 0; j < kTopN; j++)
		{
			if (topCntIdx[j] == UINT32_MAX)
				break;
			pos += snprintf(topCntBuf + pos, sizeof(topCntBuf) - pos, "%s0x%x:%s:%u(%.1fms)",
				(j ? "," : ""), topCntIdx[j], hleSlotName(topCntIdx[j]), topCntVal[j], tscToMs(topCntTsc[j]));
			if (pos >= (int)sizeof(topCntBuf) - 1)
				break;
		}
	}

	char coreBuf[512];
	coreBuf[0] = 0;
	{
		int pos = 0;
		for (uint32_t c = 0; c < kCoreCount; c++)
		{
			const double all = phaseMs[c][0] + phaseMs[c][1] + phaseMs[c][2] + phaseMs[c][3];
			pos += snprintf(coreBuf + pos, sizeof(coreBuf) - pos, " c%u[s=%.0f j=%.0f i=%.0f h=%.0f all=%.0f sw=%llu]",
				c, phaseMs[c][PPC_PROF_PHASE_SCHED], phaseMs[c][PPC_PROF_PHASE_JIT],
				phaseMs[c][PPC_PROF_PHASE_INTERP], phaseMs[c][PPC_PROF_PHASE_HLE], all, (unsigned long long)switchCnt[c]);
			if (pos >= (int)sizeof(coreBuf) - 1)
				break;
		}
	}
	const double sumJit = phaseMs[0][1] + phaseMs[1][1] + phaseMs[2][1];
	const double sumInterp = phaseMs[0][2] + phaseMs[1][2] + phaseMs[2][2];
	const double sumHle = phaseMs[0][3] + phaseMs[1][3] + phaseMs[2][3];
	const double sumSched = phaseMs[0][0] + phaseMs[1][0] + phaseMs[2][0];

	if (!WyPerf_FPSTraceEnabled())
		return;
	WyPerf_FPSTracePrintf("[C] %s%s | tot[j=%.1f i=%.1f h=%.1f s=%.1f] | hleN=%llu hleIncl=%.1f hleExcl=%.1f gx2=%.1f/%u | top=%s | cnt=%s\n",
		timebuf, coreBuf,
		sumJit, sumInterp, sumHle, sumSched,
		(unsigned long long)hleTotalCnt, tscToMs(hleInclTsc), sumHle, tscToMs(gx2Tsc), gx2Cnt,
		(topTimeBuf[0] ? topTimeBuf : "none"),
		(topCntBuf[0] ? topCntBuf : "none"));
}