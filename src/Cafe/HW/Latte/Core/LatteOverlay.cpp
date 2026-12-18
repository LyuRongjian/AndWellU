#include "Cafe/HW/Latte/Core/LatteOverlay.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteOverlaySensors.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/Account/Account.h"
#include "config/CemuConfig.h"
#include "config/ActiveSettings.h"
#include "WindowSystem.h"

#include <imgui.h>
#include "resource/IconsFontAwesome5.h"
#include "imgui/imgui_extension.h"

#include "input/InputManager.h"
#include "util/SystemInfo/SystemInfo.h"

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <mutex>
#include <string>

struct OverlayStats
{
	OverlayStats() {};

	int processor_count = 1;
	ProcessorTime processor_time_cemu;
	std::vector<ProcessorTime> processor_times;

	double fps{};
	uint32 draw_calls_per_frame{};
	uint32 fast_draw_calls_per_frame{};
	float cpu_usage{}; // cemu cpu usage in %
	std::vector<float> cpu_per_core; // global cpu usage in % per core
	uint32 ram_usage{}; // ram usage in MB

	int vramUsage{}, vramTotal{}; // vram usage in mb
} g_state{};

static std::mutex g_overlayStatsMutex;

extern std::atomic_int g_compiled_shaders_total;
extern std::atomic_int g_compiled_shaders_async;
extern std::atomic_int g_shaderStateCacheSetCount;
extern std::atomic_int g_shaderStateCacheSetAuxCount;

std::atomic_int g_compiling_pipelines;
std::atomic_int g_compiling_pipelines_async;
std::atomic_uint64_t g_compiling_pipelines_syncTimeSum;

extern std::mutex g_friend_notification_mutex;
extern std::vector< std::pair<std::string, int> > g_friend_notifications;

std::mutex g_notification_mutex;
std::vector< std::pair<std::string, int> > g_notifications;

void LatteOverlay_pushNotification(const std::string& text, sint32 duration)
{
	std::unique_lock lock(g_notification_mutex);
	g_notifications.emplace_back(text, duration);
}

struct OverlayList
{
	std::wstring text;
	float pos_x = 0;
	float pos_y = 0;
	float width;

	OverlayList(std::wstring text, float width)
		: text(std::move(text)), width(width) {}
};

const auto kPopupFlags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;

const float kBackgroundAlpha = 0.65f;
void LatteOverlay_renderOverlay(ImVec2& position, ImVec2& pivot, sint32 direction, float fontSize, bool pad)
{
	auto& config = GetConfig();

	const auto font = ImGui_GetFont(fontSize);
	ImGui::PushFont(font);

	const ImVec4 color = ImGui::ColorConvertU32ToFloat4(config.overlay.text_color);
	ImGui::PushStyleColor(ImGuiCol_Text, color);
	// stats overlay
	const bool anySensorStat = config.overlay.cpu_temperature || config.overlay.gpu_temperature || config.overlay.memory_usage || config.overlay.ddr_temperature;
	if (anySensorStat)
		LatteOverlaySensors_start(); // idempotent; sampling runs on its own thread, never here
	if (config.overlay.fps || config.overlay.drawcalls || config.overlay.cpu_usage || config.overlay.cpu_per_core_usage || config.overlay.ram_usage || anySensorStat || config.overlay.gpu_load)
	{
		ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
		ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
		if (ImGui::Begin("Stats overlay", nullptr, kPopupFlags))
		{
			if (config.overlay.fps)
				ImGui::Text("FPS: %.2lf", g_state.fps);

			if (config.overlay.drawcalls)
				ImGui::Text("Draws/f: %d (fast: %d)", g_state.draw_calls_per_frame, g_state.fast_draw_calls_per_frame);

			if (config.overlay.cpu_usage)
				ImGui::Text("CPU: %.2lf%% (AndWellU)", g_state.cpu_usage);

			if (config.overlay.cpu_per_core_usage)
			{
				for (sint32 i = 0; i < g_state.processor_count; ++i)
				{
					ImGui::Text("CPU #%d: %.2lf%%", i + 1, g_state.cpu_per_core[i]);
				}
			}

			if (anySensorStat)
			{
				const LatteOverlaySensorSnapshot sensors = LatteOverlaySensors_get();
				if (config.overlay.cpu_temperature)
				{
					if (sensors.cpuTemperatureValid)
						ImGui::Text("CPU: %.1f C", sensors.cpuTemperatureC);
					else
						ImGui::Text("CPU: N/A");
				}
			}

			// GPU busy approximation: GPU execution time measured with Vulkan timestamp queries
			// (first/last timestamp per command buffer) over the last ~1s stat cycle.
			if (config.overlay.gpu_load)
			{
				if (performanceMonitor.gpuTimestampsAvailable && performanceMonitor.gpuExecuteSamplesLastCycle > 0 && performanceMonitor.gpuExecuteCycleMs > 0)
				{
					const double gpuMs = (double)performanceMonitor.gpuExecuteNsLastCycle / 1e6;
					const double cycleMs = (double)performanceMonitor.gpuExecuteCycleMs;
					double busyPercent = 100.0 * gpuMs / cycleMs;
					if (busyPercent > 100.0)
						busyPercent = 100.0;
					const double framesInCycle = g_state.fps * cycleMs / 1000.0;
					if (framesInCycle > 0.5)
						ImGui::Text("GPU: %.1f%% (%.2f ms/f)", busyPercent, gpuMs / framesInCycle);
					else
						ImGui::Text("GPU: %.1f%%", busyPercent);
				}
				else
					ImGui::Text("GPU: N/A");
			}

			if (anySensorStat)
			{
				const LatteOverlaySensorSnapshot sensors = LatteOverlaySensors_get();
				if (config.overlay.gpu_temperature)
				{
					if (sensors.gpuTemperatureValid)
						ImGui::Text("GPU: %.1f C", sensors.gpuTemperatureC);
					else
						ImGui::Text("GPU: N/A");
				}
			}

			if (config.overlay.ram_usage)
				ImGui::Text("RAM: %dMB", g_state.ram_usage);

			if (config.overlay.memory_usage)
			{
				const LatteOverlaySensorSnapshot sensors = LatteOverlaySensors_get();
				if (sensors.memoryValid)
				{
					if (sensors.processRssMB > 0)
						ImGui::Text("Mem: %.1f%% (AndWellU %uMB)", sensors.memoryUsedPercent, sensors.processRssMB);
					else
						ImGui::Text("Mem: %.1f%%", sensors.memoryUsedPercent);
				}
				else
					ImGui::Text("Mem: N/A");
			}

			if (config.overlay.ddr_temperature)
			{
				const LatteOverlaySensorSnapshot sensors = LatteOverlaySensors_get();
				if (sensors.ddrTemperatureValid)
					ImGui::Text("DDR: %.1f C", sensors.ddrTemperatureC);
				else
					ImGui::Text("DDR: N/A");
			}

			if(config.overlay.vram_usage && g_state.vramUsage != -1 && g_state.vramTotal != -1)
				ImGui::Text("VRAM: %dMB / %dMB", g_state.vramUsage, g_state.vramTotal);

			if (config.overlay.debug)
			{
				// general debug info
				ImGui::Text("--- Debug info ---");
				ImGui::Text("IndexUploadPerFrame: %dKB", (performanceMonitor.stats.indexDataUploadPerFrame+1023)/1024);
				ImGui::Text("SHCSets: %d / %d", g_shaderStateCacheSetCount.load(), g_shaderStateCacheSetAuxCount.load());
				// backend specific info
				g_renderer->AppendOverlayDebugInfo();
			}

			position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
		}
		ImGui::End();
	}

	ImGui::PopStyleColor();
	ImGui::PopFont();
}

void LatteOverlay_RenderNotifications(ImVec2& position, ImVec2& pivot, sint32 direction, float fontSize, bool pad)
{
	auto& config = GetConfig();

	const auto font = ImGui_GetFont(fontSize);
	ImGui::PushFont(font);

	const ImVec4 color = ImGui::ColorConvertU32ToFloat4(config.notification.text_color);
	ImGui::PushStyleColor(ImGuiCol_Text, color);

	// selected controller profiles in the beginning
	if (config.notification.controller_profiles)
	{
		static bool s_init_overlay = false;
		if (!s_init_overlay)
		{
			static std::chrono::steady_clock::time_point s_started = tick_cached();

			const auto now = tick_cached();
			if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_started).count() <= 5000)
			{
				// active account
				ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
				ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
				if (ImGui::Begin("Active account", nullptr, kPopupFlags))
				{
					ImGui::TextUnformatted((const char*)ICON_FA_USER);
					ImGui::SameLine();

					static std::string s_mii_name;
					if (s_mii_name.empty())
					{
						auto tmp_view = Account::GetAccount(ActiveSettings::GetPersistentId()).GetMiiName();
						std::wstring tmp{ tmp_view };
						s_mii_name = utf::narrow(tmp);
					}
					ImGui::TextUnformatted(s_mii_name.c_str());

					position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
				}
				ImGui::End();
				
				// controller
				std::vector<std::pair<int, std::string>> profiles;
				auto& input_manager = InputManager::instance();
				for (int i = 0; i < InputManager::kMaxController; ++i)
				{
					const auto controller = input_manager.get_controller(i);
					if (!controller)
						continue;

					const auto& profile_name = controller->get_profile_name();
					if (profile_name.empty())
						continue;

					profiles.emplace_back(i, profile_name);
				}

				if (!profiles.empty())
				{
					ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
					ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
					if (ImGui::Begin("Controller profile names", nullptr, kPopupFlags))
					{
						auto it = profiles.cbegin();
						ImGui::TextUnformatted((const char*)ICON_FA_GAMEPAD);
						ImGui::SameLine();
						ImGui::Text("Player %d: %s", it->first + 1, it->second.c_str());

						for (++it; it != profiles.cend(); ++it)
						{
							ImGui::Separator();
							ImGui::TextUnformatted((const char*)ICON_FA_GAMEPAD);
							ImGui::SameLine();
							ImGui::Text("Player %d: %s", it->first + 1, it->second.c_str());
						}

						position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
					}
					ImGui::End();
				}
				else
					s_init_overlay = true;
			}
			else
				s_init_overlay = true;
		}
	}

	if (config.notification.friends)
	{
		static std::vector< std::pair<std::string, std::chrono::steady_clock::time_point> > s_friend_list;

		std::unique_lock lock(g_friend_notification_mutex);
		if (!g_friend_notifications.empty())
		{
			const auto tick = tick_cached();

			for (const auto& entry : g_friend_notifications)
			{
				s_friend_list.emplace_back(entry.first, tick + std::chrono::milliseconds(entry.second));
			}

			g_friend_notifications.clear();
		}

		if (!s_friend_list.empty())
		{
			ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
			ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
			if (ImGui::Begin("Friends overlay", nullptr, kPopupFlags))
			{
				const auto tick = tick_cached();
				for (auto it = s_friend_list.cbegin(); it != s_friend_list.cend();)
				{
					ImGui::TextUnformatted(it->first.c_str(), it->first.c_str() + it->first.size());
					if (tick >= it->second)
						it = s_friend_list.erase(it);
					else
						++it;
				}

				position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
			}
			ImGui::End();
		}
	}

	// low battery warning
	if (config.notification.controller_battery)
	{
		std::vector<int> batteries;
		auto& input_manager = InputManager::instance();
		for (int i = 0; i < InputManager::kMaxController; ++i)
		{
			const auto controller = input_manager.get_controller(i);
			if (!controller)
				continue;

			if (controller->is_battery_low())
				batteries.emplace_back(i);
		}

		if (!batteries.empty())
		{
			static std::chrono::steady_clock::time_point s_last_tick = tick_cached();
			static bool s_blink_state = false;
			const auto now = tick_cached();

			if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last_tick).count() >= 750)
			{
				s_blink_state = !s_blink_state;
				s_last_tick = now;
			}

			ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
			ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
			if (ImGui::Begin("Low battery overlay", nullptr, kPopupFlags))
			{
				auto it = batteries.cbegin();
				ImGui::TextUnformatted((const char*)(s_blink_state ? ICON_FA_BATTERY_EMPTY : ICON_FA_BATTERY_QUARTER));
				ImGui::SameLine();
				ImGui::Text("Player %d", *it + 1);

				for (++it; it != batteries.cend(); ++it)
				{
					ImGui::Separator();
					ImGui::TextUnformatted((const char*)(s_blink_state ? ICON_FA_BATTERY_EMPTY : ICON_FA_BATTERY_QUARTER));
					ImGui::SameLine();
					ImGui::Text("Player %d", *it + 1);
				}

				position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
			}
			ImGui::End();
		}
	}

	if (config.notification.shader_compiling)
	{
		static int32_t s_shader_count = 0;
		static int32_t s_shader_count_async = 0;
		if (s_shader_count > 0 || g_compiled_shaders_total > 0)
		{
			const int tmp = g_compiled_shaders_total.exchange(0);
			const int tmpAsync = g_compiled_shaders_async.exchange(0);
			s_shader_count += tmp;
			s_shader_count_async += tmpAsync;

			static std::chrono::steady_clock::time_point s_last_tick = tick_cached();
			const auto now = tick_cached();

			if (tmp > 0)
				s_last_tick = now;

			if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last_tick).count() >= 2500)
			{
				s_shader_count = 0;
				s_shader_count_async = 0;
			}

			if (s_shader_count > 0)
			{
				ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
				ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
				if (ImGui::Begin("Compiling shaders overlay", nullptr, kPopupFlags))
				{
					ImRotateStart();
					ImGui::TextUnformatted((const char*)ICON_FA_SPINNER);

					const auto ticks = std::chrono::time_point_cast<std::chrono::milliseconds>(now);
					ImRotateEnd(0.001f * ticks.time_since_epoch().count());
					ImGui::SameLine();

					if (s_shader_count_async > 0 && GetConfig().async_compile) // the latter condition is to never show async count when async isn't enabled. Since it can be confusing to the user
					{
						if(s_shader_count > 1)
							ImGui::Text("Compiled %d new shaders... (%d async)", s_shader_count, s_shader_count_async);
						else
							ImGui::Text("Compiled %d new shader... (%d async)", s_shader_count, s_shader_count_async);
					}
					else
					{
						if (s_shader_count > 1)
							ImGui::Text("Compiled %d new shaders...", s_shader_count);
						else
							ImGui::Text("Compiled %d new shader...", s_shader_count);
					}

					position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
				}
				ImGui::End();
			}
		}
		
		static int32_t s_pipeline_count = 0;
		static int32_t s_pipeline_count_async = 0;
		if (s_pipeline_count > 0 || g_compiling_pipelines > 0)
		{
			const int tmp = g_compiling_pipelines.exchange(0);
			const int tmpAsync = g_compiling_pipelines_async.exchange(0);
			s_pipeline_count += tmp;
			s_pipeline_count_async += tmpAsync;

			static std::chrono::steady_clock::time_point s_last_tick = tick_cached();
			const auto now = tick_cached();

			if (tmp > 0)
				s_last_tick = now;

			if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last_tick).count() >= 2500)
			{
				s_pipeline_count = 0;
				s_pipeline_count_async = 0;
			}

			if (s_pipeline_count > 0)
			{
				ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
				ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
				if (ImGui::Begin("Compiling pipeline overlay", nullptr, kPopupFlags))
				{
					ImRotateStart();
					ImGui::TextUnformatted((const char*)ICON_FA_SPINNER);

					const auto ticks = std::chrono::time_point_cast<std::chrono::milliseconds>(now);
					ImRotateEnd(0.001f * ticks.time_since_epoch().count());
					ImGui::SameLine();

#ifdef CEMU_DEBUG_ASSERT
					uint64 totalTime = g_compiling_pipelines_syncTimeSum / 1000000ull;
					if (s_pipeline_count_async > 0)
					{
						if (s_pipeline_count > 1)
							ImGui::Text("Compiled %d new pipelines... (%d async) TotalSync: %" PRIu64 "ms", s_pipeline_count, s_pipeline_count_async, totalTime);
						else
							ImGui::Text("Compiled %d new pipeline... (%d async) TotalSync: %" PRIu64 "ms", s_pipeline_count, s_pipeline_count_async, totalTime);
					}
					else
					{
						if (s_pipeline_count > 1)
							ImGui::Text("Compiled %d new pipelines... TotalSync: %" PRIu64 "ms", s_pipeline_count, totalTime);
						else
							ImGui::Text("Compiled %d new pipeline... TotalSync: %" PRIu64 "ms", s_pipeline_count, totalTime);
					}
#else
					if (s_pipeline_count_async > 0)
					{
						if (s_pipeline_count > 1)
							ImGui::Text("Compiled %d new pipelines... (%d async)", s_pipeline_count, s_pipeline_count_async);
						else
							ImGui::Text("Compiled %d new pipeline... (%d async)", s_pipeline_count, s_pipeline_count_async);
					}
					else
					{
						if (s_pipeline_count > 1)
							ImGui::Text("Compiled %d new pipelines...", s_pipeline_count);
						else
							ImGui::Text("Compiled %d new pipeline...", s_pipeline_count);
					}
#endif
					position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
				}
				ImGui::End();
			}
		}
	}

	// misc notifications
	static std::vector< std::pair<std::string, std::chrono::steady_clock::time_point> > s_misc_notifications;

	std::unique_lock misc_lock(g_notification_mutex);
	if (!g_notifications.empty())
	{
		const auto tick = tick_cached();

		for (const auto& entry : g_notifications)
		{
			s_misc_notifications.emplace_back(entry.first, tick + std::chrono::milliseconds(entry.second));
		}

		g_notifications.clear();
	}
	misc_lock.unlock();

	if (!s_misc_notifications.empty())
	{
		ImGui::SetNextWindowPos(position, ImGuiCond_Always, pivot);
		ImGui::SetNextWindowBgAlpha(kBackgroundAlpha);
		if (ImGui::Begin("Misc notifications", nullptr, kPopupFlags))
		{
			const auto tick = tick_cached();
			for (auto it = s_misc_notifications.cbegin(); it != s_misc_notifications.cend();)
			{
				ImGui::TextUnformatted(it->first.c_str(), it->first.c_str() + it->first.size());
				if (tick >= it->second)
					it = s_misc_notifications.erase(it);
				else
					++it;
			}

			position.y += (ImGui::GetWindowSize().y + 10.0f) * direction;
		}
		ImGui::End();
	}
	ImGui::PopStyleColor();
	ImGui::PopFont();
}

void LatteOverlay_translateScreenPosition(ScreenPosition pos, const Vector2f& window_size, ImVec2& position, ImVec2& pivot, sint32& direction)
{
	switch (pos)
	{
	case ScreenPosition::kTopLeft:
		position = { 10, 10 };
		pivot = { 0, 0 };
		direction = 1;
		break;
	case ScreenPosition::kTopCenter:
		position = { window_size.x / 2.0f, 10 };
		pivot = { 0.5f, 0 };
		direction = 1;
		break;
	case ScreenPosition::kTopRight:
		position = { window_size.x - 10, 10 };
		pivot = { 1, 0 };
		direction = 1;
		break;
	case ScreenPosition::kBottomLeft:
		position = { 10, window_size.y - 10 };
		pivot = { 0, 1 };
		direction = -1;
		break;
	case ScreenPosition::kBottomCenter:
		position = { window_size.x / 2.0f, window_size.y - 10 };
		pivot = { 0.5f, 1 };
		direction = -1;
		break;
	case ScreenPosition::kBottomRight:
		position = { window_size.x - 10, window_size.y - 10 };
		pivot = { 1, 1 };
		direction = -1;
		break;
	default:
		UNREACHABLE;
	}
}

void LatteOverlay_render(bool pad_view)
{
	// The GamePad (DRC) surface only shows the game's own picture: no stats overlay and no
	// notifications are drawn on it, everything goes to the TV surface.
	if (pad_view)
		return;
	const auto& config = GetConfig();
	const bool overlayVisible = config.overlay.enabled && config.overlay.position != ScreenPosition::kDisabled;
	if(!overlayVisible && config.notification.position == ScreenPosition::kDisabled)
		return;

	sint32 w = 0, h = 0;
	if (pad_view && WindowSystem::IsPadWindowOpen())
		WindowSystem::GetPadWindowPhysSize(w, h);
	else
		WindowSystem::GetWindowPhysSize(w, h);

	if (w == 0 || h == 0)
		return;

	const Vector2f window_size{ (float)w,(float)h };

	float fontDPIScale = !pad_view ? WindowSystem::GetWindowDPIScale() : WindowSystem::GetPadDPIScale();

	float overlayFontSize = 14.0f * (float)config.overlay.text_scale / 100.0f * fontDPIScale;

	// test if fonts are already precached
	if (!ImGui_GetFont(overlayFontSize))
		return;

	float notificationsFontSize = 14.0f * (float)config.notification.text_scale / 100.0f * fontDPIScale;
	
	if (!ImGui_GetFont(notificationsFontSize))
		return;

	ImVec2 position{}, pivot{};
	sint32 direction{};

	if (overlayVisible)
	{
		LatteOverlay_translateScreenPosition(config.overlay.position, window_size, position, pivot, direction);
#ifndef __ANDROID__
		// On Android the stats panel is rendered by the Compose screen-level overlay instead,
		// so it stays at the physical screen's top-left corner and never gets baked into the
		// TV surface (where the blurred backdrop's PixelCopy would capture it).
		LatteOverlay_renderOverlay(position, pivot, direction, overlayFontSize, pad_view);
#endif
	}
	

	if (config.notification.position != ScreenPosition::kDisabled)
	{
		if(config.overlay.position != config.notification.position)
			LatteOverlay_translateScreenPosition(config.notification.position, window_size, position, pivot, direction);

		LatteOverlay_RenderNotifications(position, pivot, direction, notificationsFontSize, pad_view);
	}
}

void LatteOverlay_init()
{
	std::lock_guard<std::mutex> lock(g_overlayStatsMutex);
	g_state.processor_count = GetProcessorCount();

	g_state.processor_times.resize(g_state.processor_count);
	g_state.cpu_per_core.assign(g_state.processor_count, 0.0f);
}

void LatteOverlay_shutdown()
{
	LatteOverlaySensors_stop();
}

static void UpdateStats_CemuCpu()
{
	ProcessorTime now;
	QueryProcTime(now);
	
	double cpu = ProcessorTime::Compare(g_state.processor_time_cemu, now);
	cpu /= g_state.processor_count;
	
	g_state.cpu_usage = cpu * 100;
	g_state.processor_time_cemu = now;
}

static void UpdateStats_CpuPerCore()
{
	std::vector<ProcessorTime> now(g_state.processor_count);
	QueryCoreTimes(g_state.processor_count, now);

	const int32_t coreCount = std::min<int32_t>(g_state.processor_count, (int32_t)g_state.processor_times.size());
	for (int32_t i = 0; i < coreCount; ++i)
	{
		double cpu = ProcessorTime::Compare(g_state.processor_times[i], now[i]);

		g_state.cpu_per_core[i] = cpu * 100;
		g_state.processor_times[i] = now[i];
	}
}

void LatteOverlay_updateStats(double fps, sint32 drawcalls, sint32 fastDrawcalls)
{
	if (!GetConfig().overlay.enabled || GetConfig().overlay.position == ScreenPosition::kDisabled)
		return;

	int vramUsage = -1, vramTotal = -1;
	g_renderer->GetVRAMInfo(vramUsage, vramTotal);
	const uint32 ramUsage = (QueryRamUsage() / 1000) / 1000;

	std::lock_guard<std::mutex> lock(g_overlayStatsMutex);
	UpdateStats_CemuCpu();
	UpdateStats_CpuPerCore();
	g_state.fps = fps;
	g_state.draw_calls_per_frame = drawcalls;
	g_state.fast_draw_calls_per_frame = fastDrawcalls;
	// update ram
	g_state.ram_usage = ramUsage;
	// update vram
	g_state.vramUsage = vramUsage;
	g_state.vramTotal = vramTotal;
}

static void appendStatsLine(std::string& out, const char* fmt, ...)
{
	char buffer[256];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, args);
	va_end(args);
	if (!out.empty())
		out += '\n';
	out += buffer;
}

std::string LatteOverlay_getStatsText()
{
	const auto& config = GetConfig();
	if (!config.overlay.enabled || config.overlay.position == ScreenPosition::kDisabled)
		return {};

	const bool anySensorStat = config.overlay.cpu_temperature || config.overlay.gpu_temperature ||
		config.overlay.memory_usage || config.overlay.ddr_temperature;
	if (anySensorStat)
		LatteOverlaySensors_start(); // idempotent; sampling runs on its own thread

	std::string text;
	if (config.overlay.fps || config.overlay.drawcalls || config.overlay.cpu_usage ||
		config.overlay.cpu_per_core_usage || config.overlay.ram_usage || anySensorStat ||
		config.overlay.gpu_load || config.overlay.vram_usage || config.overlay.debug)
	{
		double fps;
		uint32 drawcalls, fastDrawcalls, ramUsage;
		float cpuUsage;
		int processorCount;
		std::vector<float> cpuPerCore;
		int vramUsage, vramTotal;
		{
			std::lock_guard<std::mutex> lock(g_overlayStatsMutex);
			fps = g_state.fps;
			drawcalls = g_state.draw_calls_per_frame;
			fastDrawcalls = g_state.fast_draw_calls_per_frame;
			ramUsage = g_state.ram_usage;
			cpuUsage = g_state.cpu_usage;
			processorCount = g_state.processor_count;
			cpuPerCore = g_state.cpu_per_core;
			vramUsage = g_state.vramUsage;
			vramTotal = g_state.vramTotal;
		}

		if (config.overlay.fps)
			appendStatsLine(text, "FPS: %.2f", fps);
		if (config.overlay.drawcalls)
			appendStatsLine(text, "Draws/f: %d (fast: %d)", drawcalls, fastDrawcalls);
		if (config.overlay.cpu_usage)
			appendStatsLine(text, "CPU: %.2f%% (AndWellU)", cpuUsage);
		if (config.overlay.cpu_per_core_usage)
		{
			const int cores = std::min<int>(processorCount, (int)cpuPerCore.size());
			for (int i = 0; i < cores; ++i)
				appendStatsLine(text, "CPU #%d: %.2f%%", i + 1, cpuPerCore[i]);
		}

		LatteOverlaySensorSnapshot sensors{};
		if (anySensorStat)
			sensors = LatteOverlaySensors_get();
		if (config.overlay.cpu_temperature)
		{
			if (sensors.cpuTemperatureValid)
				appendStatsLine(text, "CPU: %.1f C", sensors.cpuTemperatureC);
			else
				appendStatsLine(text, "CPU: N/A");
		}

		if (config.overlay.gpu_load)
		{
			if (performanceMonitor.gpuTimestampsAvailable && performanceMonitor.gpuExecuteSamplesLastCycle > 0 && performanceMonitor.gpuExecuteCycleMs > 0)
			{
				const double gpuMs = (double)performanceMonitor.gpuExecuteNsLastCycle / 1e6;
				const double cycleMs = (double)performanceMonitor.gpuExecuteCycleMs;
				double busyPercent = 100.0 * gpuMs / cycleMs;
				if (busyPercent > 100.0)
					busyPercent = 100.0;
				const double framesInCycle = fps * cycleMs / 1000.0;
				if (framesInCycle > 0.5)
					appendStatsLine(text, "GPU: %.1f%% (%.2f ms/f)", busyPercent, gpuMs / framesInCycle);
				else
					appendStatsLine(text, "GPU: %.1f%%", busyPercent);
			}
			else
				appendStatsLine(text, "GPU: N/A");
		}

		if (config.overlay.gpu_temperature)
		{
			if (sensors.gpuTemperatureValid)
				appendStatsLine(text, "GPU: %.1f C", sensors.gpuTemperatureC);
			else
				appendStatsLine(text, "GPU: N/A");
		}
		if (config.overlay.ram_usage)
			appendStatsLine(text, "RAM: %uMB", (unsigned)ramUsage);
		if (config.overlay.memory_usage)
		{
			if (sensors.memoryValid)
			{
				if (sensors.processRssMB > 0)
					appendStatsLine(text, "Mem: %.1f%% (AndWellU %uMB)", sensors.memoryUsedPercent, (unsigned)sensors.processRssMB);
				else
					appendStatsLine(text, "Mem: %.1f%%", sensors.memoryUsedPercent);
			}
			else
				appendStatsLine(text, "Mem: N/A");
		}
		if (config.overlay.ddr_temperature)
		{
			if (sensors.ddrTemperatureValid)
				appendStatsLine(text, "DDR: %.1f C", sensors.ddrTemperatureC);
			else
				appendStatsLine(text, "DDR: N/A");
		}
		if (config.overlay.vram_usage && vramUsage != -1 && vramTotal != -1)
			appendStatsLine(text, "VRAM: %dMB / %dMB", vramUsage, vramTotal);
		if (config.overlay.debug)
		{
			appendStatsLine(text, "--- Debug info ---");
			appendStatsLine(text, "IndexUploadPerFrame: %dKB", (int)((performanceMonitor.stats.indexDataUploadPerFrame + 1023) / 1024));
			appendStatsLine(text, "SHCSets: %d / %d", g_shaderStateCacheSetCount.load(), g_shaderStateCacheSetAuxCount.load());
		}
	}
	return text;
}
