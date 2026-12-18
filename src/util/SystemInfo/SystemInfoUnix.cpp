#include "util/SystemInfo/SystemInfo.h"

#include <sys/times.h>

#if defined(__linux__)
#include <cstdio>
#endif

void QueryProcTime(uint64 &out_now, uint64 &out_user, uint64 &out_kernel)
{
	struct tms time_info;
	clock_t clock_now = times(&time_info);
#if defined(__linux__)
	// Linux times() only reports the calling thread's CPU time (plus reaped children), which
	// made the overlay show just the Latte thread. /proc/self/stat holds the process-wide
	// utime/stime (fields 14/15, in clock ticks like times()).
	out_now = static_cast<uint64>(clock_now);
	FILE* f = fopen("/proc/self/stat", "r");
	if (f)
	{
		// skip pid and "(comm)" (comm may contain spaces/parens), then fields 3..13
		unsigned long long utime = 0, stime = 0;
		int c;
		bool commClosed = false;
		while ((c = fgetc(f)) != EOF)
		{
			if (c == ')')
			{
				commClosed = true;
				break;
			}
		}
		if (commClosed)
		{
			for (int i = 0; i < 11; i++)
				if (fscanf(f, "%*s") == EOF)
					break;
			if (fscanf(f, "%llu %llu", &utime, &stime) == 2)
			{
				out_user = utime;
				out_kernel = stime;
				fclose(f);
				return;
			}
		}
		fclose(f);
	}
	out_user = static_cast<uint64>(time_info.tms_utime);
	out_kernel = static_cast<uint64>(time_info.tms_stime);
#else
	out_now = static_cast<uint64>(clock_now);
	out_user = static_cast<uint64>(time_info.tms_utime);
	out_kernel = static_cast<uint64>(time_info.tms_stime);
#endif
}
