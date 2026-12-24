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
		long l_max = 0;
		for (int i = 0; i < l_cpus; ++i)
		{
			char l_path[128];
			snprintf(l_path, sizeof(l_path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
			FILE* f = fopen(l_path, "r");
			if (!f)
				continue;
			long v = 0;
			if (fscanf(f, "%ld", &v) != 1)
				v = 0;
			fclose(f);
			l_freq[i] = v;
			if (v > l_max)
				l_max = v;
		}
		if (l_max <= 0)
			return;
		int l_big[16];
		int l_nBig = 0;
		for (int i = 0; i < l_cpus; ++i)
		{
			if (l_freq[i] >= l_max * 3 / 4)
				l_big[l_nBig++] = i;
		}
		if (l_nBig <= 0 || (l_nBig == l_cpus && l_freq[0] >= l_max))
			return; // 没有大小核区分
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
			l_cpu = l_big[slot % l_nBig];
			l_mask = 1UL << l_cpu;
		}
		const long l_rc = syscall(__NR_sched_setaffinity, 0, sizeof(l_mask), &l_mask);
		static int s_wyAffinityLogged = 0;
		if (s_wyAffinityLogged < 8)
		{
			s_wyAffinityLogged++;
			__android_log_print(ANDROID_LOG_INFO, "AndWellU", "OE368 pin slot=%d cpus=%d nBig=%d cpu=%d mask=%lx rc=%ld errno=%d", slot, l_cpus, l_nBig, l_cpu, l_mask, l_rc, l_rc ? errno : 0);
		}
	}
}
#endif