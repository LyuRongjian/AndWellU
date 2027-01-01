#pragma once
#if defined(__ANDROID__)
#include <sched.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/system_properties.h>
#include <sys/syscall.h>
#include <android/log.h>

// OE368: Android EAS 调度器在 CPU 占空比 <100%（多线程分摊）时倾向把小任务留在小核，
// 导致三个 OSSched 线程被压到 1.76GHz 小核、2.8GHz 大核闲置。把重负载的模拟线程
// 钉到大核簇，显著降低单帧 CPU 时间。debug.andwellu.bigpin=0 可关闭。
namespace WyHostAffinity
{
	inline void PinCurrentThreadToBigCores(int slot)
	{
		// G-2B Round 27: default ON (opt-out via debug.andwellu.bigpin=0); proven -8.9ms/f CP CPU and -25.7% cpMs on Odin.
		static const bool s_enabled = []() {
			char l_prop[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.bigpin", l_prop) > 0 && l_prop[0] == '0')
				return false;
			return true;
		}();
		if (!s_enabled)
			return;
		const int l_cpus = std::min((int)sysconf(_SC_NPROCESSORS_ONLN), 16);
		if (l_cpus <= 0)
			return;
		long l_freq[16] = { 0 };
		long l_cap[16] = { 0 };
		long l_maxFreq = 0;
		long l_maxCap = 0;
		long l_minCap = 0x7fffffffL;
		int l_capCount = 0;
		for (int i = 0; i < l_cpus; ++i)
		{
			char l_path[128];
			snprintf(l_path, sizeof(l_path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
			FILE* f = fopen(l_path, "r");
			if (f)
			{
				long v = 0;
				if (fscanf(f, "%ld", &v) != 1)
					v = 0;
				fclose(f);
				l_freq[i] = v;
				if (v > l_maxFreq)
					l_maxFreq = v;
			}
			snprintf(l_path, sizeof(l_path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
			FILE* fc = fopen(l_path, "r");
			if (fc)
			{
				long c = 0;
				if (fscanf(fc, "%ld", &c) == 1 && c > 0)
				{
					l_cap[i] = c;
					l_capCount++;
					if (c > l_maxCap)
						l_maxCap = c;
					if (c < l_minCap)
						l_minCap = c;
				}
				fclose(fc);
			}
		}
		if (l_maxFreq <= 0 && l_maxCap <= 0)
			return;
		int l_big[16];
		int l_nBig = 0;
		// Prefer kernel EAS cpu_capacity when available and heterogeneous: modern SoCs often clock
		// LITTLE cores (e.g. A55 @ 2.18GHz, cap=336) above 75% of PRIME frequency (2.70GHz, cap=1024),
		// which fools a pure frequency ratio threshold into pinning hot threads onto LITTLE cores.
		const bool l_useCap = (l_capCount == l_cpus && l_maxCap > 0 && l_minCap < l_maxCap * 3 / 4);
		if (l_useCap)
		{
			for (int i = 0; i < l_cpus; ++i)
			{
				if (l_cap[i] >= l_maxCap / 2)
					l_big[l_nBig++] = i;
			}
		}
		else if (l_maxFreq > 0)
		{
			for (int i = 0; i < l_cpus; ++i)
			{
				if (l_freq[i] >= l_maxFreq * 3 / 4)
					l_big[l_nBig++] = i;
			}
		}
		if (l_nBig <= 0 || (!l_useCap && l_nBig == l_cpus && l_freq[0] >= l_maxFreq))
			return; // 没有大小核区分
		// When kernel EAS cpu_capacity is present and the performance cluster itself has distinct
		// capacity/frequency tiers (e.g. 1+3+4 / 1+4+3 DynamIQ prime core), sort descending so
		// the primary Cafe OS core (core 1) receives the highest-capacity (prime) core.
		// Otherwise (no cpu_capacity, or uniform performance cluster), keep ascending CPU order
		// and original slot mapping (e.g. core 0/1/2 -> cpu4/5/6 on 4+4 big.LITTLE).
		bool l_hasBigTier = false;
		if (l_useCap)
		{
			for (int i = 1; i < l_nBig; ++i)
			{
				if (l_cap[l_big[i]] != l_cap[l_big[0]] || l_freq[l_big[i]] != l_freq[l_big[0]])
				{
					l_hasBigTier = true;
					break;
				}
			}
		}
		const bool l_prioritizePrime = l_useCap && l_hasBigTier;
		if (l_prioritizePrime)
		{
			std::sort(l_big, l_big + l_nBig, [&](int a, int b) {
				if (l_cap[a] != l_cap[b])
					return l_cap[a] > l_cap[b];
				if (l_freq[a] != l_freq[b])
					return l_freq[a] > l_freq[b];
				return a > b;
			});
		}
		// 直接用 64 位掩码调内核：SDM845 为 8 核，bionic cpu_set_t(128B) 在部分内核上返回 EINVAL
		unsigned long l_mask = 0;
		int l_cpu = -1;
		if (slot < 0)
		{
			static const int s_maxBig = []() {
				char l_prop[PROP_VALUE_MAX] = { 0 };
				if (__system_property_get("debug.andwellu.bigpin_max", l_prop) > 0 && l_prop[0] != '\0')
					return std::atoi(l_prop);
				return 0;
			}();
			const int l_useBig = (s_maxBig > 0 && s_maxBig < l_nBig) ? s_maxBig : l_nBig;
			for (int i = 0; i < l_useBig; ++i)
				l_mask |= 1UL << l_big[i];
		}
		else
		{
			// Cafe OS primary main-loop core is core 1: rank it first onto l_big[0] (prime core)
			// when performance cores are heterogeneous.
			const int l_rank = l_prioritizePrime ? ((slot == 1) ? 0 : (slot == 0) ? 1 : slot) : slot;
			l_cpu = l_big[l_rank % l_nBig];
			l_mask = 1UL << l_cpu;
		}
		const long l_rc = syscall(__NR_sched_setaffinity, 0, sizeof(l_mask), &l_mask);
		static int s_wyAffinityLogged = 0;
		if (s_wyAffinityLogged < 8)
		{
			s_wyAffinityLogged++;
			__android_log_print(ANDROID_LOG_INFO, "AndWellU", "OE368 pin slot=%d cpus=%d nBig=%d useCap=%d cpu=%d mask=%lx rc=%ld errno=%d", slot, l_cpus, l_nBig, l_useCap ? 1 : 0, l_cpu, l_mask, l_rc, l_rc ? errno : 0);
		}
	}

	// Pin background async shader/pipeline compiler workers to the LITTLE/efficiency cluster
	// so compile bursts never evict L1/L2 caches or preempt PPC Core 0/1/2 and LatteThread
	// on the performance/prime cores. Generic sysfs cpu_capacity/max_freq discovery; no-ops
	// on uniform CPUs. Opt-out via debug.andwellu.comppin=0.
	inline void PinCurrentThreadToLittleCores()
	{
		static const bool s_enabled = []() {
			char l_prop[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.comppin", l_prop) > 0 && l_prop[0] == '0')
				return false;
			return true;
		}();
		if (!s_enabled)
			return;
		const int l_cpus = std::min((int)sysconf(_SC_NPROCESSORS_ONLN), 16);
		if (l_cpus <= 1)
			return;
		long l_freq[16] = { 0 };
		long l_cap[16] = { 0 };
		long l_maxFreq = 0, l_maxCap = 0, l_minCap = 0x7fffffffL;
		int l_capCount = 0;
		for (int i = 0; i < l_cpus; ++i)
		{
			char l_path[128];
			snprintf(l_path, sizeof(l_path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
			if (FILE* f = fopen(l_path, "r"))
			{
				long v = 0;
				if (fscanf(f, "%ld", &v) == 1 && v > 0)
				{
					l_freq[i] = v;
					if (v > l_maxFreq) l_maxFreq = v;
				}
				fclose(f);
			}
			snprintf(l_path, sizeof(l_path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", i);
			if (FILE* fc = fopen(l_path, "r"))
			{
				long c = 0;
				if (fscanf(fc, "%ld", &c) == 1 && c > 0)
				{
					l_cap[i] = c;
					l_capCount++;
					if (c > l_maxCap) l_maxCap = c;
					if (c < l_minCap) l_minCap = c;
				}
				fclose(fc);
			}
		}
		const bool l_useCap = (l_capCount == l_cpus && l_maxCap > 0 && l_minCap < l_maxCap * 3 / 4);
		unsigned long l_mask = 0;
		int l_nLittle = 0;
		if (l_useCap)
		{
			for (int i = 0; i < l_cpus; ++i)
				if (l_cap[i] < l_maxCap / 2) { l_mask |= 1UL << i; l_nLittle++; }
		}
		else if (l_maxFreq > 0)
		{
			for (int i = 0; i < l_cpus; ++i)
				if (l_freq[i] > 0 && l_freq[i] < l_maxFreq * 3 / 4) { l_mask |= 1UL << i; l_nLittle++; }
		}
		if (l_nLittle <= 0 || l_nLittle >= l_cpus)
			return;
		const long l_rc = syscall(__NR_sched_setaffinity, 0, sizeof(l_mask), &l_mask);
		static int s_wyLittleLogged = 0;
		if (s_wyLittleLogged < 6)
		{
			s_wyLittleLogged++;
			__android_log_print(ANDROID_LOG_INFO, "AndWellU", "comppin little cpus=%d nLittle=%d useCap=%d mask=%lx rc=%ld errno=%d", l_cpus, l_nLittle, l_useCap ? 1 : 0, l_mask, l_rc, l_rc ? errno : 0);
		}
	}
}
#endif