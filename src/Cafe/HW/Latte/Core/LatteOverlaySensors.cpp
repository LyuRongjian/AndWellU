#include "Cafe/HW/Latte/Core/LatteOverlaySensors.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#if defined(__ANDROID__)
#include <dirent.h>
#include <unistd.h>
#endif

namespace
{
	struct SensorState
	{
		std::mutex mutex;
		std::condition_variable cv;
		bool stopRequested{ false };
		std::thread thread;
		std::atomic_bool started{ false };
	};

	SensorState s_sensorState;
	std::atomic<float> s_cpuTempC{ -1000.0f };   // values below -900 mean "no valid sample"
	std::atomic<float> s_gpuTempC{ -1000.0f };
	std::atomic<float> s_ddrTempC{ -1000.0f };
	std::atomic<float> s_memoryUsedPercent{ -1000.0f };
	std::atomic<uint32_t> s_processRssMB{ 0 };

	constexpr float kInvalidTemperature = -1000.0f;

#if defined(__ANDROID__)
	std::string ReadSmallFile(const char* path)
	{
		FILE* f = fopen(path, "r");
		if (!f)
			return {};
		char buffer[256]{};
		size_t n = fread(buffer, 1, sizeof(buffer) - 1, f);
		fclose(f);
		buffer[n] = '\0';
		return std::string(buffer);
	}

	// thermal_zone temp is in millidegrees Celsius; reject negative and implausible values
	bool ParseMilliCelsius(const std::string& text, float& outCelsius)
	{
		long long value = 0;
		if (sscanf(text.c_str(), "%lld", &value) != 1)
			return false;
		if (value <= 0 || value > 200000)
			return false;
		outCelsius = (float)value / 1000.0f;
		return true;
	}

	bool ContainsIgnoreCase(const std::string& text, const char* needle)
	{
		const size_t needleLen = strlen(needle);
		if (text.size() < needleLen)
			return false;
		for (size_t i = 0; i + needleLen <= text.size(); ++i)
		{
			bool matches = true;
			for (size_t j = 0; j < needleLen; ++j)
			{
				char a = text[i + j];
				char b = needle[j];
				if (a >= 'A' && a <= 'Z')
					a = (char)(a - 'A' + 'a');
				if (b >= 'A' && b <= 'Z')
					b = (char)(b - 'A' + 'a');
				if (a != b)
				{
					matches = false;
					break;
				}
			}
			if (matches)
				return true;
		}
		return false;
	}

	void SampleThermalZones()
	{
		float cpuMax = kInvalidTemperature;
		float gpuMax = kInvalidTemperature;
		float ddrMax = kInvalidTemperature;
		float memMax = kInvalidTemperature;

		DIR* dir = opendir("/sys/class/thermal");
		if (dir)
		{
			while (dirent* entry = readdir(dir))
			{
				if (strncmp(entry->d_name, "thermal_zone", 12) != 0)
					continue;
				const std::string base = std::string("/sys/class/thermal/") + entry->d_name + "/";
				const std::string type = ReadSmallFile((base + "type").c_str());
				if (type.empty())
					continue;
				float celsius;
				if (!ParseMilliCelsius(ReadSmallFile((base + "temp").c_str()), celsius))
					continue;

				// cpu-0-0-usr .. cpu-1-7-usr (max across cores); gpuss-0/1-usr; ddr-usr
				// ("mem" zones such as pop-mem-step are only a fallback when no ddr zone exists)
				if (type.rfind("cpu-", 0) == 0)
					cpuMax = std::max(cpuMax, celsius);
				else if (ContainsIgnoreCase(type, "gpu"))
					gpuMax = std::max(gpuMax, celsius);
				else if (ContainsIgnoreCase(type, "ddr"))
					ddrMax = std::max(ddrMax, celsius);
				else if (ContainsIgnoreCase(type, "mem"))
					memMax = std::max(memMax, celsius);
			}
			closedir(dir);
		}
		if (ddrMax <= -900.0f)
			ddrMax = memMax;
		s_cpuTempC.store(cpuMax, std::memory_order_relaxed);
		s_gpuTempC.store(gpuMax, std::memory_order_relaxed);
		s_ddrTempC.store(ddrMax, std::memory_order_relaxed);
	}

	void SampleMemory()
	{
		const std::string meminfo = ReadSmallFile("/proc/meminfo");
		long long memTotal = 0;
		long long memAvailable = 0;
		const char* p = meminfo.c_str();
		while (*p)
		{
			const char* lineEnd = strchr(p, '\n');
			const size_t lineLen = lineEnd ? (size_t)(lineEnd - p) : strlen(p);
			std::string line(p, lineLen);
			long long value = 0;
			if (sscanf(line.c_str(), "MemTotal: %lld kB", &value) == 1)
				memTotal = value;
			else if (sscanf(line.c_str(), "MemAvailable: %lld kB", &value) == 1)
				memAvailable = value;
			p = lineEnd ? lineEnd + 1 : p + lineLen;
		}
		if (memTotal > 0 && memAvailable >= 0 && memAvailable <= memTotal)
			s_memoryUsedPercent.store(100.0f * (float)(memTotal - memAvailable) / (float)memTotal, std::memory_order_relaxed);
		else
			s_memoryUsedPercent.store(kInvalidTemperature, std::memory_order_relaxed);

		const std::string statm = ReadSmallFile("/proc/self/statm");
		long long sizePages = 0, residentPages = 0;
		if (sscanf(statm.c_str(), "%lld %lld", &sizePages, &residentPages) == 2 && residentPages > 0)
			s_processRssMB.store((uint32_t)((residentPages * (long long)sysconf(_SC_PAGESIZE)) / (1024 * 1024)), std::memory_order_relaxed);
		else
			s_processRssMB.store(0, std::memory_order_relaxed);
	}

	void SamplerThreadMain()
	{
		std::unique_lock lock(s_sensorState.mutex);
		while (!s_sensorState.stopRequested)
		{
			lock.unlock();
			SampleThermalZones();
			SampleMemory();
			lock.lock();
			s_sensorState.cv.wait_for(lock, std::chrono::seconds(1), [] { return s_sensorState.stopRequested; });
		}
	}
#endif // __ANDROID__
} // namespace

void LatteOverlaySensors_start()
{
#if defined(__ANDROID__)
	bool expected = false;
	if (!s_sensorState.started.compare_exchange_strong(expected, true))
		return;
	s_sensorState.stopRequested = false;
	s_sensorState.thread = std::thread(SamplerThreadMain);
#endif
}

void LatteOverlaySensors_stop()
{
#if defined(__ANDROID__)
	if (!s_sensorState.started.load())
		return;
	{
		std::lock_guard lock(s_sensorState.mutex);
		s_sensorState.stopRequested = true;
	}
	s_sensorState.cv.notify_all();
	if (s_sensorState.thread.joinable())
		s_sensorState.thread.join();
	s_sensorState.started.store(false);
#endif
}

LatteOverlaySensorSnapshot LatteOverlaySensors_get()
{
	LatteOverlaySensorSnapshot snapshot;
	const float cpu = s_cpuTempC.load(std::memory_order_relaxed);
	const float gpu = s_gpuTempC.load(std::memory_order_relaxed);
	const float ddr = s_ddrTempC.load(std::memory_order_relaxed);
	const float mem = s_memoryUsedPercent.load(std::memory_order_relaxed);
	if (cpu > -900.0f)
	{
		snapshot.cpuTemperatureValid = true;
		snapshot.cpuTemperatureC = cpu;
	}
	if (gpu > -900.0f)
	{
		snapshot.gpuTemperatureValid = true;
		snapshot.gpuTemperatureC = gpu;
	}
	if (ddr > -900.0f)
	{
		snapshot.ddrTemperatureValid = true;
		snapshot.ddrTemperatureC = ddr;
	}
	if (mem > -900.0f)
	{
		snapshot.memoryValid = true;
		snapshot.memoryUsedPercent = mem;
	}
	snapshot.processRssMB = s_processRssMB.load(std::memory_order_relaxed);
	return snapshot;
}
