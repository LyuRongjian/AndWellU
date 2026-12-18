#pragma once
// ~1Hz background sampler for the Android system sensors shown in the stats overlay
// (CPU / GPU / DDR temperatures, whole-device memory usage, AndWellU RSS). The render
// thread only reads the cached snapshot; all file access happens on the sampler thread so
// an unreadable sysfs/proc node can never stall or crash the game.

#include <atomic>
#include <cstdint>

struct LatteOverlaySensorSnapshot
{
	bool cpuTemperatureValid{};
	float cpuTemperatureC{};
	bool gpuTemperatureValid{};
	float gpuTemperatureC{};
	bool ddrTemperatureValid{};
	float ddrTemperatureC{};
	bool memoryValid{};
	float memoryUsedPercent{}; // whole device, 0..100
	uint32_t processRssMB{};    // AndWellU resident set size
};

// Starts the sampler thread once (idempotent, never blocks). No-op on non-Android builds.
void LatteOverlaySensors_start();
// Stops and joins the sampler thread (call from the Latte thread at shutdown).
void LatteOverlaySensors_stop();
// Returns the most recent sample (values stay invalid until the first sample lands).
LatteOverlaySensorSnapshot LatteOverlaySensors_get();
