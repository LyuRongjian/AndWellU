#include <unistd.h>
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include <cstdlib>
#include <algorithm>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanTextureReadback.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/CocoaSurface.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyRingScatterSpv.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyBcGpu.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyBcGpuDecodeSpv.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyDrcSkip.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyBc2Astc.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyR17DiagProbes.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyDeadStoreCensus.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <unordered_map>

#include "Cafe/HW/Latte/Core/LatteTextureLoader.h"

#if BOOST_OS_WINDOWS
#include "util/DXGIWrapper/DXGIWrapper.h"
#endif

#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/WyVtxSnapGuard.h"
#include "Cafe/HW/Latte/Core/WyVtxDirtyPolicy.h"
#include "Cafe/HW/Latte/Core/WyCpuShadowBits.h"
#include "Cafe/HW/Latte/Core/WyRingShadowBits.h"
#include "Cafe/HW/Latte/Core/LatteOverlay.h"

#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"

#include "Cafe/CafeSystem.h"

#include "util/helpers/helpers.h"
#include "util/helpers/StringHelpers.h"

#include "config/ActiveSettings.h"
#include "config/CemuConfig.h"
#include "WindowSystem.h"

#include "imgui/imgui_extension.h"
#include "imgui/imgui_impl_vulkan.h"

#include "Cafe/TitleList/GameInfo.h"

#include "Cafe/HW/Latte/Core/LatteTiming.h" // vsync control

#include <cstdint>
#include <glslang/Public/ShaderLang.h>

#ifndef VK_API_VERSION_MAJOR
#define VK_API_VERSION_MAJOR(version) (((uint32_t)(version) >> 22) & 0x7FU)
#define VK_API_VERSION_MINOR(version) (((uint32_t)(version) >> 12) & 0x3FFU)
#endif

// S1k: passMs Top-10 non-snapshot pass census (debug.andwellu.s1k=1, pure diagnostics).
namespace AndWellUS1kPass
{
	struct Key
	{
		uint64_t fbo = 0;
		uint32_t ext = 0, cf = 0, df = 0, colorCnt = 0, ldMask = 0, stMask = 0, reason = 0;
		uint64_t psHash = 0;
		bool operator==(const Key& o) const
		{
			return fbo == o.fbo && ext == o.ext && cf == o.cf && df == o.df && colorCnt == o.colorCnt &&
				ldMask == o.ldMask && stMask == o.stMask && reason == o.reason && psHash == o.psHash;
		}
	};
	struct KeyHash
	{
		size_t operator()(const Key& k) const
		{
			uint64_t h = 1469598103934665603ULL;
			auto mix = [&h](uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
			mix(k.fbo); mix(((uint64_t)k.ext << 32) | k.cf); mix(((uint64_t)k.df << 32) | k.colorCnt);
			mix(((uint64_t)k.ldMask << 32) | k.stMask); mix(((uint64_t)k.reason << 32) | (k.psHash & 0xffffffffu)); mix(k.psHash >> 32);
			return (size_t)h;
		}
	};
	struct Agg
	{
		uint64_t ns = 0;
		uint32_t cnt = 0;
		uint64_t draws = 0;
		uint64_t loadBytes = 0, storeBytes = 0;
	};
	struct State
	{
		std::unordered_map<Key, Agg, KeyHash> m;
		uint32_t bucket = 0, lastFr = 0;
		uint64_t allNs = 0, allCnt = 0;
	};
	inline State& St()
	{
		static State s;
		return s;
	}
	inline void Flush(State& s, uint32_t curFr)
	{
		const uint32_t dfr = std::max<uint32_t>(1, curFr - s.lastFr);
		const double inv = 1.0 / (double)dfr;
		uint64_t selfNs = 0, selfCnt = 0;
		std::vector<std::pair<Key, Agg>> list;
		list.reserve(s.m.size());
		for (const auto& kv : s.m)
		{
			if (kv.first.reason == (uint32_t)WyFboBrkSelfSnap)
			{
				selfNs += kv.second.ns;
				selfCnt += kv.second.cnt;
			}
			else
				list.push_back(kv);
		}
		cemuLog_log(LogType::Force, "[S1K] passTop bucket={} frs={} passMs/f={:.2f} passCnt/f={:.1f} uniq={} selfBrkMs/f={:.2f} selfBrkCnt/f={:.1f}",
			s.bucket, dfr, (double)s.allNs / 1e6 * inv, (double)s.allCnt * inv, (uint32_t)s.m.size(), (double)selfNs / 1e6 * inv, (double)selfCnt * inv);
		std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
		for (size_t i = 0; i < list.size() && i < 10; ++i)
		{
			const Key& k = list[i].first;
			const Agg& a = list[i].second;
			const uint32_t w = k.ext >> 16, h = k.ext & 0xFFFFu;
			cemuLog_log(LogType::Force,
				"[S1K] pass#{} cnt/f={:.1f} ms/f={:.2f} us/p={:.0f} fbo={:016x} size={}x{} fmt={}/{} ps={:016x} draws/f={:.1f} dr/p={:.1f} color={} ldKB/f={:.1f} stKB/f={:.1f} ldMask={:x} stMask={:x} rsn={} selfBrk=0",
				(uint32_t)(i + 1), (double)a.cnt * inv, (double)a.ns / 1e6 * inv, (double)a.ns / 1000.0 / std::max<uint32_t>(1, a.cnt),
				(unsigned long long)k.fbo, w, h, k.cf, k.df, (unsigned long long)k.psHash,
				(double)a.draws * inv, (double)a.draws / (double)std::max<uint32_t>(1, a.cnt),
				k.colorCnt, (double)a.loadBytes / 1024.0 * inv, (double)a.storeBytes / 1024.0 * inv, k.ldMask, k.stMask, k.reason);
		}
		s.bucket++;
		s.lastFr = curFr;
		s.m.clear();
		s.allNs = s.allCnt = 0;
	}
	inline void OnPass(const WyGpuPassMeta& m, uint64_t ns, uint32_t curFr)
	{
		if (!WyR17Probes::S1kEnabled() || !m.valid)
			return;
		State& s = St();
		if (s.lastFr == 0)
			s.lastFr = curFr;
		else if (curFr >= s.lastFr + 300)
			Flush(s, curFr);
		Key k{};
		k.fbo = m.fboFull;
		k.ext = m.ext;
		k.cf = m.cf;
		k.df = m.df;
		k.colorCnt = m.colorCount;
		k.ldMask = m.loadMask;
		k.stMask = m.storeMask;
		k.reason = m.reason;
		k.psHash = m.psHash ? m.psHash : m.domPS;
		Agg& a = s.m[k];
		a.ns += ns;
		a.cnt++;
		a.draws += m.draws;
		a.loadBytes += m.loadBytes;
		a.storeBytes += m.storeBytes;
		s.allNs += ns;
		s.allCnt++;
	}
}


// OE403 V3: standard-Vulkan render target experiment, default off and strictly opt-in.
static std::atomic<bool> s_wyOptMutableRuntimeFailed{ false };
// B-1R: mismatch ban is process-wide, not renderer-instance-local (renderer recreation
// must not re-enable a shadow that already failed a byte comparison in this process).
static std::atomic<bool> s_wyRingShadowProcessBanned{ false };
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
static std::atomic<bool> s_wyRingShadowPoisonDone{ false };
static std::atomic<bool> s_wyRingShadowMissGpuDone{ false };
static std::atomic<bool> s_wyRingShadowMissWrapDone{ false };

static bool WyRingShadowMissClearEnabled()
{
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxshadowmissclear", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WyRingShadowPoisonEnabled()
{
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxshadowpoison", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WyRingShadowAllocFailEnabled()
{
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxshadowallocfail", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WyRingShadowSampleOffEnabled()
{
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxshadowsampleoff", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

// Inject-build only: measure the real sampling memcmp cost (calls / bytes / CPU ns). The timing
// wrapper exists solely in diagnostic builds; production builds compile the plain memcmp below.
static inline int WyRingShadowSampleMemcmpTimed(const void* a, const void* b, size_t n)
{
	const auto l_t0 = std::chrono::steady_clock::now();
	const int l_r = memcmp(a, b, n);
	const auto l_t1 = std::chrono::steady_clock::now();
	performanceMonitor.wyRingShadowSampleMemcmpCalls++;
	performanceMonitor.wyRingShadowSampleMemcmpBytes += n;
	performanceMonitor.wyRingShadowSampleMemcmpNs += (uint64)std::chrono::duration_cast<std::chrono::nanoseconds>(l_t1 - l_t0).count();
	return l_r;
}
#define WY_RING_SHADOW_SAMPLE_MEMCMP(a, b, n) WyRingShadowSampleMemcmpTimed((a), (b), (n))
#else
#define WY_RING_SHADOW_SAMPLE_MEMCMP(a, b, n) memcmp((a), (b), (n))
#endif // ANDWELLU_ENABLE_RING_SHADOW_INJECT

bool WyOptMutableEnabled()
{
	static const bool s_enabled = []() {
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		const bool en = __system_property_get("debug.andwellu.optmutable", p) > 0 && p[0] == '1';
		cemuLog_log(LogType::Force, "OE403: optmutable={} (opt-in debug.andwellu.optmutable=1)", en ? 1u : 0u);
		return en;
#else
		return false;
#endif
	}();
	return s_enabled && !s_wyOptMutableRuntimeFailed.load(std::memory_order_relaxed);
}

void WyOptMutableDisableRuntime()
{
	s_wyOptMutableRuntimeFailed.store(true, std::memory_order_relaxed);
}

// OE395 A3: opt-in diagnostics (debug.andwellu.a3diag=1, default off)
namespace
{
	bool WyA3DiagEnabled()
	{
		static const bool s_enabled = []() {
#if defined(__ANDROID__)
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.a3diag", p) > 0 && p[0] == '1';
#else
			return false;
#endif
		}();
		return s_enabled;
	}

	struct WyA3UploadDiagState
	{
		uint64 calls = 0;
		uint64 totalBytes = 0;
		uint64 ringCalls = 0;
		uint64 ringBytes = 0;
		uint64 ringOpenCalls = 0;
		uint64 ringOpenBytes = 0;
		uint64 ringClosedCalls = 0;
		uint64 ringClosedBytes = 0;
		uint64 doubleCopyCalls = 0;
		uint64 doubleCopyBytes = 0;
	};

	WyA3UploadDiagState g_wyA3UploadDiag;

	void WyA3DiagRingInit(uint32 memoryTypeIndex, const VkMemoryRequirements& req, VkMemoryPropertyFlags requestedProps, VkPhysicalDevice physicalDevice)
	{
		if (!WyA3DiagEnabled())
			return;
		if (memoryTypeIndex >= 32)
		{
			cemuLog_log(LogType::Force, "OE395A3: wyRing memoryType unknown (index={}) typeBits=0x{:x} reqProps=0x{:x}", memoryTypeIndex, (uint64)req.memoryTypeBits, (uint32)requestedProps);
			return;
		}
		VkPhysicalDeviceMemoryProperties memProps{};
		vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
		const VkMemoryType& mt = memProps.memoryTypes[memoryTypeIndex];
		const uint32 heapIndex = mt.heapIndex;
		const bool validHeap = heapIndex < memProps.memoryHeapCount;
		const VkMemoryHeap& heap = validHeap ? memProps.memoryHeaps[heapIndex] : VkMemoryHeap{};
		cemuLog_log(LogType::Force,
			"OE395A3: wyRing memoryType={} propertyFlags=0x{:x} hostVisible={} hostCoherent={} hostCached={} deviceLocal={} heap={} heapFlags=0x{:x} heapSizeMB={:.1f} typeBits=0x{:x} reqProps=0x{:x}",
			memoryTypeIndex, (uint32)mt.propertyFlags,
			(mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? 1 : 0,
			(mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? 1 : 0,
			(mt.propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? 1 : 0,
			(mt.propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? 1 : 0,
			heapIndex, validHeap ? (uint32)heap.flags : 0u, validHeap ? (double)heap.size / (1024.0 * 1024.0) : 0.0,
			(uint64)req.memoryTypeBits, (uint32)requestedProps);
	}

	void WyA3DiagUpload(bool ringWrote, bool passOpen, bool doubleCopy, uint32 bytes)
	{
		if (!WyA3DiagEnabled())
			return;
		WyA3UploadDiagState& d = g_wyA3UploadDiag;
		d.calls++;
		d.totalBytes += bytes;
		if (ringWrote)
		{
			d.ringCalls++;
			d.ringBytes += bytes;
			if (passOpen)
			{
				d.ringOpenCalls++;
				d.ringOpenBytes += bytes;
			}
			else
			{
				d.ringClosedCalls++;
				d.ringClosedBytes += bytes;
			}
		}
		if (doubleCopy)
		{
			d.doubleCopyCalls++;
			d.doubleCopyBytes += bytes;
		}
		if ((d.calls & 4095u) == 0)
		{
			const double totalMB = (double)d.totalBytes / (1024.0 * 1024.0);
			const double ringMB = (double)d.ringBytes / (1024.0 * 1024.0);
			const double closedMB = (double)d.ringClosedBytes / (1024.0 * 1024.0);
			const double dblMB = (double)d.doubleCopyBytes / (1024.0 * 1024.0);
			const double closedPctAll = d.totalBytes ? 100.0 * (double)d.ringClosedBytes / (double)d.totalBytes : 0.0;
			const double closedPctRing = d.ringBytes ? 100.0 * (double)d.ringClosedBytes / (double)d.ringBytes : 0.0;
			cemuLog_log(LogType::Force,
				"OE395A3up: calls={} totalMB={:.2f} ring={}/{}MB ringOpen={}/{}MB ringClosedDouble={}/{}MB doubleCopySame={}/{}MB closedShareAll={:.1f}% closedShareRing={:.1f}%",
				d.calls, totalMB, d.ringCalls, ringMB, d.ringOpenCalls, (double)d.ringOpenBytes / (1024.0 * 1024.0),
				d.ringClosedCalls, closedMB, d.doubleCopyCalls, dblMB, closedPctAll, closedPctRing);
		}
	}
}

extern std::atomic_int g_compiling_pipelines;
// OE375: g_wyRingGenSerial is defined in LatteBufferCache.cpp so non-Vulkan builds link.
extern uint32_t g_wyRingGenSerial;

const  std::vector<const char*> kOptionalDeviceExtensions =
{
	VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME,
	VK_NV_FILL_RECTANGLE_EXTENSION_NAME,
	VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME,
	VK_EXT_FILTER_CUBIC_EXTENSION_NAME, // not supported by any device yet
	VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
	VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
	VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME,
	VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
	VK_KHR_PRESENT_ID_EXTENSION_NAME,
	VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME,
	VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME,
	VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
	VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME,
	VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME,
	VK_EXT_DEVICE_FAULT_EXTENSION_NAME
};

const std::vector<const char*> kRequiredDeviceExtensions =
{
	VK_KHR_SWAPCHAIN_EXTENSION_NAME,
	VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME
}; // Intel doesnt support VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME

VKAPI_ATTR VkBool32 VKAPI_CALL DebugUtilsCallback(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity, VkDebugUtilsMessageTypeFlagsEXT messageTypes, const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData, void* pUserData)
{
#ifdef CEMU_DEBUG_ASSERT

	if (strstr(pCallbackData->pMessage, "consumes input location"))
		return VK_FALSE; // false means we dont care
	if (strstr(pCallbackData->pMessage, "blend"))
		return VK_FALSE; //

	// note: Check if previously used location in VK_EXT_debug_report callback is the same as messageIdNumber under the new extension
	// validation errors which are difficult to fix
	if (pCallbackData->messageIdNumber == 0x6c3b517c || pCallbackData->messageIdNumber == 0xffffffffa6b17cdf || pCallbackData->messageIdNumber == 0xffffffffc406fcb7)
		return VK_FALSE; // its illegal to render to and sample from same texture
	if (pCallbackData->messageIdNumber == 0xffffffffb408bc0b)
		return VK_FALSE; // too many samplers

	if (pCallbackData->messageIdNumber == 0x6bbb14)
		return VK_FALSE; // SPIR-V inconsistency

	if (strstr(pCallbackData->pMessage, "Number of currently valid sampler objects is not less than the maximum allowed"))
		return VK_FALSE;

#endif

	cemuLog_log(LogType::Force, (char*)pCallbackData->pMessage);

	return VK_FALSE;
}

std::vector<VulkanRenderer::DeviceInfo> VulkanRenderer::GetDevices()
{
    if(!vkEnumerateInstanceVersion)
    {
        cemuLog_log(LogType::Force, "Vulkan cant list devices because Vulkan loader failed");
        return {};
    }
	uint32 apiVersion = VK_API_VERSION_1_1;
	if (vkEnumerateInstanceVersion(&apiVersion) != VK_SUCCESS)
	{
		if (VK_API_VERSION_MAJOR(apiVersion) < 1 || VK_API_VERSION_MINOR(apiVersion) < 2)
			apiVersion = VK_API_VERSION_1_1;
	}

	std::vector<DeviceInfo> result;

	std::vector<const char*> requiredExtensions;
	requiredExtensions.clear();
	requiredExtensions.emplace_back(VK_KHR_SURFACE_EXTENSION_NAME);
	#if BOOST_OS_WINDOWS
	requiredExtensions.emplace_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
	#elif BOOST_PLAT_ANDROID
	requiredExtensions.emplace_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
	#elif BOOST_OS_LINUX || BOOST_OS_BSD
	auto backend = WindowSystem::GetWindowInfo().window_main.backend;
	if(backend == WindowSystem::WindowHandleInfo::Backend::X11)
		requiredExtensions.emplace_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
	#ifdef HAS_WAYLAND
	else if (backend == WindowSystem::WindowHandleInfo::Backend::Wayland)
		requiredExtensions.emplace_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
	#endif
	#elif BOOST_OS_MACOS
	requiredExtensions.emplace_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
	#endif

	VkApplicationInfo app_info{};
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = EMULATOR_NAME;
	app_info.applicationVersion = VK_MAKE_VERSION(EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_PATCH);
	app_info.pEngineName = EMULATOR_NAME;
	app_info.engineVersion = app_info.applicationVersion;
	app_info.apiVersion = apiVersion;

	VkInstanceCreateInfo create_info{};
	create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	create_info.pApplicationInfo = &app_info;
	create_info.ppEnabledExtensionNames = requiredExtensions.data();
	create_info.enabledExtensionCount = requiredExtensions.size();
	create_info.ppEnabledLayerNames = nullptr;
	create_info.enabledLayerCount = 0;

	VkInstance instance = nullptr;
	try
	{
		VkResult err;
		if ((err = vkCreateInstance(&create_info, nullptr, &instance)) != VK_SUCCESS)
			throw std::runtime_error(fmt::format("Unable to create a Vulkan instance: {}", err));

		if (!InitializeInstanceVulkan(instance))
			throw std::runtime_error("can't initialize instanced vulkan functions");

		uint32_t device_count = 0;
		vkEnumeratePhysicalDevices(instance, &device_count, nullptr);
		if (device_count == 0)
			throw std::runtime_error("Failed to find a GPU with Vulkan support.");

		// create tmp surface to create a logical device
		auto surface = CreateFramebufferSurface(instance, WindowSystem::GetWindowInfo().window_main);
		std::vector<VkPhysicalDevice> devices(device_count);
		vkEnumeratePhysicalDevices(instance, &device_count, devices.data());
		for (const auto& device : devices)
		{
			if (IsDeviceSuitable(surface, device))
			{
				VkPhysicalDeviceIDProperties physDeviceIDProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
				VkPhysicalDeviceProperties2 physDeviceProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
				physDeviceProps.pNext = &physDeviceIDProps;
				vkGetPhysicalDeviceProperties2(device, &physDeviceProps);

				result.emplace_back(physDeviceProps.properties.deviceName, physDeviceIDProps.deviceUUID);
			}
		}
		vkDestroySurfaceKHR(instance, surface, nullptr);
	}
	catch (...)
	{
	}

	if (instance)
		vkDestroyInstance(instance, nullptr);

	return result;

}

void VulkanRenderer::DetermineVendor()
{
	VkPhysicalDeviceProperties2 properties{};
	VkPhysicalDeviceDriverProperties driverProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	if (m_featureControl.deviceExtensions.driver_properties)
		properties.pNext = &driverProperties;

	vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);
	switch (properties.properties.vendorID)
	{
	case 0x10DE:
		m_vendor = GfxVendor::Nvidia;
		break;
	case 0x8086: // iGPU
		m_vendor = GfxVendor::Intel;
		break;
	case 0x1002:
		m_vendor = GfxVendor::AMD;
		break;
	case 0x106B:
		m_vendor = GfxVendor::Apple;
		break;
	}

	VkDriverId driverId = driverProperties.driverID;

	if(driverId == VK_DRIVER_ID_MESA_RADV || driverId == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA)
		m_vendor = GfxVendor::Mesa;

	cemuLog_log(LogType::Force, "Using GPU: {}", properties.properties.deviceName);

	if (m_featureControl.deviceExtensions.driver_properties)
	{
		cemuLog_log(LogType::Force, "Driver version: {}", driverProperties.driverInfo);

		if(m_vendor == GfxVendor::Nvidia)
		{
			// multithreaded pipelines on nvidia (requires 515 or higher)
			m_featureControl.disableMultithreadedCompilation = (StringHelpers::ToInt(std::string(driverProperties.driverInfo)) < 515);
		}
	}

	else
	{
		cemuLog_log(LogType::Force, "Driver version (as stored in device info): {:08}", properties.properties.driverVersion);

		if(m_vendor == GfxVendor::Nvidia)
		{
			// if the driver does not support the extension,
			// it is assumed the driver is under version 515
			m_featureControl.disableMultithreadedCompilation = true;
		}
	}
}

void VulkanRenderer::GetDeviceFeatures()
{
	/* Get Vulkan features via GetPhysicalDeviceFeatures2 */
	void* prevStruct = nullptr;
	VkPhysicalDeviceCustomBorderColorFeaturesEXT bcf{};
	bcf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
	bcf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
	prevStruct = &bcf;

	VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT pcc{};
	pcc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT;
	pcc.pNext = prevStruct;
	prevStruct = &pcc;

	VkPhysicalDevicePresentIdFeaturesKHR pidf{};
	pidf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
	pidf.pNext = prevStruct;
	prevStruct = &pidf;

	VkPhysicalDevicePresentWaitFeaturesKHR pwf{};
	pwf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
	pwf.pNext = prevStruct;
	prevStruct = &pwf;

	VkPhysicalDevicePipelineRobustnessFeaturesEXT pprf{};
	if (m_featureControl.deviceExtensions.pipeline_robustness)
	{
		pprf.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT;
		pprf.pNext = prevStruct;
		prevStruct = &pprf;
	}

	VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT attachmentFeedbackLoopDynamicStateFeature{};
	if (m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state)
	{
		attachmentFeedbackLoopDynamicStateFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT;
		attachmentFeedbackLoopDynamicStateFeature.pNext = prevStruct;
		prevStruct = &attachmentFeedbackLoopDynamicStateFeature;
	}

	VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT attachmentFeedbackLoopLayoutFeature{};
	if (m_featureControl.deviceExtensions.attachment_feedback_loop_layout)
	{
		attachmentFeedbackLoopLayoutFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT;
		attachmentFeedbackLoopLayoutFeature.pNext = prevStruct;
		prevStruct = &attachmentFeedbackLoopLayoutFeature;
	}

	VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR vertexAttributeDivisorFeature{};
	if (m_featureControl.deviceExtensions.vertex_attribute_divisor)
	{
		vertexAttributeDivisorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR;
		vertexAttributeDivisorFeature.pNext = prevStruct;
		prevStruct = &vertexAttributeDivisorFeature;
	}

	VkPhysicalDeviceFeatures2 physicalDeviceFeatures2{};
	physicalDeviceFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	physicalDeviceFeatures2.pNext = prevStruct;

	vkGetPhysicalDeviceFeatures2(m_physicalDevice, &physicalDeviceFeatures2);

	cemuLog_log(LogType::Force, "Vulkan: present_wait extension: {}", (pwf.presentWait && pidf.presentId) ? "supported" : "unsupported");

	/* Get Vulkan device properties and limits */
	VkPhysicalDeviceFloatControlsPropertiesKHR pfcp{};
	prevStruct = nullptr;
	if (m_featureControl.deviceExtensions.shader_float_controls)
	{
		pfcp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES_KHR;
		pfcp.pNext = prevStruct;
		prevStruct = &pfcp;
	}

	VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR vertexAttributeDivisorProperties{};
	if (m_featureControl.deviceExtensions.vertex_attribute_divisor)
	{
		vertexAttributeDivisorProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR;
		vertexAttributeDivisorProperties.pNext = prevStruct;
		prevStruct = &vertexAttributeDivisorProperties;
	}

	VkPhysicalDeviceProperties2 prop2{};
	prop2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	prop2.pNext = prevStruct;

	vkGetPhysicalDeviceProperties2(m_physicalDevice, &prop2);

	/* Determine which subfeatures we can use */

	m_featureControl.deviceExtensions.pipeline_creation_cache_control = pcc.pipelineCreationCacheControl;
	m_featureControl.deviceExtensions.custom_border_color_without_format = m_featureControl.deviceExtensions.custom_border_color && bcf.customBorderColorWithoutFormat;
	m_featureControl.shaderFloatControls.shaderRoundingModeRTEFloat32 = m_featureControl.deviceExtensions.shader_float_controls && pfcp.shaderRoundingModeRTEFloat32;
	if(!m_featureControl.shaderFloatControls.shaderRoundingModeRTEFloat32)
		cemuLog_log(LogType::Force, "Shader round mode control not available on this device or driver. Some rendering issues might occur.");

	if (!m_featureControl.deviceExtensions.pipeline_creation_cache_control)
	{
		cemuLog_log(LogType::Force, "VK_EXT_pipeline_creation_cache_control not supported. Cannot use asynchronous shader and pipeline compilation");
		// if async shader compilation is enabled show warning message
		if (GetConfig().async_compile)
			LatteOverlay_pushNotification(_tr("Async shader compile is enabled but not supported by the graphics driver\nCemu will use synchronous compilation which can cause additional stutter"), 10000);
	}
	if (!m_featureControl.deviceExtensions.custom_border_color_without_format)
	{
		if (m_featureControl.deviceExtensions.custom_border_color)
		{
			cemuLog_log(LogType::Force, "VK_EXT_custom_border_color is present but only with limited support. Cannot emulate arbitrary border color");
		}
		else
		{
			cemuLog_log(LogType::Force, "VK_EXT_custom_border_color not supported. Cannot emulate arbitrary border color");
		}
	}
	if (!m_featureControl.deviceExtensions.depth_clip_enable)
	{
		cemuLog_log(LogType::Force, "VK_EXT_depth_clip_enable not supported");
	}
	if (m_featureControl.deviceExtensions.pipeline_robustness)
	{
		if ( pprf.pipelineRobustness != VK_TRUE )
			m_featureControl.deviceExtensions.pipeline_robustness = false;
	}
	m_featureControl.deviceExtensions.vertex_attribute_divisor = m_featureControl.deviceExtensions.vertex_attribute_divisor &&
		vertexAttributeDivisorFeature.vertexAttributeInstanceRateDivisor == VK_TRUE &&
		vertexAttributeDivisorProperties.supportsNonZeroFirstInstance == VK_TRUE &&
		vertexAttributeDivisorProperties.maxVertexAttribDivisor >= 0xFFFF;
	const bool l_wyFbExtLayout = m_featureControl.deviceExtensions.attachment_feedback_loop_layout;
	const bool l_wyFbExtDynamic = m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state;
	if (m_featureControl.deviceExtensions.attachment_feedback_loop_layout)
		m_featureControl.deviceExtensions.attachment_feedback_loop_layout = attachmentFeedbackLoopLayoutFeature.attachmentFeedbackLoopLayout == VK_TRUE;
	// OE381w: dynamic_state requires layout feature too; previously a false layout feature could leave dynamic_state true
	if (!m_featureControl.deviceExtensions.attachment_feedback_loop_layout)
		m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state = false;
	else if (m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state)
		m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state = attachmentFeedbackLoopDynamicStateFeature.attachmentFeedbackLoopDynamicState == VK_TRUE;
	cemuLog_log(LogType::Force, "VK_FEEDBACK_LOOP: ext_layout={} feat_layout={} ext_dynamic={} feat_dynamic={} use={}",
		l_wyFbExtLayout, attachmentFeedbackLoopLayoutFeature.attachmentFeedbackLoopLayout,
		l_wyFbExtDynamic, attachmentFeedbackLoopDynamicStateFeature.attachmentFeedbackLoopDynamicState,
		UseAttachmentFeedbackLoop());
	if (!UseAttachmentFeedbackLoop())
		cemuLog_log(LogType::Force, "VK_EXT_attachment_feedback_loop_layout(_dynamic_state) not supported");
	// get limits
	m_featureControl.limits.minUniformBufferOffsetAlignment = std::max(prop2.properties.limits.minUniformBufferOffsetAlignment, (VkDeviceSize)4);
	m_featureControl.limits.nonCoherentAtomSize = std::max(prop2.properties.limits.nonCoherentAtomSize, (VkDeviceSize)4);
	cemuLog_log(LogType::Force, fmt::format("VulkanLimits: UBAlignment {0} nonCoherentAtomSize {1}", prop2.properties.limits.minUniformBufferOffsetAlignment, prop2.properties.limits.nonCoherentAtomSize));
	// calculate used limits
	m_featureControl.limits.calcUniformBufferAlignmentM1 = std::max(m_featureControl.limits.minUniformBufferOffsetAlignment, m_featureControl.limits.nonCoherentAtomSize) - 1;
	m_gpuTsPeriodNs = (double)prop2.properties.limits.timestampPeriod; // OE345b
}

#if BOOST_OS_LINUX
#include <sys/wait.h>
#include "resource/IconsFontAwesome5.h"

int BreathOfTheWildChildProcessMain()
{
	InitializeGlobalVulkan();
	struct sigaction sa{};
	sa.sa_handler = [](int unused) { _exit(1); };

	int ret = sigaction(SIGABRT, &sa, nullptr);

	freopen("/dev/null", "w", stderr);

	setenv("RADV_DEBUG", "llvm", 1);

	VkInstanceCreateInfo create_info{};
	create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	VkInstance instance = VK_NULL_HANDLE;
	if (vkCreateInstance(&create_info, nullptr, &instance) != VK_SUCCESS)
		return 1;
	InitializeInstanceVulkan(instance);

	// this function will abort() when LLVM is absent
	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);

	vkDestroyInstance(instance, nullptr);
	return 0;
}

static void LinuxBreathOfTheWildWorkaround(VkInstance& instance, const VkInstanceCreateInfo* create_info)
{

	// if the user specified either shader backend, do nothing.
	// should parse the flag list but there are currently no other flags containing llvm or aco as a substring
	const char* debugEnvC = getenv("RADV_DEBUG");
	std::string_view debugEnv = debugEnvC != nullptr ? debugEnvC : "";
	if (debugEnv.find("aco") != std::string_view::npos || debugEnv.find("llvm") != std::string_view::npos)
		return;

	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);

	std::vector<VkPhysicalDevice> physicalDevices{count};
	vkEnumeratePhysicalDevices(instance, &count, physicalDevices.data());

	// Find the first AMD device using a RADV driver and store its version
	int version = 0;
	for (auto& i : physicalDevices)
	{
		VkPhysicalDeviceDriverProperties driverProps{};
		driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
		VkPhysicalDeviceProperties2 prop{};
		prop.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		prop.pNext = &driverProps;
		vkGetPhysicalDeviceProperties2(i, &prop);
		if (prop.properties.vendorID != 0x1002 || driverProps.driverID != VK_DRIVER_ID_MESA_RADV)
			continue;

		version = prop.properties.driverVersion;
		break;
	}

	if (version == 0)
		return;


	int major = VK_API_VERSION_MAJOR(version);
	int minor = VK_API_VERSION_MINOR(version);
	int patch = VK_API_VERSION_PATCH(version);

	// If the driver is unaffected skip the workaround.
	// affected drivers:
	// 25.3.0 - 26.0.4
	if ((major <= 25 && minor < 3) || (major == 26 && (minor > 0 || patch >= 5)) || major > 26)
		return;

	// check if running with LLVM would crash because mesa is LLVM-less.
	int childID = fork();
	if (childID == 0) // inside this if statement runs in child
	{
		setenv("CEMU_DETECT_RADV","1", 1);
		execl("/proc/self/exe", "/proc/self/exe", nullptr);
		_exit(2); // exec failed so err on the safe side and signal failure
	}

	int childStatus = 0;
	waitpid(childID,  &childStatus, 0);

	// if the process didn't exit cleanly or failed to determine LLVM status
	if (!WIFEXITED(childStatus) || WEXITSTATUS(childStatus) == 2)
	{
		cemuLog_log(LogType::Force, "BOTW/RADV workaround not applied because detecting LLVM presence failed unexpectedly");
		return;
	}

	if (WEXITSTATUS(childStatus) == 1)
		cemuLog_log(LogType::Force, "BOTW/RADV workaround not applied because mesa was built without LLVM");

	// only continue if the process exits with code zero, which means it didn't crash
	if (WEXITSTATUS(childStatus) != 0)
		return;

	cemuLog_log(LogType::Force, "BOTW/RADV workaround active. Adding \"llvm\" to RADV_DEBUG environment variable");
	if (debugEnv.empty())
	{
		setenv("RADV_DEBUG", "llvm", 1);
	}
	else
	{
		std::string appendedDebugEnv{debugEnv};
		appendedDebugEnv.append(",llvm");
		setenv("RADV_DEBUG", appendedDebugEnv.c_str(), 1);
	}

	// recreate the vulkan instance to update debug setting
	vkDestroyInstance(instance, nullptr);
	VkResult err = vkCreateInstance(create_info, nullptr, &instance);
	// re-check for errors just in case.
	if (err != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Unable to re-create a Vulkan instance after RADV/LLVM workaround: {}", err));
	InitializeInstanceVulkan(instance);

	LatteOverlay_pushNotification(std::string{(const char*)ICON_FA_EXCLAMATION_TRIANGLE} + "RADV_DEBUG=llvm set automatically to avoid crashing due to a driver bug. If possible update mesa to 26.0.5 or newer", 10'000);

}

#endif

VulkanRenderer::VulkanRenderer() : Renderer(RendererAPI::Vulkan)
{
	glslang::InitializeProcess();

	cemuLog_log(LogType::Force, "------- Init Vulkan graphics backend -------");

	const bool useValidationLayer = cemuLog_isLoggingEnabled(LogType::VulkanValidation);
	if (useValidationLayer)
		cemuLog_log(LogType::Force, "Validation layer is enabled");

	VkResult err;

	// build list of layers
	m_layerNames.clear();
	if (useValidationLayer)
		m_layerNames.emplace_back("VK_LAYER_KHRONOS_validation");

	// check available instance extensions
	std::vector<const char*> enabledInstanceExtensions = CheckInstanceExtensionSupport(m_featureControl);

	uint32 apiVersion = VK_API_VERSION_1_1;
	if (vkEnumerateInstanceVersion(&apiVersion) != VK_SUCCESS)
	{
		if (VK_API_VERSION_MAJOR(apiVersion) < 1 || VK_API_VERSION_MINOR(apiVersion) < 2)
			apiVersion = VK_API_VERSION_1_1;
	}

	cemuLog_log(LogType::Force, fmt::format("Vulkan instance version: {}.{}", VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion)));

	VkApplicationInfo app_info{};
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = EMULATOR_NAME;
	app_info.applicationVersion = VK_MAKE_VERSION(EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_PATCH);
	app_info.pEngineName = EMULATOR_NAME;
	app_info.engineVersion = app_info.applicationVersion;
	app_info.apiVersion = apiVersion;

	VkInstanceCreateInfo create_info{};
	create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	create_info.pApplicationInfo = &app_info;
	create_info.ppEnabledExtensionNames = enabledInstanceExtensions.data();
	create_info.enabledExtensionCount = enabledInstanceExtensions.size();
	create_info.ppEnabledLayerNames = m_layerNames.data();
	create_info.enabledLayerCount = m_layerNames.size();

	err = vkCreateInstance(&create_info, nullptr, &m_instance);

	if (err == VK_ERROR_LAYER_NOT_PRESENT) {
		cemuLog_log(LogType::Force, "Failed to enable vulkan validation (VK_LAYER_KHRONOS_validation)");
		create_info.enabledLayerCount = 0;
		err = vkCreateInstance(&create_info, nullptr, &m_instance);
	}

	if (err != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Unable to create a Vulkan instance: {}", err));

	if (!InitializeInstanceVulkan(m_instance))
		throw std::runtime_error("Unable to load instanced Vulkan functions");

	// Workaround for BOTW + RADV. Runes like Magnesis and the camera cause GPU crashes.
#if BOOST_OS_LINUX
	uint64 currentTitleId = CafeSystem::GetForegroundTitleId();
	if (currentTitleId == 0x00050000101c9500 || currentTitleId == 0x00050000101c9400 || currentTitleId == 0x00050000101c9300)
	{
		LinuxBreathOfTheWildWorkaround(m_instance, &create_info);
	}
#endif

	uint32_t device_count = 0;
	vkEnumeratePhysicalDevices(m_instance, &device_count, nullptr);
	if (device_count == 0)
		throw std::runtime_error("Failed to find a GPU with Vulkan support.");

	// create tmp surface to create a logical device
	auto surface = CreateFramebufferSurface(m_instance, WindowSystem::GetWindowInfo().window_main);

	auto& config = GetConfig();
	decltype(config.vk_graphic_device_uuid) zero{};
	const bool has_device_set = config.vk_graphic_device_uuid != zero;

	VkPhysicalDevice fallbackDevice = VK_NULL_HANDLE;
	std::string fallbackDeviceName = "";

	std::vector<VkPhysicalDevice> devices(device_count);
	vkEnumeratePhysicalDevices(m_instance, &device_count, devices.data());
	for (const auto& device : devices)
	{
		if (IsDeviceSuitable(surface, device))
		{
			VkPhysicalDeviceIDProperties physDeviceIDProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
			VkPhysicalDeviceProperties2 physDeviceProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
			physDeviceProps.pNext = &physDeviceIDProps;
			vkGetPhysicalDeviceProperties2(device, &physDeviceProps);

			if (fallbackDevice == VK_NULL_HANDLE)
			{
				fallbackDevice = device;
				fallbackDeviceName = physDeviceProps.properties.deviceName;
			}

			if (has_device_set)
			{
				if (memcmp(config.vk_graphic_device_uuid.data(), physDeviceIDProps.deviceUUID, VK_UUID_SIZE) != 0)
					continue;
			}

			m_physicalDevice = device;
			m_selectedDeviceName = physDeviceProps.properties.deviceName;
			break;
		}
	}

	if (m_physicalDevice == VK_NULL_HANDLE && fallbackDevice != VK_NULL_HANDLE)
	{
		cemuLog_log(LogType::Force, "The selected GPU could not be found or is not suitable. Falling back to first available device instead");
		m_physicalDevice = fallbackDevice;
		m_selectedDeviceName = fallbackDeviceName;
		config.vk_graphic_device_uuid = {}; // resetting device selection
	}
	else if (m_physicalDevice == VK_NULL_HANDLE)
	{
		cemuLog_log(LogType::Force, "No physical GPU could be found with the required extensions and swap chain support.");
		throw std::runtime_error("No physical GPU could be found with the required extensions and swap chain support.");
	}
	if (WyR17Probes::S1kEnabled())
	{
		VkPhysicalDeviceProperties l_s1kProps{};
		vkGetPhysicalDeviceProperties(m_physicalDevice, &l_s1kProps);
		cemuLog_log(LogType::Force, "[S1K] device maxColorAttachments={} maxImageDimension2D={} maxFramebufferLayers={} apiVersion={}.{}.{}",
			l_s1kProps.limits.maxColorAttachments, l_s1kProps.limits.maxImageDimension2D, l_s1kProps.limits.maxFramebufferLayers,
			VK_VERSION_MAJOR(l_s1kProps.apiVersion), VK_VERSION_MINOR(l_s1kProps.apiVersion), VK_VERSION_PATCH(l_s1kProps.apiVersion));
	}

	CheckDeviceExtensionSupport(m_physicalDevice, m_featureControl); // todo - merge this with GetDeviceFeatures and separate from IsDeviceSuitable?

	DetermineVendor();
	GetDeviceFeatures();

	// init memory manager
	memoryManager.reset(new VKRMemoryManager(this));

	try
	{
		VkPhysicalDeviceIDProperties physDeviceIDProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
		VkPhysicalDeviceProperties2 physDeviceProps = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
		physDeviceProps.pNext = &physDeviceIDProps;
		vkGetPhysicalDeviceProperties2(m_physicalDevice, &physDeviceProps);

		#if BOOST_OS_WINDOWS
		m_dxgi_wrapper = std::make_unique<DXGIWrapper>(physDeviceIDProps.deviceLUID);
		#endif
	}
	catch (const std::exception& ex)
	{
		cemuLog_log(LogType::Force, "can't create dxgi wrapper: {}", ex.what());
	}

	// create logical device
	m_indices = FindQueueFamilies(surface, m_physicalDevice);
	std::set<int> uniqueQueueFamilies = { m_indices.graphicsFamily, m_indices.presentFamily };
	std::vector<VkDeviceQueueCreateInfo> queueCreateInfos = CreateQueueCreateInfos(uniqueQueueFamilies);
	VkPhysicalDeviceFeatures deviceFeatures = {};
	VkPhysicalDeviceFeatures2 deviceFeatures2 = {};
	deviceFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	vkGetPhysicalDeviceFeatures2(m_physicalDevice, &deviceFeatures2);

	deviceFeatures.independentBlend = VK_TRUE;
	deviceFeatures.samplerAnisotropy = deviceFeatures2.features.samplerAnisotropy;
	deviceFeatures.imageCubeArray = VK_TRUE;
	//moltenVK supports logicOp via private api
	deviceFeatures.logicOp = deviceFeatures2.features.logicOp;
	if (!deviceFeatures.logicOp) {
		cemuLog_log(LogType::Force, "LogicOp not supported by the driver, some rendering issues might occur");
#if BOOST_OS_MACOS
		cemuLog_log(LogType::Force, "Install the privateapi variant of MoltenVK to get logicOp support on macOS");
#endif
	}
	deviceFeatures.geometryShader = deviceFeatures2.features.geometryShader;
	deviceFeatures.occlusionQueryPrecise = deviceFeatures2.features.occlusionQueryPrecise;
	deviceFeatures.depthClamp = deviceFeatures2.features.depthClamp;
	deviceFeatures.depthBiasClamp = VK_TRUE;

	if (m_featureControl.deviceExtensions.pipeline_robustness)
	{
		deviceFeatures.robustBufferAccess = VK_FALSE;
	}
	else
	{
		cemuLog_log(LogType::Force, "VK_EXT_pipeline_robustness not supported. Falling back to robustBufferAccess");
		deviceFeatures.robustBufferAccess = VK_TRUE;
	}

	deviceFeatures.vertexPipelineStoresAndAtomics = deviceFeatures2.features.vertexPipelineStoresAndAtomics;
	if (!deviceFeatures.vertexPipelineStoresAndAtomics)
		cemuLog_log(LogType::Force, "vertexPipelineStoresAndAtomics not supported by the driver. Games which use the streamout feature will not render correctly");

	void* deviceExtensionFeatures = nullptr;

	// enable VK_EXT_pipeline_creation_cache_control
	VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cacheControlFeature{};
	if (m_featureControl.deviceExtensions.pipeline_creation_cache_control)
	{
		cacheControlFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT;
		cacheControlFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &cacheControlFeature;
		cacheControlFeature.pipelineCreationCacheControl = VK_TRUE;
	}
	// enable VK_EXT_custom_border_color
	VkPhysicalDeviceCustomBorderColorFeaturesEXT customBorderColorFeature{};
	if (m_featureControl.deviceExtensions.custom_border_color_without_format)
	{
		customBorderColorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
		customBorderColorFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &customBorderColorFeature;
		customBorderColorFeature.customBorderColors = VK_TRUE;
		customBorderColorFeature.customBorderColorWithoutFormat = VK_TRUE;
	}
	// enable VK_KHR_present_id
	VkPhysicalDevicePresentIdFeaturesKHR presentIdFeature{};
	if(m_featureControl.deviceExtensions.present_wait)
	{
		presentIdFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
		presentIdFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &presentIdFeature;
		presentIdFeature.presentId = VK_TRUE;
	}
	// enable VK_KHR_present_wait
	VkPhysicalDevicePresentWaitFeaturesKHR presentWaitFeature{};
	if(m_featureControl.deviceExtensions.present_wait)
	{
		presentWaitFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR;
		presentWaitFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &presentWaitFeature;
		presentWaitFeature.presentWait = VK_TRUE;
	}
	// enable VK_EXT_pipeline_robustness
	VkPhysicalDevicePipelineRobustnessFeaturesEXT pipelineRobustnessFeature{};
	if (m_featureControl.deviceExtensions.pipeline_robustness)
	{
		pipelineRobustnessFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT;
		pipelineRobustnessFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &pipelineRobustnessFeature;
		pipelineRobustnessFeature.pipelineRobustness = VK_TRUE;
	}
	// enable attachment feedback loop layout + dynamic state if both are supported
	VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT attachmentFeedbackLoopLayoutFeature{};
	VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT attachmentFeedbackLoopDynamicStateFeature{};
	if (UseAttachmentFeedbackLoop())
	{
		attachmentFeedbackLoopLayoutFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT;
		attachmentFeedbackLoopLayoutFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &attachmentFeedbackLoopLayoutFeature;
		attachmentFeedbackLoopLayoutFeature.attachmentFeedbackLoopLayout = VK_TRUE;

		attachmentFeedbackLoopDynamicStateFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT;
		attachmentFeedbackLoopDynamicStateFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &attachmentFeedbackLoopDynamicStateFeature;
		attachmentFeedbackLoopDynamicStateFeature.attachmentFeedbackLoopDynamicState = VK_TRUE;
	}

	// enable VK_KHR_vertex_attribute_divisor
	VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR vertexAttributeDivisorFeature{};
	if (m_featureControl.deviceExtensions.vertex_attribute_divisor)
	{
		vertexAttributeDivisorFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR;
		vertexAttributeDivisorFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &vertexAttributeDivisorFeature;
		vertexAttributeDivisorFeature.vertexAttributeInstanceRateDivisor = VK_TRUE;
	}

	// OE349o61: enable the dynamicRendering feature
	VkPhysicalDeviceDynamicRenderingFeatures dynRenderingFeature{};
	if (m_featureControl.deviceExtensions.dynamic_rendering)
	{
		dynRenderingFeature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR;
		dynRenderingFeature.pNext = deviceExtensionFeatures;
		deviceExtensionFeatures = &dynRenderingFeature;
		dynRenderingFeature.dynamicRendering = VK_TRUE;
	}

	// S1e featx: opt-in enable of advertised ROAA / separateDepthStencilLayouts / shader_tile_image.
	// Default off; only chain structs whose extension is advertised and whose feature bits are reported supported.
	bool l_featx = false;
#ifdef __ANDROID__
	{
		char l_fx[8] = {};
		l_featx = __system_property_get("debug.andwellu.featx", l_fx) > 0 && l_fx[0] == '1';
	}
#endif
	bool l_hasRoaExt = false, l_hasRoaArm = false, l_hasTile = false, l_hasSepExt = false;
	bool l_fxRoaC = false, l_fxRoaD = false, l_fxRoaS = false;
	bool l_fxTileC = false, l_fxTileD = false, l_fxTileS = false;
	bool l_fxSep = false;
	VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT l_fxRoa{};
	VkPhysicalDeviceShaderTileImageFeaturesEXT l_fxTile{};
	VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures l_fxSepFeat{};
	if (l_featx)
	{
		uint32_t l_ec = 0;
		vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &l_ec, nullptr);
		std::vector<VkExtensionProperties> l_ep(l_ec);
		if (l_ec > 0)
			vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &l_ec, l_ep.data());
		for (const auto& e : l_ep)
		{
			if (!strcmp(e.extensionName, "VK_EXT_rasterization_order_attachment_access")) l_hasRoaExt = true;
			else if (!strcmp(e.extensionName, "VK_ARM_rasterization_order_attachment_access")) l_hasRoaArm = true;
			else if (!strcmp(e.extensionName, "VK_EXT_shader_tile_image")) l_hasTile = true;
			else if (!strcmp(e.extensionName, "VK_KHR_separate_depth_stencil_layouts")) l_hasSepExt = true;
		}
		VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT l_qRoa{};
		l_qRoa.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT;
		VkPhysicalDeviceShaderTileImageFeaturesEXT l_qTile{};
		l_qTile.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TILE_IMAGE_FEATURES_EXT;
		VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures l_qSep{};
		l_qSep.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES;
		void* l_qnext = nullptr;
		if (l_hasSepExt) { l_qSep.pNext = l_qnext; l_qnext = &l_qSep; }
		if (l_hasRoaExt || l_hasRoaArm) { l_qRoa.pNext = l_qnext; l_qnext = &l_qRoa; }
		if (l_hasTile) { l_qTile.pNext = l_qnext; l_qnext = &l_qTile; }
		VkPhysicalDeviceFeatures2 l_f2{};
		l_f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
		l_f2.pNext = l_qnext;
		vkGetPhysicalDeviceFeatures2(m_physicalDevice, &l_f2);
		if (l_hasRoaExt || l_hasRoaArm)
		{
			l_fxRoaC = l_qRoa.rasterizationOrderColorAttachmentAccess != 0;
			l_fxRoaD = l_qRoa.rasterizationOrderDepthAttachmentAccess != 0;
			l_fxRoaS = l_qRoa.rasterizationOrderStencilAttachmentAccess != 0;
		}
		if (l_hasTile)
		{
			l_fxTileC = l_qTile.shaderTileImageColorReadAccess != 0;
			l_fxTileD = l_qTile.shaderTileImageDepthReadAccess != 0;
			l_fxTileS = l_qTile.shaderTileImageStencilReadAccess != 0;
		}
		if (l_hasSepExt)
			l_fxSep = l_qSep.separateDepthStencilLayouts != 0;
		if (l_fxRoaC || l_fxRoaD || l_fxRoaS)
		{
			l_fxRoa.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT;
			l_fxRoa.pNext = deviceExtensionFeatures;
			deviceExtensionFeatures = &l_fxRoa;
			l_fxRoa.rasterizationOrderColorAttachmentAccess = l_fxRoaC ? VK_TRUE : VK_FALSE;
			l_fxRoa.rasterizationOrderDepthAttachmentAccess = l_fxRoaD ? VK_TRUE : VK_FALSE;
			l_fxRoa.rasterizationOrderStencilAttachmentAccess = l_fxRoaS ? VK_TRUE : VK_FALSE;
			if (l_hasRoaExt)
				m_featureControl.deviceExtensions.wy_featx_roaa_ext = true;
			else if (l_hasRoaArm)
				m_featureControl.deviceExtensions.wy_featx_roaa_arm = true;
		}
		if (l_fxTileC || l_fxTileD || l_fxTileS)
		{
			l_fxTile.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TILE_IMAGE_FEATURES_EXT;
			l_fxTile.pNext = deviceExtensionFeatures;
			deviceExtensionFeatures = &l_fxTile;
			l_fxTile.shaderTileImageColorReadAccess = l_fxTileC ? VK_TRUE : VK_FALSE;
			l_fxTile.shaderTileImageDepthReadAccess = l_fxTileD ? VK_TRUE : VK_FALSE;
			l_fxTile.shaderTileImageStencilReadAccess = l_fxTileS ? VK_TRUE : VK_FALSE;
			m_featureControl.deviceExtensions.wy_featx_tile_image = true;
		}
		if (l_fxSep)
		{
			l_fxSepFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES;
			l_fxSepFeat.pNext = deviceExtensionFeatures;
			deviceExtensionFeatures = &l_fxSepFeat;
			l_fxSepFeat.separateDepthStencilLayouts = VK_TRUE;
			m_featureControl.deviceExtensions.wy_featx_sep_ds = true;
		}
	}
	cemuLog_log(LogType::Force, "[S1E] featx={} adv(roaaExt={} roaaArm={} tile={} sepDS={}) sup(roaaC={} roaaD={} roaaS={} tileC={} tileD={} tileS={} sepDS={}) req(roaaExt={} roaaArm={} tile={} sepDS={})",
		l_featx ? 1 : 0, l_hasRoaExt ? 1 : 0, l_hasRoaArm ? 1 : 0, l_hasTile ? 1 : 0, l_hasSepExt ? 1 : 0,
		l_fxRoaC ? 1 : 0, l_fxRoaD ? 1 : 0, l_fxRoaS ? 1 : 0, l_fxTileC ? 1 : 0, l_fxTileD ? 1 : 0, l_fxTileS ? 1 : 0, l_fxSep ? 1 : 0,
		m_featureControl.deviceExtensions.wy_featx_roaa_ext ? 1 : 0, m_featureControl.deviceExtensions.wy_featx_roaa_arm ? 1 : 0,
		m_featureControl.deviceExtensions.wy_featx_tile_image ? 1 : 0, m_featureControl.deviceExtensions.wy_featx_sep_ds ? 1 : 0);

	std::vector<const char*> used_extensions;
	VkDeviceCreateInfo createInfo = CreateDeviceCreateInfo(queueCreateInfos, deviceFeatures, deviceExtensionFeatures, used_extensions);

	VkResult result = vkCreateDevice(m_physicalDevice, &createInfo, nullptr, &m_logicalDevice);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Vulkan: Unable to create a logical device. Error {}", (sint32)result);
		throw std::runtime_error(fmt::format("Unable to create a logical device: {}", result));
	}

	InitializeDeviceVulkan(m_logicalDevice);

	vkGetDeviceQueue(m_logicalDevice, m_indices.graphicsFamily, 0, &m_graphicsQueue);
	vkGetDeviceQueue(m_logicalDevice, m_indices.graphicsFamily, 0, &m_presentQueue);

	vkDestroySurfaceKHR(m_instance, surface, nullptr);

	if (useValidationLayer && m_featureControl.instanceExtensions.debug_utils)
	{
		PFN_vkCreateDebugUtilsMessengerEXT vkCreateDebugUtilsMessengerEXT = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(m_instance, "vkCreateDebugUtilsMessengerEXT"));

		VkDebugUtilsMessengerCreateInfoEXT debugCallback{};
		debugCallback.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
		debugCallback.pNext = nullptr;
		debugCallback.flags = 0;
		debugCallback.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT;
		debugCallback.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
		debugCallback.pfnUserCallback = &DebugUtilsCallback;

		vkCreateDebugUtilsMessengerEXT(m_instance, &debugCallback, nullptr, &m_debugCallback);

		cemuLog_log(LogType::Force, "Debug: Vulkan validation layer enabled, vkCreateDebugUtilsMessengerEXT will be used to log validation errors");
	}

	if (this->IsTracingToolEnabled())
		cemuLog_log(LogType::Force, "Debug: Tracing tool detected, will recompile all shaders with debug info enabled. This disables the SPIR-V cache.");
	if (this->IsDebugMarkersEnabled())
		cemuLog_log(LogType::Force, "Debug: Detected tool capable of using debug markers, will use vkDebugMarkerSetObjectNameEXT to identify Vulkan objects");

	// set initial viewport and scissor box size
	m_state.currentViewport.width = 4;
	m_state.currentViewport.height = 4;
	m_state.currentScissorRect.extent.width = 4;
	m_state.currentScissorRect.extent.height = 4;

	QueryMemoryInfo();
	QueryAvailableFormats();
	CreateCommandPool();
	CreateCommandBuffers();
	CreateDescriptorPool();
	swapchain_createDescriptorSetLayout();

	// extension info
	cemuLog_log(LogType::Force, "VK_KHR_dynamic_rendering: {}", m_featureControl.deviceExtensions.dynamic_rendering?"supported":"not supported");
	cemuLog_log(LogType::Force, "VK_LOAD_STORE_OP_NONE: khr={} ext={} use={}",
		m_featureControl.deviceExtensions.load_store_op_none_khr ? 1 : 0,
		m_featureControl.deviceExtensions.load_store_op_none_ext ? 1 : 0,
		m_featureControl.deviceExtensions.load_store_op_none ? 1 : 0);
	{ extern uint32_t g_wyDynRender; g_wyDynRender = m_featureControl.deviceExtensions.dynamic_rendering ? 1u : 0u; } // OE349o62

	void* bufferPtr;
	// init ringbuffer for uniform vars
	m_uniformVarBufferMemoryIsCoherent = false;
	if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true;
	else if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true; // unified memory
	else if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true;
	else if (memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory))
		m_uniformVarBufferMemoryIsCoherent = true;
	else
	{
		memoryManager->CreateBuffer(UNIFORMVAR_RINGBUFFER_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, m_uniformVarBuffer, m_uniformVarBufferMemory);
	}

	if (!m_uniformVarBufferMemoryIsCoherent)
		cemuLog_log(LogType::Force, "[Vulkan-Info] Using non-coherent memory for uniform data");
	bufferPtr = nullptr;
	vkMapMemory(m_logicalDevice, m_uniformVarBufferMemory, 0, VK_WHOLE_SIZE, 0, &bufferPtr);
	m_uniformVarBufferPtr = (uint8*)bufferPtr;

	// texture readback buffer
	if (!memoryManager->CreateBuffer(TEXTURE_READBACK_SIZE, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_textureReadbackBuffer, m_textureReadbackBufferMemory))
	{
		memoryManager->CreateBuffer(TEXTURE_READBACK_SIZE, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_textureReadbackBuffer, m_textureReadbackBufferMemory);
	}
	bufferPtr = nullptr;
	vkMapMemory(m_logicalDevice, m_textureReadbackBufferMemory, 0, VK_WHOLE_SIZE, 0, &bufferPtr);
	m_textureReadbackBufferPtr = (uint8*)bufferPtr;

	// transform feedback ringbuffer
	VkBufferUsageFlags xfbRingBufferUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	memoryManager->CreateBuffer(LatteStreamout_GetRingBufferSize(), xfbRingBufferUsage, 0, m_xfbRingBuffer, m_xfbRingBufferMemory);

	// occlusion query result buffer
	if (!memoryManager->CreateBuffer(OCCLUSION_QUERY_POOL_SIZE * sizeof(uint64), VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_occlusionQueries.bufferQueryResults, m_occlusionQueries.memoryQueryResults))
	{
		memoryManager->CreateBuffer(OCCLUSION_QUERY_POOL_SIZE * sizeof(uint64), VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_occlusionQueries.bufferQueryResults, m_occlusionQueries.memoryQueryResults);
	}
	bufferPtr = nullptr;
	vkMapMemory(m_logicalDevice, m_occlusionQueries.memoryQueryResults, 0, VK_WHOLE_SIZE, 0, &bufferPtr);
	m_occlusionQueries.ptrQueryResults = (uint64*)bufferPtr;

	for (sint32 i = 0; i < OCCLUSION_QUERY_POOL_SIZE; i++)
		m_occlusionQueries.list_availableQueryIndices.emplace_back(i);

	// start compilation threads
	RendererShaderVk::Init(); // shaders
	PipelineCompiler::CompileThreadPool_Start(); // pipelines
}

VulkanRenderer::~VulkanRenderer()
{
	SubmitCommandBuffer();
	WaitDeviceIdle();
	WaitCommandBufferFinished(GetCurrentCommandBufferId());
	wyD720Shutdown(); // OE382: device is idle; destroy depth-shadow snapshots before memory/device teardown
	// shut down pipeline save thread
	m_destructionRequested = true;
	m_pipeline_cache_semaphore.notify();
	m_pipeline_cache_save_thread.join();

	vkDestroyPipelineCache(m_logicalDevice, m_pipeline_cache, nullptr);

	if(!m_backbufferBlitDescriptorSetCache.empty())
	{
		std::vector<VkDescriptorSet> freeVector;
		freeVector.reserve(m_backbufferBlitDescriptorSetCache.size());
		std::transform(m_backbufferBlitDescriptorSetCache.begin(), m_backbufferBlitDescriptorSetCache.end(), std::back_inserter(freeVector), [](auto& i) {
		  return i.second;
		});
		for (auto l_ds : freeVector)
			G2B::DsFree((uint64_t)(uintptr_t)l_ds, 1);
		vkFreeDescriptorSets(m_logicalDevice, m_descriptorPool, freeVector.size(), freeVector.data());
	}

	// AndWellU: drain deferred descriptor-set frees and destructible objects while the pool is
	// still alive (the tail loop after pool destruction would free sets into a dead pool).
	while (!m_destructionQueue.empty() || !m_wyDeferredDescriptorSetFree.empty())
		ProcessDestructionQueue();
	wySubpassPpShutdown();

	G2B::DsPoolDestroy((uint64_t)(uintptr_t)m_descriptorPool);
	vkDestroyDescriptorPool(m_logicalDevice, m_descriptorPool, nullptr);

	for(auto& i : m_backbufferBlitPipelineCache)
	{
		vkDestroyPipeline(m_logicalDevice, i.second, nullptr);
	}
	m_backbufferBlitPipelineCache = {};

	if(m_occlusionQueries.queryPool != VK_NULL_HANDLE)
		vkDestroyQueryPool(m_logicalDevice, m_occlusionQueries.queryPool, nullptr);

	vkDestroyDescriptorSetLayout(m_logicalDevice, m_swapchainDescriptorSetLayout, nullptr);

	// shut down imgui
	ImGui_ImplVulkan_Shutdown();

	// delete null objects
	DeleteNullObjects();

	// delete buffers
	memoryManager->DeleteBuffer(m_uniformVarBuffer, m_uniformVarBufferMemory);
	memoryManager->DeleteBuffer(m_textureReadbackBuffer, m_textureReadbackBufferMemory);
	memoryManager->DeleteBuffer(m_xfbRingBuffer, m_xfbRingBufferMemory);
	memoryManager->DeleteBuffer(m_occlusionQueries.bufferQueryResults, m_occlusionQueries.memoryQueryResults);
	wyRingShutdown(); // OE349o66
	wyDcTransferShutdown(); // OE377
	memoryManager->DeleteBuffer(m_bufferCache, m_bufferCacheMemory);

	m_padSwapchainInfo = nullptr;
	m_mainSwapchainInfo = nullptr;

	// clean up resources used for surface copy
	surfaceCopy_cleanup();

	// clean up default shaders
	delete defaultShaders.copySurface_vs;
	defaultShaders.copySurface_vs = nullptr;
	delete defaultShaders.copySurface_psColor2Depth;
	defaultShaders.copySurface_psColor2Depth = nullptr;
	delete defaultShaders.copySurface_psDepth2Color;
	defaultShaders.copySurface_psDepth2Color = nullptr;

	// destroy misc
	for (auto& it : m_cmdBufferFences)
	{
		vkDestroyFence(m_logicalDevice, it, nullptr);
		it = VK_NULL_HANDLE;
	}

	for(auto& sem : m_commandBufferSemaphores)
	{
		vkDestroySemaphore(m_logicalDevice, sem, nullptr);
		sem = VK_NULL_HANDLE;
	}

	if (m_pipelineLayout != VK_NULL_HANDLE)
		vkDestroyPipelineLayout(m_logicalDevice, m_pipelineLayout, nullptr);

	if (m_commandPool != VK_NULL_HANDLE)
		vkDestroyCommandPool(m_logicalDevice, m_commandPool, nullptr);

	// C1: destroy per-slot command pools (CBs are owned and freed by their pools)
	for (VkCommandPool p : m_commandPools)
		if (p != VK_NULL_HANDLE)
			vkDestroyCommandPool(m_logicalDevice, p, nullptr);
	m_commandPools.clear();

	VKRObjectSampler::DestroyCache();

	// destroy debug callback
	if (m_debugCallback)
	{
		PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(m_instance, "vkDestroyDebugUtilsMessengerEXT"));
		vkDestroyDebugUtilsMessengerEXT(m_instance, m_debugCallback, nullptr);
	}

	while(!m_destructionQueue.empty())
		ProcessDestructionQueue();

	// destroy memory manager
	memoryManager.reset();
	delete[] m_bchPageFrame;
	m_bchPageFrame = nullptr;

	// destroy instance, devices
	if (m_instance != VK_NULL_HANDLE)
	{
		if (m_logicalDevice != VK_NULL_HANDLE)
		{
			// Guarantee the background spare-chunk pool worker is stopped and joined before vkDestroyDevice,
			// even if no VkTextureChunkedHeap existed to trigger shutdown in its destructor.
			WySpareChunkPool_Shutdown(m_logicalDevice);
			vkDestroyDevice(m_logicalDevice, nullptr);
		}

		vkDestroyInstance(m_instance, nullptr);
	}

	// crashes?
	//glslang::FinalizeProcess();
}

VulkanRenderer* VulkanRenderer::GetInstance()
{
	cemu_assert_debug(g_renderer->GetType() == RendererAPI::Vulkan);
	return static_cast<VulkanRenderer*>(g_renderer.get());
}

void VulkanRenderer::InitializeSurface(const Vector2i& size, bool mainWindow)
{
	if (mainWindow)
	{
		m_mainSwapchainInfo = std::make_unique<SwapchainInfoVk>(mainWindow, size);
		m_mainSwapchainInfo->Create();
	}
	else
	{
		m_padSwapchainInfo = std::make_unique<SwapchainInfoVk>(mainWindow, size);
		// todo: figure out a way to exclusively create swapchain on main LatteThread
		m_padSwapchainInfo->Create();
	}
}

const std::unique_ptr<SwapchainInfoVk>& VulkanRenderer::GetChainInfoPtr(bool mainWindow) const
{
	return mainWindow ? m_mainSwapchainInfo : m_padSwapchainInfo;
}

SwapchainInfoVk& VulkanRenderer::GetChainInfo(bool mainWindow) const
{
	return *GetChainInfoPtr(mainWindow);
}

#if BOOST_PLAT_ANDROID
static std::atomic_bool s_padPresentationVisible{true};

void VulkanRenderer::SetPadPresentationVisible(bool visible)
{
	s_padPresentationVisible.store(visible, std::memory_order_relaxed);
}
#endif

void VulkanRenderer::StopUsingPadAndWait()
{
#if BOOST_PLAT_ANDROID
	if (!m_padSwapchainInfo)
		return;
#endif
	m_destroyPadSwapchainNextAcquire.test_and_set();
	m_destroyPadSwapchainNextAcquire.wait(true);
}

bool VulkanRenderer::IsPadWindowActive()
{
#if BOOST_PLAT_ANDROID
	if (!s_padPresentationVisible.load(std::memory_order_relaxed))
		return false;
#endif
	return IsSwapchainInfoValid(false);
}

void VulkanRenderer::HandleScreenshotRequest(LatteTextureView* texView, bool padView)
{
	if (!m_screenshot_requested && m_screenshot_state == ScreenshotState::None)
		return;
	wyEndSwapchainPassIfOpen();

	if (IsSwapchainInfoValid(false))
	{
		// we already took a pad view screenshow and want a main window screenshot
		if (m_screenshot_state == ScreenshotState::Main && padView)
			return;

		if (m_screenshot_state == ScreenshotState::Pad && !padView)
			return;

		// remember which screenshot is left to take
		if (m_screenshot_state == ScreenshotState::None)
			m_screenshot_state = padView ? ScreenshotState::Main : ScreenshotState::Pad;
		else
			m_screenshot_state = ScreenshotState::None;
	}
	else
		m_screenshot_state = ScreenshotState::None;

	auto texViewVk = (LatteTextureViewVk*)texView;
	auto baseImageTex = texViewVk->GetBaseImage();

	auto textureVk = baseImageTex->GetImageObj();
	textureVk->flagForCurrentCommandBuffer();

	auto dumpImage = textureVk->m_image;
	auto baseImage = dumpImage;

	int width, height;
	baseImageTex->GetEffectiveSize(width, height, 0);

	VkImage image = nullptr;
	VkDeviceMemory imageMemory = nullptr;

	if (texViewVk->firstMip != 0)
	{
		cemuLog_log(LogType::Force, "Failed to capture screenshot: capturing non-zero mip is not supported");
		return;
	}

	auto format = baseImageTex->GetFormat();
	if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R8G8B8A8_SRGB && format != VK_FORMAT_R8G8B8_UNORM && format != VK_FORMAT_R8G8B8_SNORM)
	{
		VkFormatProperties formatProps;
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, format, &formatProps);
		bool supportsBlit = (formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;

		const bool dstUsesSRGB = (!padView && LatteGPUState.tvBufferUsesSRGB) || (padView && LatteGPUState.drcBufferUsesSRGB);
		const auto blitFormat = dstUsesSRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;

		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, blitFormat, &formatProps);
		supportsBlit &= (formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;

		if (!supportsBlit)
		{
			cemuLog_log(LogType::Force, "Screenshot failed: Framebuffer is not in RGB8 format and blitting is unsupported");
			return;
		}

		// convert texture using blitting
		VkImageCreateInfo imageInfo{};
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.format = blitFormat;
		imageInfo.extent = {(uint32)width, (uint32)height, 1};
		imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
		imageInfo.arrayLayers = 1;
		imageInfo.mipLevels = 1;
		imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;

		if (vkCreateImage(m_logicalDevice, &imageInfo, nullptr, &image) != VK_SUCCESS)
			return;

		VkMemoryRequirements memRequirements;
		vkGetImageMemoryRequirements(m_logicalDevice, image, &memRequirements);

		VkMemoryAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = memRequirements.size;
		uint32 memIndex;
		bool foundMemory = memoryManager->FindMemoryType(memRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memIndex);
		if (!foundMemory)
		{
			vkDestroyImage(m_logicalDevice, image, nullptr);
			cemuLog_log(LogType::Force, "Screenshot request failed due to incompatible vulkan memory types.");
			return;
		}
		allocInfo.memoryTypeIndex = memIndex;

		if (vkAllocateMemory(m_logicalDevice, &allocInfo, nullptr, &imageMemory) != VK_SUCCESS)
		{
			vkDestroyImage(m_logicalDevice, image, nullptr);
			cemuLog_log(LogType::Force, "Screenshot request failed due to failed memory allocation.");
			return;
		}

		vkBindImageMemory(m_logicalDevice, image, imageMemory, 0);

		// prepare dst image for blitting
		{
			VkImageSubresourceRange range;
			range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			range.baseMipLevel = 0;
			range.levelCount = 1;
			range.baseArrayLayer = 0;
			range.layerCount = 1;
			// TRANSFER_READ is here only to silence validation as srcStageMask = 0 is only supported when using synchronization2
			barrier_image<TRANSFER_READ, TRANSFER_WRITE>(image, range, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		}
		// prepare src image for blitting
		{
			VkImageSubresourceLayers range;
			range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			range.mipLevel = 0;
			range.baseArrayLayer = texViewVk->firstSlice;
			range.layerCount = 1;
			barrier_image<IMAGE_WRITE | TRANSFER_WRITE, SYNC_OP::TRANSFER_READ>(baseImageTex, range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		}

		VkOffset3D blitSize{width, height, 1};
		VkImageBlit imageBlitRegion{};
		imageBlitRegion.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imageBlitRegion.srcSubresource.mipLevel = 0;
		imageBlitRegion.srcSubresource.baseArrayLayer = texViewVk->firstSlice;
		imageBlitRegion.srcSubresource.layerCount = 1;
		imageBlitRegion.srcOffsets[1] = blitSize;

		imageBlitRegion.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		imageBlitRegion.dstSubresource.mipLevel = 0;
		imageBlitRegion.dstSubresource.baseArrayLayer = 0;
		imageBlitRegion.dstSubresource.layerCount = 1;
		imageBlitRegion.dstOffsets[1] = blitSize;

		// Issue the blit command
		vkCmdBlitImage(m_state.currentCommandBuffer, dumpImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &imageBlitRegion, VK_FILTER_NEAREST);

		// dest image to general layout
		{
			VkImageSubresourceRange range;
			range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			range.baseMipLevel = 0;
			range.levelCount = 1;
			range.baseArrayLayer = 0;
			range.layerCount = 1;
			barrier_image<TRANSFER_WRITE, TRANSFER_READ>(image, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
		}
		// transition image back
		{
			VkImageSubresourceLayers range;
			range.aspectMask = baseImageTex->GetImageAspect();
			range.mipLevel = 0;
			range.baseArrayLayer = texViewVk->firstSlice;
			range.layerCount = 1;
			barrier_image<TRANSFER_READ, TRANSFER_WRITE | IMAGE_WRITE>(baseImageTex, range, baseImageTex->GetDefaultLayout());
		}

		format = VK_FORMAT_R8G8B8A8_UNORM;
		dumpImage = image;
	}

	uint32 size;
	switch (format)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
		size = 4 * width * height;
		break;
	case VK_FORMAT_R8G8B8_UNORM:
	case VK_FORMAT_R8G8B8_SRGB:
		size = 3 * width * height;
		break;
	default:
		size = 0;
	}

	if (size == 0)
	{
		cemu_assert_debug(false);
		return;
	}

	VkBufferImageCopy region{};
	region.bufferOffset = 0;
	region.bufferRowLength = width;
	region.bufferImageHeight = height;

	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.baseArrayLayer = 0;
	region.imageSubresource.layerCount = 1;
	region.imageSubresource.mipLevel = 0;

	region.imageOffset = { 0,0,0 };
	region.imageExtent = { (uint32)width,(uint32)height,1 };

	void* bufferPtr = nullptr;

	VkBuffer buffer = nullptr;
	VkDeviceMemory bufferMemory = nullptr;
	memoryManager->CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, buffer, bufferMemory);
	vkMapMemory(m_logicalDevice, bufferMemory, 0, VK_WHOLE_SIZE, 0, &bufferPtr);

	// if no blit was necessary a barrier still needs to be inserted and slice may not be zero
	const VkImageLayout l_dumpLayout = (dumpImage == baseImage && UseG2BOptLayout()) ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
	if (dumpImage == baseImage)
	{
		region.imageSubresource.baseArrayLayer = texViewVk->firstSlice;
		barrier_image<IMAGE_WRITE | TRANSFER_WRITE, TRANSFER_READ>(baseImageTex, region.imageSubresource, l_dumpLayout);
	}

	vkCmdCopyImageToBuffer(m_state.currentCommandBuffer, dumpImage, l_dumpLayout, buffer, 1, &region);
	if (dumpImage == baseImage)
	{
		barrier_image<TRANSFER_READ, TRANSFER_WRITE | IMAGE_WRITE>(baseImageTex, region.imageSubresource, baseImageTex->GetDefaultLayout());
	}

	SubmitCommandBuffer();
	WaitCommandBufferFinished(GetCurrentCommandBufferId());

	bool formatValid = true;

	std::vector<uint8> rgb_data;
	rgb_data.reserve(3 * width * height);

	switch (format)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
		for (auto ptr = (uint8*)bufferPtr; ptr < (uint8*)bufferPtr + size; ptr += 4)
		{
			rgb_data.emplace_back(*ptr);
			rgb_data.emplace_back(*(ptr + 1));
			rgb_data.emplace_back(*(ptr + 2));
		}
		break;
	case VK_FORMAT_R8G8B8A8_SRGB:
		for (auto ptr = (uint8*)bufferPtr; ptr < (uint8*)bufferPtr + size; ptr += 4)
		{
			rgb_data.emplace_back(SRGBComponentToRGB(*ptr));
			rgb_data.emplace_back(SRGBComponentToRGB(*(ptr + 1)));
			rgb_data.emplace_back(SRGBComponentToRGB(*(ptr + 2)));
		}
		break;
	case VK_FORMAT_R8G8B8_UNORM:
		std::copy((uint8*)bufferPtr, (uint8*)bufferPtr + size, rgb_data.begin());
		break;
	case VK_FORMAT_R8G8B8_SRGB:
		std::transform((uint8*)bufferPtr, (uint8*)bufferPtr + size, rgb_data.begin(), SRGBComponentToRGB);
		break;
	default:
		formatValid = false;
		cemu_assert_debug(false);
	}

	vkUnmapMemory(m_logicalDevice, bufferMemory);
	vkFreeMemory(m_logicalDevice, bufferMemory, nullptr);
	vkDestroyBuffer(m_logicalDevice, buffer, nullptr);

	if (image)
		vkDestroyImage(m_logicalDevice, image, nullptr);
	if (imageMemory)
		vkFreeMemory(m_logicalDevice, imageMemory, nullptr);

	if (formatValid)
		SaveScreenshot(rgb_data, width, height, !padView);
}

static const float kQueuePriority = 1.0f;

std::vector<VkDeviceQueueCreateInfo> VulkanRenderer::CreateQueueCreateInfos(const std::set<sint32>& uniqueQueueFamilies) const
{
	std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;

	for (int queueFamily : uniqueQueueFamilies)
	{
		VkDeviceQueueCreateInfo queueCreateInfo{};
		queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
		queueCreateInfo.queueFamilyIndex = queueFamily;
		queueCreateInfo.queueCount = 1;
		queueCreateInfo.pQueuePriorities = &kQueuePriority;
		queueCreateInfos.emplace_back(queueCreateInfo);
	}

	return queueCreateInfos;
}

VkDeviceCreateInfo VulkanRenderer::CreateDeviceCreateInfo(const std::vector<VkDeviceQueueCreateInfo>& queueCreateInfos, const VkPhysicalDeviceFeatures& deviceFeatures, const void* deviceExtensionStructs, std::vector<const char*>& used_extensions) const
{
	used_extensions = kRequiredDeviceExtensions;
	if (m_featureControl.deviceExtensions.tooling_info)
		used_extensions.emplace_back(VK_EXT_TOOLING_INFO_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.depth_range_unrestricted)
		used_extensions.emplace_back(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.nv_fill_rectangle)
		used_extensions.emplace_back(VK_NV_FILL_RECTANGLE_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.pipeline_feedback)
		used_extensions.emplace_back(VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.cubic_filter)
		used_extensions.emplace_back(VK_EXT_FILTER_CUBIC_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.custom_border_color)
		used_extensions.emplace_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.driver_properties)
		used_extensions.emplace_back(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.external_memory_host)
		used_extensions.emplace_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.synchronization2)
		used_extensions.emplace_back(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.dynamic_rendering)
		used_extensions.emplace_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.shader_float_controls)
		used_extensions.emplace_back(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.depth_clip_enable)
		used_extensions.emplace_back(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.present_wait)
	{
		used_extensions.emplace_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
		used_extensions.emplace_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
	}
	if (m_featureControl.deviceExtensions.pipeline_robustness)
		used_extensions.emplace_back(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.vertex_attribute_divisor)
		used_extensions.emplace_back(VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.device_fault)
		used_extensions.emplace_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
	if (m_featureControl.deviceExtensions.load_store_op_none_khr)
		used_extensions.emplace_back("VK_KHR_load_store_op_none");
	else if (m_featureControl.deviceExtensions.load_store_op_none_ext)
		used_extensions.emplace_back(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME);
	// S1e featx: only present when the opt-in feature chain requested them
	if (m_featureControl.deviceExtensions.wy_featx_roaa_ext)
		used_extensions.emplace_back("VK_EXT_rasterization_order_attachment_access");
	if (m_featureControl.deviceExtensions.wy_featx_roaa_arm)
		used_extensions.emplace_back("VK_ARM_rasterization_order_attachment_access");
	if (m_featureControl.deviceExtensions.wy_featx_tile_image)
		used_extensions.emplace_back("VK_EXT_shader_tile_image");
	if (m_featureControl.deviceExtensions.wy_featx_sep_ds)
		used_extensions.emplace_back("VK_KHR_separate_depth_stencil_layouts");
	if (UseAttachmentFeedbackLoop())
	{
		used_extensions.emplace_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
		used_extensions.emplace_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
	}

	VkDeviceCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	createInfo.pQueueCreateInfos = queueCreateInfos.data();
	createInfo.queueCreateInfoCount = (uint32_t)queueCreateInfos.size();
	createInfo.pEnabledFeatures = &deviceFeatures;
	createInfo.enabledExtensionCount = used_extensions.size();
	createInfo.ppEnabledExtensionNames = used_extensions.data();

	createInfo.pNext = deviceExtensionStructs;

	if (!m_layerNames.empty())
	{
		createInfo.enabledLayerCount = m_layerNames.size();
		createInfo.ppEnabledLayerNames = m_layerNames.data();
	}

	return createInfo;
}

RendererShader* VulkanRenderer::shader_create(RendererShader::ShaderType type, uint64 baseHash, uint64 auxHash, const std::string& source, bool isGameShader, bool isGfxPackShader)
{
	return new RendererShaderVk(type, baseHash, auxHash, isGameShader, isGfxPackShader, source);
}

VulkanRenderer::QueueFamilyIndices VulkanRenderer::FindQueueFamilies(VkSurfaceKHR surface, VkPhysicalDevice device)
{
	uint32_t queueFamilyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, nullptr);

	std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, queueFamilies.data());

	QueueFamilyIndices indices;
	for (int i = 0; i < (int)queueFamilies.size(); ++i)
	{
		const auto& queueFamily = queueFamilies[i];
		if (queueFamily.queueCount > 0 && queueFamily.queueFlags & VK_QUEUE_GRAPHICS_BIT)
			indices.graphicsFamily = i;

		VkBool32 presentSupport = false;
		const VkResult result = vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presentSupport);
		if (result != VK_SUCCESS)
			throw std::runtime_error(fmt::format("Error while attempting to check if a surface supports presentation: {}", result));

		if (queueFamily.queueCount > 0 && presentSupport)
			indices.presentFamily = i;

		if (indices.IsComplete())
			break;
	}

	return indices;
}

bool VulkanRenderer::CheckDeviceExtensionSupport(const VkPhysicalDevice device, FeatureControl& info)
{
	std::vector<VkExtensionProperties> availableDeviceExtensions;

	auto isExtensionAvailable = [&availableDeviceExtensions](const char* extensionName) -> bool
	{
		return std::find_if(availableDeviceExtensions.begin(), availableDeviceExtensions.end(),
			[&extensionName](const VkExtensionProperties& prop) -> bool
		{
			return strcmp(prop.extensionName, extensionName) == 0;
		}) != availableDeviceExtensions.cend();
	};

	uint32_t extensionCount;
	VkResult result = vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
	if (result != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Cannot retrieve count of properties for a physical device: {}", result));

	availableDeviceExtensions.resize(extensionCount);
	result = vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, availableDeviceExtensions.data());
	if (result != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Cannot retrieve properties for a physical device: {}", result));

	if (WyR17Probes::ExtEnabled())
	{
		static bool s_r17ExtLogged = false;
		if (!s_r17ExtLogged)
		{
			s_r17ExtLogged = true;
			cemuLog_log(LogType::Force, "R17EXT count={}", extensionCount);
			for (const auto& extension : availableDeviceExtensions)
				cemuLog_log(LogType::Force, "R17EXT name={} spec={}", extension.extensionName, extension.specVersion);
		}
	}

	std::set<std::string> requiredExtensions(kRequiredDeviceExtensions.begin(), kRequiredDeviceExtensions.end());
	for (const auto& extension : availableDeviceExtensions)
	{
		requiredExtensions.erase(extension.extensionName);
	}

	info.deviceExtensions.tooling_info = isExtensionAvailable(VK_EXT_TOOLING_INFO_EXTENSION_NAME);
	info.deviceExtensions.depth_range_unrestricted = isExtensionAvailable(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
	info.deviceExtensions.nv_fill_rectangle = isExtensionAvailable(VK_NV_FILL_RECTANGLE_EXTENSION_NAME);
	info.deviceExtensions.pipeline_feedback = isExtensionAvailable(VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
	info.deviceExtensions.cubic_filter = isExtensionAvailable(VK_EXT_FILTER_CUBIC_EXTENSION_NAME);
	info.deviceExtensions.custom_border_color = isExtensionAvailable(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
	info.deviceExtensions.driver_properties = isExtensionAvailable(VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
	info.deviceExtensions.external_memory_host = isExtensionAvailable(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
	info.deviceExtensions.synchronization2 = isExtensionAvailable(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
	info.deviceExtensions.shader_float_controls = isExtensionAvailable(VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME);
	// dynamic_rendering is OFF by default: PipelineCompiler::Compile() still binds
	// m_renderPassObj->m_renderPass (not VkPipelineRenderingCreateInfoKHR), which is invalid
	// Vulkan under vkCmdBeginRenderingKHR, breaks colors on Mali-G57 Android 15, and disables
	// UseG2BOptLayout() optimal attachment transitions (AFBC/UBWC). Explicit opt-in only via dynrender=1.
	{
		char l_dynProp[PROP_VALUE_MAX] = { 0 };
		const bool l_dynOn = (__system_property_get("debug.andwellu.dynrender", l_dynProp) > 0 && l_dynProp[0] == '1');
		const bool l_wyDynAvailable = isExtensionAvailable(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
		info.deviceExtensions.dynamic_rendering = (l_dynOn && l_wyDynAvailable);
	}
	info.deviceExtensions.load_store_op_none_khr = isExtensionAvailable("VK_KHR_load_store_op_none");
	info.deviceExtensions.load_store_op_none_ext = isExtensionAvailable(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME);
	info.deviceExtensions.load_store_op_none = info.deviceExtensions.load_store_op_none_khr || info.deviceExtensions.load_store_op_none_ext;
	info.deviceExtensions.depth_clip_enable = isExtensionAvailable(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
	info.deviceExtensions.pipeline_robustness = isExtensionAvailable(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
	info.deviceExtensions.vertex_attribute_divisor = isExtensionAvailable(VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
	info.deviceExtensions.attachment_feedback_loop_layout = isExtensionAvailable(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
	info.deviceExtensions.attachment_feedback_loop_dynamic_state = isExtensionAvailable(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
	info.deviceExtensions.device_fault = isExtensionAvailable(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
	// dynamic rendering doesn't provide any benefits for us right now. Driver implementations are very unoptimized as of Feb 2022
	info.deviceExtensions.present_wait = isExtensionAvailable(VK_KHR_PRESENT_WAIT_EXTENSION_NAME) && isExtensionAvailable(VK_KHR_PRESENT_ID_EXTENSION_NAME);

	// check for validation layers and frame debuggers
	info.usingDebugMarkerTool = false;
	info.usingTracingTool = false;
	if (info.deviceExtensions.tooling_info && vkGetPhysicalDeviceToolPropertiesEXT)
	{
		uint32_t toolCount = 0;
		if (vkGetPhysicalDeviceToolPropertiesEXT(device, &toolCount, nullptr) == VK_SUCCESS)
		{
			std::vector<VkPhysicalDeviceToolPropertiesEXT> toolProperties(toolCount);
			if (toolCount > 0 && vkGetPhysicalDeviceToolPropertiesEXT(device, &toolCount, toolProperties.data()) == VK_SUCCESS)
			{
				for (auto& itr : toolProperties)
				{
					if ((itr.purposes & VK_TOOL_PURPOSE_DEBUG_MARKERS_BIT_EXT) != 0 && info.instanceExtensions.debug_utils && vkSetDebugUtilsObjectNameEXT)
						info.usingDebugMarkerTool = true;
					if ((itr.purposes & VK_TOOL_PURPOSE_TRACING_BIT) != 0)
						info.usingTracingTool = true;
				}
			}
		}
	}

	return requiredExtensions.empty();
}

std::vector<const char*> VulkanRenderer::CheckInstanceExtensionSupport(FeatureControl& info)
{
	std::vector<VkExtensionProperties> availableInstanceExtensions;
	std::vector<const char*> enabledInstanceExtensions;
	VkResult err;

	auto isExtensionAvailable = [&availableInstanceExtensions](const char* extensionName) -> bool
	{
		return std::find_if(availableInstanceExtensions.begin(), availableInstanceExtensions.end(),
			[&extensionName](const VkExtensionProperties& prop) -> bool
		{
			return strcmp(prop.extensionName, extensionName) == 0;
		}) != availableInstanceExtensions.cend();
	};

	// get list of available instance extensions
	uint32_t count;
	if ((err = vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr)) != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Failed to retrieve the instance extension properties : {}", err));

	availableInstanceExtensions.resize(count);
	if ((err = vkEnumerateInstanceExtensionProperties(nullptr, &count, availableInstanceExtensions.data())) != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Failed to retrieve the instance extension properties: {}", err));

	// build list of required extensions
	std::vector<const char*> requiredInstanceExtensions;
	requiredInstanceExtensions.emplace_back(VK_KHR_SURFACE_EXTENSION_NAME);
	#if BOOST_OS_WINDOWS
	requiredInstanceExtensions.emplace_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
	#elif BOOST_PLAT_ANDROID
	requiredInstanceExtensions.emplace_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
	#elif BOOST_OS_LINUX || BOOST_OS_BSD
	auto backend = WindowSystem::GetWindowInfo().window_main.backend;
	if(backend == WindowSystem::WindowHandleInfo::Backend::X11)
		requiredInstanceExtensions.emplace_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
	#if HAS_WAYLAND
	else if (backend == WindowSystem::WindowHandleInfo::Backend::Wayland)
		requiredInstanceExtensions.emplace_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
	#endif
	#elif BOOST_OS_MACOS
	requiredInstanceExtensions.emplace_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
	#endif
	if (cemuLog_isLoggingEnabled(LogType::VulkanValidation))
		requiredInstanceExtensions.emplace_back(VK_EXT_DEBUG_REPORT_EXTENSION_NAME);

	// make sure all required extensions are supported
	for (const auto& extension : availableInstanceExtensions)
	{
		for (auto it = requiredInstanceExtensions.begin(); it < requiredInstanceExtensions.end(); ++it)
		{
			if (strcmp(*it, extension.extensionName) == 0)
			{
				enabledInstanceExtensions.emplace_back(*it);
				requiredInstanceExtensions.erase(it);
				break;
			}
		}
	}
	if (!requiredInstanceExtensions.empty())
	{
		cemuLog_log(LogType::Force, "The following required Vulkan instance extensions are not supported:");

		std::stringstream ss;
		for (const auto& extension : requiredInstanceExtensions)
			cemuLog_log(LogType::Force, "{}", extension);
		cemuLog_waitForFlush();
		throw std::runtime_error(ss.str());
	}

	// check for optional extensions
	info.instanceExtensions.debug_utils = isExtensionAvailable(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	if (info.instanceExtensions.debug_utils)
		enabledInstanceExtensions.emplace_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	return enabledInstanceExtensions;
}

bool VulkanRenderer::IsDeviceSuitable(VkSurfaceKHR surface, const VkPhysicalDevice& device)
{
	VkPhysicalDeviceProperties properties{};
	vkGetPhysicalDeviceProperties(device, &properties);
	if (!FindQueueFamilies(surface, device).IsComplete())
	{
		cemuLog_log(LogType::Force, "Vulkan device '{}' rejected: incomplete queue families", properties.deviceName);
		return false;
	}

	// check API version (using Vulkan 1.0 way of querying properties)
	uint32 vkVersionMajor = VK_API_VERSION_MAJOR(properties.apiVersion);
	uint32 vkVersionMinor = VK_API_VERSION_MINOR(properties.apiVersion);
	if (vkVersionMajor < 1 || (vkVersionMajor == 1 && vkVersionMinor < 1))
	{
		cemuLog_log(LogType::Force, "Vulkan device '{}' rejected: API {}.{} (requires 1.1)", properties.deviceName, vkVersionMajor, vkVersionMinor);
		return false; // minimum required version is Vulkan 1.1
	}

	FeatureControl info;
	if (!CheckDeviceExtensionSupport(device, info))
	{
		cemuLog_log(LogType::Force, "Vulkan device '{}' rejected: missing required extensions", properties.deviceName);
		return false;
	}

	const auto swapchainSupport = SwapchainInfoVk::QuerySwapchainSupport(surface, device);
	if (swapchainSupport.formats.empty() || swapchainSupport.presentModes.empty())
	{
		cemuLog_log(LogType::Force, "Vulkan device '{}' rejected: no swapchain formats ({}) or present modes ({})", properties.deviceName, swapchainSupport.formats.size(), swapchainSupport.presentModes.size());
		return false;
	}

	cemuLog_log(LogType::Force, "Vulkan device '{}' is suitable (API {}.{})", properties.deviceName, vkVersionMajor, vkVersionMinor);
	ActiveSettings::SetAdrenoVulkan(properties.vendorID == 0x5143 || strstr(properties.deviceName, "Adreno") != nullptr);
	return true;
}

#if BOOST_OS_WINDOWS
VkSurfaceKHR VulkanRenderer::CreateWinSurface(VkInstance instance, HWND hwindow)
{
	VkWin32SurfaceCreateInfoKHR sci{};
	sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
	sci.hwnd = hwindow;
	sci.hinstance = GetModuleHandle(nullptr);

	VkSurfaceKHR result;
	VkResult err;
	if ((err = vkCreateWin32SurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Cannot create a Win32 Vulkan surface: {}", (sint32)err);
		throw std::runtime_error(fmt::format("Cannot create a Win32 Vulkan surface: {}", err));
	}

	return result;
}
#endif

#if BOOST_PLAT_ANDROID
VkSurfaceKHR VulkanRenderer::CreateAndroidSurface(VkInstance instance, ANativeWindow* window)
{
    VkAndroidSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    sci.flags = 0;
    sci.window = window;

    VkSurfaceKHR result;
    VkResult err;
    if ((err = vkCreateAndroidSurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
    {
		cemuLog_log(LogType::Force, "Cannot create an Android Vulkan surface: {}", (sint32)err);
        throw std::runtime_error(fmt::format("Cannot create an Android Vulkan surface: {}", err));
    }

    return result;
}
#elif BOOST_OS_LINUX || BOOST_OS_BSD
VkSurfaceKHR VulkanRenderer::CreateXlibSurface(VkInstance instance, Display* dpy, Window window)
{
    VkXlibSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
    sci.flags = 0;
	sci.dpy = dpy;
    sci.window = window;

    VkSurfaceKHR result;
    VkResult err;
    if ((err = vkCreateXlibSurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
    {
		cemuLog_log(LogType::Force, "Cannot create a X11 Vulkan surface: {}", (sint32)err);
        throw std::runtime_error(fmt::format("Cannot create a X11 Vulkan surface: {}", err));
    }

    return result;
}

VkSurfaceKHR VulkanRenderer::CreateXcbSurface(VkInstance instance, xcb_connection_t* connection, xcb_window_t window)
{
    VkXcbSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR;
    sci.flags = 0;
    sci.connection = connection;
    sci.window = window;

    VkSurfaceKHR result;
    VkResult err;
    if ((err = vkCreateXcbSurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
    {
        cemuLog_log(LogType::Force, "Cannot create a XCB Vulkan surface: {}", (sint32)err);
        throw std::runtime_error(fmt::format("Cannot create a XCB Vulkan surface: {}", err));
    }

    return result;
}
#ifdef HAS_WAYLAND
VkSurfaceKHR VulkanRenderer::CreateWaylandSurface(VkInstance instance, wl_display* display, wl_surface* surface)
{
    VkWaylandSurfaceCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
    sci.flags = 0;
	sci.display = display;
	sci.surface = surface;

    VkSurfaceKHR result;
    VkResult err;
    if ((err = vkCreateWaylandSurfaceKHR(instance, &sci, nullptr, &result)) != VK_SUCCESS)
    {
        cemuLog_log(LogType::Force, "Cannot create a Wayland Vulkan surface: {}", (sint32)err);
        throw std::runtime_error(fmt::format("Cannot create a Wayland Vulkan surface: {}", err));
    }

    return result;
}
#endif
#endif

#if BOOST_PLAT_ANDROID
VkSurfaceKHR VulkanRenderer::CreateFramebufferSurface(VkInstance instance, struct WindowSystem::WindowHandleInfo& windowInfo, ANativeWindow** nativeWindow)
{
	auto window = static_cast<ANativeWindow*>(windowInfo.surface.load());
	VkSurfaceKHR surface = CreateAndroidSurface(instance, window);

	if (nativeWindow != nullptr)
	{
		*nativeWindow = window;
	}

	return surface;
}
#else
VkSurfaceKHR VulkanRenderer::CreateFramebufferSurface(VkInstance instance, WindowSystem::WindowHandleInfo& windowInfo)
{
#if BOOST_OS_WINDOWS
	return CreateWinSurface(instance, static_cast<HWND>(windowInfo.surface.load()));
#elif BOOST_OS_LINUX || BOOST_OS_BSD
	if (windowInfo.backend == WindowSystem::WindowHandleInfo::Backend::X11)
		return CreateXlibSurface(instance, static_cast<Display*>(windowInfo.display.load()), reinterpret_cast<Window>(windowInfo.surface.load()));
#ifdef HAS_WAYLAND
	if (windowInfo.backend == WindowSystem::WindowHandleInfo::Backend::Wayland)
		return CreateWaylandSurface(instance, static_cast<wl_display*>(windowInfo.display.load()), static_cast<wl_surface*>(windowInfo.surface.load()));
#endif
	return {};
#elif BOOST_OS_MACOS
	return CreateCocoaSurface(instance, windowInfo.surface.load());
#endif
}
#endif

void VulkanRenderer::CreateCommandPool()
{
	VkCommandPoolCreateInfo poolInfo{};
	poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	poolInfo.queueFamilyIndex = m_indices.graphicsFamily;
	poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

	VkResult result = vkCreateCommandPool(m_logicalDevice, &poolInfo, nullptr, &m_commandPool);
	if (result != VK_SUCCESS)
		throw std::runtime_error(fmt::format("Failed to create command pool: {}", result));

	// C1: optional per-slot pools (debug.andwellu.cmdpool=1). The original m_commandPool is kept intact
	// for ImGui/one-shot helper command buffers; each slot pool owns exactly one of m_commandBuffers[i].
	if (WyCmdPoolEnabled())
	{
		m_commandPools.assign(kCommandBufferPoolSize, VK_NULL_HANDLE);
		VkCommandPoolCreateInfo slotInfo = poolInfo;
		slotInfo.flags = 0; // no RESET_COMMAND_BUFFER_BIT: slot CBs are only reset via vkResetCommandPool
		for (uint32 i = 0; i < kCommandBufferPoolSize; ++i)
		{
			VkResult slotResult = vkCreateCommandPool(m_logicalDevice, &slotInfo, nullptr, &m_commandPools[i]);
			if (slotResult != VK_SUCCESS)
			{
				for (VkCommandPool p : m_commandPools)
					if (p != VK_NULL_HANDLE)
						vkDestroyCommandPool(m_logicalDevice, p, nullptr);
				m_commandPools.clear();
				throw std::runtime_error(fmt::format("Failed to create per-slot command pool {}: {}", i, slotResult));
			}
		}
		cemuLog_log(LogType::Force, "[C1] cmdpool=1: created {} per-slot VkCommandPools (original m_commandPool kept for helper CBs)", kCommandBufferPoolSize);
	}
}

void VulkanRenderer::CreateCommandBuffers()
{
	auto it = m_cmdBufferFences.begin();
	VkFenceCreateInfo fenceInfo{};
	fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	vkCreateFence(m_logicalDevice, &fenceInfo, nullptr, &*it);

	++it;
	fenceInfo.flags = 0;
	for (; it != m_cmdBufferFences.end(); ++it)
	{
		vkCreateFence(m_logicalDevice, &fenceInfo, nullptr, &*it);
	}

	if (WyCmdPoolEnabled())
	{
		for (size_t i = 0; i < m_commandBuffers.size(); ++i)
		{
			VkCommandBufferAllocateInfo allocInfo = {};
			allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
			allocInfo.commandPool = m_commandPools[i];
			allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			allocInfo.commandBufferCount = 1;
			const VkResult result = vkAllocateCommandBuffers(m_logicalDevice, &allocInfo, &m_commandBuffers[i]);
			if (result != VK_SUCCESS)
			{
				for (VkCommandPool p : m_commandPools)
					if (p != VK_NULL_HANDLE)
						vkDestroyCommandPool(m_logicalDevice, p, nullptr);
				m_commandPools.clear();
				cemuLog_log(LogType::Force, "Failed to allocate per-slot command buffer {}: {}", i, result);
				throw std::runtime_error(fmt::format("Failed to allocate per-slot command buffer {}: {}", i, result));
			}
		}
	}
	else
	{
		VkCommandBufferAllocateInfo allocInfo = {};
		allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		allocInfo.commandPool = m_commandPool;
		allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocInfo.commandBufferCount = (uint32_t)m_commandBuffers.size();

		const VkResult result = vkAllocateCommandBuffers(m_logicalDevice, &allocInfo, m_commandBuffers.data());
		if (result != VK_SUCCESS)
		{
			cemuLog_log(LogType::Force, "Failed to allocate command buffers: {}", result);
			throw std::runtime_error(fmt::format("Failed to allocate command buffers: {}", result));
		}
	}
	// OE345b: timestamp query pool for GPU execution time
	{
		VkQueryPoolCreateInfo tsInfo{};
		tsInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		tsInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
		tsInfo.queryCount = (uint32_t)m_commandBuffers.size() * 2;
		if (vkCreateQueryPool(m_logicalDevice, &tsInfo, nullptr, &m_gpuTsQueryPool) != VK_SUCCESS)
		{
			cemuLog_log(LogType::Force, "Failed to create GPU timestamp query pool (GPU time stats disabled)");
			m_gpuTsQueryPool = VK_NULL_HANDLE;
		}
		performanceMonitor.gpuTimestampsAvailable = m_gpuTsQueryPool != VK_NULL_HANDLE;
	}
	// OE361: 每个 render pass 的 GPU 时间归因（按 RT 尺寸分桶），依赖当前命令缓冲数量
	// OE369: 每 pass 的 BOTTOM_OF_PIPE 时间戳会强制 GPU 在 pass 边界/每次 clear+copy 前后等待管线排空
	// （约 10k+ 次/秒），实测明显抬高 GPU/CPU 耗时。诊断归因改为 opt-in：debug.andwellu.gpuprobe=1。
	{
		char l_probeVal[PROP_VALUE_MAX] = { 0 };
		const bool l_passProbe = (__system_property_get("debug.andwellu.gpuprobe", l_probeVal) > 0 && l_probeVal[0] == '1');
		m_wyGpuProbeAlways = l_passProbe;
		if (l_passProbe || m_gpuTsQueryPool != VK_NULL_HANDLE)
		{
		const uint32 l_bufCount = (uint32)m_commandBuffers.size();
		VkQueryPoolCreateInfo tsInfo{};
		tsInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		tsInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
		tsInfo.queryCount = l_bufCount * kWyGpuPassTsMax * 2;
		if (vkCreateQueryPool(m_logicalDevice, &tsInfo, nullptr, &m_gpuPassTsPool) != VK_SUCCESS)
		{
			cemuLog_log(LogType::Force, "Failed to create GPU pass timestamp query pool (pass time stats disabled)");
			m_gpuPassTsPool = VK_NULL_HANDLE;
		}
		if (m_gpuPassTsPool != VK_NULL_HANDLE)
		{
			m_gpuPassTsActive = new bool[l_bufCount]();
			m_gpuPassTsKey = new uint32[l_bufCount * kWyGpuPassTsMax]();
			m_gpuPassTsAux = new uint64[l_bufCount * kWyGpuPassTsMax]();
			m_gpuPassTsNum = new uint32[l_bufCount]();
			m_gpuPassTsOpen = new sint32[l_bufCount];
			for (uint32 i = 0; i < l_bufCount; ++i) m_gpuPassTsOpen[i] = -1;
			if (WyPerf_GpuPassDetailEnabled())
			{
				m_gpuPassTsMeta = new WyGpuPassMeta[l_bufCount * kWyGpuPassTsMax]();
				cemuLog_log(LogType::Force, "OE386: pass detail enabled (debug.andwellu.passdetail=1)");
			}
			if (WyPerf_B1ShadowEnabled())
			{
				if (m_gpuPassTsMeta)
				{
					WyPerf_B1ShadowInit(l_bufCount);
					cemuLog_log(LogType::Force, "OE395: B1 shadow stats enabled (debug.andwellu.b1shadow=1)");
				}
				else
					cemuLog_log(LogType::Force, "OE395: b1shadow requires passdetail=1; disabled");
			}
			if (WyPerf_Pass815ProfEnabled())
			{
				if (m_gpuPassTsMeta)
					cemuLog_log(LogType::Force, "OE394: pass815prof enabled (f7a7e 8-15 draw joint grouping)");
				else
					cemuLog_log(LogType::Force, "OE394: pass815prof requires passdetail=1; disabled");
			}
			if (l_passProbe)
				cemuLog_log(LogType::Force, "OE369: GPU pass probe enabled (debug.andwellu.gpuprobe=1)");
			else
				cemuLog_log(LogType::Force, "WYGPUPROF_INIT: one-shot pool created bufs={}", l_bufCount);
		}
		}
	}

	for (auto& semItr : m_commandBufferSemaphores)
	{
		VkSemaphoreCreateInfo info = {};
		info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		if (vkCreateSemaphore(m_logicalDevice, &info, nullptr, &semItr) != VK_SUCCESS)
			UnrecoverableError("Failed to create semaphore for command buffer");
	}
}

bool VulkanRenderer::IsSwapchainInfoValid(bool mainWindow) const
{
	auto& chainInfo = GetChainInfoPtr(mainWindow);
	return chainInfo && chainInfo->IsValid();
}


void VulkanRenderer::CreateNullTexture(NullTexture& nullTex, VkImageType imageType)
{
	// these are used when the game requests NULL ptr textures
	VkImageCreateInfo imageInfo{};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	if (imageType == VK_IMAGE_TYPE_1D)
	{
		imageInfo.extent.width = 4;
		imageInfo.extent.height = 1;
	}
	else if (imageType == VK_IMAGE_TYPE_2D)
	{
		imageInfo.extent.width = 4;
		imageInfo.extent.height = 1;
	}
	else
	{
		cemu_assert(false);
	}
	imageInfo.mipLevels = 1;
	imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.extent.depth = 1;
	imageInfo.arrayLayers = 1;
	imageInfo.imageType = imageType;
	imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	if (vkCreateImage(m_logicalDevice, &imageInfo, nullptr, &nullTex.image) != VK_SUCCESS)
		UnrecoverableError("Failed to create nullTex image");
	nullTex.allocation = memoryManager->imageMemoryAllocate(nullTex.image);

	VkClearColorValue clrColor{};
	const VkImageLayout l_nullLayout = UseG2BOptLayout() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
	ClearColorImageRaw(nullTex.image, 0, 0, clrColor, VK_IMAGE_LAYOUT_UNDEFINED, l_nullLayout);
	// texture view
	VkImageViewCreateInfo viewInfo{};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.image = nullTex.image;
	if (imageType == VK_IMAGE_TYPE_1D)
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_1D;
	else if (imageType == VK_IMAGE_TYPE_2D)
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	else
	{
		cemu_assert(false);
	}
	viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	viewInfo.subresourceRange.baseMipLevel = 0;
	viewInfo.subresourceRange.levelCount = 1;
	viewInfo.subresourceRange.baseArrayLayer = 0;
	viewInfo.subresourceRange.layerCount = 1;
	if (vkCreateImageView(m_logicalDevice, &viewInfo, nullptr, &nullTex.view) != VK_SUCCESS)
		UnrecoverableError("Failed to create nullTex image view");
	// sampler
	VkSamplerCreateInfo samplerInfo{};
	samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	samplerInfo.magFilter = VK_FILTER_LINEAR;
	samplerInfo.minFilter = VK_FILTER_LINEAR;
	samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.mipLodBias = 0.0f;
	samplerInfo.compareOp = VK_COMPARE_OP_NEVER;
	samplerInfo.minLod = 0.0f;
	samplerInfo.maxLod = 0.0f;
	samplerInfo.maxAnisotropy = 1.0;
	samplerInfo.anisotropyEnable = VK_FALSE;
	samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
	vkCreateSampler(m_logicalDevice, &samplerInfo, nullptr, &nullTex.sampler);
}

void VulkanRenderer::CreateNullObjects()
{
	CreateNullTexture(nullTexture1D, VK_IMAGE_TYPE_1D);
	CreateNullTexture(nullTexture2D, VK_IMAGE_TYPE_2D);
}

void VulkanRenderer::DeleteNullTexture(NullTexture& nullTex)
{
	vkDestroySampler(m_logicalDevice, nullTex.sampler, nullptr);
	nullTex.sampler = VK_NULL_HANDLE;
	vkDestroyImageView(m_logicalDevice, nullTex.view, nullptr);
	nullTex.view = VK_NULL_HANDLE;
	vkDestroyImage(m_logicalDevice, nullTex.image, nullptr);
	nullTex.image = VK_NULL_HANDLE;
	memoryManager->imageMemoryFree(nullTex.allocation);
	nullTex.allocation = nullptr;
}

void VulkanRenderer::DeleteNullObjects()
{
	DeleteNullTexture(nullTexture1D);
	DeleteNullTexture(nullTexture2D);
}

void VulkanRenderer::ImguiInit()
{
	VkRenderPass prevRenderPass = m_imguiRenderPass;

	VkAttachmentDescription colorAttachment = {};
	colorAttachment.format = m_mainSwapchainInfo->m_surfaceFormat.format;
	colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
	colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	colorAttachment.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	colorAttachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

	VkAttachmentReference colorAttachmentRef = {};
	colorAttachmentRef.attachment = 0;
	colorAttachmentRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	VkSubpassDescription subpass = {};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &colorAttachmentRef;

	VkRenderPassCreateInfo renderPassInfo = {};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	renderPassInfo.attachmentCount = 1;
	renderPassInfo.pAttachments = &colorAttachment;
	renderPassInfo.subpassCount = 1;
	renderPassInfo.pSubpasses = &subpass;
	const auto result = vkCreateRenderPass(m_logicalDevice, &renderPassInfo, nullptr, &m_imguiRenderPass);
	if (result != VK_SUCCESS)
		throw VkException(result, "can't create imgui renderpass");

	ImGui_ImplVulkan_InitInfo info{};
	info.Instance = m_instance;
	info.PhysicalDevice = m_physicalDevice;
	info.Device = m_logicalDevice;
	info.QueueFamily = m_indices.presentFamily;
	info.Queue = m_presentQueue;
	info.PipelineCache = m_pipeline_cache;
	info.DescriptorPool = m_descriptorPool;
	info.MinImageCount = m_mainSwapchainInfo->m_swapchainImages.size();
	info.ImageCount = info.MinImageCount;

	ImGui_ImplVulkan_Init(&info, m_imguiRenderPass);

	if (prevRenderPass != VK_NULL_HANDLE)
		vkDestroyRenderPass(GetLogicalDevice(), prevRenderPass, nullptr);
}

void VulkanRenderer::Initialize()
{
	Renderer::Initialize();
	InitFirstCommandBuffer();
	CreatePipelineCache();
	ImguiInit();
	CreateNullObjects();
	copySurface_initShaders();
}

void VulkanRenderer::Shutdown()
{
	SubmitCommandBuffer();
	WaitDeviceIdle();
	// stop compilation threads
	RendererShaderVk::Shutdown();
	PipelineCompiler::CompileThreadPool_Stop();

	DeleteFontTextures();
	Renderer::Shutdown();
	if (m_imguiRenderPass != VK_NULL_HANDLE)
	{
		vkDestroyRenderPass(m_logicalDevice, m_imguiRenderPass, nullptr);
		m_imguiRenderPass = VK_NULL_HANDLE;
	}
	RendererShaderVk::Shutdown();
}

void VulkanRenderer::UnrecoverableError(const char* errMsg) const
{
	cemuLog_log(LogType::Force, "Unrecoverable error in Vulkan renderer");
	cemuLog_log(LogType::Force, "Msg: {}", errMsg);
	throw std::runtime_error(errMsg);
}

struct VulkanRequestedFormat_t
{
	VkFormat fmt;
	const char* name;
	bool isDepth;
	bool mustSupportAttachment;
	bool mustSupportBlending;
};

#define reqColorFormat(__name, __reqAttachment, __reqBlend) {__name, ""#__name, false, __reqAttachment, __reqBlend}
#define reqDepthFormat(__name) {__name, ""#__name, true, true, false}

VulkanRequestedFormat_t requestedFormatList[] =
{
	reqDepthFormat(VK_FORMAT_D32_SFLOAT_S8_UINT),
	reqDepthFormat(VK_FORMAT_D24_UNORM_S8_UINT),
	reqDepthFormat(VK_FORMAT_D32_SFLOAT),
	reqDepthFormat(VK_FORMAT_D16_UNORM),
	reqColorFormat(VK_FORMAT_R32G32B32A32_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R32G32B32A32_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16G16B16A16_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R16G16B16A16_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16G16B16A16_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R16G16B16A16_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_SRGB, true, true),
	reqColorFormat(VK_FORMAT_R8G8B8A8_UINT, true, false),
	reqColorFormat(VK_FORMAT_R8G8B8A8_SINT, true, false),
	reqColorFormat(VK_FORMAT_R4G4B4A4_UNORM_PACK16, true, true),
	reqColorFormat(VK_FORMAT_R32G32_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R32G32_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16G16_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R16G16_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R8G8_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R8G8_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R4G4_UNORM_PACK8, true, true),
	reqColorFormat(VK_FORMAT_R32_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R32_UINT, true, false),
	reqColorFormat(VK_FORMAT_R16_SFLOAT, true, true),
	reqColorFormat(VK_FORMAT_R16_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R16_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R8_UNORM, true, true),
	reqColorFormat(VK_FORMAT_R8_SNORM, true, true),
	reqColorFormat(VK_FORMAT_R5G6B5_UNORM_PACK16, true, true),
	reqColorFormat(VK_FORMAT_R5G5B5A1_UNORM_PACK16, true, true),
	reqColorFormat(VK_FORMAT_B10G11R11_UFLOAT_PACK32, true, true),
	reqColorFormat(VK_FORMAT_R16G16B16A16_SNORM, true, true),
	reqColorFormat(VK_FORMAT_BC1_RGBA_SRGB_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC2_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC2_SRGB_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC3_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC3_SRGB_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC4_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC4_SNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC5_UNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_BC5_SNORM_BLOCK, false, false),
	reqColorFormat(VK_FORMAT_A2B10G10R10_UNORM_PACK32, true, true),
	reqColorFormat(VK_FORMAT_R32_SFLOAT, true, true)
};

void VulkanRenderer::QueryMemoryInfo()
{
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memProperties);
	cemuLog_log(LogType::Force, "Vulkan device memory info:");
	for (uint32 i = 0; i < memProperties.memoryHeapCount; i++)
	{
		cemuLog_log(LogType::Force, "Heap {} - Size {}MB Flags 0x{:08x}", i, (sint32)(memProperties.memoryHeaps[i].size / 1024ll / 1024ll), (uint32)memProperties.memoryHeaps[i].flags);
	}
	for (uint32 i = 0; i < memProperties.memoryTypeCount; i++)
	{
		cemuLog_log(LogType::Force, "Memory {} - HeapIndex {} Flags 0x{:08x}", i, (sint32)memProperties.memoryTypes[i].heapIndex, (uint32)memProperties.memoryTypes[i].propertyFlags);
	}
}

void VulkanRenderer::QueryAvailableFormats()
{
	// todo - more restrictive check
	auto isFormatOptimal = [this](VkFormat format) -> bool {
		VkFormatProperties fmtProp{};
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, format, &fmtProp);
		return fmtProp.optimalTilingFeatures != 0;
	};
	// BCn
	m_supportedFormatInfo.fmt_bc1 = isFormatOptimal(VK_FORMAT_BC1_RGBA_SRGB_BLOCK) && isFormatOptimal(VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
	m_supportedFormatInfo.fmt_bc2 = isFormatOptimal(VK_FORMAT_BC2_UNORM_BLOCK) && isFormatOptimal(VK_FORMAT_BC2_SRGB_BLOCK);
	m_supportedFormatInfo.fmt_bc3 = isFormatOptimal(VK_FORMAT_BC3_UNORM_BLOCK) && isFormatOptimal(VK_FORMAT_BC3_SRGB_BLOCK);
	m_supportedFormatInfo.fmt_bc4 = isFormatOptimal(VK_FORMAT_BC4_UNORM_BLOCK) && isFormatOptimal(VK_FORMAT_BC4_SNORM_BLOCK);
	m_supportedFormatInfo.fmt_bc5 = isFormatOptimal(VK_FORMAT_BC5_UNORM_BLOCK) && isFormatOptimal(VK_FORMAT_BC5_SNORM_BLOCK);
	// ASTC 4x4 LDR (runtime capability check for Stage 2 BC1/BC3->ASTC opt-in transcoder)
	auto isAstcSampledOptimal = [this](VkFormat format) -> bool {
		VkFormatProperties fmtProp{};
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, format, &fmtProp);
		constexpr VkFormatFeatureFlags kReq = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
			VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
			VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		return (fmtProp.optimalTilingFeatures & kReq) == kReq;
	};
	m_supportedFormatInfo.fmt_astc_4x4 = isAstcSampledOptimal(VK_FORMAT_ASTC_4x4_UNORM_BLOCK) &&
		isAstcSampledOptimal(VK_FORMAT_ASTC_4x4_SRGB_BLOCK);
	// D24S8
	m_supportedFormatInfo.fmt_d24_unorm_s8_uint = isFormatOptimal(VK_FORMAT_D24_UNORM_S8_UINT);
	// R4G4
	m_supportedFormatInfo.fmt_r4g4_unorm_pack = isFormatOptimal(VK_FORMAT_R4G4_UNORM_PACK8);;
	// R5G6B5
	m_supportedFormatInfo.fmt_r5g6b5_unorm_pack = isFormatOptimal(VK_FORMAT_R5G6B5_UNORM_PACK16);
	// R4G4B4A4
	m_supportedFormatInfo.fmt_r4g4b4a4_unorm_pack = isFormatOptimal(VK_FORMAT_R4G4B4A4_UNORM_PACK16);
	// A1R5G5B5
	m_supportedFormatInfo.fmt_a1r5g5b5_unorm_pack = isFormatOptimal(VK_FORMAT_A1R5G5B5_UNORM_PACK16);

	// print info about unsupported formats to log
	VkFormatProperties fmtProp;
	for (auto& it : requestedFormatList)
	{
		fmtProp = {};
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, it.fmt, &fmtProp);
		VkFormatFeatureFlags requestedBits = 0;
		if (it.mustSupportAttachment)
		{
			if (it.isDepth)
				requestedBits |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
			else
				requestedBits |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
			if (!it.isDepth && it.mustSupportBlending)
				requestedBits |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
		}
		requestedBits |= VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
		requestedBits |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;

		if (fmtProp.optimalTilingFeatures == 0)
		{
			cemuLog_log(LogType::Force, "{} not supported", it.name);
		}
		else if ((fmtProp.optimalTilingFeatures & requestedBits) != requestedBits)
		{
			//std::string missingStr;
			//missingStr.assign(fmt::format("{} missing features:", it.name));
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && !it.isDepth && it.mustSupportAttachment)
			//	missingStr.append(" COLOR_ATTACHMENT");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) && !it.isDepth && it.mustSupportBlending)
			//	missingStr.append(" COLOR_ATTACHMENT_BLEND");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) && it.isDepth && it.mustSupportAttachment)
			//	missingStr.append(" DEPTH_ATTACHMENT");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
			//	missingStr.append(" TRANSFER_DST");
			//if (!(fmtProp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
			//	missingStr.append(" SAMPLED_IMAGE");
			//cemuLog_log(LogType::Force, "{}", missingStr.c_str());
		}
	}
}

static bool WyImguiMergeEnabled()
{
#if defined(__ANDROID__)
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.imguimerge", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_enabled;
#else
	return false;
#endif
}

void VulkanRenderer::wyEndSwapchainPassIfOpen()
{
	if (!m_wySwapchainPassOpen)
		return;
	vkCmdEndRenderPass(m_state.currentCommandBuffer);
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);
	m_wySwapchainPassOpen = false;
	m_wyImguiInSwapchainPass = false;
	m_wySwapchainPassMainWindow = false;
	m_wySwapchainPassImageIndex = -1;
	m_state.currentPipeline = VK_NULL_HANDLE;
}

bool VulkanRenderer::ImguiBegin(bool mainWindow)
{
	if (!Renderer::ImguiBegin(mainWindow))
	{
		wyEndSwapchainPassIfOpen();
		return false;
	}

	auto& chainInfo = GetChainInfo(mainWindow);

	if (!AcquireNextSwapchainImage(mainWindow))
	{
		wyEndSwapchainPassIfOpen();
		return false;
	}

	const bool l_merge = WyImguiMergeEnabled();
	if (l_merge && m_wySwapchainPassOpen && m_wySwapchainPassMainWindow == mainWindow &&
		m_wySwapchainPassImageIndex == chainInfo.swapchainImageIndex && ImGui_ImplVulkan_HasFontsTexture())
	{
		// Render ImGui overlay directly inside the open m_swapchainRenderPass (compatible single-color RP),
		// eliminating the separate 1080p m_imguiRenderPass LOAD+STORE roundtrip through DRAM.
		m_wyImguiInSwapchainPass = true;
		m_wyImguiDeferredFb = VK_NULL_HANDLE;
		ImGui_UpdateWindowInformation(mainWindow);
		ImGui::NewFrame();
		return true;
	}

	wyEndSwapchainPassIfOpen();
	draw_endRenderPass();
	m_state.currentPipeline = VK_NULL_HANDLE;

	ImGui_ImplVulkan_CreateFontsTexture(m_state.currentCommandBuffer);
	m_wyImguiInSwapchainPass = false;
	if (l_merge)
	{
		m_wyImguiDeferredFb = chainInfo.m_swapchainFramebuffers[chainInfo.swapchainImageIndex];
		m_wyImguiDeferredExt = chainInfo.getExtent();
	}
	else
	{
		ImGui_ImplVulkan_NewFrame(m_state.currentCommandBuffer, chainInfo.m_swapchainFramebuffers[chainInfo.swapchainImageIndex], chainInfo.getExtent());
	}
	ImGui_UpdateWindowInformation(mainWindow);
	ImGui::NewFrame();
	return true;
}

void VulkanRenderer::ImguiEnd()
{
	ImGui::Render();
	ImDrawData* l_drawData = ImGui::GetDrawData();
	const bool l_hasDraw = l_drawData && l_drawData->TotalVtxCount > 0 && l_drawData->CmdListsCount > 0;
	if (m_wyImguiInSwapchainPass)
	{
		if (l_hasDraw)
			ImGui_ImplVulkan_RenderDrawData(l_drawData, m_state.currentCommandBuffer);
		wyEndSwapchainPassIfOpen();
		return;
	}
	if (m_wyImguiDeferredFb != VK_NULL_HANDLE)
	{
		if (l_hasDraw)
		{
			ImGui_ImplVulkan_NewFrame(m_state.currentCommandBuffer, m_wyImguiDeferredFb, m_wyImguiDeferredExt);
			ImGui_ImplVulkan_RenderDrawData(l_drawData, m_state.currentCommandBuffer);
			vkCmdEndRenderPass(m_state.currentCommandBuffer);
			vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
			vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);
		}
		m_wyImguiDeferredFb = VK_NULL_HANDLE;
		return;
	}
	ImGui_ImplVulkan_RenderDrawData(l_drawData, m_state.currentCommandBuffer);
	vkCmdEndRenderPass(m_state.currentCommandBuffer);

	// restore viewport and scissor box
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);
}

ImTextureID VulkanRenderer::GenerateTexture(const std::vector<uint8>& data, const Vector2i& size)
{
	try
	{
		std::vector <uint8> tmp(size.x * size.y * 4);
		for (size_t i = 0; i < data.size() / 3; ++i)
		{
			tmp[(i * 4) + 0] = data[(i * 3) + 0];
			tmp[(i * 4) + 1] = data[(i * 3) + 1];
			tmp[(i * 4) + 2] = data[(i * 3) + 2];
			tmp[(i * 4) + 3] = 0xFF;
		}
		return (ImTextureID)ImGui_ImplVulkan_GenerateTexture(m_state.currentCommandBuffer, tmp, size);
	}
	catch (const std::exception& ex)
	{
		cemuLog_log(LogType::Force, "can't generate imgui texture: {}", ex.what());
		return nullptr;
	}
}

void VulkanRenderer::DeleteTexture(ImTextureID id)
{
	WaitDeviceIdle();
	ImGui_ImplVulkan_DeleteTexture(id);
}

void VulkanRenderer::DeleteFontTextures()
{
	WaitDeviceIdle();
	ImGui_ImplVulkan_DestroyFontsTexture();
}


bool VulkanRenderer::BeginFrame(bool mainWindow)
{
	wyEndSwapchainPassIfOpen();
	if (!AcquireNextSwapchainImage(mainWindow))
		return false;

	auto& chainInfo = GetChainInfo(mainWindow);

	VkClearColorValue clearColor{ 0, 0, 0, 0 };
	ClearColorImageRaw(chainInfo.m_swapchainImages[chainInfo.swapchainImageIndex], 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

	// mark current swapchain image as well defined
	chainInfo.hasDefinedSwapchainImage = true;

	return true;
}

void VulkanRenderer::DrawEmptyFrame(bool mainWindow)
{
	if (!BeginFrame(mainWindow))
		return;
	SwapBuffers(mainWindow, !mainWindow);
}

void VulkanRenderer::InitFirstCommandBuffer()
{
	cemu_assert_debug(m_state.currentCommandBuffer == nullptr);
	// m_commandBufferIndex always points to the currently used command buffer, so we set it to 0
	m_commandBufferIndex = 0;
	m_commandBufferSyncIndex = 0;

	m_state.currentCommandBuffer = m_commandBuffers[m_commandBufferIndex];
	vkResetFences(m_logicalDevice, 1, &m_cmdBufferFences[m_commandBufferIndex]);
	m_wySubpassReorderSecUsed[m_commandBufferIndex] = 0;
	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(m_state.currentCommandBuffer, &beginInfo);

	if (m_gpuTsQueryPool) // OE345b
	{
		vkCmdResetQueryPool(m_state.currentCommandBuffer, m_gpuTsQueryPool, m_commandBufferIndex * 2, 2);
		vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, m_gpuTsQueryPool, m_commandBufferIndex * 2);
	}
	// OE361: 本命令缓冲的 pass 时间戳槽位清零
	if (m_gpuPassTsPool)
	{
		const bool l_act = WyR17Probes::TsEnabled() || m_wyGpuProbeAlways || (!m_wyGpuProbeOneShotDone && LatteGPUState.frameCounter >= 6400 && LatteGPUState.frameCounter < 6412);
		m_gpuPassTsActive[m_commandBufferIndex] = l_act;
		m_gpuPassTsNum[m_commandBufferIndex] = 0;
		m_gpuPassTsOpen[m_commandBufferIndex] = -1;
		if (l_act)
		{
			if (WyPerf_B1ShadowEnabled())
				WyPerf_B1ShadowResetCmdBuf(m_commandBufferIndex);
			vkCmdResetQueryPool(m_state.currentCommandBuffer, m_gpuPassTsPool, m_commandBufferIndex * kWyGpuPassTsMax * 2, kWyGpuPassTsMax * 2);
		}
	}
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);

	m_state.resetCommandBufferState();
}

static std::atomic<uint64> g_r17TsDropCopy{ 0 };
static std::atomic<uint64> g_r17TsDropBreak{ 0 };
static std::atomic<uint64> g_r17TsDropOther{ 0 };

void VulkanRenderer::ProcessFinishedCommandBuffers()
{
	bool finishedCmdBuffers = false;
	static uint64 s_r17TsAllCbNs = 0; // R140: monotonic total GPU ns when r17ts=1 (never cleared by perfmon)
	while (m_commandBufferSyncIndex != m_commandBufferIndex)
	{
		VkResult fenceStatus = vkGetFenceStatus(m_logicalDevice, m_cmdBufferFences[m_commandBufferSyncIndex]);
		if (fenceStatus == VK_SUCCESS)
		{
			// OE345b: accumulate GPU execution time of this command buffer
			if (m_gpuTsQueryPool)
			{
				uint64 ts[2] = { 0, 0 };
				if (vkGetQueryPoolResults(m_logicalDevice, m_gpuTsQueryPool, m_commandBufferSyncIndex * 2, 2,
					sizeof(ts), ts, sizeof(uint64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
				{
					if (ts[1] > ts[0])
					{
						// OE381g: keep fractional timestampPeriod instead of rounding it to an integer ns/tick.
						const uint64 l_cbGpuNs = (uint64)((double)(ts[1] - ts[0]) * m_gpuTsPeriodNs + 0.5);
						performanceMonitor.gpuExecuteNsAccum += l_cbGpuNs;
						performanceMonitor.gpuExecuteSamples++;
						if (WyR17Probes::TsEnabled())
							s_r17TsAllCbNs += l_cbGpuNs;
					}
					// OE398: S1(a) correlate this command buffer's GPU tick interval with its frame
					if (WyPerf_FrameCorrEnabled())
						WyPerf_FrameCorrOnGpuFinished(m_commandBufferSyncIndex, ts[0], ts[1], m_gpuTsPeriodNs, PPCTimer_getRawTsc());
				}
			}
			// OE361: 累加每个 render pass 的 GPU 时间，按 RT 尺寸分桶
			if (m_gpuPassTsPool && m_gpuPassTsNum[m_commandBufferSyncIndex] > 0)
			{
				const uint32 l_n = m_gpuPassTsNum[m_commandBufferSyncIndex];
				static uint64 ts[2 * kWyGpuPassTsMax];
				static uint64 l_b1Ns[kWyGpuPassTsMax];
				const bool l_b1ShadowOn = WyPerf_B1ShadowEnabled();
				if (l_b1ShadowOn)
				{
					for (uint32 i = 0; i < l_n; ++i)
						l_b1Ns[i] = 0;
				}
				const bool l_osActive = !m_wyGpuProbeAlways && !m_wyGpuProbeOneShotDone;
				const VkResult l_qr = vkGetQueryPoolResults(m_logicalDevice, m_gpuPassTsPool,
					m_commandBufferSyncIndex * kWyGpuPassTsMax * 2, l_n * 2, l_n * 2 * sizeof(uint64), ts, sizeof(uint64),
					l_osActive ? (VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) : VK_QUERY_RESULT_64_BIT);
				if (l_osActive)
				{
					static uint32 s_osDbg = 0;
					if (s_osDbg < 4)
					{
						s_osDbg++;
						cemuLog_log(LogType::Force, "WYGPUPROF_DBG #{}: f={} l_n={} qr={} ts0={} ts1={} per={}",
							s_osDbg, LatteGPUState.frameCounter, l_n, (int)l_qr, ts[0], ts[1], m_gpuTsPeriodNs);
					}
				}
				if (l_qr == VK_SUCCESS)
				{
					const double l_period = m_gpuTsPeriodNs;
					const uint32* l_key = m_gpuPassTsKey + m_commandBufferSyncIndex * kWyGpuPassTsMax;
					const uint64* l_aux = m_gpuPassTsAux + m_commandBufferSyncIndex * kWyGpuPassTsMax;
					const WyGpuPassMeta* l_meta = m_gpuPassTsMeta ? (m_gpuPassTsMeta + m_commandBufferSyncIndex * kWyGpuPassTsMax) : nullptr;
					// OE367b: debug.andwellu.passlog=N 时，转储后续 8 个命令缓冲内按执行顺序的全部 pass/探针
					bool l_wyPassLog = false;
					{
						static bool s_wyPassLogDone = false;
						static int s_wyPassLogLeft = 0;
						if (!s_wyPassLogDone && s_wyPassLogLeft == 0)
						{
							char l_pl[PROP_VALUE_MAX] = { 0 };
							if (__system_property_get("debug.andwellu.passlog", l_pl) > 0)
							{
								const int l_thr = std::atoi(l_pl);
								if (l_thr > 0 && LatteGPUState.frameCounter >= (uint32)l_thr)
									s_wyPassLogLeft = 8;
							}
						}
						if (s_wyPassLogLeft > 0)
						{
							l_wyPassLog = true;
							if (--s_wyPassLogLeft == 0)
								s_wyPassLogDone = true;
						}
					}
					if (l_wyPassLog)
						cemuLog_log(LogType::Force, "O367PB frame={} n={}", LatteGPUState.frameCounter, l_n);
					for (uint32 i = 0; i < l_n; ++i)
					{
						performanceMonitor.wyGpuPassTotal++;
						const bool l_pdTarget = l_meta &&
							WyPassDetailIsTarget(l_key[i], (uint32)((l_aux[i] >> 32) & 0xFFu), (uint32)((l_aux[i] >> 40) & 0xFFu));
						if (l_pdTarget)
						{
							performanceMonitor.wyPdTargetPass++;
							if (!l_meta[i].valid)
								performanceMonitor.wyPdTargetNoMeta++;
						}
						if (ts[i * 2 + 1] <= ts[i * 2])
						{
							if (l_pdTarget && l_meta[i].valid)
							{
								performanceMonitor.wyPdTargetInv++;
								// OE394: valid meta lets us attribute 8-15 draw invalids separately.
								if (WyPerf_Pass815ProfEnabled() && l_meta[i].draws >= 8 && l_meta[i].draws <= 15)
								{
									performanceMonitor.wyP815InvCnt++;
									performanceMonitor.wyP815InvDraws += l_meta[i].draws;
								}
							}
							continue;
						}
						const uint64 l_ns = (uint64)((double)(ts[i * 2 + 1] - ts[i * 2]) * l_period + 0.5);
						if (l_meta && l_meta[i].valid)
							AndWellUS1kPass::OnPass(l_meta[i], l_ns, LatteGPUState.frameCounter);
						if (l_b1ShadowOn)
							l_b1Ns[i] = l_ns;
						if (l_pdTarget && l_meta[i].valid)
							WyPerf_RecordGpuPassDetail(l_ns, l_meta[i]);
						if (l_wyPassLog && i < 400)
						{
							const WyGpuPassMeta& lm = l_meta ? l_meta[i] : WyGpuPassMeta{};
							cemuLog_log(LogType::Force, "O367P #{} aux={:08x} ext={:08x} us={} dr={} vs={} ar={} sc={} rm={} ld={:x} st={:x} cf={} df={} rsn={} vp={:016x} vsd={:016x} psd={:016x} dd={} mvs={} mps={} mp={} covf={}",
								i, (uint32)l_aux[i], l_key[i], (uint32)(l_ns / 1000),
								lm.draws, (uint32)lm.verts, (uint32)(lm.area >> 10), (uint32)(lm.scissorArea >> 10),
								lm.reason, lm.loadMask, lm.storeMask, lm.cf, lm.df,
								(lm.valid ? 1u : 0u), (unsigned long long)lm.pipeHash, (unsigned long long)lm.domVS, (unsigned long long)lm.domPS,
								lm.domDraws, lm.multiVS, lm.multiPS, lm.multiPipe, lm.comboOvf);
						}
						sint32 l_slot = -1;
						for (uint32 k = 0; k < performanceMonitor.wyGpuPassN; ++k)
							if (performanceMonitor.wyGpuPassKey[k] == l_key[i]) { l_slot = (sint32)k; break; }
						if (l_slot < 0 && performanceMonitor.wyGpuPassN < 16)
						{
							l_slot = (sint32)performanceMonitor.wyGpuPassN++;
							performanceMonitor.wyGpuPassKey[l_slot] = l_key[i];
							performanceMonitor.wyGpuPassNs[l_slot] = 0;
							performanceMonitor.wyGpuPassCnt[l_slot] = 0;
						}
						if (l_slot >= 0)
						{
							performanceMonitor.wyGpuPassNs[l_slot] += l_ns;
							performanceMonitor.wyGpuPassCnt[l_slot]++;
						}
						// OE366b: 按 FBO 指针归因
						performanceMonitor.wyGpuFboTotal++;
						if (l_aux[i] != 0)
						{
							sint32 l_fs = -1;
							for (uint32 k = 0; k < performanceMonitor.wyGpuFboN; ++k)
								if (performanceMonitor.wyGpuFboKey[k] == l_aux[i]) { l_fs = (sint32)k; break; }
							if (l_fs < 0 && performanceMonitor.wyGpuFboN < 24)
							{
								l_fs = (sint32)performanceMonitor.wyGpuFboN++;
								performanceMonitor.wyGpuFboKey[l_fs] = l_aux[i];
								performanceMonitor.wyGpuFboExt[l_fs] = l_key[i];
								performanceMonitor.wyGpuFboNs[l_fs] = 0;
								performanceMonitor.wyGpuFboCnt[l_fs] = 0;
							}
							if (l_fs >= 0)
							{
								performanceMonitor.wyGpuFboNs[l_fs] += l_ns;
								performanceMonitor.wyGpuFboCnt[l_fs]++;
							}
						}
					}
					// G-2B Round 17 (G12): guaranteed 1-shot GPU pass/clear/copy/selfsnap attribution dump
					struct WyOneShotBkt { uint32 key{0}; uint64 ns{0}; uint32 cnt{0}; };
					struct WyOneShotFbo { uint64 aux{0}; uint32 ext{0}; uint64 ns{0}; uint32 cnt{0}; };
					static WyOneShotBkt s_osBkt[24]{};
					static uint32 s_osBktN = 0;
					static WyOneShotFbo s_osFbo[32]{};
					static uint32 s_osFboN = 0;
					static uint32 s_osCmdBufs = 0;
					static uint32 s_osFirstF = 0;
					static uint32 s_osLastF = 0;
					static uint64 s_osCbSpanNs = 0;
					if (WyR17Probes::TsEnabled() && l_n > 0)
					{
						static uint64 s_r17CopyNs = 0, s_r17BreakNs = 0, s_r17PrevGpuNs = 0;
						static uint64 s_r17CopyCnt = 0, s_r17BreakCnt = 0;
						static uint64 s_r17CopyInNs = 0, s_r17CopyOutNs = 0, s_r17CopyInCnt = 0, s_r17CopyOutCnt = 0;
						static uint64 s_r17PreBarNs = 0, s_r17PostBarNs = 0, s_r17PreBarCnt = 0, s_r17PostBarCnt = 0;
						static uint64 s_r17SnapPostNs = 0, s_r17TgtPostNs = 0, s_r17SnapPostCnt = 0, s_r17TgtPostCnt = 0;
						static uint32 s_r17TsBucket = 0, s_r17TsLastFr = 0;
						for (uint32 i = 0; i < l_n; ++i)
						{
							if (ts[i * 2 + 1] <= ts[i * 2])
								continue;
							const uint64 l_ns = (uint64)((double)(ts[i * 2 + 1] - ts[i * 2]) * l_period + 0.5);
							if (l_key[i] == 0xFE000020u)
							{
								s_r17CopyNs += l_ns; s_r17CopyCnt++;
								// bit63 is tagged at record time by wyGpuProbeMarkBreak (nested inside break TS)
								if (l_aux[i] & (1ULL << 63)) { s_r17CopyInNs += l_ns; s_r17CopyInCnt++; }
								else { s_r17CopyOutNs += l_ns; s_r17CopyOutCnt++; }
							}
							else if (l_key[i] == 0xFE000021u) { s_r17BreakNs += l_ns; s_r17BreakCnt++; }
							else if (l_key[i] == 0xFE000030u) { s_r17PreBarNs += l_ns; s_r17PreBarCnt++; }
							else if (l_key[i] == 0xFE000031u) { s_r17PostBarNs += l_ns; s_r17PostBarCnt++; }
							else if (l_key[i] == 0xFE000032u) { s_r17SnapPostNs += l_ns; s_r17SnapPostCnt++; }
							else if (l_key[i] == 0xFE000033u) { s_r17TgtPostNs += l_ns; s_r17TgtPostCnt++; }
						}
						const uint32 curFr = LatteGPUState.frameCounter;
						if (s_r17TsLastFr == 0) { s_r17TsLastFr = curFr; s_r17PrevGpuNs = s_r17TsAllCbNs; }
						else if (curFr >= s_r17TsLastFr + 300)
						{
							const uint32 dFr = std::max<uint32>(1, curFr - s_r17TsLastFr);
							const uint64 curGpuNs = s_r17TsAllCbNs;
							const uint64 totNs = (curGpuNs >= s_r17PrevGpuNs) ? (curGpuNs - s_r17PrevGpuNs) : 0;
							s_r17PrevGpuNs = curGpuNs;
							s_r17TsLastFr = curFr;
							const double copyMs = (double)s_r17CopyNs / (1e6 * dFr);
							const double breakMs = (double)s_r17BreakNs / (1e6 * dFr);
							const double totMs = (double)totNs / (1e6 * dFr);
							const double drawMs = std::max(0.0, totMs - copyMs - breakMs);
							// S1d mutually-exclusive decomposition (Qoder/AG agreed):
							// raw sum double-counts copies nested inside break; only subtract copyInBreak.
							const double copyInMs = (double)s_r17CopyInNs / (1e6 * dFr);
							const double copyOutMs = (double)s_r17CopyOutNs / (1e6 * dFr);
							const double brkExclMs = std::max(0.0, breakMs - copyInMs);
							const double totExclMs = std::max(0.0, totMs - copyInMs);
							const double passMs = std::max(0.0, totExclMs - brkExclMs - copyOutMs);
							const bool l_copyPart = ((s_r17CopyInCnt + s_r17CopyOutCnt) == s_r17CopyCnt);
							const bool l_sumOk = (totExclMs + 0.05 >= brkExclMs + copyOutMs);
							const char* l_ident = (l_copyPart && l_sumOk) ? "OK" : "MISMATCH";
							const uint64 dC = g_r17TsDropCopy.exchange(0, std::memory_order_relaxed);
							const uint64 dB = g_r17TsDropBreak.exchange(0, std::memory_order_relaxed);
							const uint64 dO = g_r17TsDropOther.exchange(0, std::memory_order_relaxed);
							const uint64 dAll = dC + dB + dO;
							cemuLog_log(LogType::Force, "R17TS bucket={} fr={} frames={} copyMs/f={:.2f} copyCnt/f={:.1f} breakMs/f={:.2f} breakCnt/f={:.1f} drawMs/f={:.2f} totalGpuMs/f={:.2f} dropCnt/f={:.1f}(c={} b={} o={}) copyInMs/f={:.2f} copyOutMs/f={:.2f} copyInCnt/f={:.1f} copyOutCnt/f={:.1f} brkInclMs/f={:.2f} brkExclMs/f={:.2f} totExclMs/f={:.2f} passMs/f={:.2f} ident={}",
								s_r17TsBucket++, curFr, dFr, copyMs, (double)s_r17CopyCnt / dFr, breakMs, (double)s_r17BreakCnt / dFr, drawMs, totMs, (double)dAll / dFr, dC, dB, dO,
								copyInMs, copyOutMs, (double)s_r17CopyInCnt / dFr, (double)s_r17CopyOutCnt / dFr,
								breakMs, brkExclMs, totExclMs, passMs, l_ident);
							s_r17CopyNs = 0; s_r17BreakNs = 0; s_r17CopyCnt = 0; s_r17BreakCnt = 0;
							s_r17CopyInNs = 0; s_r17CopyOutNs = 0; s_r17CopyInCnt = 0; s_r17CopyOutCnt = 0;
							if (s_r17PreBarCnt || s_r17PostBarCnt || s_r17SnapPostCnt || s_r17TgtPostCnt)
							{
								extern uint64 g_wys1hSnaps;
								extern uint64 g_wys1hCandLayout;
								const double preMs = (double)s_r17PreBarNs / (1e6 * dFr);
								const double postMs = (double)s_r17PostBarNs / (1e6 * dFr);
								const double snapPostMs = (double)s_r17SnapPostNs / (1e6 * dFr);
								const double tgtPostMs = (double)s_r17TgtPostNs / (1e6 * dFr);
								const double barMs = preMs + postMs + snapPostMs + tgtPostMs;
								const double share = (barMs + copyMs > 1e-9) ? (barMs / (barMs + copyMs)) : 0.0;
								const double candPct = g_wys1hSnaps ? (100.0 * (double)g_wys1hCandLayout / (double)g_wys1hSnaps) : 0.0;
								const double upperMs = barMs * candPct / 100.0;
								cemuLog_log(LogType::Force, "[S1H] fr={} preBarMs/f={:.2f}({:.1f}/f) copyMs/f={:.2f}({:.1f}/f) postBarMs/f={:.2f}({:.1f}/f) snapPostMs/f={:.2f}({:.1f}/f) tgtPostMs/f={:.2f}({:.1f}/f) barrierShare={:.1f}% candLayoutPct={:.1f}% upperTrimMs/f={:.2f} snaps={} candLayout={}",
									curFr, preMs, (double)s_r17PreBarCnt / dFr, copyMs, (double)s_r17CopyCnt / dFr,
									postMs, (double)s_r17PostBarCnt / dFr, snapPostMs, (double)s_r17SnapPostCnt / dFr,
									tgtPostMs, (double)s_r17TgtPostCnt / dFr, share * 100.0, candPct, upperMs,
									g_wys1hSnaps, g_wys1hCandLayout);
							}
							s_r17PreBarNs = 0; s_r17PostBarNs = 0; s_r17PreBarCnt = 0; s_r17PostBarCnt = 0;
							s_r17SnapPostNs = 0; s_r17TgtPostNs = 0; s_r17SnapPostCnt = 0; s_r17TgtPostCnt = 0;
						}
					}
					if (!WyR17Probes::TsEnabled() && !m_wyGpuProbeAlways && !m_wyGpuProbeOneShotDone && l_n > 0)
					{
						if (m_gpuTsQueryPool)
						{
							uint64 cbTs[2] = { 0, 0 };
							if (vkGetQueryPoolResults(m_logicalDevice, m_gpuTsQueryPool, m_commandBufferSyncIndex * 2, 2,
								sizeof(cbTs), cbTs, sizeof(uint64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && cbTs[1] > cbTs[0])
								s_osCbSpanNs += (uint64)((double)(cbTs[1] - cbTs[0]) * l_period + 0.5);
						}
						s_osCmdBufs++;
						if (s_osCmdBufs <= 2)
						{
							for (uint32 i = 0; i < l_n; ++i)
							{
								const double ms = (ts[i * 2 + 1] > ts[i * 2]) ? (double)(ts[i * 2 + 1] - ts[i * 2]) * l_period * 1e-6 : 0.0;
								const uint32 key = l_key[i];
								const uint32 low = (uint32)(l_aux[i] & 0xFFFFFu);
								const uint32 cf = (uint32)((l_aux[i] >> 32) & 0xFFu);
								const uint32 df = (uint32)((l_aux[i] >> 40) & 0xFFu);
								if (key == 0xFE000001u)
									cemuLog_log(LogType::Force, "WYPASSMS cb={} ts={}: Clr ms={:.3f}", s_osCmdBufs, i, ms);
								else if (key == 0xFE000002u)
									cemuLog_log(LogType::Force, "WYPASSMS cb={} ts={}: Cpy ms={:.3f}", s_osCmdBufs, i, ms);
								else if (key == 0xFE000003u)
									cemuLog_log(LogType::Force, "WYPASSMS cb={} ts={}: SSnap ms={:.3f}", s_osCmdBufs, i, ms);
								else if (key == 0xFE000020u || key == 0xFE000021u)
									; // summarized in R17TS every 300 frames
								else if (key == 0xFE000011u)
									cemuLog_log(LogType::Force, "WYPASSMS cb={} ts={}: RingCpy ms={:.3f}", s_osCmdBufs, i, ms);
								else
									cemuLog_log(LogType::Force, "WYPASSMS cb={} ts={}: {}x{} fbo={:05x} cf={} df={} ms={:.3f}", s_osCmdBufs, i, key >> 16, key & 0xFFFFu, low, cf, df, ms);
							}
						}
						if (s_osFirstF == 0) s_osFirstF = LatteGPUState.frameCounter;
						s_osLastF = LatteGPUState.frameCounter;
						for (uint32 i = 0; i < l_n; ++i)
						{
							if (ts[i * 2 + 1] <= ts[i * 2])
								continue;
							const uint64 l_ns = (uint64)((double)(ts[i * 2 + 1] - ts[i * 2]) * l_period + 0.5);
							sint32 bs = -1;
							for (uint32 k = 0; k < s_osBktN; ++k)
								if (s_osBkt[k].key == l_key[i]) { bs = (sint32)k; break; }
							if (bs < 0 && s_osBktN < 24)
								bs = (sint32)s_osBktN++;
							if (bs >= 0) { s_osBkt[bs].key = l_key[i]; s_osBkt[bs].ns += l_ns; s_osBkt[bs].cnt++; }
							if (l_aux[i] != 0)
							{
								sint32 fs = -1;
								for (uint32 k = 0; k < s_osFboN; ++k)
									if (s_osFbo[k].aux == l_aux[i]) { fs = (sint32)k; break; }
								if (fs < 0 && s_osFboN < 32)
									fs = (sint32)s_osFboN++;
								if (fs >= 0) { s_osFbo[fs].aux = l_aux[i]; s_osFbo[fs].ext = l_key[i]; s_osFbo[fs].ns += l_ns; s_osFbo[fs].cnt++; }
							}
						}
						if (s_osCmdBufs >= 10 && s_osBktN > 0)
						{
							m_wyGpuProbeOneShotDone = true;
							std::sort(s_osBkt, s_osBkt + s_osBktN, [](const WyOneShotBkt& a, const WyOneShotBkt& b) { return a.ns > b.ns; });
							std::sort(s_osFbo, s_osFbo + s_osFboN, [](const WyOneShotFbo& a, const WyOneShotFbo& b) { return a.ns > b.ns; });
							uint64 l_totNs = 0;
							for (uint32 k = 0; k < s_osBktN; ++k) l_totNs += s_osBkt[k].ns;
							const double l_frames = (double)std::max<uint32>(1u, s_osCmdBufs);
							const double l_invF = 1.0 / l_frames;
							std::string l_s;
							for (uint32 k = 0; k < s_osBktN && k < 14; ++k)
							{
								char l_b[96];
								const uint32 key = s_osBkt[k].key;
								const double msF = (double)s_osBkt[k].ns * 1e-6 * l_invF;
								const double cntF = (double)s_osBkt[k].cnt * l_invF;
								if (key == 0xFE000001u) snprintf(l_b, sizeof(l_b), " Clr=%.2fms(%.1f/f)", msF, cntF);
								else if (key == 0xFE000002u) snprintf(l_b, sizeof(l_b), " Cpy=%.2fms(%.1f/f)", msF, cntF);
								else if (key == 0xFE000003u) snprintf(l_b, sizeof(l_b), " SSnap=%.2fms(%.1f/f)", msF, cntF);
								else if (key == 0xFE000011u) snprintf(l_b, sizeof(l_b), " RingCpy=%.2fms(%.1f/f)", msF, cntF);
								else snprintf(l_b, sizeof(l_b), " %ux%u=%.2fms(%.1f/f)", key >> 16, key & 0xFFFFu, msF, cntF);
								l_s += l_b;
							}
							const double l_cbMsF = (double)s_osCbSpanNs * 1e-6 * l_invF;
							const double l_sumMsF = (double)l_totNs * 1e-6 * l_invF;
							cemuLog_log(LogType::Force, "WYGPUPROF f={}..{} cb={} (estF={:.1f}) cbSpan={:.2f}ms/f sum={:.2f}ms/f gap={:.2f}ms/f |{}", s_osFirstF, s_osLastF, s_osCmdBufs, l_frames, l_cbMsF, l_sumMsF, l_cbMsF - l_sumMsF, l_s);
							std::string l_fs;
							for (uint32 k = 0; k < s_osFboN && k < 12; ++k)
							{
								char l_b[128];
								const uint32 ext = s_osFbo[k].ext;
								const uint32 low = (uint32)(s_osFbo[k].aux & 0xFFFFFFFFu);
								const uint32 cf = (uint32)((s_osFbo[k].aux >> 32) & 0xFFu);
								const uint32 df = (uint32)((s_osFbo[k].aux >> 40) & 0xFFu);
								snprintf(l_b, sizeof(l_b), " [%ux%u:%x cf=%u df=%u]=%.2fms(%.1f/f)",
									ext >> 16, ext & 0xFFFFu, low & 0xFFFFFu, cf, df,
									(double)s_osFbo[k].ns * 1e-6 * l_invF, (double)s_osFbo[k].cnt * l_invF);
								l_fs += l_b;
							}
							cemuLog_log(LogType::Force, "WYGPUPROF_FBO |{}", l_fs);
						}
					}
					if (l_b1ShadowOn)
						WyPerf_B1ShadowAnalyzeCmdBuf(m_commandBufferSyncIndex, l_n, l_b1Ns);
				}
				else if (m_gpuPassTsMeta)
				{
					if (l_b1ShadowOn)
						WyPerf_B1ShadowNoteQueryFail(l_n);
					// OE386: query result unavailable -> target passes present are unresolved, not silently dropped.
					const uint32* l_key = m_gpuPassTsKey + m_commandBufferSyncIndex * kWyGpuPassTsMax;
					const uint64* l_aux = m_gpuPassTsAux + m_commandBufferSyncIndex * kWyGpuPassTsMax;
					const WyGpuPassMeta* l_meta = m_gpuPassTsMeta + m_commandBufferSyncIndex * kWyGpuPassTsMax;
					for (uint32 i = 0; i < l_n; ++i)
					{
						if (!WyPassDetailIsTarget(l_key[i], (uint32)((l_aux[i] >> 32) & 0xFFu), (uint32)((l_aux[i] >> 40) & 0xFFu)))
							continue;
						performanceMonitor.wyPdTargetPass++;
						if (l_meta[i].valid)
						{
							performanceMonitor.wyPdTargetQFail++;
							// OE394: keep query-failed 8-15 draw count separate from grouped passes.
							if (WyPerf_Pass815ProfEnabled() && l_meta[i].draws >= 8 && l_meta[i].draws <= 15)
							{
								performanceMonitor.wyP815QFailCnt++;
								performanceMonitor.wyP815QFailDraws += l_meta[i].draws;
							}
						}
						else
							performanceMonitor.wyPdTargetNoMeta++;
					}
				}
				m_gpuPassTsNum[m_commandBufferSyncIndex] = 0;
			}
			ProcessDestructionQueue();
			m_uniformVarBufferReadIndex = m_cmdBufferUniformRingbufIndices[m_commandBufferSyncIndex];
			m_commandBufferSyncIndex = (m_commandBufferSyncIndex + 1) % m_commandBuffers.size();
			memoryManager->cleanupBuffers(m_countCommandBufferFinished);
			memoryManager->wyLogMemoryStatsOnce();
			m_countCommandBufferFinished++;
			finishedCmdBuffers = true;
			continue;
		}
		else if (fenceStatus == VK_NOT_READY)
		{
			// not signaled
			break;
		}
		UnrecoverableError(fmt::format("vkGetFenceStatus returned unexpected error {}", (sint32)fenceStatus).c_str());
	}
	if (finishedCmdBuffers)
	{
		LatteTextureReadback_UpdateFinishedTransfers(false);
	}
}

void VulkanRenderer::WaitForNextFinishedCommandBuffer()
{
	cemu_assert_debug(m_commandBufferSyncIndex != m_commandBufferIndex);
	// wait on least recently submitted command buffer
	const bool l_c1st = WyCmdStatsEnabled();
	const bool l_m5on = WyR17Probes::M5Enabled();
	const uint64 l_fT0 = l_c1st ? WyPerf_GetThreadCpuNs() : 0;
	const auto l_m5W0 = l_m5on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	VkResult result = vkWaitForFences(m_logicalDevice, 1, &m_cmdBufferFences[m_commandBufferSyncIndex], true, m_wyStagingBudgetFlush ? 500'000'000ULL : UINT64_MAX);
	if (l_m5on)
	{
		const uint64 l_m5Ns = (uint64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - l_m5W0).count();
		WyR17Probes::M5Tracker::Inst().OnFenceWaitNs(l_m5Ns);
	}
	if (l_c1st)
	{
		const uint64 l_fT1 = WyPerf_GetThreadCpuNs();
		if (l_fT1 != kWyCpuNsInvalid && l_fT1 >= l_fT0)
			performanceMonitor.c1FenceWaitNs.fetch_add(l_fT1 - l_fT0, std::memory_order_relaxed);
	}
	if (result == VK_TIMEOUT)
	{
		if (m_wyStagingBudgetFlush)
		{
			// Fence failed to signal within the staging-rotation budget: bail out instead of
			// deadlocking the CPU thread; the caller fails the upload and the allocator will
			// refuse to reuse still-pending ring slots, so no GPU resource is recycled early.
			static std::atomic<uint32> s_timeoutLog{ 0 };
			const uint32 l_n = s_timeoutLog.fetch_add(1, std::memory_order_relaxed) + 1;
			if (l_n <= 16 || (l_n % 256) == 0)
				cemuLog_log(LogType::Force, "AndWellUStagingFenceTimeout: syncIndex={} pending={} count={}", m_commandBufferSyncIndex, m_wyPendingAcquireCount, l_n);
			return;
		}
		cemuLog_log(LogType::Force, "vkWaitForFences: Returned VK_TIMEOUT on infinite fence");
	}
	else if (result != VK_SUCCESS)
	{
		UnrecoverableError(fmt::format("vkWaitForFences: Returned unhandled error {}", (sint32)result).c_str());
	}
	// process
	ProcessFinishedCommandBuffers();
}

bool VulkanRenderer::WyReclaimStagingBudget()
{
	const uint32 l_before = m_countCommandBufferFinished;
	ProcessFinishedCommandBuffers();
	bool l_progress = (m_countCommandBufferFinished != l_before);
	if (m_commandBufferSyncIndex == m_commandBufferIndex)
		return l_progress; // only the actively recording command buffer remains
	WaitForNextFinishedCommandBuffer();
	l_progress = l_progress || (m_countCommandBufferFinished != l_before);
	return l_progress;
}

bool VulkanRenderer::GetTextureMemoryStats(uint64& dedicatedBytes, uint64& heapAllocBytes, uint64& heapTotalBytes) const
{
	if (!memoryManager)
		return false;
	memoryManager->wyGetTextureMemoryStats(dedicatedBytes, heapAllocBytes, heapTotalBytes);
	return true;
}

bool VulkanRenderer::WyEnsureStagingCapacity(uint32 size, uint32 alignment)
{
	if (!memoryManager)
		return false;
	auto& l_alloc = memoryManager->getStagingAllocator();
	if (l_alloc.CanAllocateWithinBudget(size, alignment))
		return true;
	if (l_alloc.kStagingBudgetBytes < size)
	{
		static std::atomic<uint32> s_oversizeLog{ 0 };
		const uint32 l_n = s_oversizeLog.fetch_add(1, std::memory_order_relaxed) + 1;
		if (l_n <= 16 || (l_n % 256) == 0)
			cemuLog_log(LogType::Force, "AndWellUStagingReject: request={}MB exceeds hard budget {}MB count={}", (size + 1024 * 1024 - 1) / (1024 * 1024), l_alloc.kStagingBudgetBytes / (1024 * 1024), l_n);
		return false;
	}
	if (m_wyStagingBudgetFlush)
	{
		static std::atomic<uint32> s_reentryLog{ 0 };
		const uint32 l_n = s_reentryLog.fetch_add(1, std::memory_order_relaxed) + 1;
		if (l_n <= 16 || (l_n % 256) == 0)
			cemuLog_log(LogType::Force, "AndWellUStagingReentry: request={}KB count={}", (size + 1023) / 1024, l_n);
		return false;
	}
	m_wyStagingBudgetFlush = true;
	const auto l_stWaitT0 = std::chrono::steady_clock::now();
	bool l_ok = false;
	uint32 l_submits = 0;
	for (uint32 l_attempt = 0; l_attempt < 6 && !l_ok; ++l_attempt)
	{
		if (WyReclaimStagingBudget() && l_alloc.CanAllocateWithinBudget(size, alignment))
		{
			l_ok = true;
			break;
		}
		if (l_alloc.CanAllocateWithinBudget(size, alignment))
		{
			l_ok = true;
			break;
		}
		// Retreat the current command buffer only from this safe upload boundary. The
		// allocator itself never submits. Once it is retired, the next loop iteration
		// waits for its fence and makes its ring space reusable.
		if (l_submits < 3)
		{
			l_submits++;
			cemu_assert_debug(m_state.activeRenderpassFBO == nullptr);
			SubmitCommandBuffer();
			WyReclaimStagingBudget();
			if (l_alloc.CanAllocateWithinBudget(size, alignment))
			{
				l_ok = true;
				break;
			}
		}
		else
			break;
	}
	m_wyStagingBudgetFlush = false;
	const double l_stWaitMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_stWaitT0).count();
	if (l_stWaitMs >= 2.0)
	{
		static std::atomic<uint32> s_stWaitLog{ 0 };
		const uint32 l_wn = s_stWaitLog.fetch_add(1, std::memory_order_relaxed) + 1;
		if (l_wn <= 48 || (l_wn % 64) == 0)
			cemuLog_log(LogType::Force, "[STAGINGWAIT] #{} f={} reqKB={} submits={} ok={} took={:.2f}ms",
				l_wn, LatteGPUState.frameCounter, (size + 1023u) / 1024u, l_submits, l_ok ? 1 : 0, l_stWaitMs);
	}
	if (!l_ok)
	{
		static std::atomic<uint32> s_rotateFailLog{ 0 };
		const uint32 l_n = s_rotateFailLog.fetch_add(1, std::memory_order_relaxed) + 1;
		if (l_n <= 16 || (l_n % 128) == 0)
			cemuLog_log(LogType::Force, "AndWellUStagingReject: request={}KB cannot fit in {}MB budget (reserved={}MB submits={}) count={}",
				(size + 1023) / 1024, l_alloc.kStagingBudgetBytes / (1024 * 1024), l_alloc.GetReservedBytes() / (1024 * 1024), l_submits, l_n);
	}
	return l_ok;
}

extern void WyCpProfAddSubmitNs(uint64 ns);
extern void WyCpProfAddCopyClrNs(uint64 ns);
extern bool WyCpProfIsActive();
extern void WyCpProfAddBindVbNs(uint64 ns);
extern void WyCpProfAddUploadPartsNs(uint64 ns);

static uint64 s_wyStagingBytesSinceSubmit = 0;

static uint64 WyStagingEarlySubmitThresholdBytes()
{
	static int s_mb = -1;
	if (s_mb < 0)
	{
		s_mb = 32; // default 32 MB non-blocking chunk submit for staging pipelining
#if defined(__ANDROID__)
		char l_buf[PROP_VALUE_MAX] = {};
		if (__system_property_get("debug.andwellu.stagingsubmitmb", l_buf) > 0 && l_buf[0] != '\0')
		{
			const int l_v = std::atoi(l_buf);
			s_mb = (l_v >= 0 && l_v <= 256) ? l_v : 32;
		}
#endif
		cemuLog_log(LogType::Force, "AndWellU: stagingsubmitmb={}", s_mb);
	}
	return static_cast<uint64>(s_mb) * 1024ull * 1024ull;
}

void VulkanRenderer::SubmitCommandBuffer(VkSemaphore signalSemaphore, VkSemaphore waitSemaphore)
{
	const uint64 l_cpProfSubT0 = WyPerf_GetThreadCpuNs();
	const bool l_c1stats = WyCmdStatsEnabled();
	const uint64 l_c1T0 = l_c1stats ? WyPerf_GetThreadCpuNs() : 0;
	if (l_c1stats)
		performanceMonitor.c1SubTotal.fetch_add(1, std::memory_order_relaxed);
	draw_endRenderPass(WyFboBrkSubmit); // OE381v
	wySubpassReorderFlush("submit");
	wyEndSwapchainPassIfOpen();
	wyRingFlushIfPossible(); // G-2B Round 8: ensure any batched non-pass ring uploads are mirrored before submit
	m_wyPendingThresholdSubmit = false;
	s_wyStagingBytesSinceSubmit = 0;
	wyFlushPendingStreamoutCopies();
	wyFlushG2BPendingCopies("submit");
	// G-2C.3: explicit sync point - materialize queued clears before submitting this command buffer.
	wyFlushG2BPendingClears(WyFboBrkSubmit);
	// OE400: do NOT flush attach clears here; a pending clear may safely cross command-buffer
	// submission as long as no submitted command touches the texture. Every touch path
	// (sampling, copy, upload, readback, attachment begin) consumes or flushes it.
	(void)0;
	if (WyPerf_ClrBreakProfEnabled())
		WyPerf_ClrProfOnSubmit(GetCurrentCommandBufferId());
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnSubmit(GetCurrentCommandBufferId());

	occlusionQuery_notifyEndCommandBuffer();

	if (m_gpuTsQueryPool) // OE345b
		vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, m_gpuTsQueryPool, m_commandBufferIndex * 2 + 1);

	vkEndCommandBuffer(m_state.currentCommandBuffer);

	VkSubmitInfo submitInfo = {};
	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &m_state.currentCommandBuffer;

	// signal current command buffer semaphore
	const bool l_noPrevSem = WyG2BNoPrevSemEnabled();
	VkSemaphore signalSemArray[2];
	if (l_noPrevSem)
	{
		if (signalSemaphore != VK_NULL_HANDLE)
		{
			submitInfo.signalSemaphoreCount = 1;
			signalSemArray[0] = signalSemaphore;
			submitInfo.pSignalSemaphores = signalSemArray;
		}
		else
		{
			submitInfo.signalSemaphoreCount = 0;
			submitInfo.pSignalSemaphores = nullptr;
		}
	}
	else if (signalSemaphore != VK_NULL_HANDLE)
	{
		submitInfo.signalSemaphoreCount = 2;
		signalSemArray[0] = m_commandBufferSemaphores[m_commandBufferIndex]; // signal current
		signalSemArray[1] = signalSemaphore; // signal current
		submitInfo.pSignalSemaphores = signalSemArray;
	}
	else
	{
		submitInfo.signalSemaphoreCount = 1;
		submitInfo.pSignalSemaphores = &m_commandBufferSemaphores[m_commandBufferIndex]; // signal current
	}

	// wait for previous command buffer semaphore (omitted on same queue when g2b_noprevsem is enabled
	// so Adreno/Mali/PowerVR can overlap vertex/binning of submit N+1 with fragment work of submit N)
	VkSemaphore prevSem = GetLastSubmittedCmdBufferSemaphore();
	// G-2B: acquire semaphores deferred by AcquireNextSwapchainImage are waited here (the submit that
	// only carries backbuffer/present work). All-commands wait stage keeps the original, hazard-free
	// semantics for the swapchain image (layout transition / clear / blit happen strictly after the wait).
	const VkPipelineStageFlags semWaitStageMask[2 + kWyPendingAcquireMax] = {
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT };
	VkSemaphore waitSemArray[2 + kWyPendingAcquireMax];
	submitInfo.waitSemaphoreCount = 0;
	if (waitSemaphore != VK_NULL_HANDLE)
		waitSemArray[submitInfo.waitSemaphoreCount++] = waitSemaphore;
	for (uint32 l_pa = 0; l_pa < m_wyPendingAcquireCount; ++l_pa)
	{
		if (m_wyPendingAcquireSems[l_pa] != VK_NULL_HANDLE)
			waitSemArray[submitInfo.waitSemaphoreCount++] = m_wyPendingAcquireSems[l_pa];
		m_wyPendingAcquireSems[l_pa] = VK_NULL_HANDLE;
	}
	m_wyPendingAcquireCount = 0;
	if (!l_noPrevSem && m_numSubmittedCmdBuffers > 0)
		waitSemArray[submitInfo.waitSemaphoreCount++] = prevSem; // wait on semaphore from previous submit
	submitInfo.pWaitDstStageMask = submitInfo.waitSemaphoreCount ? semWaitStageMask : nullptr;
	submitInfo.pWaitSemaphores = submitInfo.waitSemaphoreCount ? waitSemArray : nullptr;

	const uint64 l_qT0 = l_c1stats ? WyPerf_GetThreadCpuNs() : 0;
	const VkResult result = vkQueueSubmit(m_graphicsQueue, 1, &submitInfo, m_cmdBufferFences[m_commandBufferIndex]);
	if (l_c1stats)
	{
		const uint64 l_qT1 = WyPerf_GetThreadCpuNs();
		if (l_qT1 != kWyCpuNsInvalid && l_qT1 >= l_qT0)
			performanceMonitor.c1QueueCpuNs.fetch_add(l_qT1 - l_qT0, std::memory_order_relaxed);
	}
	if (result == VK_SUCCESS)
		G2B::Submit(LatteGPUState.frameCounter, GetCurrentCommandBufferId(), (uint32)m_commandBufferIndex,
			(uint64_t)(uintptr_t)signalSemaphore, (uint64_t)(uintptr_t)waitSemaphore, (uint64_t)(uintptr_t)m_cmdBufferFences[m_commandBufferIndex]);
	if (result == VK_SUCCESS && WyPerf_FrameCorrEnabled()) // OE398: S1(a) same-frame correlation
		WyPerf_FrameCorrOnVulkanSubmit(m_commandBufferIndex, PPCTimer_getRawTsc());
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "VkQueueSubmit failed: result={} cmdBufferIndex={} syncIndex={} submitted={} recorded={} activePipeline={} viewport={}x{} signalSem={} waitSem={}",
			(sint32)result, m_commandBufferIndex, m_commandBufferSyncIndex, m_numSubmittedCmdBuffers, m_recordedDrawcalls,
			m_state.activePipelineInfo ? m_state.activePipelineInfo->stateHash : 0,
			m_state.currentViewport.width, m_state.currentViewport.height,
            (void*)signalSemaphore, (void*)waitSemaphore);

		// Dump the last recorded draw calls (oldest first, then newest).
		for (uint32 i = 0; i < m_lastDrawcalls.size(); i++)
		{
			const DebugLastDrawcall& rec = m_lastDrawcalls[(m_lastDrawcallIndex + i) % m_lastDrawcalls.size()];
			if (rec.stateHash == 0)
				continue;
			cemuLog_log(LogType::Force, "  lastDraw[{}] stateHash={:016x} minimalStateHash={:016x} vs={:016x} ps={:016x} count={} instances={} baseVertex={} baseInstance={} prim={} viewport=({},{}) {}x{}",
				i, rec.stateHash, rec.minimalStateHash, rec.vertexShaderHash, rec.pixelShaderHash,
				rec.vertexCount, rec.instanceCount, rec.baseVertex, rec.baseInstance, rec.primitiveMode,
				rec.viewportX, rec.viewportY, rec.viewportWidth, rec.viewportHeight);
		}

		if (m_featureControl.deviceExtensions.device_fault)
		{
			PFN_vkGetDeviceFaultInfoEXT getDeviceFaultInfo = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(m_logicalDevice, "vkGetDeviceFaultInfoEXT");
			if (getDeviceFaultInfo)
			{
				VkDeviceFaultCountsEXT faultCounts{};
				faultCounts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
				VkDeviceFaultInfoEXT faultInfo{};
				faultInfo.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
				VkDeviceFaultAddressInfoEXT addressInfos[8]{};
				VkDeviceFaultVendorInfoEXT vendorInfos[8]{};
				faultCounts.addressInfoCount = 8;
				faultCounts.vendorInfoCount = 8;
				faultInfo.pAddressInfos = addressInfos;
				faultInfo.pVendorInfos = vendorInfos;
				VkResult faultResult = getDeviceFaultInfo(m_logicalDevice, &faultCounts, &faultInfo);
				cemuLog_log(LogType::Force, "VK_EXT_device_fault result={} description='{}' addressInfoCount={} vendorInfoCount={}",
					(sint32)faultResult, faultInfo.description, faultCounts.addressInfoCount, faultCounts.vendorInfoCount);
				for (uint32 i = 0; i < faultCounts.addressInfoCount && i < 8; i++)
					cemuLog_log(LogType::Force, "  faultAddress[{}] type={} address={:016x} precision={}", i, (sint32)addressInfos[i].addressType, addressInfos[i].reportedAddress, addressInfos[i].addressPrecision);
			}
		}
		UnrecoverableError(fmt::format("failed to submit command buffer. Error {}", result).c_str());
	}
	m_numSubmittedCmdBuffers++;

	// check if any previously submitted command buffers have finished execution
	ProcessFinishedCommandBuffers();

	// Optional command-buffer-count throttle (debug.andwellu.maxinflightcb, default 0 = disabled).
	// Frame-level in-flight depth is already enforced in SwapBuffer() (debug.andwellu.inflight, default 2 frames);
	// capping raw command buffer count below a single frame's CB count stalls mid-frame and serializes CPU/GPU.
	const uint32 l_maxInFlightCb = WyMaxInFlightCmdBuffers();
	while (l_maxInFlightCb > 0 &&
		(m_numSubmittedCmdBuffers - m_countCommandBufferFinished) >= l_maxInFlightCb &&
		m_commandBufferSyncIndex != m_commandBufferIndex)
		WaitForNextFinishedCommandBuffer();

	// acquire next command buffer
	auto nextCmdBufferIndex = (m_commandBufferIndex + 1) % m_commandBuffers.size();
	if (nextCmdBufferIndex == m_commandBufferSyncIndex)
	{
		// force wait for the next command buffer
		cemuLog_logDebug(LogType::Force, "Vulkan: Waiting for available command buffer...");
		WaitForNextFinishedCommandBuffer();
	}
	m_cmdBufferUniformRingbufIndices[nextCmdBufferIndex] = m_cmdBufferUniformRingbufIndices[m_commandBufferIndex];
	m_commandBufferIndex = nextCmdBufferIndex;


	m_state.currentCommandBuffer = m_commandBuffers[m_commandBufferIndex];
	vkResetFences(m_logicalDevice, 1, &m_cmdBufferFences[m_commandBufferIndex]);
	m_wySubpassReorderSecUsed[m_commandBufferIndex] = 0;
	const uint64 l_rstT0 = l_c1stats ? WyPerf_GetThreadCpuNs() : 0;
	if (WyCmdPoolEnabled())
	{
		if (m_commandBufferIndex >= m_commandPools.size() || m_commandPools[m_commandBufferIndex] == VK_NULL_HANDLE)
			UnrecoverableError(fmt::format("cmdpool=1 but per-slot VkCommandPool missing for slot {}", m_commandBufferIndex).c_str());
		const VkResult l_rstRes = vkResetCommandPool(m_logicalDevice, m_commandPools[m_commandBufferIndex], 0);
		if (l_rstRes != VK_SUCCESS)
			UnrecoverableError(fmt::format("vkResetCommandPool failed: result={} slot={}", (sint32)l_rstRes, m_commandBufferIndex).c_str());
	}
	else
	{
		vkResetCommandBuffer(m_state.currentCommandBuffer, 0);
	}
	if (l_c1stats)
	{
		const uint64 l_rstT1 = WyPerf_GetThreadCpuNs();
		performanceMonitor.c1ResetCnt.fetch_add(1, std::memory_order_relaxed);
		if (l_rstT1 != kWyCpuNsInvalid && l_rstT1 >= l_rstT0)
			performanceMonitor.c1ResetCpuNs.fetch_add(l_rstT1 - l_rstT0, std::memory_order_relaxed);
	}

	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(m_state.currentCommandBuffer, &beginInfo);

	if (m_gpuTsQueryPool) // OE345b
	{
		vkCmdResetQueryPool(m_state.currentCommandBuffer, m_gpuTsQueryPool, m_commandBufferIndex * 2, 2);
		vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, m_gpuTsQueryPool, m_commandBufferIndex * 2);
	}
	// OE361: 本命令缓冲的 pass 时间戳槽位清零
	if (m_gpuPassTsPool)
	{
		const bool l_act = WyR17Probes::TsEnabled() || m_wyGpuProbeAlways || (!m_wyGpuProbeOneShotDone && LatteGPUState.frameCounter >= 6400 && LatteGPUState.frameCounter < 6412);
		m_gpuPassTsActive[m_commandBufferIndex] = l_act;
		m_gpuPassTsNum[m_commandBufferIndex] = 0;
		m_gpuPassTsOpen[m_commandBufferIndex] = -1;
		if (l_act)
		{
			if (WyPerf_B1ShadowEnabled())
				WyPerf_B1ShadowResetCmdBuf(m_commandBufferIndex);
			vkCmdResetQueryPool(m_state.currentCommandBuffer, m_gpuPassTsPool, m_commandBufferIndex * kWyGpuPassTsMax * 2, kWyGpuPassTsMax * 2);
		}
	}
	// make sure some states are set for this command buffer
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);

	// DEBUG
	//debug_genericBarrier();

	// reset states which are bound to a command buffer
	m_state.resetCommandBufferState();

	occlusionQuery_notifyBeginCommandBuffer();

	m_recordedDrawcalls = 0;
	m_submitThreshold = WyG2BSubmitThreshold();
	m_submitOnIdle = false;
	{
		const uint64 l_cpProfSubT1 = WyPerf_GetThreadCpuNs();
		if (l_cpProfSubT0 != kWyCpuNsInvalid && l_cpProfSubT1 != kWyCpuNsInvalid && l_cpProfSubT1 >= l_cpProfSubT0)
			WyCpProfAddSubmitNs(l_cpProfSubT1 - l_cpProfSubT0);
	}
	if (l_c1stats)
	{
		const uint64 l_c1T1 = WyPerf_GetThreadCpuNs();
		if (l_c1T1 != kWyCpuNsInvalid && l_c1T1 >= l_c1T0)
			performanceMonitor.c1SubCpuNs.fetch_add(l_c1T1 - l_c1T0, std::memory_order_relaxed);
	}
}

// submit within next 10 drawcalls
void VulkanRenderer::RequestSubmitSoon()
{
	m_submitThreshold = std::min(m_submitThreshold, m_recordedDrawcalls + 10);
}

// command buffer will be submitted when GPU has no more commands to process or when threshold is reached
void VulkanRenderer::RequestSubmitOnIdle()
{
	m_submitOnIdle = true;
}

uint64 VulkanRenderer::GetCurrentCommandBufferId() const
{
	if (WyPerf_ClrBreakProfEnabled())
		WyPerf_ClrProfNoteCmdId(m_numSubmittedCmdBuffers);
	return m_numSubmittedCmdBuffers;
}

bool VulkanRenderer::HasCommandBufferFinished(uint64 commandBufferId) const
{
	return m_countCommandBufferFinished > commandBufferId;
}

void VulkanRenderer::WaitCommandBufferFinished(uint64 commandBufferId)
{
	if (commandBufferId == m_numSubmittedCmdBuffers)
		SubmitCommandBuffer();
	while (HasCommandBufferFinished(commandBufferId) == false)
		WaitForNextFinishedCommandBuffer();
}

static const uint64 s_pipelineCacheBuildSalt = (uint64)std::hash<std::string>{}(std::string(__DATE__ " " __TIME__));

static uint64 WyPipelineCacheSalt()
{
	return s_pipelineCacheBuildSalt ^ WySpvCacheFlagSalt();
}

void VulkanRenderer::PipelineCacheSaveThread(size_t cache_size)
{
	SetThreadName("vkDriverPlCache");
	const auto dir = ActiveSettings::GetCachePath("shaderCache/driver/vk");
	if (!fs::exists(dir))
	{
		try
		{
			fs::create_directories(dir);
		}
		catch (const std::exception& ex)
		{
			cemuLog_log(LogType::Force, "can't create vulkan pipeline cache directory \"{}\": {}", _pathToUtf8(dir), ex.what());
			return;
		}
	}

	const auto filename = dir / fmt::format(L"{:016x}_{:016x}.bin", CafeSystem::GetForegroundTitleId(), WyPipelineCacheSalt());

	while (true)
	{
		if (m_destructionRequested)
			return;
		m_pipeline_cache_semaphore.wait();
		if (m_destructionRequested)
			return;
		for (sint32 i = 0; i < 15 * 4; i++)
		{
			if (m_destructionRequested)
				return;
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
		}

		// always prioritize the compiler threads over this thread
		// avoid calling stalling lock() since it will block other threads from entering even when the lock is currently held in shared mode
		while (!m_pipeline_cache_save_mutex.try_lock())
			std::this_thread::sleep_for(std::chrono::milliseconds(250));

		size_t size = 0;
		VkResult res = vkGetPipelineCacheData(m_logicalDevice, m_pipeline_cache, &size, nullptr);
		if (res == VK_SUCCESS && size > 0 && size != cache_size)
		{
			std::vector<uint8_t> cacheData(size);
			res = vkGetPipelineCacheData(m_logicalDevice, m_pipeline_cache, &size, cacheData.data());
			m_pipeline_cache_semaphore.reset();
			m_pipeline_cache_save_mutex.unlock();

			if (res == VK_SUCCESS)
			{

				auto file = std::ofstream(filename, std::ios::out | std::ios::binary);
				if (file.is_open())
				{
					file.write((char*)cacheData.data(), cacheData.size());
					file.close();

					cache_size = size;
					cemuLog_logDebug(LogType::Force, "pipeline cache saved");
				}
				else
				{
					cemuLog_log(LogType::Force, "can't write pipeline cache to disk");
				}
			}
			else
			{
				cemuLog_log(LogType::Force, "can't retrieve pipeline cache data: 0x{:x}", res);
			}
		}
		else
		{
			m_pipeline_cache_semaphore.reset();
			m_pipeline_cache_save_mutex.unlock();
		}
	}
}

void VulkanRenderer::CreatePipelineCache()
{
	std::vector<uint8_t> cacheData;
	const auto dir = ActiveSettings::GetCachePath("shaderCache/driver/vk");
	if (fs::exists(dir))
	{
		const auto filename = dir / fmt::format("{:016x}_{:016x}.bin", CafeSystem::GetForegroundTitleId(), WyPipelineCacheSalt());
		auto file = std::ifstream(filename, std::ios::in | std::ios::binary | std::ios::ate);
		if (file.is_open())
		{
			const size_t fileSize = file.tellg();
			file.seekg(0, std::ifstream::beg);
			cacheData.resize(fileSize);
			file.read((char*)cacheData.data(), cacheData.size());
			file.close();
		}
	}

	VkPipelineCacheCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
	createInfo.initialDataSize = cacheData.size();
	createInfo.pInitialData = cacheData.data();
	VkResult result = vkCreatePipelineCache(m_logicalDevice, &createInfo, nullptr, &m_pipeline_cache);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to open Vulkan pipeline cache: {}", result);
		// unable to load the existing cache, start with an empty cache instead
		createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		createInfo.initialDataSize = 0;
		createInfo.pInitialData = nullptr;
		result = vkCreatePipelineCache(m_logicalDevice, &createInfo, nullptr, &m_pipeline_cache);
		if (result != VK_SUCCESS)
			UnrecoverableError(fmt::format("Failed to create new Vulkan pipeline cache: {}", result).c_str());
	}

	size_t cache_size = 0;
	vkGetPipelineCacheData(m_logicalDevice, m_pipeline_cache, &cache_size, nullptr);

	m_pipeline_cache_save_thread = std::thread(&VulkanRenderer::PipelineCacheSaveThread, this, cache_size);
}

void VulkanRenderer::swapchain_createDescriptorSetLayout()
{
	VkDescriptorSetLayoutBinding bindings[2]{};
	VkDescriptorSetLayoutBinding& samplerLayoutBinding = bindings[0];
	samplerLayoutBinding.binding = 0;
	samplerLayoutBinding.descriptorCount = 1;
	samplerLayoutBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	samplerLayoutBinding.pImmutableSamplers = nullptr;
	samplerLayoutBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutBinding& uniformBufferBinding = bindings[1];
	uniformBufferBinding.binding = 1;
	uniformBufferBinding.descriptorCount = 1;
	uniformBufferBinding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	uniformBufferBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = std::size(bindings);
	layoutInfo.pBindings = bindings;

	if (vkCreateDescriptorSetLayout(m_logicalDevice, &layoutInfo, nullptr, &m_swapchainDescriptorSetLayout) != VK_SUCCESS)
		UnrecoverableError("failed to create descriptor set layout for swapchain");
}

void VulkanRenderer::GetTextureFormatInfoVK(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, sint32 width, sint32 height, FormatInfoVK* formatInfoOut)
{
	formatInfoOut->texelCountX = width;
	formatInfoOut->texelCountY = height;
	formatInfoOut->isCompressed = false;
	formatInfoOut->isAlternateFormat = false;
	if (isDepth)
	{
		switch (format)
		{
		case Latte::E_GX2SURFFMT::D24_S8_UNORM:
			if (m_supportedFormatInfo.fmt_d24_unorm_s8_uint == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
				formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
				formatInfoOut->decoder = TextureDecoder_NullData64::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_D24_UNORM_S8_UINT;
				formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
				formatInfoOut->decoder = TextureDecoder_D24_S8::getInstance();
			}
			break;
		case Latte::E_GX2SURFFMT::D24_S8_FLOAT:
			// alternative format
			formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
			formatInfoOut->decoder = TextureDecoder_NullData64::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::D32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
			formatInfoOut->decoder = TextureDecoder_R32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::D16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_D16_UNORM;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
			formatInfoOut->decoder = TextureDecoder_R16_UNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::D32_S8_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
			formatInfoOut->decoder = TextureDecoder_D32_S8_UINT_X24::getInstance();
			break;
		default:
			cemuLog_log(LogType::Force, "Unsupported depth texture format {:04x}", (uint32)format);
			// default to placeholder format
			formatInfoOut->vkImageFormat = VK_FORMAT_D16_UNORM;
			formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
			formatInfoOut->decoder = nullptr;
			formatInfoOut->isAlternateFormat = true;
			break;
		}
	}
	else
	{
		formatInfoOut->vkImageAspect = VK_IMAGE_ASPECT_COLOR_BIT;
		if(format == (Latte::E_GX2SURFFMT::R16_G16_B16_A16_FLOAT | Latte::E_GX2SURFFMT::FMT_BIT_SRGB)) // Seen in Sonic Transformed level Starry Speedway. SRGB should just be ignored for native float formats?
			format = Latte::E_GX2SURFFMT::R16_G16_B16_A16_FLOAT;
		switch (format)
		{
			// RGBA formats
		case Latte::E_GX2SURFFMT::R32_G32_B32_A32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_B32_A32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R32_G32_B32_A32_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32B32A32_UINT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_B32_A32_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_UINT;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_UNORM;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_B16_A16_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SNORM;
			formatInfoOut->decoder = TextureDecoder_R16_G16_B16_A16::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_SRGB:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SRGB;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UINT;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_B8_A8_SINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SINT;
			formatInfoOut->decoder = TextureDecoder_R8_G8_B8_A8::getInstance();
			break;
			// RG formats
		case Latte::E_GX2SURFFMT::R32_G32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R32_G32_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32G32_UINT;
			formatInfoOut->decoder = TextureDecoder_R32_G32_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16_UNORM;
			formatInfoOut->decoder = TextureDecoder_R16_G16::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_G16_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R16_G16_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8_UNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_G8_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8_SNORM;
			formatInfoOut->decoder = TextureDecoder_R8_G8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R4_G4_UNORM:
			if (m_supportedFormatInfo.fmt_r4g4_unorm_pack == false)
			{
				if (m_supportedFormatInfo.fmt_r4g4b4a4_unorm_pack == false)
				{
					formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
					formatInfoOut->decoder = TextureDecoder_R4G4_UNORM_To_RGBA8::getInstance();
					formatInfoOut->isAlternateFormat = true;
				}
				else
				{
					formatInfoOut->vkImageFormat = VK_FORMAT_R4G4B4A4_UNORM_PACK16;
					formatInfoOut->decoder = TextureDecoder_R4_G4_UNORM_To_ABGR4::getInstance();
					formatInfoOut->isAlternateFormat = true;
				}
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R4G4_UNORM_PACK8;
				formatInfoOut->decoder = TextureDecoder_R4_G4::getInstance();
				formatInfoOut->isAlternateFormat = true; // R and G swapped?
			}
			break;
			// R formats
		case Latte::E_GX2SURFFMT::R32_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R32_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R32_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_UINT;
			formatInfoOut->decoder = TextureDecoder_R32_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R16_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_UNORM;
			formatInfoOut->decoder = TextureDecoder_R16_UNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_SNORM;
			formatInfoOut->decoder = TextureDecoder_R16_SNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R16_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16_UINT;
			formatInfoOut->decoder = TextureDecoder_R16_UINT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8_UNORM;
			formatInfoOut->decoder = TextureDecoder_R8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8_SNORM;
			formatInfoOut->decoder = TextureDecoder_R8::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R8_UINT:
			formatInfoOut->vkImageFormat = VK_FORMAT_R8_UINT;
			formatInfoOut->decoder = TextureDecoder_R8_UINT::getInstance();
			break;
			// special formats
		case Latte::E_GX2SURFFMT::R5_G6_B5_UNORM:
			if (m_supportedFormatInfo.fmt_r5g6b5_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_R5G6B5_UNORM_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				// Vulkan has R in MSB, GPU7 has it in LSB
				formatInfoOut->vkImageFormat = VK_FORMAT_R5G6B5_UNORM_PACK16;
				formatInfoOut->decoder = TextureDecoder_R5_G6_B5_swappedRB::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::R5_G5_B5_A1_UNORM:
			if (m_supportedFormatInfo.fmt_a1r5g5b5_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				// used in Super Mario 3D World for the hidden Luigi sprites
				// since order of channels is reversed in Vulkan compared to GX2 the format we need is A1B5G5R5
				formatInfoOut->vkImageFormat = VK_FORMAT_A1R5G5B5_UNORM_PACK16;
				formatInfoOut->decoder = TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::A1_B5_G5_R5_UNORM:
			if (m_supportedFormatInfo.fmt_a1r5g5b5_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_A1_B5_G5_R5_UNORM_vulkan_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				// used by VC64 (e.g. Ocarina of Time)
				formatInfoOut->vkImageFormat = VK_FORMAT_A1R5G5B5_UNORM_PACK16; // A 15 R 10..14, G 5..9 B 0..4
				formatInfoOut->decoder = TextureDecoder_A1_B5_G5_R5_UNORM_vulkan::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::R11_G11_B10_FLOAT:
			formatInfoOut->vkImageFormat = VK_FORMAT_B10G11R11_UFLOAT_PACK32; // verify if order of channels is still the same as GX2
			formatInfoOut->decoder = TextureDecoder_R11_G11_B10_FLOAT::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R4_G4_B4_A4_UNORM:
			if (m_supportedFormatInfo.fmt_r4g4b4a4_unorm_pack == false)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_R4G4B4A4_UNORM_To_RGBA8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R4G4B4A4_UNORM_PACK16;
 				formatInfoOut->decoder = TextureDecoder_R4_G4_B4_A4_UNORM::getInstance();
				formatInfoOut->isAlternateFormat = true; // channel order is different?
			}
			break;
			// special formats - R10G10B10_A2
		case Latte::E_GX2SURFFMT::R10_G10_B10_A2_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32; // todo - verify
			formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_UNORM::getInstance();
			break;
		case Latte::E_GX2SURFFMT::R10_G10_B10_A2_SNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SNORM; // Vulkan has VK_FORMAT_A2R10G10B10_SNORM_PACK32 but it doesnt work?
			formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_SNORM_To_RGBA16::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::R10_G10_B10_A2_SRGB:
			//formatInfoOut->vkImageFormat = VK_FORMAT_R16G16B16A16_SNORM; // Vulkan has no uncompressed SRGB format with more than 8 bits per channel
			//formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_SNORM_To_RGBA16::getInstance();
			//break;
			formatInfoOut->vkImageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32; // todo - verify
			formatInfoOut->decoder = TextureDecoder_R10_G10_B10_A2_UNORM::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
			// compressed formats
		case Latte::E_GX2SURFFMT::BC1_SRGB:
			if (m_supportedFormatInfo.fmt_bc1)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC1_RGBA_SRGB_BLOCK; // todo - verify
				formatInfoOut->decoder = TextureDecoder_BC1::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SRGB;
				formatInfoOut->decoder = TextureDecoder_BC1_To_R8G8B8A8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC1_UNORM:
			if (m_supportedFormatInfo.fmt_bc1)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; // todo - verify
				formatInfoOut->decoder = TextureDecoder_BC1::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_BC1_To_R8G8B8A8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC2_UNORM:
			if (m_supportedFormatInfo.fmt_bc2)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC2_UNORM_BLOCK; // todo - verify
				formatInfoOut->decoder = TextureDecoder_BC2::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_BC2_To_R8G8B8A8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC2_SRGB:
			if (m_supportedFormatInfo.fmt_bc2)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC2_SRGB_BLOCK; // todo - verify
				formatInfoOut->decoder = TextureDecoder_BC2::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SRGB;
				formatInfoOut->decoder = TextureDecoder_BC2_To_R8G8B8A8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC3_UNORM:
			if (m_supportedFormatInfo.fmt_bc3)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC3_UNORM_BLOCK;
				formatInfoOut->decoder = TextureDecoder_BC3::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UNORM;
				formatInfoOut->decoder = TextureDecoder_BC3_To_R8G8B8A8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC3_SRGB:
			if (m_supportedFormatInfo.fmt_bc3)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC3_SRGB_BLOCK;
				formatInfoOut->decoder = TextureDecoder_BC3::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_SRGB;
				formatInfoOut->decoder = TextureDecoder_BC3_To_R8G8B8A8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC4_UNORM:
			if (m_supportedFormatInfo.fmt_bc4)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC4_UNORM_BLOCK;
				formatInfoOut->decoder = TextureDecoder_BC4::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8_UNORM;
				formatInfoOut->decoder = TextureDecoder_BC4_To_R8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC4_SNORM:
			if (m_supportedFormatInfo.fmt_bc4)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC4_SNORM_BLOCK;
				formatInfoOut->decoder = TextureDecoder_BC4::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8_SNORM;
				formatInfoOut->decoder = TextureDecoder_BC4_SNORM_To_R8::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC5_UNORM:
			if (m_supportedFormatInfo.fmt_bc5)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC5_UNORM_BLOCK;
				formatInfoOut->decoder = TextureDecoder_BC5::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8_UNORM;
				formatInfoOut->decoder = TextureDecoder_BC5_To_R8G8<decodeBC5Block_UNORM>::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::BC5_SNORM:
			if (m_supportedFormatInfo.fmt_bc5)
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_BC5_SNORM_BLOCK;
				formatInfoOut->decoder = TextureDecoder_BC5::getInstance();
			}
			else
			{
				formatInfoOut->vkImageFormat = VK_FORMAT_R8G8_SNORM;
				formatInfoOut->decoder = TextureDecoder_BC5_To_R8G8<decodeBC5Block_SNORM, true>::getInstance();
				formatInfoOut->isAlternateFormat = true;
			}
			break;
		case Latte::E_GX2SURFFMT::R24_X8_UNORM:
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_R24_X8::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::X24_G8_UINT:
			// used by Color Splash and Resident Evil
			formatInfoOut->vkImageFormat = VK_FORMAT_R8G8B8A8_UINT; // todo - should we use ABGR format?
			formatInfoOut->decoder = TextureDecoder_X24_G8_UINT::getInstance(); // todo - verify
			formatInfoOut->isAlternateFormat = true;
			break;
		case Latte::E_GX2SURFFMT::R32_X8_FLOAT:
			// seen in Disney Infinity 3.0
			formatInfoOut->vkImageFormat = VK_FORMAT_R32_SFLOAT;
			formatInfoOut->decoder = TextureDecoder_NullData64::getInstance();
			formatInfoOut->isAlternateFormat = true;
			break;
		default:
			cemuLog_log(LogType::Force, "Unsupported color texture format {:04x}", (uint32)format);
			cemu_assert_debug(false);
		}
	}
}

VkPipelineShaderStageCreateInfo VulkanRenderer::CreatePipelineShaderStageCreateInfo(VkShaderStageFlagBits stage, VkShaderModule& module, const char* entryName) const
{
	VkPipelineShaderStageCreateInfo shaderStageInfo{};
	shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	shaderStageInfo.stage = stage;
	shaderStageInfo.module = module;
	shaderStageInfo.pName = entryName;
	return shaderStageInfo;
}

VkPipeline VulkanRenderer::backbufferBlit_createGraphicsPipeline(VkDescriptorSetLayout descriptorLayout, bool padView, RendererOutputShader* shader)
{
	auto& chainInfo = GetChainInfo(!padView);

	RendererShaderVk* vertexRendererShader = static_cast<RendererShaderVk*>(shader->GetVertexShader());
	RendererShaderVk* fragmentRendererShader = static_cast<RendererShaderVk*>(shader->GetFragmentShader());

	uint64 hash = 0;
	hash += (uint64)vertexRendererShader;
	hash += (uint64)fragmentRendererShader;
	hash += ((uint64)padView) << 1;

	const auto it = m_backbufferBlitPipelineCache.find(hash);
	if (it != m_backbufferBlitPipelineCache.cend())
		return it->second;

	std::vector<VkPipelineShaderStageCreateInfo> shaderStages;
	if (vertexRendererShader)
		shaderStages.emplace_back(CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, vertexRendererShader->GetShaderModule(), "main"));

	if (fragmentRendererShader)
		shaderStages.emplace_back(CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_FRAGMENT_BIT, fragmentRendererShader->GetShaderModule(), "main"));

	VkPipelineVertexInputStateCreateInfo vertexInputInfo{};
	vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vertexInputInfo.vertexBindingDescriptionCount = 0;
	vertexInputInfo.vertexAttributeDescriptionCount = 0;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
	inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	inputAssembly.primitiveRestartEnable = VK_FALSE;

	VkPipelineViewportStateCreateInfo viewportState{};
	viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	VkDynamicState dynamicStates[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };

	VkPipelineDynamicStateCreateInfo dynamicState = {};
	dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamicState.dynamicStateCount = std::size(dynamicStates);
	dynamicState.pDynamicStates = dynamicStates;

	VkPipelineRasterizationStateCreateInfo rasterizer{};
	rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterizer.depthClampEnable = VK_FALSE;
	rasterizer.rasterizerDiscardEnable = VK_FALSE;
	rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
	rasterizer.lineWidth = 1.0f;
	rasterizer.cullMode = VK_CULL_MODE_BACK_BIT;
	rasterizer.frontFace = VK_FRONT_FACE_CLOCKWISE;
	rasterizer.depthBiasEnable = VK_FALSE;

	VkPipelineMultisampleStateCreateInfo multisampling{};
	multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisampling.sampleShadingEnable = VK_FALSE;
	multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineColorBlendAttachmentState colorBlendAttachment{};
	colorBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	colorBlendAttachment.blendEnable = VK_FALSE;

	VkPipelineColorBlendStateCreateInfo colorBlending{};
	colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	colorBlending.logicOpEnable = VK_FALSE;
	colorBlending.logicOp = VK_LOGIC_OP_COPY;
	colorBlending.attachmentCount = 1;
	colorBlending.pAttachments = &colorBlendAttachment;
	colorBlending.blendConstants[0] = 0.0f;
	colorBlending.blendConstants[1] = 0.0f;
	colorBlending.blendConstants[2] = 0.0f;
	colorBlending.blendConstants[3] = 0.0f;

	VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
	pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipelineLayoutInfo.setLayoutCount = 1;
	pipelineLayoutInfo.pSetLayouts = &descriptorLayout;

	VkResult result;
	if (m_pipelineLayout == VK_NULL_HANDLE)
	{
		result = vkCreatePipelineLayout(m_logicalDevice, &pipelineLayoutInfo, nullptr, &m_pipelineLayout);
		if (result != VK_SUCCESS)
			throw std::runtime_error(fmt::format("Failed to create pipeline layout: {}", result));
	}

	VkGraphicsPipelineCreateInfo pipelineInfo = {};
	pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipelineInfo.stageCount = shaderStages.size();
	pipelineInfo.pStages = shaderStages.data();
	pipelineInfo.pVertexInputState = &vertexInputInfo;
	pipelineInfo.pInputAssemblyState = &inputAssembly;
	pipelineInfo.pViewportState = &viewportState;
	pipelineInfo.pDynamicState = &dynamicState;
	pipelineInfo.pRasterizationState = &rasterizer;
	pipelineInfo.pMultisampleState = &multisampling;
	pipelineInfo.pColorBlendState = &colorBlending;
	pipelineInfo.layout = m_pipelineLayout;
	pipelineInfo.renderPass = chainInfo.m_swapchainRenderPass;
	pipelineInfo.subpass = 0;
	pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;

	VkPipeline pipeline = nullptr;
	std::shared_lock lock(m_pipeline_cache_save_mutex);
	result = vkCreateGraphicsPipelines(m_logicalDevice, m_pipeline_cache, 1, &pipelineInfo, nullptr, &pipeline);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to create graphics pipeline. Error {}", result);
		throw std::runtime_error(fmt::format("Failed to create graphics pipeline: {}", result));
	}

	m_backbufferBlitPipelineCache[hash] = pipeline;
	m_pipeline_cache_semaphore.notify();

	return pipeline;
}

bool VulkanRenderer::AcquireNextSwapchainImage(bool mainWindow)
{
	if(!mainWindow && m_destroyPadSwapchainNextAcquire.test())
	{
		RecreateSwapchain(mainWindow, true);
		m_destroyPadSwapchainNextAcquire.clear();
		m_destroyPadSwapchainNextAcquire.notify_all();
		return false;
	}

	if(!IsSwapchainInfoValid(mainWindow))
		return false;

	auto& chainInfo = GetChainInfo(mainWindow);

	if (chainInfo.swapchainImageIndex != -1)
		return true; // image already reserved

	if (!UpdateSwapchainProperties(mainWindow))
		return false;

	bool result = chainInfo.AcquireImage();
	if (!result)
		return false;

	if (WyCmdStatsEnabled())
		performanceMonitor.c1SubAcq.fetch_add(1, std::memory_order_relaxed);
	G2B::SetSubmitTag("acq");
	if (WyG2BAcquireLateEnabled() && m_wyPendingAcquireCount < kWyPendingAcquireMax)
	{
		// G-2B: flush everything recorded so far WITHOUT gating it on the swapchain image. The frame's
		// offscreen work no longer stalls until the compositor releases the image; only the following
		// submit (backbuffer blit / overlay / present) waits for the acquire semaphore.
		VkSemaphore l_acqSem = chainInfo.ConsumeAcquireSemaphore();
		SubmitCommandBuffer();
		if (l_acqSem != VK_NULL_HANDLE)
			m_wyPendingAcquireSems[m_wyPendingAcquireCount++] = l_acqSem;
		return true;
	}
	SubmitCommandBuffer(VK_NULL_HANDLE, chainInfo.ConsumeAcquireSemaphore());
	return true;
}

bool VulkanRenderer::WyG2BAcquireLateEnabled()
{
	static const bool s_on = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.g2b_acqlate", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_on;
}

bool VulkanRenderer::WyG2BAcquireFenceLateEnabled()
{
	static const bool s_on = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.g2b_acqfence", p) > 0 && p[0] == '1';
	}();
	return s_on;
}

bool VulkanRenderer::WyG2BOptLayoutEnabled()
{
	static const bool s_on = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		const bool on = !(__system_property_get("debug.andwellu.g2b_optlayout", p) > 0 && p[0] == '0');
		cemuLog_log(LogType::Force, "G2B_OPTLAYOUT: prop={}", on ? 1 : 0);
		return on;
	}();
	return s_on;
}

bool VulkanRenderer::WyG2BNoPrevSemEnabled()
{
	static const bool s_on = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.g2b_noprevsem", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_on;
}

bool VulkanRenderer::WyG2BNarrowBarrierEnabled()
{
	static const bool s_on = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.g2b_narrowbarrier", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_on;
}

uint32 VulkanRenderer::WyMaxInFlightCmdBuffers()
{
	static const uint32 s_cap = []() -> uint32 {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.maxinflightcb", p) > 0 && p[0] != '\0')
		{
			const sint32 v = std::atoi(p);
			if (v >= 1 && v < (sint32)kCommandBufferPoolSize)
				return (uint32)v;
		}
#endif
		return 0u;
	}();
	return s_cap;
}

uint32 VulkanRenderer::WyG2BSubmitThreshold()
{
	static const uint32 s_thr = []() -> uint32 {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.g2b_subthr", p) > 0 && p[0] != '\0')
		{
			const sint32 v = std::atoi(p);
			if (v >= 64 && v <= 16384)
				return (uint32)v;
		}
		return 2048u;
	}();
	return s_thr;
}

bool VulkanRenderer::WyG2BCpuFastEnabled()
{
	static const bool s_on = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.g2b_cpufast", p) > 0 && p[0] == '0')
			return false;
#endif
		return true;
	}();
	return s_on;
}

bool VulkanRenderer::WyG2BCopyDeferEnabled()
{
	static const bool s_on = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.g2b_copydefer", p) > 0 && p[0] == '0')
			return false;
#endif
		return true;
	}();
	return s_on;
}

bool VulkanRenderer::WyStreamoutDeferEnabled()
{
	static const bool s_on = []() {
#ifdef __ANDROID__
		// Opt-in on Android (debug.andwellu.strmdefer=1): keep default aligned with verified
		// spotless 360-degree rotation runs (bcring=0, strmdefer=0, nosyncsnap=1).
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.strmdefer", p) > 0 && p[0] == '1';
#else
		return true;
#endif
	}();
	return s_on;
}

void VulkanRenderer::wyFlushStreamoutIfSrcOverlaps(uint32 offset, uint32 size)
{
	if (m_wyPendingStreamoutCopies.empty() || size == 0)
		return;
	const uint64 s0 = offset;
	const uint64 s1 = (uint64)offset + size;
	for (const auto& it : m_wyPendingStreamoutCopies)
	{
		const uint64 p0 = it.srcOffset;
		const uint64 p1 = (uint64)it.srcOffset + it.size;
		if (s0 < p1 && p0 < s1)
		{
			wyFlushPendingStreamoutCopies();
			return;
		}
	}
}

void VulkanRenderer::wyFlushStreamoutIfDstOverlaps(uint32 offset, uint32 size)
{
	if (m_wyPendingStreamoutCopies.empty() || size == 0)
		return;
	const uint64 d0 = offset;
	const uint64 d1 = (uint64)offset + size;
	if (d1 <= m_wyPendingStrmDstMin || d0 >= m_wyPendingStrmDstMax)
		return;
	for (const auto& it : m_wyPendingStreamoutCopies)
	{
		const uint64 p0 = it.dstOffset;
		const uint64 p1 = (uint64)it.dstOffset + it.size;
		if (d0 < p1 && p0 < d1)
		{
			wyFlushPendingStreamoutCopies();
			return;
		}
	}
}

void VulkanRenderer::wyFlushPendingStreamoutCopies()
{
	if (m_wyPendingStreamoutCopies.empty() || m_wyFlushingStreamoutCopies)
		return;
	m_wyFlushingStreamoutCopies = true;
	if (m_state.activeRenderpassFBO)
		draw_endRenderPass(WyFboBrkCopy);
	std::vector<WyPendingStreamoutCopy> local;
	local.swap(m_wyPendingStreamoutCopies);
	m_wyPendingStrmDstMin = UINT64_MAX;
	m_wyPendingStrmDstMax = 0;

	if (m_wyRingActive && !m_wyRingPendingRecs.empty())
		wyRingFlushPending();

	VkBuffer dstBuffer = m_bufferCache;
	uint64 srcMin = UINT64_MAX, srcMax = 0;
	uint64 dstMin = UINT64_MAX, dstMax = 0;
	std::vector<VkBufferCopy> regions;
	regions.reserve(local.size());
	for (const auto& it : local)
	{
		srcMin = std::min<uint64>(srcMin, it.srcOffset);
		srcMax = std::max<uint64>(srcMax, (uint64)it.srcOffset + it.size);
		dstMin = std::min<uint64>(dstMin, it.dstOffset);
		dstMax = std::max<uint64>(dstMax, (uint64)it.dstOffset + it.size);
		VkBufferCopy r{};
		r.srcOffset = it.srcOffset;
		r.dstOffset = it.dstOffset;
		r.size = it.size;
		regions.push_back(r);
	}

	barrier_bufferRange<BUFFER_SHADER_WRITE, TRANSFER_READ,
		ANY_TRANSFER | BUFFER_SHADER_READ, TRANSFER_WRITE>(
			m_xfbRingBuffer, srcMin, srcMax - srcMin,
			dstBuffer, dstMin, dstMax - dstMin);

	barrier_sequentializeTransfer();

	vkCmdCopyBuffer(m_state.currentCommandBuffer, m_xfbRingBuffer, dstBuffer, (uint32)regions.size(), regions.data());

	barrier_sequentializeTransfer();
	for (const auto& it : local)
	{
		if (m_wyCpuShadow)
			wyCpuShadowInvalidate(it.dstOffset, it.size);
		wyRingMarkFresh(it.dstOffset, it.size);
		wyRingMirrorSupersedesRange(it.dstOffset, it.size);
	}
	m_wyFlushingStreamoutCopies = false;
}

void VulkanRenderer::RecreateSwapchain(bool mainWindow, bool skipCreate)
{
	SubmitCommandBuffer();
	WaitDeviceIdle();
	auto& chainInfo = GetChainInfo(mainWindow);

	Vector2i size;
	if (mainWindow)
	{
		ImGui_ImplVulkan_Shutdown();
		WindowSystem::GetWindowPhysSize(size.x, size.y);
	}
	else
	{
		WindowSystem::GetPadWindowPhysSize(size.x, size.y);
	}

	chainInfo.swapchainImageIndex = -1;
	chainInfo.Cleanup();
	chainInfo.m_desiredExtent = size;
	if(!skipCreate)
	{
		chainInfo.Create();
	}

	if (mainWindow)
		ImguiInit();
}

bool VulkanRenderer::UpdateSwapchainProperties(bool mainWindow)
{
	auto& chainInfo = GetChainInfo(mainWindow);
	bool stateChanged = chainInfo.m_shouldRecreate;

	const auto configValue =  (VSync)GetConfig().vsync.GetValue();
	if(chainInfo.m_vsyncState != configValue)
		stateChanged = true;

	int width, height;
	if (mainWindow)
		WindowSystem::GetWindowPhysSize(width, height);
	else
		WindowSystem::GetPadWindowPhysSize(width, height);
	auto extent = chainInfo.getExtent();
	if (width != extent.width || height != extent.height)
		stateChanged = true;

#if BOOST_PLAT_ANDROID
	if (chainInfo.surfaceWasLost)
		stateChanged = true;
#endif

	if(stateChanged)
	{
		try
		{
			RecreateSwapchain(mainWindow);
		}
		catch (std::exception&)
		{
			cemu_assert_debug(false);
			return false;
		}
	}

	chainInfo.m_shouldRecreate = false;
	chainInfo.m_vsyncState = configValue;
	return true;
}

void VulkanRenderer::SwapBuffer(bool mainWindow)
{
	// OE378: split acquire / submit / GPU fence / present stages for frame wall accounting (gated by debug.andwellu.wallprof=1)
	const bool l_wyWallProfile = WyPerf_WallProfEnabled();
	const uint64 l_wyAcq0 = l_wyWallProfile ? PPCTimer_getRawTsc() : 0;
	const bool l_wyAcqOk = AcquireNextSwapchainImage(mainWindow);
	if (l_wyWallProfile)
		performanceMonitor.wySwapAcquireTsc += PPCTimer_getRawTsc() - l_wyAcq0;
	if(!l_wyAcqOk)
		return;

	auto& chainInfo = GetChainInfo(mainWindow);

	if (!chainInfo.hasDefinedSwapchainImage)
	{
		// set the swapchain image to a defined state
		VkClearColorValue clearColor{ 0, 0, 0, 0 };
		ClearColorImageRaw(chainInfo.m_swapchainImages[chainInfo.swapchainImageIndex], 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	}

	const size_t currentFrameCmdBufferID = GetCurrentCommandBufferId();

	VkSemaphore presentSemaphore = chainInfo.m_presentSemaphores[chainInfo.swapchainImageIndex];
	const uint64 l_wySubmit0 = l_wyWallProfile ? PPCTimer_getRawTsc() : 0;
	if (WyCmdStatsEnabled())
		performanceMonitor.c1SubPresent.fetch_add(1, std::memory_order_relaxed);
	G2B::SetSubmitTag("present");
	SubmitCommandBuffer(presentSemaphore); // submit all command and signal semaphore
	if (l_wyWallProfile)
		performanceMonitor.wySwapSubmitTsc += PPCTimer_getRawTsc() - l_wySubmit0;

	cemu_assert_debug(m_numSubmittedCmdBuffers > 0);

	// OE349o55e-inflight: upstream waits for the *previous* frame to fully finish on the GPU
	// before this swap returns, which pins the in-flight depth to 1 and serializes command issue
	// against GPU execution. debug.andwellu.inflight N (1..8, default 2 = OE369) lets
	// the LatteThread run N frames deep so CPU issue and GPU exec overlap.
	{
		static uint64 s_wyFrameCmdIds[16];
		static uint64 s_wyFrameSeq = 0;
		s_wyFrameCmdIds[s_wyFrameSeq & 15] = currentFrameCmdBufferID;
		if (s_wyFrameSeq > 0)
		{
			uint64 l_inflight = 2; // Allow 2 frames in flight by default so CPU recording overlaps GPU execution (override via debug.andwellu.inflight)
			char l_propVal[PROP_VALUE_MAX];
			if (__system_property_get("debug.andwellu.inflight", l_propVal) > 0)
			{
				const sint32 l_v = std::atoi(l_propVal);
				if (l_v >= 1 && l_v <= 8)
					l_inflight = (uint64)l_v;
			}
			m_wyInflightDepth = (uint32)l_inflight; // OE349fix: ring allocator needs the real depth
			const uint64 l_back = (l_inflight < s_wyFrameSeq) ? l_inflight : s_wyFrameSeq;
			const uint64 l_wyFence0 = l_wyWallProfile ? PPCTimer_getRawTsc() : 0;
			WaitCommandBufferFinished(s_wyFrameCmdIds[(s_wyFrameSeq - l_back) & 15]);
			if (l_wyWallProfile)
				performanceMonitor.wySwapFenceTsc += PPCTimer_getRawTsc() - l_wyFence0;
		}
		// OE349fix: a new frame starts recording right after this point. Snapshot where its ring
		// uploads will begin and which lap they belong to, so wyRingReserve() can tell which byte
		// range is still referenced by frames the GPU has not finished.
		s_wyFrameSeq++;
		m_wyRingFrameNo++;
		m_wyRingFrameBase[m_wyRingFrameNo & 15] = (uint32)m_wyRingCur;
		m_wyRingFrameLap[m_wyRingFrameNo & 15] = m_wyRingGen;
		m_commandBufferIDOfPrevFrame = currentFrameCmdBufferID;
	}

	{
		const uint64 l_wyWAv0 = l_wyWallProfile ? PPCTimer_getRawTsc() : 0;
		// G-2B: the CPU-side image-available fence only guards reuse of that fence object; the GPU-side
		// ordering is carried by the acquire semaphore. Defer the (potentially vsync-long) CPU wait to the
		// next AcquireImage() so the CP thread is not parked right before present.
		if (!WyG2BAcquireFenceLateEnabled())
			chainInfo.WaitAvailableFence();
		if (l_wyWallProfile)
			performanceMonitor.wySwapWaitAvailTsc += PPCTimer_getRawTsc() - l_wyWAv0;
	}

	VkPresentIdKHR presentId = {};

	VkPresentInfoKHR presentInfo = {};
	presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	presentInfo.swapchainCount = 1;
	presentInfo.pSwapchains = &chainInfo.m_swapchain;
	presentInfo.pImageIndices = &chainInfo.swapchainImageIndex;
	// wait on command buffer semaphore
	presentInfo.waitSemaphoreCount = 1;
	presentInfo.pWaitSemaphores = &presentSemaphore;

	// if present_wait is available and enabled, add frame markers to present requests
	// and limit the number of queued present operations
	if (m_featureControl.deviceExtensions.present_wait && chainInfo.m_maxQueued > 0)
	{
		presentId.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
		presentId.swapchainCount = 1;
		presentId.pPresentIds = &chainInfo.m_presentId;

		presentInfo.pNext = &presentId;

		if(chainInfo.m_queueDepth >= chainInfo.m_maxQueued)
		{
			uint64 waitFrameId = chainInfo.m_presentId - chainInfo.m_queueDepth;
			const bool l_wyFc = WyPerf_FrameCorrEnabled(); // OE398: S1(a)
			const uint64 l_wyPW0 = (l_wyWallProfile || l_wyFc) ? PPCTimer_getRawTsc() : 0;
			const VkResult l_wyPwRes = vkWaitForPresentKHR(m_logicalDevice, chainInfo.m_swapchain, waitFrameId, 40'000'000);
			const uint64 l_wyPW1 = (l_wyWallProfile || l_wyFc) ? PPCTimer_getRawTsc() : 0;
			if (l_wyWallProfile)
				performanceMonitor.wySwapPresentWaitTsc += l_wyPW1 - l_wyPW0;
			if (l_wyFc)
				WyPerf_FrameCorrNotePresentWait((uint32)waitFrameId, l_wyPW0, l_wyPW1, (sint32)l_wyPwRes);
			chainInfo.m_queueDepth--;
		}
	}

	const bool l_wyFcPres = WyPerf_FrameCorrEnabled(); // OE398: S1(a)
	const uint64 l_wyPres0 = (l_wyWallProfile || l_wyFcPres) ? PPCTimer_getRawTsc() : 0;
	VkResult result = vkQueuePresentKHR(m_presentQueue, &presentInfo);
	G2B::Present(LatteGPUState.frameCounter, (uint64_t)(uintptr_t)chainInfo.m_swapchain, (uint32_t)chainInfo.swapchainImageIndex, (uint64_t)chainInfo.m_presentId, (int32_t)result);
	const uint64 l_wyPres1 = (l_wyWallProfile || l_wyFcPres) ? PPCTimer_getRawTsc() : 0;
	if (l_wyWallProfile)
		performanceMonitor.wySwapPresentTsc += l_wyPres1 - l_wyPres0;
	if (l_wyFcPres && result >= 0)
		WyPerf_FrameCorrNotePresent(l_wyPres1, chainInfo.m_presentId);
	if (result < 0 && result != VK_ERROR_OUT_OF_DATE_KHR
#if BOOST_PLAT_ANDROID
		&& result != VK_ERROR_SURFACE_LOST_KHR
#endif
	)
	{
		throw std::runtime_error(fmt::format("Failed to present image: {}", result));
	}

	if (result == VK_ERROR_OUT_OF_DATE_KHR)
		chainInfo.m_shouldRecreate = true;

	if (result >= 0)
	{
		chainInfo.m_queueDepth++;
		chainInfo.m_presentId++;
	}

#if BOOST_PLAT_ANDROID
	if (result == VK_ERROR_SURFACE_LOST_KHR)
		chainInfo.surfaceWasLost = true;
#endif

#if !BOOST_PLAT_ANDROID
	if (result == VK_SUBOPTIMAL_KHR)
		chainInfo.m_shouldRecreate = true;
#endif

	chainInfo.hasDefinedSwapchainImage = false;

	chainInfo.swapchainImageIndex = -1;
	if (l_wyWallProfile)
		performanceMonitor.wySwapCnt++;
}

void VulkanRenderer::Flush(bool waitIdle)
{
	if (m_recordedDrawcalls > 0 || m_submitOnIdle)
	{
		if (WyCmdStatsEnabled())
			performanceMonitor.c1SubFlush.fetch_add(1, std::memory_order_relaxed);
		SubmitCommandBuffer();
	}
	if (waitIdle)
		WaitCommandBufferFinished(GetCurrentCommandBufferId());
}

void VulkanRenderer::NotifyLatteCommandProcessorIdle()
{
	if (m_submitOnIdle)
	{
		if (WyCmdStatsEnabled())
			performanceMonitor.c1SubIdle.fetch_add(1, std::memory_order_relaxed);
		SubmitCommandBuffer();
	}
}

void VulkanBenchmarkPrintResults();

void VulkanRenderer::SwapBuffers(bool swapTV, bool swapDRC)
{
	if (swapTV)
		WyR17Probes::M5Tracker::Inst().OnFrameEnd();
#if BOOST_PLAT_ANDROID
	// 抽屉隐藏时仍须处理销毁请求，否则 UI 线程会一直等待。
	if (m_destroyPadSwapchainNextAcquire.test())
		AcquireNextSwapchainImage(false);

	// Present exactly what the game copied to the TV scan buffer. The lastTV
	// heuristic selects UI-only or stale intermediates on some scenes.
	static constexpr bool kUseLastTVPresentation = false;
	LatteTextureView* tvPresentationView = nullptr;
	if (kUseLastTVPresentation && swapTV)
	{
		uint32 lastTVPhys = LatteRenderTarget_getLastTVColorPhys();
		if (lastTVPhys != 0 && lastTVPhys != 0xF4000800)
		{
			std::vector<LatteTexture*> textures;
			LatteTC_LookupTexturesByPhysAddr(lastTVPhys, textures);
			if (!textures.empty() && textures[0]->baseView)
			{
				static std::atomic<uint32> s_log{0};
				if (s_log.fetch_add(1) < 3)
					cemuLog_log(LogType::Force, "SwapPresentLastTV: phys={:08x}", lastTVPhys);
				tvPresentationView = textures[0]->baseView;
				LatteRenderTarget_copyToBackbuffer(tvPresentationView, false);
			}
		}
	}
	if (!swapDRC && tvPresentationView && IsPadWindowActive())
	{
		// GamePad is not producing a frame (TV-only scene). Mirror the final TV image
		// so the single-window dual-screen layout still shows both displays.
		LatteRenderTarget_copyToBackbuffer(tvPresentationView, true);
		swapDRC = true;
	}
	// Pixel-probe the actual DRC surface before checking whether a Pad
	// swapchain exists. The Pad surface is only created after the floating window
	// appears, so gating the probe on swapDRC would deadlock: no probe -> no window
	// -> no Pad surface -> no DRC swap.
	WyDrcSkip_SetScreenshotPending(m_screenshot_requested || m_screenshot_state != ScreenshotState::None);
	LatteRenderTarget_probePadContentFromDRCSurface();
	// Some titles stop issuing GX2CopySurface for the DRC once the Pad is no
	// longer TV-only, even though they keep drawing the DRC texture. Present the
	// probed DRC texture directly so the floating Pad window is not left black.
	if (IsPadWindowActive() && LatteRenderTarget_isPadContentActive())
	{
		uint32 padPhys = LatteRenderTarget_getPadSurfacePhys();
		if (padPhys != 0)
		{
			std::vector<LatteTexture*> padTextures;
			LatteTC_LookupTexturesByPhysAddr(padPhys, padTextures);
			if (!padTextures.empty() && padTextures[0]->baseView)
			{
				LatteRenderTarget_copyToBackbuffer(padTextures[0]->baseView, true);
				swapDRC = true;
			}
		}
	}
	if (swapDRC && !IsPadWindowActive())
		swapDRC = false;
#endif
	// OE378: account the pre-present submit separately from SubmitCommandBuffer inside SwapBuffer (gated by debug.andwellu.wallprof=1)
	const bool l_wyC3A = WyC3AEnabled(); // C3a: opt-in, skip redundant pre-present submit; SwapBuffer(s) take over
	if (!l_wyC3A)
	{
		const bool l_wyWallProfile = WyPerf_WallProfEnabled();
		const uint64 l_wySubmit0 = l_wyWallProfile ? PPCTimer_getRawTsc() : 0;
		if (WyCmdStatsEnabled())
			performanceMonitor.c1SubPrePresent.fetch_add(1, std::memory_order_relaxed);
		SubmitCommandBuffer();
		if (l_wyWallProfile)
			performanceMonitor.wySwapSubmitTsc += PPCTimer_getRawTsc() - l_wySubmit0;
	}

	if (swapTV && IsSwapchainInfoValid(true))
		SwapBuffer(true);

	if (swapDRC && IsSwapchainInfoValid(false))
		SwapBuffer(false);

	// C3a: if no swapchain took ownership (no presentable window, invalid swapchain,
	// or SwapBuffer bailed out before submitting), preserve pending commands with
	// the original fallback submit.
	if (l_wyC3A && (m_recordedDrawcalls > 0 || m_submitOnIdle))
	{
		const bool l_wyWallProfile = WyPerf_WallProfEnabled();
		const uint64 l_wySubmit0 = l_wyWallProfile ? PPCTimer_getRawTsc() : 0;
		SubmitCommandBuffer();
		if (l_wyWallProfile)
			performanceMonitor.wySwapSubmitTsc += PPCTimer_getRawTsc() - l_wySubmit0;
	}

	if (swapTV)
	{
		if (WyBc2Astc::Enabled())
		{
			draw_endRenderPass();
			WyBc2Astc::ProcessReadyUploads(this, m_state.currentCommandBuffer);
			WyBc2Astc::LogStatsPeriodic(LatteGPUState.frameCounter);
		}
		VulkanBenchmarkPrintResults();
	}
}

void VulkanRenderer::ClearColorbuffer(bool padView)
{
	wyEndSwapchainPassIfOpen();
	if (!IsSwapchainInfoValid(!padView))
		return;

	auto& chainInfo = GetChainInfo(!padView);
	if (chainInfo.swapchainImageIndex == -1)
		return;

	VkClearColorValue clearColor{ 0, 0, 0, 0 };
	ClearColorImageRaw(chainInfo.m_swapchainImages[chainInfo.swapchainImageIndex], 0, 0, clearColor, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
}

sint32 VulkanRenderer::wyGpuProbeBegin(uint32 id)
{
	if (!m_gpuPassTsPool || !m_gpuPassTsActive || !m_gpuPassTsActive[m_commandBufferIndex])
		return -1;
	const uint32 l_buf = m_commandBufferIndex;
	const uint32 l_n = m_gpuPassTsNum[l_buf];
	if (l_n >= kWyGpuPassTsMax)
	{
		if (WyR17Probes::TsEnabled())
		{
			if (id == 0xFE000020u) g_r17TsDropCopy.fetch_add(1, std::memory_order_relaxed);
			else if (id == 0xFE000021u) g_r17TsDropBreak.fetch_add(1, std::memory_order_relaxed);
			else g_r17TsDropOther.fetch_add(1, std::memory_order_relaxed);
		}
		return -1;
	}
	m_gpuPassTsKey[l_buf * kWyGpuPassTsMax + l_n] = id;
	m_gpuPassTsAux[l_buf * kWyGpuPassTsMax + l_n] = (uint64)id;
	if (m_gpuPassTsMeta)
		m_gpuPassTsMeta[l_buf * kWyGpuPassTsMax + l_n] = WyGpuPassMeta{}; // OE386: probe slot has no pass metadata
	if (WyPerf_B1ShadowEnabled())
		WyPerf_B1ShadowClearRecord(l_buf, l_n);
	vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_gpuPassTsPool, (l_buf * kWyGpuPassTsMax + l_n) * 2);
	m_gpuPassTsNum[l_buf] = l_n + 1;
	return (sint32)l_n;
}

void VulkanRenderer::wyGpuProbeEnd(sint32 slot)
{
	if (slot < 0 || !m_gpuPassTsPool || !m_gpuPassTsActive || !m_gpuPassTsActive[m_commandBufferIndex])
		return;
	const uint32 l_buf = m_commandBufferIndex;
	vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_gpuPassTsPool, (l_buf * kWyGpuPassTsMax + (uint32)slot) * 2 + 1);
}

void VulkanRenderer::wyGpuProbeMarkBreak(sint32 slot)
{
	if (slot < 0 || !m_gpuPassTsPool || !m_gpuPassTsActive || !m_gpuPassTsActive[m_commandBufferIndex])
		return;
	if ((uint32)slot >= kWyGpuPassTsMax)
		return;
	m_gpuPassTsAux[(uint32)m_commandBufferIndex * kWyGpuPassTsMax + (uint32)slot] |= (1ULL << 63);
}

// S1d census: one-shot capability table, distinguishing driver-advertised vs
// actually enabled at vkCreateDevice. Currently none of these three features
// are chained into deviceExtensionFeatures (see Init()), so reported=true
// does NOT mean usable; they are printed for the follow-up spike planning.
void VulkanRenderer::wyS1cFeatureCensusOnce()
{
	static std::atomic<bool> s_done{ false };
	if (s_done.exchange(true, std::memory_order_relaxed))
		return;
	uint32_t l_extCount = 0;
	vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &l_extCount, nullptr);
	std::vector<VkExtensionProperties> l_exts(l_extCount);
	if (l_extCount > 0)
		vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &l_extCount, l_exts.data());
	bool l_hasTile = false, l_hasRoaaArm = false, l_hasRoaaExt = false, l_hasSepDs = false, l_hasAfl = false;
	bool l_hasStoreNoneKhr = false, l_hasStoreNoneExt = false;
	for (const auto& e : l_exts)
	{
		if (!strcmp(e.extensionName, "VK_EXT_shader_tile_image")) l_hasTile = true;
		else if (!strcmp(e.extensionName, "VK_ARM_rasterization_order_attachment_access")) l_hasRoaaArm = true;
		else if (!strcmp(e.extensionName, "VK_EXT_rasterization_order_attachment_access")) l_hasRoaaExt = true;
		else if (!strcmp(e.extensionName, "VK_KHR_separate_depth_stencil_layouts")) l_hasSepDs = true;
		else if (!strcmp(e.extensionName, "VK_EXT_attachment_feedback_loop_layout")) l_hasAfl = true;
		else if (!strcmp(e.extensionName, "VK_KHR_load_store_op_none")) l_hasStoreNoneKhr = true;
		else if (!strcmp(e.extensionName, "VK_EXT_load_store_op_none")) l_hasStoreNoneExt = true;
	}
	l_hasStoreNoneKhr = l_hasStoreNoneKhr || m_featureControl.deviceExtensions.load_store_op_none_khr;
	l_hasStoreNoneExt = l_hasStoreNoneExt || m_featureControl.deviceExtensions.load_store_op_none_ext;
	struct WyTileFeat { VkStructureType sType; void* pNext; VkBool32 color; VkBool32 depth; VkBool32 stencil; };
	struct WyRoaaFeat { VkStructureType sType; void* pNext; VkBool32 color; VkBool32 depth; VkBool32 stencil; };
	struct WySepDsFeat { VkStructureType sType; void* pNext; VkBool32 separate; };
	WyTileFeat l_tile{ (VkStructureType)1000395000, nullptr, 0, 0, 0 };
	WyRoaaFeat l_roaa{ (VkStructureType)1000342000, nullptr, 0, 0, 0 };
	WySepDsFeat l_sep{ (VkStructureType)1000241000, nullptr, 0 };
	void* l_chain = nullptr;
	if (l_hasSepDs) { l_sep.pNext = l_chain; l_chain = &l_sep; }
	if (l_hasRoaaArm || l_hasRoaaExt) { l_roaa.pNext = l_chain; l_chain = &l_roaa; }
	if (l_hasTile) { l_tile.pNext = l_chain; l_chain = &l_tile; }
	VkPhysicalDeviceFeatures2 l_f2{};
	l_f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
	l_f2.pNext = l_chain;
	vkGetPhysicalDeviceFeatures2(m_physicalDevice, &l_f2);
	cemuLog_log(LogType::Force, "[CENSUS] feat exts(total={}) tileImage(EXT_shader_tile_image)={} roaa(ARM={} EXT={}) sepDS={} afl={} storeOpNone(khr={} ext={} use={})",
		l_extCount, l_hasTile ? 1 : 0, l_hasRoaaArm ? 1 : 0, l_hasRoaaExt ? 1 : 0, l_hasSepDs ? 1 : 0, l_hasAfl ? 1 : 0,
		l_hasStoreNoneKhr ? 1 : 0, l_hasStoreNoneExt ? 1 : 0, m_featureControl.deviceExtensions.load_store_op_none ? 1 : 0);
	cemuLog_log(LogType::Force, "[CENSUS] reported_only VkPhysicalDeviceShaderTileImageFeaturesEXT(sType=1000395000) c={} d={} s={}",
		l_tile.color ? 1 : 0, l_tile.depth ? 1 : 0, l_tile.stencil ? 1 : 0);
	cemuLog_log(LogType::Force, "[CENSUS] reported_only VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT(sType=1000342000) c={} d={} s={}",
		l_roaa.color ? 1 : 0, l_roaa.depth ? 1 : 0, l_roaa.stencil ? 1 : 0);
	cemuLog_log(LogType::Force, "[CENSUS] reported_only VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures(sType=1000241000) sep={} enabled=0",
		l_sep.separate ? 1 : 0);
}

// ClearColorImage must decide whether vkCmdClearColorImage is legal from the
// actual host VkImage format, not the guest GX2 format. On devices without
// native BC/EAC support the host image is uncompressed RGBA8/R8/RG8 and can
// be cleared even though the guest descriptor is compressed.
static bool WyVkFormatIsCompressed(VkFormat fmt)
{
	switch (fmt)
	{
	case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
	case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
	case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
	case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
	case VK_FORMAT_BC2_UNORM_BLOCK:
	case VK_FORMAT_BC2_SRGB_BLOCK:
	case VK_FORMAT_BC3_UNORM_BLOCK:
	case VK_FORMAT_BC3_SRGB_BLOCK:
	case VK_FORMAT_BC4_UNORM_BLOCK:
	case VK_FORMAT_BC4_SNORM_BLOCK:
	case VK_FORMAT_BC5_UNORM_BLOCK:
	case VK_FORMAT_BC5_SNORM_BLOCK:
	case VK_FORMAT_BC6H_UFLOAT_BLOCK:
	case VK_FORMAT_BC6H_SFLOAT_BLOCK:
	case VK_FORMAT_BC7_UNORM_BLOCK:
	case VK_FORMAT_BC7_SRGB_BLOCK:
	case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
	case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
	case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
	case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
	case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
	case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
	case VK_FORMAT_EAC_R11_UNORM_BLOCK:
	case VK_FORMAT_EAC_R11_SNORM_BLOCK:
	case VK_FORMAT_EAC_R11G11_UNORM_BLOCK:
	case VK_FORMAT_EAC_R11G11_SNORM_BLOCK:
	case VK_FORMAT_ASTC_4x4_UNORM_BLOCK:
	case VK_FORMAT_ASTC_4x4_SRGB_BLOCK:
	case VK_FORMAT_ASTC_5x4_UNORM_BLOCK:
	case VK_FORMAT_ASTC_5x4_SRGB_BLOCK:
	case VK_FORMAT_ASTC_5x5_UNORM_BLOCK:
	case VK_FORMAT_ASTC_5x5_SRGB_BLOCK:
	case VK_FORMAT_ASTC_6x5_UNORM_BLOCK:
	case VK_FORMAT_ASTC_6x5_SRGB_BLOCK:
	case VK_FORMAT_ASTC_6x6_UNORM_BLOCK:
	case VK_FORMAT_ASTC_6x6_SRGB_BLOCK:
	case VK_FORMAT_ASTC_8x5_UNORM_BLOCK:
	case VK_FORMAT_ASTC_8x5_SRGB_BLOCK:
	case VK_FORMAT_ASTC_8x6_UNORM_BLOCK:
	case VK_FORMAT_ASTC_8x6_SRGB_BLOCK:
	case VK_FORMAT_ASTC_8x8_UNORM_BLOCK:
	case VK_FORMAT_ASTC_8x8_SRGB_BLOCK:
	case VK_FORMAT_ASTC_10x5_UNORM_BLOCK:
	case VK_FORMAT_ASTC_10x5_SRGB_BLOCK:
	case VK_FORMAT_ASTC_10x6_UNORM_BLOCK:
	case VK_FORMAT_ASTC_10x6_SRGB_BLOCK:
	case VK_FORMAT_ASTC_10x8_UNORM_BLOCK:
	case VK_FORMAT_ASTC_10x8_SRGB_BLOCK:
	case VK_FORMAT_ASTC_10x10_UNORM_BLOCK:
	case VK_FORMAT_ASTC_10x10_SRGB_BLOCK:
	case VK_FORMAT_ASTC_12x10_UNORM_BLOCK:
	case VK_FORMAT_ASTC_12x10_SRGB_BLOCK:
	case VK_FORMAT_ASTC_12x12_UNORM_BLOCK:
	case VK_FORMAT_ASTC_12x12_SRGB_BLOCK:
#ifdef VK_IMG_format_pvrtc
	case VK_FORMAT_PVRTC1_2BPP_UNORM_BLOCK_IMG:
	case VK_FORMAT_PVRTC1_4BPP_UNORM_BLOCK_IMG:
	case VK_FORMAT_PVRTC2_2BPP_UNORM_BLOCK_IMG:
	case VK_FORMAT_PVRTC2_4BPP_UNORM_BLOCK_IMG:
	case VK_FORMAT_PVRTC1_2BPP_SRGB_BLOCK_IMG:
	case VK_FORMAT_PVRTC1_4BPP_SRGB_BLOCK_IMG:
	case VK_FORMAT_PVRTC2_2BPP_SRGB_BLOCK_IMG:
	case VK_FORMAT_PVRTC2_4BPP_SRGB_BLOCK_IMG:
#endif
		return true;
	default:
		return false;
	}
}

static bool WyClearDiagEnabled()
{
	static const bool s_enabled = []()
	{
		char prop[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.cleardiag", prop) > 0 && prop[0] == '1';
	}();
	return s_enabled;
}

void VulkanRenderer::ClearColorImageRaw(VkImage image, uint32 sliceIndex, uint32 mipIndex, const VkClearColorValue& color, VkImageLayout inputLayout, VkImageLayout outputLayout)
{
	draw_endRenderPass(WyFboBrkClear); // OE381v

	VkImageSubresourceRange subresourceRange{};
	subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	subresourceRange.baseMipLevel = mipIndex;
	subresourceRange.levelCount = 1;
	subresourceRange.baseArrayLayer = sliceIndex;
	subresourceRange.layerCount = 1;

	// G-2B Round 10/16 (G11): vkCmdClearColorImage overwrites 100% of this color subresource; transition from
	// VK_IMAGE_LAYOUT_UNDEFINED (avoids UBWC/AFBC decompression resolves) and narrow stages to color+shader+transfer
	// (no depth-stencil stages on a color image, and TRANSFER_WRITE only after clear).
	if (WyG2BNarrowBarrierEnabled())
	{
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = image;
		b.subresourceRange = subresourceRange;
		b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 1, &b);
	}
	else
	{
		barrier_image<SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE, SYNC_OP::ANY_TRANSFER>(image, subresourceRange, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	}

	// OE367b: 单独统计独立 clear 的 GPU 耗时（[Q] 中 id=fe000001）
	G2B::Clear((uint64_t)(uintptr_t)image, 0, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0, 0, mipIndex, 1, sliceIndex, 1, "ClearColorImageRaw", 0);
	const sint32 l_wyProbe = wyGpuProbeBegin(0xFE000001u);
	if (l_wyProbe >= 0 && LatteGPUState.frameCounter == 6402)
		cemuLog_log(LogType::Force, "WYCLRDBG ts={}: raw img={:p} mip={} sl={}", l_wyProbe, (void*)image, mipIndex, sliceIndex);
	vkCmdClearColorImage(m_state.currentCommandBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &subresourceRange);
	wyGpuProbeEnd(l_wyProbe);
	performanceMonitor.wyClearColorCnt++; // OE349o56

	if (WyG2BNarrowBarrierEnabled())
	{
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = image;
		b.subresourceRange = subresourceRange;
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = outputLayout;
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 1, &b);
	}
	else
	{
		barrier_image<ANY_TRANSFER, SYNC_OP::ANY_TRANSFER | SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE>(image, subresourceRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, outputLayout);
	}
}

void VulkanRenderer::ClearColorImage(LatteTextureVk* vkTexture, uint32 sliceIndex, uint32 mipIndex, const VkClearColorValue& color, VkImageLayout outputLayout)
{
	if(vkTexture->isDepth)
	{
		cemu_assert_suspicious();
		return;
	}
	const VkFormat hostFormat = vkTexture->GetFormat();
	if (WyVkFormatIsCompressed(hostFormat))
	{
		// vkCmdClearColorImage cannot be called on compressed host formats.
		// Still transition the image to the correct layout; do not skip when only
		// the guest format is compressed but the host image is an uncompressed fallback.
		if (WyClearDiagEnabled())
		{
			static std::atomic<uint32> s_wyClearHostCompressedCount{0};
			uint32 compressedCount = s_wyClearHostCompressedCount.fetch_add(1);
			if (compressedCount < 4 || (compressedCount % 4096) == 0)
				cemuLog_log(LogType::Force, "AndWellU ClearColorImage: hostCompressedTransition n={} guestFmt={:04x} hostFmt={} {}x{} mip={} slice={} phys={:08x}",
					compressedCount, (uint32)vkTexture->format, (int)hostFormat, vkTexture->width, vkTexture->height, mipIndex, sliceIndex, vkTexture->physAddress);
		}
		auto imageObj = vkTexture->GetImageObj();
		imageObj->flagForCurrentCommandBuffer();
		VkImageSubresourceLayers subresourceRange{};
		subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		subresourceRange.mipLevel = mipIndex;
		subresourceRange.baseArrayLayer = sliceIndex;
		subresourceRange.layerCount = 1;
		barrier_image<ANY_TRANSFER | IMAGE_READ, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkTexture, subresourceRange, outputLayout);
		if(color.float32[0] == 0.0f && color.float32[1] == 0.0f && color.float32[2] == 0.0f && color.float32[3] == 0.0f)
		{
			static bool dbgMsgPrinted = false;
			if(!dbgMsgPrinted)
			{
				cemuLog_logDebug(LogType::Force, "Unsupported compressed texture clear to zero");
				dbgMsgPrinted = true;
			}
		}
		if (WyPerf_B1ShadowEnabled())
			WyPerf_B1ShadowNoteClear((uint64)(uintptr_t)vkTexture, sliceIndex, mipIndex, 1, 0);
		return;
	}

	VkImageSubresourceRange subresourceRange;

	subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	subresourceRange.baseMipLevel = mipIndex;
	subresourceRange.levelCount = 1;
	subresourceRange.baseArrayLayer = sliceIndex;
	subresourceRange.layerCount = 1;

	auto imageObj = vkTexture->GetImageObj();
	imageObj->flagForCurrentCommandBuffer();

	// OE403 V3.2: end any active render pass before reading the tracked layout so ClearColorImageRaw
// never leaves an active render pass with a stale inputLayout.
	if (LatteTexture_HasAnyDeferredRtSync())
		LatteTexture_FlushAllDeferredRtSyncs(nullptr);
	draw_endRenderPass(WyFboBrkClear);
	if (vkTexture->WyIsPpAltActive() && mipIndex == 0 && sliceIndex == 0 && vkTexture->mipLevels == 1 && vkTexture->depth == 1)
		wyPpDiscard(vkTexture);
	else if (vkTexture->WyIsPpAltActive())
		wyPpMaterialize(vkTexture);
	VkImageLayout inputLayout = vkTexture->GetImageLayout(subresourceRange);
	ClearColorImageRaw(imageObj->m_image, sliceIndex, mipIndex, color, inputLayout, outputLayout);
	if (WyClearDiagEnabled())
	{
		static std::atomic<uint32> s_wyClearHostIssuedCount{0};
		uint32 issuedCount = s_wyClearHostIssuedCount.fetch_add(1);
		if (issuedCount < 4 || (issuedCount % 4096) == 0)
			cemuLog_log(LogType::Force, "AndWellU ClearColorImage: hostClearIssued n={} guestFmt={:04x} hostFmt={} guestCompressed={} {}x{} mip={} slice={} phys={:08x} color=({},{},{},{})",
				issuedCount, (uint32)vkTexture->format, (int)hostFormat, vkTexture->IsCompressedFormat() ? 1 : 0, vkTexture->width, vkTexture->height, mipIndex, sliceIndex, vkTexture->physAddress,
				color.float32[0], color.float32[1], color.float32[2], color.float32[3]);
		if (vkTexture->IsCompressedFormat() && !WyVkFormatIsCompressed(hostFormat))
		{
			static std::atomic<bool> s_wyLoggedGuestCompressedToHostUncompressed{false};
			if (!s_wyLoggedGuestCompressedToHostUncompressed.exchange(true))
				cemuLog_log(LogType::Force, "AndWellU ClearColorImage: first guestCompressed->hostUncompressed write guestFmt={:04x} hostFmt={} {}x{} mip={} slice={} phys={:08x}",
					(uint32)vkTexture->format, (int)hostFormat, vkTexture->width, vkTexture->height, mipIndex, sliceIndex, vkTexture->physAddress);
		}
	}
	if (WyPerf_B1ShadowEnabled())
		WyPerf_B1ShadowNoteClear((uint64)(uintptr_t)vkTexture, sliceIndex, mipIndex, 1, 1);
	vkTexture->SetImageLayout(subresourceRange, outputLayout);
	vkTexture->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq;
}

void VulkanRenderer::DrawBackbufferQuad(LatteTextureView* texView, RendererOutputShader* shader, bool useLinearTexFilter, sint32 imageX, sint32 imageY, sint32 imageWidth, sint32 imageHeight, bool padView, bool clearBackground, sint32 sourceVisibleWidth, sint32 sourceVisibleHeight)
{
	wyEndSwapchainPassIfOpen();
	if(!AcquireNextSwapchainImage(!padView))
		return;

	auto& chainInfo = GetChainInfo(!padView);
	LatteTextureViewVk* texViewVk = (LatteTextureViewVk*)texView;
	if (LatteTexture_HasAnyDeferredRtSync())
		LatteTexture_FlushAllDeferredRtSyncs(nullptr);
	draw_endRenderPass();

	// barrier for input texture
	VkMemoryBarrier memoryBarrier{};
	memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkPipelineStageFlags dstStage = WyG2BNarrowBarrierEnabled()
		? (VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
		: (VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	memoryBarrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	memoryBarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnBarrier(GetCurrentCommandBufferId());
	vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

	auto pipeline = backbufferBlit_createGraphicsPipeline(m_swapchainDescriptorSetLayout, padView, shader);

	VkRenderPassBeginInfo renderPassInfo = {};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	renderPassInfo.renderPass = chainInfo.m_swapchainRenderPass;
	renderPassInfo.framebuffer = chainInfo.m_swapchainFramebuffers[chainInfo.swapchainImageIndex];
	renderPassInfo.renderArea.offset = { 0, 0 };
	renderPassInfo.renderArea.extent = chainInfo.getExtent();
	renderPassInfo.clearValueCount = 0;

	VkViewport viewport{};
	viewport.x = imageX;
	viewport.width = imageWidth;
#ifdef __ANDROID__
	// Scan buffers can have alignment padding on the right/bottom (e.g. 1920x1088 for
	// 1920x1080 TV, 864x480 for 854x480 DRC). Enlarge the viewport proportionally so
	// the visible source region fills the image area and the padded right/bottom edge
	// is clipped by the scissor instead of shrinking the picture with black seams.
	if (sourceVisibleWidth > 0 && sourceVisibleHeight > 0)
	{
		sint32 srcEffW = 0, srcEffH = 0;
		texView->baseTexture->GetEffectiveSize(srcEffW, srcEffH, 0);
		if (sourceVisibleWidth < srcEffW && srcEffW > 0)
			viewport.width = (sint32)(((sint64)imageWidth * srcEffW + sourceVisibleWidth / 2) / sourceVisibleWidth);
		sint32 viewportHeight = imageHeight;
		if (sourceVisibleHeight < srcEffH && srcEffH > 0)
			viewportHeight = (sint32)(((sint64)imageHeight * srcEffH + sourceVisibleHeight / 2) / sourceVisibleHeight);
		// Adreno: negative viewport height on the final backbuffer blit can produce a black output.
		viewport.y = imageY;
		viewport.height = viewportHeight;
	}
	else
	{
		viewport.y = imageY;
		viewport.height = imageHeight;
	}
#else
	viewport.y = imageY + imageHeight;
	viewport.height = -imageHeight;
#endif
	viewport.minDepth = 0.0f;
	viewport.maxDepth = 1.0f;
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &viewport);

	VkRect2D scissor{};
	const VkExtent2D& swapchainExtent = chainInfo.getExtent();
	const sint32 clipX = std::max(imageX, 0);
	const sint32 clipY = std::max(imageY, 0);
	const sint32 clipRight = std::min<sint32>(imageX + imageWidth, (sint32)swapchainExtent.width);
	const sint32 clipBottom = std::min<sint32>(imageY + imageHeight, (sint32)swapchainExtent.height);
	if (clipRight > clipX && clipBottom > clipY)
	{
		scissor.offset = {clipX, clipY};
		scissor.extent = {(uint32)(clipRight - clipX), (uint32)(clipBottom - clipY)};
	}
	else
	{
		scissor.extent = swapchainExtent;
	}
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &scissor);

	auto descriptSet = backbufferBlit_createDescriptorSet(m_swapchainDescriptorSetLayout, texViewVk, useLinearTexFilter);

	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnActualPassBegin(0x4000000000000001ULL, GetCurrentCommandBufferId());
	vkCmdBeginRenderPass(m_state.currentCommandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);

	if (clearBackground)
	{
		VkClearAttachment clearAttachment{};
		clearAttachment.clearValue = {0,0,0,0};
		clearAttachment.colorAttachment = 0;
		clearAttachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		VkClearRect clearExtent = {{{0,0},chainInfo.m_actualExtent}, 0, 1};
		vkCmdClearAttachments(m_state.currentCommandBuffer, 1, &clearAttachment, 1, &clearExtent);
	}

	vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	m_state.currentPipeline = pipeline;

	auto outputUniforms = shader->FillUniformBlockBuffer(*texView, {imageWidth, imageHeight}, padView);

	auto outputUniformOffset = uniformData_uploadUniformDataBufferGetOffset({(uint8*)&outputUniforms, sizeof(decltype(outputUniforms))});

	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &descriptSet,
		1, &outputUniformOffset);
	m_state.invalidateDescriptorSetCache();

	vkCmdDraw(m_state.currentCommandBuffer, 6, 1, 0, 0);

	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnPassEnd(0x4000000000000001ULL, WyFboBrkSetSwitch, nullptr, false, GetCurrentCommandBufferId());
	if (!padView && WyImguiMergeEnabled() && ImGui_ImplVulkan_HasFontsTexture())
	{
		// Keep m_swapchainRenderPass open so the immediately following ImguiBegin/ImguiEnd draws into the same TBDR pass.
		m_wySwapchainPassOpen = true;
		m_wySwapchainPassMainWindow = true;
		m_wyImguiInSwapchainPass = false;
		m_wySwapchainPassImageIndex = chainInfo.swapchainImageIndex;
		chainInfo.hasDefinedSwapchainImage = true;
		return;
	}
	vkCmdEndRenderPass(m_state.currentCommandBuffer);

	// restore viewport
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);

	// mark current swapchain image as well defined
	chainInfo.hasDefinedSwapchainImage = true;
}

void VulkanRenderer::CreateDescriptorPool()
{
	std::array<VkDescriptorPoolSize, 4> poolSizes = {};
	poolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	poolSizes[0].descriptorCount = 1024 * 128;
	poolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	poolSizes[1].descriptorCount = 1024 * 1;
	poolSizes[2].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	poolSizes[2].descriptorCount = 1024 * 128;
	poolSizes[3].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	poolSizes[3].descriptorCount = 1024 * 4;

	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.poolSizeCount = poolSizes.size();
	poolInfo.pPoolSizes = poolSizes.data();
	poolInfo.maxSets = 1024 * 256;
	poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;

	if (vkCreateDescriptorPool(m_logicalDevice, &poolInfo, nullptr, &m_descriptorPool) != VK_SUCCESS)
		UnrecoverableError("Failed to create descriptor pool!");
}

VkDescriptorSet VulkanRenderer::backbufferBlit_createDescriptorSet(VkDescriptorSetLayout descriptor_set_layout, LatteTextureViewVk* texViewVk, bool useLinearTexFilter)
{
	VKRObjectTextureView* view = texViewVk->GetSamplerView(LatteTextureViewVk::LATTE_RGBA_SWIZZLE);
	if (texViewVk->baseTexture)
	{
		auto* ltex = static_cast<LatteTextureVk*>(texViewVk->baseTexture);
		if (ltex->WyIsPpAltActive())
		{
			if (auto* ppView = ltex->WyGetPpSamplerView(LatteTextureViewVk::LATTE_RGBA_SWIZZLE))
			{
				view = ppView;
				if (auto* ppObj = ltex->WyGetPpTexObj())
					ppObj->flagForCurrentCommandBuffer();
				ppView->flagForCurrentCommandBuffer();
			}
		}
	}
	VkSampler sampler = texViewVk->GetDefaultTextureSampler(useLinearTexFilter);
	uint64 hash = 0;
	hash += (uint64)view;
	hash += (uint64)sampler;

	const auto it = m_backbufferBlitDescriptorSetCache.find(hash);
	if (it != m_backbufferBlitDescriptorSetCache.cend())
		return it->second;

	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &descriptor_set_layout;

	VkDescriptorSet result;
	if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &result) != VK_SUCCESS)
		UnrecoverableError("Failed to allocate descriptor sets for backbuffer blit");
	G2B::DsAlloc((uint64_t)(uintptr_t)result, 0);
	performanceMonitor.vk.numDescriptorSets.increment();

	VkDescriptorImageInfo imageInfo = {};
	imageInfo.imageLayout = static_cast<LatteTextureVk*>(texViewVk->baseTexture)->GetSampledLayout();
	imageInfo.imageView = view->m_textureImageView;
	imageInfo.sampler = sampler;

	VkWriteDescriptorSet descriptorWrites[2]{};

	VkWriteDescriptorSet& samplerWrite = descriptorWrites[0];
	samplerWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	samplerWrite.dstSet = result;
	samplerWrite.dstBinding = 0;
	samplerWrite.dstArrayElement = 0;
	samplerWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	samplerWrite.descriptorCount = 1;
	samplerWrite.pImageInfo = &imageInfo;

	VkWriteDescriptorSet& uniformBufferWrite = descriptorWrites[1];
	uniformBufferWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	uniformBufferWrite.dstSet = result;
	uniformBufferWrite.dstBinding = 1;
	uniformBufferWrite.descriptorCount = 1;
	uniformBufferWrite.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;

	VkDescriptorBufferInfo uniformBufferInfo{};
	uniformBufferInfo.buffer = m_uniformVarBuffer;
	uniformBufferInfo.offset = 0;
	uniformBufferInfo.range = sizeof(RendererOutputShader::OutputUniformVariables);
	uniformBufferWrite.pBufferInfo = &uniformBufferInfo;


	vkUpdateDescriptorSets(m_logicalDevice, std::size(descriptorWrites), descriptorWrites, 0, nullptr);
	G2B::DsUpdate((uint64_t)(uintptr_t)result, (uint32_t)std::size(descriptorWrites), 0);
	performanceMonitor.vk.numDescriptorSamplerTextures.increment();

	m_backbufferBlitDescriptorSetCache[hash] = result;
	return result;
}

void VulkanRenderer::renderTarget_setViewport(float x, float y, float width, float height, float nearZ, float farZ, bool halfZ)
{
	// the Vulkan renderer handles halfZ in the vertex shader

	float vpNewX = x;
	float vpNewY = y + height;
	float vpNewWidth = width;
	float vpNewHeight = -height;
	// 注意：这里必须对所有尺寸的视口一视同仁地做 Y 翻转（负高度视口）。
	// 之前 Android 分支曾对小视口（<=32x32）跳过翻转以规避 Adreno 挂死，但那会让
	// 小尺寸 render target（例如 1x8 直方图/曝光状态纹理）的几何纵向翻转，
	// 叠加 PA_SU_SC_MODE_CNTL 的 CCW 背面剔除后整个 draw 被剔除、状态纹理永远
	// 更新不了（Pikmin 3 雪地隔帧闪烁的根因）。Y 翻转同时影响屏幕位置和绕序判定，
	// 两者必须由同一套视口变换决定。

	if (m_state.currentViewport.x == vpNewX && m_state.currentViewport.y == vpNewY && m_state.currentViewport.width == vpNewWidth && m_state.currentViewport.height == vpNewHeight && m_state.currentViewport.minDepth == nearZ && m_state.currentViewport.maxDepth == farZ)
		return; // viewport did not change

	m_state.currentViewport.x = vpNewX;
	m_state.currentViewport.y = vpNewY;
	m_state.currentViewport.width = vpNewWidth;
	m_state.currentViewport.height = vpNewHeight;

	m_state.currentViewport.minDepth = nearZ;
	m_state.currentViewport.maxDepth = farZ;

	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
}


void VulkanRenderer::renderTarget_setScissor(sint32 scissorX, sint32 scissorY, sint32 scissorWidth, sint32 scissorHeight)
{
	m_state.currentScissorRect.offset.x = scissorX;
	m_state.currentScissorRect.offset.y = scissorY;
	m_state.currentScissorRect.extent.width = scissorWidth;
	m_state.currentScissorRect.extent.height = scissorHeight;
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);
}

LatteCachedFBO* VulkanRenderer::rendertarget_createCachedFBO(uint64 key)
{
	return new CachedFBOVk(key, m_logicalDevice);
}

void VulkanRenderer::rendertarget_deleteCachedFBO(LatteCachedFBO* cfbo)
{
	if (!cfbo)
		return;
	if (cfbo == m_state.activeFBO)
		m_state.activeFBO = nullptr;
	if (cfbo == m_wySubsetOrigFbo)
		m_wySubsetOrigFbo = nullptr;
	if (cfbo == m_state.activeRenderpassFBO)
	{
		// Close the Vulkan render pass before its framebuffer is destroyed.
		draw_endRenderPass(WyFboBrkSetSwitch);
		m_state.activeRenderpassFBO = nullptr;
	}
	if (cfbo == m_state.wySubpassPpFbo)
	{
		m_state.wySubpassPpFbo = nullptr;
		m_state.wySubpassPpTarget = nullptr;
		m_state.wySubpassPpActive = false;
	}
	const uint64 fboId = static_cast<CachedFBOVk*>(cfbo)->WyGetInstanceId();
	if (!m_wySubpassPpPlans.empty())
	{
		const uint64 k0 = fboId << 2;
		for (uint64 tail = 0; tail < 4; ++tail)
			m_wySubpassPpPlans.erase(k0 | tail);
		// Also sweep any legacy/pointer-keyed leftovers defensively.
		const uint64 legacy = ((uint64)(uintptr_t)cfbo) << 2;
		for (uint64 tail = 0; tail < 4; ++tail)
			m_wySubpassPpPlans.erase(legacy | tail);
	}
	if (!m_wySubpassPpLastColorOpen.empty())
	{
		const uint64 k0 = fboId << 1;
		m_wySubpassPpLastColorOpen.erase(k0);
		m_wySubpassPpLastColorOpen.erase(k0 | 1u);
		const uint64 legacy = ((uint64)(uintptr_t)cfbo) << 1;
		m_wySubpassPpLastColorOpen.erase(legacy);
		m_wySubpassPpLastColorOpen.erase(legacy | 1u);
	}
}

void VulkanRenderer::rendertarget_bindFramebufferObject(LatteCachedFBO* cfbo)
{
	m_wySubsetOrigFbo = nullptr;
	m_state.activeFBO = (CachedFBOVk*)cfbo;
}

void* VulkanRenderer::texture_acquireTextureUploadBuffer(uint32 size)
{
	return memoryManager->TextureUploadBufferAcquire(size);
}

void VulkanRenderer::texture_releaseTextureUploadBuffer(uint8* mem)
{
	memoryManager->TextureUploadBufferRelease(mem);
}

TextureDecoder* VulkanRenderer::texture_chooseDecodedFormat(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, uint32 width, uint32 height)
{
	FormatInfoVK texFormatInfo{};
	GetTextureFormatInfoVK(format, isDepth, dim, width, height, &texFormatInfo);
	return texFormatInfo.decoder;
}

void VulkanRenderer::ReleaseDestructibleObject(VKRDestructibleObject* destructibleObject)
{
	// destroy immediately if possible
	if (destructibleObject->canDestroy())
	{
		delete destructibleObject;
		return;
	}
	// otherwise put on queue
	m_spinlockDestructionQueue.lock();
	m_destructionQueue.emplace_back(destructibleObject);
	m_spinlockDestructionQueue.unlock();
}

void VulkanRenderer::ProcessDestructionQueue()
{
	m_spinlockDestructionQueue.lock();
	for (auto it = m_wyDeferredDescriptorSetFree.begin(); it != m_wyDeferredDescriptorSetFree.end();)
	{
		if (HasCommandBufferFinished(it->commandBufferId))
		{
			VkDescriptorSet ds = it->descriptorSet;
			VkDescriptorPool pool = it->descriptorPool != VK_NULL_HANDLE ? it->descriptorPool : m_descriptorPool;
			vkFreeDescriptorSets(m_logicalDevice, pool, 1, &ds);
			it = m_wyDeferredDescriptorSetFree.erase(it);
			continue;
		}
		++it;
	}
	for (auto it = m_destructionQueue.begin(); it != m_destructionQueue.end();)
	{
		if ((*it)->canDestroy())
		{
			delete (*it);
			it = m_destructionQueue.erase(it);
			continue;
		}
		++it;
	}
	// OE382: destroy retired 720p depth-shadow snapshots only after the recording command buffer
	// that could still reference them has finished.
	m_wyDeferredSnapshotFree.Drain(m_countCommandBufferFinished, [&](WyD720SnapshotResource* res) {
		wyD720DestroySnapshotResource(res);
	});
	m_spinlockDestructionQueue.unlock();
}

// AndWellU: descriptor sets (e.g. the self-feedback shadow descriptor set) can still be referenced
// by command buffers that are in flight when the CPU-side owner rebuilds or drops them. Freeing
// them immediately is a use-after-free on the GPU; defer until the recording command buffer finished.
void VulkanRenderer::wyReleaseDescriptorSetLater(VkDescriptorSet descriptorSet, VkDescriptorPool descriptorPool)
{
	if (descriptorSet == VK_NULL_HANDLE)
		return;
	uint64 cmdId = GetCurrentCommandBufferId();
	m_spinlockDestructionQueue.lock();
	m_wyDeferredDescriptorSetFree.push_back({ descriptorSet, cmdId, descriptorPool });
	m_spinlockDestructionQueue.unlock();
}

VkDescriptorSetInfo::~VkDescriptorSetInfo()
{
	for (auto& it : list_referencedViews)
		it->RemoveDescriptorSetReference(this);
	// unregister
	auto r = pipeline_info->GetDescriptorSetCache(shaderType).erase(stateHash);
	cemu_assert_debug(r == 1);
	// update global stats
	performanceMonitor.vk.numDescriptorSamplerTextures.decrement(statsNumSamplerTextures);
	performanceMonitor.vk.numDescriptorDynUniformBuffers.decrement(statsNumDynUniformBuffers);
	performanceMonitor.vk.numDescriptorStorageBuffers.decrement(statsNumStorageBuffers);

	auto renderer = VulkanRenderer::GetInstance();
	renderer->wyInvalidateDescSetL1(this);
	if (wyShadowDS != VK_NULL_HANDLE)
	{
		renderer->wyReleaseDescriptorSetLater(wyShadowDS);
		wyShadowDS = VK_NULL_HANDLE;
	}
	// OE375: release mirror descriptor variants (also deferred until in-flight command buffers finish)
	if (wyShadowMirrorDS != VK_NULL_HANDLE)
	{
		renderer->wyReleaseDescriptorSetLater(wyShadowMirrorDS);
		wyShadowMirrorDS = VK_NULL_HANDLE;
	}
	if (wyMirrorDS != VK_NULL_HANDLE)
	{
		renderer->wyReleaseDescriptorSetLater(wyMirrorDS);
		wyMirrorDS = VK_NULL_HANDLE;
	}
	for (int i = 0; i < 2; ++i)
	{
		if (wyPpReadDS[i] != VK_NULL_HANDLE)
		{
			renderer->wyReleaseDescriptorSetLater(wyPpReadDS[i]);
			wyPpReadDS[i] = VK_NULL_HANDLE;
		}
		if (wyPpReadMirrorDS[i] != VK_NULL_HANDLE)
		{
			renderer->wyReleaseDescriptorSetLater(wyPpReadMirrorDS[i]);
			wyPpReadMirrorDS[i] = VK_NULL_HANDLE;
		}
	}
	if (wyPpAltDS != VK_NULL_HANDLE)
	{
		renderer->wyReleaseDescriptorSetLater(wyPpAltDS);
		wyPpAltDS = VK_NULL_HANDLE;
	}
	if (wyPpAltMirrorDS != VK_NULL_HANDLE)
	{
		renderer->wyReleaseDescriptorSetLater(wyPpAltMirrorDS);
		wyPpAltMirrorDS = VK_NULL_HANDLE;
	}
	renderer->ReleaseDestructibleObject(m_vkObjDescriptorSet);
	m_vkObjDescriptorSet = nullptr;
}

void VulkanRenderer::wyInvalidateDescSetL1(VkDescriptorSetInfo* dsInfo)
{
	if (!dsInfo)
		return;
	for (uint32 i = 0; i < kWyDescSetL1Size; ++i)
	{
		if (m_wyDescSetL1[i].ds == dsInfo)
		{
			m_wyDescSetL1[i].ds = nullptr;
			m_wyDescSetL1[i].pipeline = nullptr;
		}
	}
}

// OE375: build (once) a descriptor set identical to the normal one but with all dynamic uniform-buffer
// bindings pointing at the authoritative m_bufferCache mirror. The ring path falls back to this when
// both normal resolve+fill and per-frame scratch slots are exhausted, so uniform reads never use offset 0.
VkDescriptorSet VulkanRenderer::wyEnsureMirrorDescriptorSet(VkDescriptorSetInfo* dsInfo)
{
	if (dsInfo == nullptr || dsInfo->m_vkObjDescriptorSet == nullptr || dsInfo->pipeline_info == nullptr || dsInfo->pipeline_info->m_vkrObjPipeline == nullptr)
		return VK_NULL_HANDLE;
	if (dsInfo->wyMirrorDS != VK_NULL_HANDLE)
		return dsInfo->wyMirrorDS;
	if (dsInfo->wyMirrorUniformBindings.empty() || dsInfo->wyBindings.empty())
		return VK_NULL_HANDLE;
	VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
	switch (dsInfo->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
		dsl = dsInfo->pipeline_info->m_vkrObjPipeline->m_vertexDSL;
		break;
	case LatteConst::ShaderType::Pixel:
		dsl = dsInfo->pipeline_info->m_vkrObjPipeline->m_pixelDSL;
		break;
	case LatteConst::ShaderType::Geometry:
		dsl = dsInfo->pipeline_info->m_vkrObjPipeline->m_geometryDSL;
		break;
	default:
		return VK_NULL_HANDLE;
	}
	if (dsl == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;
	VkDescriptorSetAllocateInfo allocInfo{};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &dsl;
	VkDescriptorSet mirror = VK_NULL_HANDLE;
	if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &mirror) != VK_SUCCESS)
		return VK_NULL_HANDLE;
	G2B::DsAlloc((uint64_t)(uintptr_t)mirror, (uint32_t)dsInfo->shaderType);
	const VkDescriptorSet orig = dsInfo->m_vkObjDescriptorSet->descriptorSet;
	std::vector<VkCopyDescriptorSet> copies;
	copies.reserve(dsInfo->wyBindings.size());
	for (uint32 b : dsInfo->wyBindings)
	{
		VkCopyDescriptorSet c{};
		c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
		c.srcSet = orig;
		c.srcBinding = b;
		c.srcArrayElement = 0;
		c.dstSet = mirror;
		c.dstBinding = b;
		c.dstArrayElement = 0;
		c.descriptorCount = 1;
		copies.push_back(c);
	}
	if (!copies.empty())
	{
		vkUpdateDescriptorSets(m_logicalDevice, 0, nullptr, (uint32)copies.size(), copies.data());
		G2B::DsUpdate((uint64_t)(uintptr_t)mirror, 0, (uint32_t)copies.size());
	}
	std::vector<VkDescriptorBufferInfo> infos(dsInfo->wyMirrorUniformBindings.size());
	std::vector<VkWriteDescriptorSet> writes(dsInfo->wyMirrorUniformBindings.size());
	for (size_t i = 0; i < dsInfo->wyMirrorUniformBindings.size(); i++)
	{
		infos[i].buffer = m_bufferCache;
		infos[i].offset = 0;
		infos[i].range = dsInfo->wyMirrorUniformBindings[i].range;
		writes[i] = {};
		writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[i].dstSet = mirror;
		writes[i].dstBinding = dsInfo->wyMirrorUniformBindings[i].binding;
		writes[i].dstArrayElement = 0;
		writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[i].descriptorCount = 1;
		writes[i].pBufferInfo = &infos[i];
	}
	if (!writes.empty())
	{
		vkUpdateDescriptorSets(m_logicalDevice, (uint32)writes.size(), writes.data(), 0, nullptr);
		G2B::DsUpdate((uint64_t)(uintptr_t)mirror, (uint32_t)writes.size(), 0);
	}
	dsInfo->wyMirrorDS = mirror;
	return mirror;
}

// OE371: 延迟 clear 队列（debug.andwellu.deferclear=1 时启用；仅延迟非当前 pass 附件的 clear）
struct WyPendingClear
{
	LatteTextureVk* tex;
	uint32 slice;
	uint32 mip;
	uint8 kind; // 0=color, 1=depth
	VkClearColorValue color;
	float depth;
	uint32 stencil;
	bool clearDepth;
	bool clearStencil;
};
static std::vector<WyPendingClear> s_wyPendingClears;
static bool s_wyFlushingClears = false;

// OE400: clear-on-load state. A GX2 clear on a regular 2D single-slice/single-mip render target is
// recorded here instead of being executed as a standalone transfer clear. The next dynamic
// rendering pass that binds that texture as an attachment consumes the entry and sets
// loadOp = CLEAR, which is bit-exact with the original clear but avoids the transfer clear,
// its layout barriers, and the attachment LOAD from old contents.
struct WyAttachClear
{
	LatteTexture* tex;
	uint32 slice;
	uint32 mip;
	uint8 kind; // 0=color, 1=depth(stencil)
	VkClearColorValue color;
	float depth;
	uint32 stencil;
	bool clearDepth;
	bool clearStencil;
};
static std::vector<WyAttachClear> s_wyAttachClears;
static bool s_wyAttachFlushing = false;

bool VulkanRenderer::wyClrLoadEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.clrload", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WyDeferClearEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.deferclear", p) > 0 && p[0] == '1';
	}();
	return s_enabled;
#else
	return false;
#endif
}

static bool WyTexIsActiveAttachment(LatteCachedFBO* fbo, LatteTexture* tex)
{
	if (!fbo)
		return false;
	for (int i = 0; i < 8; ++i)
		if (fbo->colorBuffer[i].texture && fbo->colorBuffer[i].texture->baseTexture == tex)
			return true;
	if (fbo->depthBuffer.texture && fbo->depthBuffer.texture->baseTexture == tex)
		return true;
	return false;
}

// G-2C: pass-preserving color clear fast path. Keep this feature self-contained and
// opt-in via debug.andwellu.g2b_passmerge=1 so the default path is byte-for-byte old behaviour.
static robin_hood::unordered_flat_map<LatteTexture*, uint8_t> s_wyG2BPassSampled;
static bool s_wyG2BPassSampledOverflow = false;
static constexpr uint32 kWyG2BPassSampledMax = 256;

bool VulkanRenderer::wyG2BPassMergeEnabled()
{
#ifdef __ANDROID__
	static const bool s_enabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.g2b_passmerge", p) > 0 && p[0] == '0');
	}();
	return s_enabled;
#else
	return false;
#endif
}

static const VkDescriptorSetInfo* s_wyG2BPassNotedDS[32]{};
static uint32 s_wyG2BPassNotedDSCnt = 0;

void VulkanRenderer::wyG2BPassResetSampled()
{
	if (!wyG2BPassMergeEnabled())
		return;
	s_wyG2BPassSampled.clear();
	s_wyG2BPassSampledOverflow = false;
	s_wyG2BPassNotedDSCnt = 0;
}

void VulkanRenderer::wyG2BPassNoteSampled()
{
	if (!wyG2BPassMergeEnabled() || s_wyG2BPassSampledOverflow)
		return;
	const VkDescriptorSetInfo* l_dsList[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
	auto l_addTex = [&](LatteTexture* tex) {
		if (!tex || s_wyG2BPassSampledOverflow)
			return;
		if (s_wyG2BPassSampled.find(tex) != s_wyG2BPassSampled.end())
			return;
		if (s_wyG2BPassSampled.size() >= kWyG2BPassSampledMax)
		{
			s_wyG2BPassSampledOverflow = true;
			return;
		}
		s_wyG2BPassSampled.emplace(tex, 0);
	};
	for (const VkDescriptorSetInfo* l_ds : l_dsList)
	{
		if (!l_ds)
			continue;
		bool l_seenDS = false;
		for (uint32 i = 0; i < s_wyG2BPassNotedDSCnt; ++i)
		{
			if (s_wyG2BPassNotedDS[i] == l_ds)
			{
				l_seenDS = true;
				break;
			}
		}
		if (l_seenDS)
			continue;
		if (s_wyG2BPassNotedDSCnt < 32)
			s_wyG2BPassNotedDS[s_wyG2BPassNotedDSCnt++] = l_ds;
		for (LatteTextureView* l_view : l_ds->list_referencedViews)
			if (l_view)
				l_addTex(l_view->baseTexture);
		for (const auto& l_tb : l_ds->wyTexBindings)
			l_addTex(l_tb.view ? l_tb.view->baseTexture : (LatteTexture*)l_tb.baseTexture);
	}
}

// G-2C admission: only float/normalized 2D color formats. Integer formats need int/uint
// VkClearColorValue members; keep them on the original clear path rather than guessing.
static bool WyG2BColorClearFormatSupported(VkFormat fmt)
{
	switch (fmt)
	{
	case VK_FORMAT_R4G4_UNORM_PACK8:
	case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
	case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
	case VK_FORMAT_R5G6B5_UNORM_PACK16:
	case VK_FORMAT_B5G6R5_UNORM_PACK16:
	case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
	case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
	case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
	case VK_FORMAT_R8_UNORM:
	case VK_FORMAT_R8_SNORM:
	case VK_FORMAT_R8G8_UNORM:
	case VK_FORMAT_R8G8_SNORM:
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB:
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
	case VK_FORMAT_A2B10G10R10_SNORM_PACK32:
	case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
	case VK_FORMAT_A2R10G10B10_SNORM_PACK32:
	case VK_FORMAT_R16_UNORM:
	case VK_FORMAT_R16_SNORM:
	case VK_FORMAT_R16_SFLOAT:
	case VK_FORMAT_R16G16_UNORM:
	case VK_FORMAT_R16G16_SNORM:
	case VK_FORMAT_R16G16_SFLOAT:
	case VK_FORMAT_R16G16B16A16_UNORM:
	case VK_FORMAT_R16G16B16A16_SNORM:
	case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_R32_SFLOAT:
	case VK_FORMAT_R32G32_SFLOAT:
	case VK_FORMAT_R32G32B32A32_SFLOAT:
	case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
	case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
		return true;
	default:
		return false;
	}
}

static bool WyG2BViewRangeOverlaps(LatteTextureView* view, uint32 rangeStart, uint32 rangeEnd, bool& valid)
{
	valid = true;
	if (!view || !view->baseTexture)
		return false;
	LatteTexture* l_bt = view->baseTexture;
	if (view->numMip <= 0 || view->numSlice <= 0 || view->firstMip < 0 || view->firstSlice < 0)
	{
		valid = false;
		return false;
	}
	for (sint32 m = view->firstMip; m < view->firstMip + view->numMip; ++m)
	{
		if (m < 0 || m >= l_bt->mipLevels)
		{
			valid = false;
			return false;
		}
		const sint32 l_sliceCount = l_bt->Is3DTexture() ? std::max(1, l_bt->depth >> m) : l_bt->depth;
		for (sint32 s = view->firstSlice; s < view->firstSlice + view->numSlice; ++s)
		{
			if (s < 0 || s >= l_sliceCount)
			{
				valid = false;
				return false;
			}
			LatteTextureSliceMipInfo* l_ai = l_bt->GetSliceMipArrayEntry(s, m);
			if (!l_ai || l_ai->addrEnd <= l_ai->addrStart)
			{
				valid = false;
				return false;
			}
			if (rangeStart < l_ai->addrEnd && l_ai->addrStart < rangeEnd)
				return true;
		}
	}
	return false;
}

static bool WyG2BTextureRangeOverlaps(LatteTexture* tex, uint32 rangeStart, uint32 rangeEnd, bool& valid)
{
	valid = false;
	if (!tex || !tex->sliceMipInfo)
		return false;
	for (sint32 m = 0; m < tex->mipLevels; ++m)
	{
		const sint32 l_sliceCount = tex->Is3DTexture() ? std::max(1, tex->depth >> m) : tex->depth;
		for (sint32 s = 0; s < l_sliceCount; ++s)
		{
			LatteTextureSliceMipInfo* l_ai = tex->GetSliceMipArrayEntry(s, m);
			if (!l_ai || l_ai->addrEnd <= l_ai->addrStart)
				continue;
			valid = true;
			if (rangeStart < l_ai->addrEnd && l_ai->addrStart < rangeEnd)
				return true;
		}
	}
	return false;
}

bool VulkanRenderer::wyTryInPassColorClear(LatteTextureVk* vkTexture, sint32 sliceIndex, sint32 mipIndex, float r, float g, float b, float a)
{
	if (!wyG2BPassMergeEnabled())
		return false;
	CachedFBOVk* l_fbo = m_state.activeRenderpassFBO;
	if (!l_fbo || !m_state.currentCommandBuffer || !vkTexture)
		return false;
	int l_slot = -1;
	LatteTextureView* l_targetView = nullptr;
	for (int i = 0; i < 8; ++i)
	{
		LatteTextureView* l_v = l_fbo->colorBuffer[i].texture;
		if (!l_v || l_v->baseTexture != vkTexture)
			continue;
		if (l_slot >= 0)
			return false; // same texture bound in multiple color slots: alias hazard
		l_slot = i;
		l_targetView = l_v;
	}
	if (l_slot < 0)
		return false; // not the active color attachment: leave existing semantics/path untouched

	auto l_reject = [&](const char* why) -> bool {
		performanceMonitor.wyClrCSkip++;
		static std::atomic<uint32> s_skipLog{ 0 };
		const uint32 l_idx = s_skipLog.fetch_add(1);
		if (l_idx < 24 || (l_idx % 500) == 0)
			cemuLog_log(LogType::Force, "VKInPassColorClearSkip #{}: f={} phys={:08x} reason={}", l_idx,
				LatteGPUState.frameCounter, vkTexture->physAddress, why ? why : "guard");
		return false;
	};

	if (s_wyFlushingClears || s_wyAttachFlushing)
		return l_reject("flush");
	if (vkTexture->isDepth || vkTexture->IsCompressedFormat())
		return l_reject("format-type");
	if (vkTexture->dim != Latte::E_DIM::DIM_2D || vkTexture->mipLevels != 1 || vkTexture->depth != 1)
		return l_reject("shape-base");
	if (l_targetView->dim != Latte::E_DIM::DIM_2D || l_targetView->numMip != 1 || l_targetView->numSlice != 1 ||
		l_targetView->firstMip != mipIndex || l_targetView->firstSlice != sliceIndex)
		return l_reject("shape-view");
	if (sliceIndex != 0 || mipIndex != 0)
		return l_reject("subresource");
	if (vkTexture->GetImageAspect() != VK_IMAGE_ASPECT_COLOR_BIT)
		return l_reject("aspect");
	if (!WyG2BColorClearFormatSupported(vkTexture->GetFormat()))
		return l_reject("format-clear");
	if (m_state.activeFBO != l_fbo)
		return l_reject("fbo-mismatch");
	// Old deferred/clear-on-load queues must not be mixed with this path for the same texture.
	if (wyHasPendingAttachClear(vkTexture))
		return l_reject("pending-attach");
	for (const auto& l_pc : s_wyPendingClears)
		if (l_pc.tex == vkTexture)
			return l_reject("pending-defer");

	const VkExtent2D l_extent = l_fbo->GetExtend();
	sint32 l_effW = 0, l_effH = 0;
	vkTexture->GetEffectiveSize(l_effW, l_effH, 0);
	if (l_extent.width == 0 || l_extent.height == 0 || l_extent.width < (uint32)l_effW || l_extent.height < (uint32)l_effH)
		return l_reject("render-area");

	LatteTextureSliceMipInfo* l_range = vkTexture->GetSliceMipArrayEntry(0, 0);
	if (!l_range || l_range->addrEnd <= l_range->addrStart)
		return l_reject("range-invalid");
	const uint32 l_rangeStart = l_range->addrStart;
	const uint32 l_rangeEnd = l_range->addrEnd;

	for (int i = 0; i < 8; ++i)
	{
		if (i == l_slot || !l_fbo->colorBuffer[i].texture)
			continue;
		bool l_valid = false;
		const bool l_overlap = WyG2BViewRangeOverlaps(l_fbo->colorBuffer[i].texture, l_rangeStart, l_rangeEnd, l_valid);
		if (!l_valid || l_overlap)
			return l_reject("alias-attachment");
	}
	if (l_fbo->depthBuffer.texture)
	{
		bool l_valid = false;
		const bool l_overlap = WyG2BViewRangeOverlaps(l_fbo->depthBuffer.texture, l_rangeStart, l_rangeEnd, l_valid);
		if (!l_valid || l_overlap)
			return l_reject("alias-depth");
	}
	if (s_wyG2BPassSampledOverflow)
		return l_reject("sample-overflow");
	for (const auto& l_entry : s_wyG2BPassSampled)
	{
		LatteTexture* l_sampled = l_entry.first;
		if (!l_sampled)
			continue;
		if (l_sampled == vkTexture)
			return l_reject("sampled-self");
		bool l_valid = false;
		const bool l_overlap = WyG2BTextureRangeOverlaps(l_sampled, l_rangeStart, l_rangeEnd, l_valid);
		if (!l_valid || l_overlap)
			return l_reject("sampled-alias");
	}

	VkImageSubresource l_sub{};
	l_sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	l_sub.mipLevel = 0;
	l_sub.arrayLayer = 0;
	if (vkTexture->GetImageLayout(l_sub) != vkTexture->GetDefaultLayout())
		return l_reject("layout");
	VKRObjectTexture* l_imgObj = vkTexture->GetImageObj();
	if (!l_imgObj || l_imgObj->m_image == VK_NULL_HANDLE)
		return l_reject("image");

	l_imgObj->flagForCurrentCommandBuffer();
	VkClearAttachment l_clear{};
	l_clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	l_clear.colorAttachment = (uint32)l_slot;
	l_clear.clearValue.color.float32[0] = r;
	l_clear.clearValue.color.float32[1] = g;
	l_clear.clearValue.color.float32[2] = b;
	l_clear.clearValue.color.float32[3] = a;
	VkClearRect l_rect{};
	l_rect.rect.offset = { 0, 0 };
	l_rect.rect.extent = l_extent;
	l_rect.baseArrayLayer = 0;
	l_rect.layerCount = 1;
	G2B::Clear((uint64_t)(uintptr_t)l_imgObj->m_image, 0, (uint32_t)VK_IMAGE_ASPECT_COLOR_BIT,
		0, 0, (int32_t)l_extent.width, (int32_t)l_extent.height, 0, 1, 0, 1, "InPassColorClear", 1);
	vkCmdClearAttachments(m_state.currentCommandBuffer, 1, &l_clear, 1, &l_rect);
	vkTexture->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq; // R134 T2-1: in-pass color clear invalidates snapshots
	performanceMonitor.wyClrCRe++;
	static std::atomic<uint32> s_okLog{ 0 };
	const uint32 l_idx = s_okLog.fetch_add(1);
	if (l_idx < 40 || (l_idx % 500) == 0)
		cemuLog_log(LogType::Force, "VKInPassColorClear #{}: f={} phys={:08x} slot={} {}x{} rgba=({:.3f},{:.3f},{:.3f},{:.3f})",
			l_idx, LatteGPUState.frameCounter, vkTexture->physAddress, l_slot, l_extent.width, l_extent.height,
			(double)r, (double)g, (double)b, (double)a);
	return true;
}

bool VulkanRenderer::wyTryInPassDepthClear(LatteTextureVk* vkTexture, sint32 sliceIndex, sint32 mipIndex, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue)
{
	if (!wyG2BPassMergeEnabled() || m_state.wyPassDepthReadOnly)
		return false;
	if (!vkTexture || !vkTexture->isDepth || !m_state.currentCommandBuffer)
		return false;
	CachedFBOVk* l_fbo = m_state.activeRenderpassFBO;
	if (!l_fbo || m_state.activeFBO != l_fbo || !l_fbo->depthBuffer.texture)
		return false;
	LatteTextureView* l_dv = l_fbo->depthBuffer.texture;
	if (l_dv->baseTexture != vkTexture)
		return false;
	if (l_dv->firstSlice != sliceIndex || l_dv->numSlice != 1 || l_dv->firstMip != mipIndex || l_dv->numMip != 1)
		return false;
	if (vkTexture->dim != Latte::E_DIM::DIM_2D && vkTexture->dim != Latte::E_DIM::DIM_2D_ARRAY)
		return false;
	if (vkTexture->IsCompressedFormat())
		return false;
	const VkExtent2D l_extent = l_fbo->GetExtend();
	sint32 l_effW = 0, l_effH = 0;
	vkTexture->GetEffectiveSize(l_effW, l_effH, mipIndex);
	if (l_effW <= 0 || l_effH <= 0 || (uint32)l_effW != l_extent.width || (uint32)l_effH != l_extent.height)
		return false;
	VkImageAspectFlags l_aspect = 0;
	if (clearDepth)
		l_aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
	if (clearStencil && vkTexture->hasStencil)
		l_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
	if (l_aspect == 0)
		return true; // nothing to clear
	VKRObjectTexture* l_imgObj = vkTexture->GetImageObj();
	if (!l_imgObj || l_imgObj->m_image == VK_NULL_HANDLE)
		return false;

	l_imgObj->flagForCurrentCommandBuffer();
	VkClearAttachment l_clear{};
	l_clear.aspectMask = l_aspect;
	l_clear.clearValue.depthStencil.depth = std::clamp(depthValue, 0.0f, 1.0f);
	l_clear.clearValue.depthStencil.stencil = stencilValue;
	VkClearRect l_rect{};
	l_rect.rect.offset = { 0, 0 };
	l_rect.rect.extent = l_extent;
	l_rect.baseArrayLayer = 0;
	l_rect.layerCount = 1;
	G2B::Clear((uint64_t)(uintptr_t)l_imgObj->m_image, 0, (uint32_t)l_aspect,
		0, 0, (int32_t)l_extent.width, (int32_t)l_extent.height, (uint32_t)mipIndex, 1, (uint32_t)sliceIndex, 1, "InPassDepthClear", 1);
	vkCmdClearAttachments(m_state.currentCommandBuffer, 1, &l_clear, 1, &l_rect);
	vkTexture->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq; // R134 T2-1: in-pass color clear invalidates snapshots
	performanceMonitor.wyClrCRe++;
	return true;
}

// G-2C.2: independent FIFO queue for clears of textures that are NOT attachments of the
// currently open renderpass. Kept strictly separate from the legacy OE371/OE400 queues;
// when debug.andwellu.g2b_passmerge=1 is active those legacy paths are explicitly disabled.
struct WyG2BPendingClear
{
	uint64 id;
	LatteTextureVk* tex;
	uint32 slice;
	uint32 mip;
	uint8 kind; // 0=color, 1=depth/stencil
	VkClearColorValue color;
	float depth;
	uint32 stencil;
	bool clearDepth;
	bool clearStencil;
};
static std::vector<WyG2BPendingClear> s_wyG2BPendingClears;
static uint64 s_wyG2BPendingClearsGen = 1;
static uint64 s_wyG2BNextClearId = 1;
static bool s_wyG2BFlushingClears = false;
static constexpr uint32 kWyG2BPendingMax = 128;

static bool WyG2BPendingEntryRange(const WyG2BPendingClear& pc, uint32& rangeStart, uint32& rangeEnd)
{
	rangeStart = 0;
	rangeEnd = 0;
	if (!pc.tex || !pc.tex->sliceMipInfo)
		return false;
	LatteTextureSliceMipInfo* ai = pc.tex->GetSliceMipArrayEntry((sint32)pc.slice, (sint32)pc.mip);
	if (!ai || ai->addrEnd <= ai->addrStart)
		return false;
	rangeStart = ai->addrStart;
	rangeEnd = ai->addrEnd;
	return true;
}

bool VulkanRenderer::wyG2BAnyPendingOverlapsRange(uint32 rangeStart, uint32 rangeEnd, const char* why)
{
	if (s_wyG2BPendingClears.empty())
		return false;
	bool hazard = rangeEnd <= rangeStart;
	if (!hazard)
	{
		for (const auto& pc : s_wyG2BPendingClears)
		{
			uint32 a = 0, b = 0;
			if (!WyG2BPendingEntryRange(pc, a, b))
			{
				hazard = true;
				break;
			}
			if (rangeStart < b && a < rangeEnd)
			{
				hazard = true;
				break;
			}
		}
	}
	if (hazard && why)
	{
		performanceMonitor.wyClrDefGd++;
		static std::atomic<uint32> s_gdLog{ 0 };
		const uint32 idx = s_gdLog.fetch_add(1);
		if (idx < 24 || (idx % 200) == 0)
			cemuLog_log(LogType::Force, "VKDefColorClearGuard #{}: f={} why={} range={:08x}-{:08x} pending={}",
				idx, LatteGPUState.frameCounter, why, rangeStart, rangeEnd, (uint32)s_wyG2BPendingClears.size());
		if (rangeEnd > rangeStart)
			wyFlushG2BConflictingClearsForRange(rangeStart, rangeEnd, WyFboBrkClear);
		else
			wyFlushG2BPendingClears(WyFboBrkClear);
	}
	return hazard;
}

void VulkanRenderer::wyDropG2BPendingClearsCoveredByCopy(LatteTextureVk* srcVk, LatteTextureVk* dstVk, sint32 dstMip, sint32 dstSlice, sint32 layerCount, sint32 dstX, sint32 dstY, sint32 copyW, sint32 copyH)
{
	static const bool s_enabled = []() {
#if defined(__ANDROID__)
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.clrdropcopy", p) > 0 && p[0] == '0')
			return false;
		return true;
#else
		return false;
#endif
	}();
	if (!s_enabled || s_wyG2BPendingClears.empty() || !srcVk || !dstVk)
		return;
	if (dstVk->IsCompressedFormat() || dstX != 0 || dstY != 0 || layerCount <= 0)
		return;
	VKRObjectTexture* srcObj = srcVk->GetImageObj();
	VKRObjectTexture* dstObj = dstVk->GetImageObj();
	if (!srcObj || !dstObj || srcObj == dstObj || dstObj->m_image == VK_NULL_HANDLE)
		return;
	sint32 dstMipW = 0, dstMipH = 0;
	dstVk->GetEffectiveSize(dstMipW, dstMipH, dstMip);
	const bool is3D = dstVk->Is3DTexture();
	const sint32 dstMipD = is3D ? std::max(dstVk->depth >> dstMip, 1) : 1;
	if (copyW < dstMipW || copyH < dstMipH || (is3D && (dstSlice != 0 || layerCount < dstMipD)))
		return;
	const sint32 layerStart = is3D ? 0 : dstSlice;
	const sint32 layerEnd = is3D ? dstMipD : (dstSlice + layerCount);
	const VkImageAspectFlags dstAspect = dstVk->GetImageAspect();
	for (size_t i = 0; i < s_wyG2BPendingClears.size();)
	{
		const auto& pc = s_wyG2BPendingClears[i];
		if (pc.tex && pc.tex->GetImageObj() == dstObj &&
			(sint32)pc.mip == dstMip &&
			(sint32)pc.slice >= layerStart && (sint32)pc.slice < layerEnd)
		{
			// Ensure copy covers both the effective (scaled) mip size and the full underlying VkImage
			// extent for aliased views (e.g. 854 vs 864 padding).
			sint32 pcMipW = 0, pcMipH = 0;
			pc.tex->GetEffectiveSize(pcMipW, pcMipH, dstMip);
			if (dstMip == 0 && pc.tex->m_wyImageExtentW > 0)
				pcMipW = std::max(pcMipW, (sint32)pc.tex->m_wyImageExtentW);
			if (dstMip == 0 && pc.tex->m_wyImageExtentH > 0)
				pcMipH = std::max(pcMipH, (sint32)pc.tex->m_wyImageExtentH);
			const VkImageAspectFlags pcAspect = (pc.kind == 0) ? VK_IMAGE_ASPECT_COLOR_BIT : pc.tex->GetImageAspect();
			if (copyW >= pcMipW && copyH >= pcMipH && (dstAspect & pcAspect) == pcAspect)
			{
				static std::atomic<uint32> s_dropLog{ 0 };
				const uint32 idx = s_dropLog.fetch_add(1, std::memory_order_relaxed);
				if (idx < 16 || (idx % 500) == 0)
					cemuLog_log(LogType::Force, "WYCLRDROP #{}: f={} phys={:08x} {}x{} m{} s{} kind={}",
						idx, LatteGPUState.frameCounter, dstVk->physAddress, dstMipW, dstMipH, dstMip, pc.slice, (uint32)pc.kind);
				s_wyG2BPendingClears.erase(s_wyG2BPendingClears.begin() + i);
				s_wyG2BPendingClearsGen++;
				continue;
			}
		}
		++i;
	}
}

bool VulkanRenderer::wyG2BAnyPendingOverlapsTexture(LatteTexture* tex, const char* why)
{
	if (s_wyG2BPendingClears.empty())
		return false;
	bool hazard = !tex || !tex->sliceMipInfo;
	if (!hazard)
	{
		const bool l_isExactVkImageGuard = (why && (strcmp(why, "pass-attach") == 0 ||
			strcmp(why, "image-copy-src") == 0 || strcmp(why, "image-copy-dst") == 0));
		auto* l_bt = static_cast<LatteTextureVk*>(tex);
		for (const auto& pc : s_wyG2BPendingClears)
		{
			if (l_isExactVkImageGuard && pc.tex && pc.tex != l_bt && pc.tex->GetImageObj() != l_bt->GetImageObj())
				continue;
			uint32 a = 0, b = 0;
			if (!WyG2BPendingEntryRange(pc, a, b))
			{
				hazard = true;
				break;
			}
			bool valid = false;
			const bool overlap = WyG2BTextureRangeOverlaps(tex, a, b, valid);
			if (!valid || overlap)
			{
				if (l_isExactVkImageGuard && tex && pc.tex)
				{
					static std::atomic<uint32> s_paDiag{ 0 };
					const uint32 di = s_paDiag.fetch_add(1);
					if (di < 30 || (di % 200) == 0)
					{
						auto* bt = static_cast<LatteTextureVk*>(tex);
						auto* pt = pc.tex;
						sint32 bw = 0, bh = 0, pw = 0, ph = 0;
						bt->GetEffectiveSize(bw, bh, 0);
						pt->GetEffectiveSize(pw, ph, 0);
						cemuLog_log(LogType::Force, "VKDefAttachDiag #{}: f={} kind={} samePtr={} pphys={:08x} trange={:08x}-{:08x} prange={:08x}-{:08x} tfmt={:x} pfmt={:x} timg={}x{} pimg={}x{} teff={}x{} peff={}x{} tdim={} pcl={} pcomp={}",
							di, LatteGPUState.frameCounter, (uint32)pc.kind, (pc.tex == tex) ? 1 : 0, pc.tex->physAddress,
							a, b, pc.tex->physAddress, pc.tex->physAddress, (uint32)bt->GetFormat(), (uint32)pt->GetFormat(),
							bt->m_wyImageExtentW, bt->m_wyImageExtentH, pt->m_wyImageExtentW, pt->m_wyImageExtentH,
							bw, bh, pw, ph, (uint32)bt->dim, (uint32)pt->dim, (uint32)pc.kind);
					}
				}
				hazard = true;
				break;
			}
		}
	}
	if (hazard && why)
	{
		performanceMonitor.wyClrDefGd++;
		static std::atomic<uint32> s_gdTexLog{ 0 };
		const uint32 idx = s_gdTexLog.fetch_add(1);
		if (idx < 24 || (idx % 200) == 0)
			cemuLog_log(LogType::Force, "VKDefColorClearGuard #{}: f={} why={} tex={:08x} pending={}",
				idx, LatteGPUState.frameCounter, why, tex ? tex->physAddress : 0u, (uint32)s_wyG2BPendingClears.size());
		const bool l_isExactFlush = (why && (strcmp(why, "pass-attach") == 0 ||
			strcmp(why, "image-copy-src") == 0 || strcmp(why, "image-copy-dst") == 0));
		wyFlushG2BConflictingClearsForTexture(tex, WyFboBrkClear, l_isExactFlush);
	}
	return hazard;
}

void VulkanRenderer::wyG2BGuardRange(uint32 rangeStart, uint32 rangeEnd, uint32 size, const char* why)
{
	if (s_wyG2BPendingClears.empty())
		return;
	const uint64 end64 = (uint64)rangeStart + (uint64)size;
	if (rangeEnd <= rangeStart && size == 0)
	{
		// unknown range
		performanceMonitor.wyClrDefGd++;
		static std::atomic<uint32> s_gdUnk{ 0 };
		const uint32 idx = s_gdUnk.fetch_add(1);
		if (idx < 24 || (idx % 200) == 0)
			cemuLog_log(LogType::Force, "VKDefColorClearGuard #{}: f={} why={} range=unknown", idx, LatteGPUState.frameCounter, why ? why : "unknown");
		wyFlushG2BPendingClears(WyFboBrkClear);
		return;
	}
	const uint32 end = (end64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32)end64;
	wyG2BAnyPendingOverlapsRange(rangeStart, end, why ? why : "range");
}

void VulkanRenderer::wyFlushG2BPendingClears(uint8 reason)
{
	if (s_wyG2BPendingClears.empty())
		return;
	// G-2C.3: draw_endRenderPass no longer drains the queue naturally. Close any active pass
	// first, then materialize the FIFO here in order.
	if (m_state.activeRenderpassFBO)
	{
		draw_endRenderPass(WyFboBrkClear);
		if (m_state.activeRenderpassFBO)
			return;
	}
	if (s_wyG2BFlushingClears)
		return;
	s_wyG2BFlushingClears = true;
	s_wyFlushingClears = true;
	std::vector<WyG2BPendingClear> local;
	local.swap(s_wyG2BPendingClears);
	s_wyG2BPendingClearsGen++;
	// G-2B Round 38 (G27): Batch >=2 pending color clears into 1 pre + 1 post vkCmdPipelineBarrier
	// (and deduplicate identical (VkImage, mip, slice) color clears keeping the latest value).
	if (local.size() >= 2 && WyG2BNarrowBarrierEnabled() && !WyPerf_CopyShadowEnabled() && !WyPerf_ClrBreakProfEnabled())
	{
		struct WyBatchClr { LatteTextureVk* tex; VkImage image; uint32 mip; uint32 slice; VkClearColorValue color; };
		std::vector<WyBatchClr> clrBatch;
		std::vector<WyG2BPendingClear> fallback;
		clrBatch.reserve(local.size());
		for (auto& c : local)
		{
			if (!c.tex) continue;
			if (c.kind == 0 && !Latte::IsCompressedFormat(c.tex->format))
			{
				VkImage img = c.tex->GetImageObj()->m_image;
				bool replaced = false;
				for (auto& b : clrBatch)
				{
					if (b.image == img && b.mip == (uint32)c.mip && b.slice == (uint32)c.slice)
					{
						b.color = c.color;
						replaced = true;
						break;
					}
				}
				if (!replaced)
					clrBatch.push_back({ c.tex, img, (uint32)c.mip, (uint32)c.slice, c.color });
			}
			else
			{
				fallback.push_back(c);
			}
		}
		if (clrBatch.size() >= 2)
		{
			const uint32 n = (uint32)clrBatch.size();
			std::vector<VkImageMemoryBarrier> pre(n);
			std::vector<VkImageMemoryBarrier> post(n);
			for (uint32 i = 0; i < n; ++i)
			{
				const auto& b = clrBatch[i];
				b.tex->GetImageObj()->flagForCurrentCommandBuffer();
				VkImageSubresourceRange sr{};
				sr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				sr.baseMipLevel = b.mip;
				sr.levelCount = 1;
				sr.baseArrayLayer = b.slice;
				sr.layerCount = 1;
				pre[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				pre[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				pre[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				pre[i].image = b.image;
				pre[i].subresourceRange = sr;
				pre[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
				pre[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				pre[i].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
				pre[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

				post[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				post[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				post[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				post[i].image = b.image;
				post[i].subresourceRange = sr;
				post[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				post[i].newLayout = b.tex->GetDefaultLayout();
				post[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				post[i].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			}
			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, nullptr, 0, nullptr, n, pre.data());
			for (uint32 i = 0; i < n; ++i)
			{
				const auto& b = clrBatch[i];
				performanceMonitor.wyClrDefFl++;
				performanceMonitor.wyClearColorCnt++;
				const sint32 l_wyProbe = wyGpuProbeBegin(0xFE000001u);
				if (l_wyProbe >= 0 && LatteGPUState.frameCounter == 6402)
					cemuLog_log(LogType::Force, "WYCLRDBG ts={}: {}x{} phys={:08x} fmt={} batch=1",
						l_wyProbe, b.tex->width, b.tex->height, b.tex->physAddress, (uint32)b.tex->format);
				vkCmdClearColorImage(m_state.currentCommandBuffer, b.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &b.color, 1, &pre[i].subresourceRange);
				b.tex->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq; // R134 T2-2: batch color clear invalidates snapshots
				wyGpuProbeEnd(l_wyProbe);
			}
			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, nullptr, 0, nullptr, n, post.data());
			for (uint32 i = 0; i < n; ++i)
				clrBatch[i].tex->SetImageLayout(post[i].subresourceRange, clrBatch[i].tex->GetDefaultLayout());
			local.swap(fallback);
		}
	}
	for (auto& c : local)
	{
		if (!c.tex)
			continue;
		performanceMonitor.wyClrDefFl++;
		if (c.kind == 0)
			ClearColorImage(c.tex, c.slice, c.mip, c.color, c.tex->GetDefaultLayout());
		else
			texture_clearDepthSlice(c.tex, c.slice, (sint32)c.mip, c.clearDepth, c.clearStencil, c.depth, c.stencil);
	}
	s_wyFlushingClears = false;
	s_wyG2BFlushingClears = false;
}

void VulkanRenderer::wyFlushG2BConflictingClearsForRange(uint32 rangeStart, uint32 rangeEnd, uint8 reason)
{
	if (s_wyG2BPendingClears.empty() || s_wyG2BFlushingClears)
		return;
	if (rangeEnd <= rangeStart)
	{
		wyFlushG2BPendingClears(reason);
		return;
	}
	std::vector<WyG2BPendingClear> toFlush;
	for (size_t i = 0; i < s_wyG2BPendingClears.size();)
	{
		uint32 a = 0, b = 0;
		if (!WyG2BPendingEntryRange(s_wyG2BPendingClears[i], a, b) || (rangeStart < b && a < rangeEnd))
		{
			toFlush.push_back(s_wyG2BPendingClears[i]);
			s_wyG2BPendingClears.erase(s_wyG2BPendingClears.begin() + i);
			s_wyG2BPendingClearsGen++;
		}
		else
		{
			++i;
		}
	}
	if (toFlush.empty())
		return;
	if (m_state.activeRenderpassFBO)
	{
		draw_endRenderPass(reason);
		if (m_state.activeRenderpassFBO)
			return;
	}
	s_wyG2BFlushingClears = true;
	s_wyFlushingClears = true;
	for (const auto& c : toFlush)
	{
		if (!c.tex)
			continue;
		performanceMonitor.wyClrDefFl++;
		if (c.kind == 0)
			ClearColorImage(c.tex, c.slice, c.mip, c.color, c.tex->GetDefaultLayout());
		else
			texture_clearDepthSlice(c.tex, c.slice, (sint32)c.mip, c.clearDepth, c.clearStencil, c.depth, c.stencil);
	}
	s_wyFlushingClears = false;
	s_wyG2BFlushingClears = false;
}

void VulkanRenderer::wyFlushG2BConflictingClearsForTexture(LatteTexture* tex, uint8 reason, bool exactTexOnly)
{
	if (s_wyG2BPendingClears.empty() || s_wyG2BFlushingClears)
		return;
	if (!tex || !tex->sliceMipInfo)
	{
		wyFlushG2BPendingClears(reason);
		return;
	}
	auto* l_bt = static_cast<LatteTextureVk*>(tex);
	std::vector<WyG2BPendingClear> toFlush;
	for (size_t i = 0; i < s_wyG2BPendingClears.size();)
	{
		const auto& l_pc = s_wyG2BPendingClears[i];
		if (exactTexOnly && l_pc.tex && l_pc.tex != l_bt && l_pc.tex->GetImageObj() != l_bt->GetImageObj())
		{
			++i;
			continue;
		}
		uint32 a = 0, b = 0;
		bool valid = false;
		if (!WyG2BPendingEntryRange(l_pc, a, b) ||
			WyG2BTextureRangeOverlaps(tex, a, b, valid) || !valid)
		{
			toFlush.push_back(l_pc);
			s_wyG2BPendingClears.erase(s_wyG2BPendingClears.begin() + i);
			s_wyG2BPendingClearsGen++;
		}
		else
		{
			++i;
		}
	}
	if (toFlush.empty())
		return;
	if (m_state.activeRenderpassFBO)
	{
		draw_endRenderPass(reason);
		if (m_state.activeRenderpassFBO)
			return;
	}
	s_wyG2BFlushingClears = true;
	s_wyFlushingClears = true;
	for (const auto& c : toFlush)
	{
		if (!c.tex)
			continue;
		performanceMonitor.wyClrDefFl++;
		if (c.kind == 0)
			ClearColorImage(c.tex, c.slice, c.mip, c.color, c.tex->GetDefaultLayout());
		else
			texture_clearDepthSlice(c.tex, c.slice, (sint32)c.mip, c.clearDepth, c.clearStencil, c.depth, c.stencil);
	}
	s_wyFlushingClears = false;
	s_wyG2BFlushingClears = false;
}

// G-2B Round 4: pass-preserving deferred vkCmdCopyImage queue
struct WyG2BPendingCopy
{
	LatteTextureVk* srcVk;
	sint32 srcMip;
	sint32 effectiveSrcX;
	sint32 effectiveSrcY;
	sint32 srcSlice;
	LatteTextureVk* dstVk;
	sint32 dstMip;
	sint32 effectiveDstX;
	sint32 effectiveDstY;
	sint32 dstSlice;
	sint32 effectiveCopyWidth;
	sint32 effectiveCopyHeight;
	sint32 srcDepth;
	uint32 srcRangeStart;
	uint32 srcRangeEnd;
	uint32 dstRangeStart;
	uint32 dstRangeEnd;
};
static std::vector<WyG2BPendingCopy> s_wyG2BPendingCopies;
static uint64 s_wyG2BPendingCopiesGen = 1;
static bool s_wyG2BFlushingCopies = false;
static constexpr uint32 kWyG2BPendingCopyMax = 32;
static std::atomic<uint64> s_wyG2BCopyDefCnt{ 0 };
static std::atomic<uint64> s_wyG2BCopyFlCnt{ 0 };
static std::atomic<uint64> s_wyG2BCopyGdCnt{ 0 };

bool VulkanRenderer::wyG2BHasPendingCopies() const
{
	return !s_wyG2BPendingCopies.empty();
}

static bool WyG2BCopySubresourceRange(LatteTexture* tex, sint32 mip, sint32 slice, sint32 depthCount, uint32& outStart, uint32& outEnd)
{
	outStart = UINT32_MAX;
	outEnd = 0;
	if (!tex || !tex->sliceMipInfo || mip < 0 || mip >= tex->mipLevels || slice < 0 || depthCount <= 0)
		return false;
	const sint32 maxSlice = tex->Is3DTexture() ? std::max(1, tex->depth >> mip) : tex->depth;
	if (slice + depthCount > maxSlice)
		return false;
	for (sint32 s = slice; s < slice + depthCount; ++s)
	{
		LatteTextureSliceMipInfo* ai = tex->GetSliceMipArrayEntry(s, mip);
		if (!ai || ai->addrEnd <= ai->addrStart)
			return false;
		if (ai->addrStart < outStart) outStart = ai->addrStart;
		if (ai->addrEnd > outEnd) outEnd = ai->addrEnd;
	}
	return outEnd > outStart;
}

bool VulkanRenderer::wyHasPendingG2BForTexture(LatteTexture* tex)
{
	if (!tex)
		return true;
	for (const auto& pc : s_wyG2BPendingClears)
		if (pc.tex == tex || (pc.tex && pc.tex->physAddress == tex->physAddress))
			return true;
	for (const auto& cp : s_wyG2BPendingCopies)
		if (cp.srcVk == tex || cp.dstVk == tex)
			return true;
	return false;
}

bool VulkanRenderer::wyTryDeferG2BCopyImage(LatteTextureVk* srcVk, sint32 srcMip, sint32 effectiveSrcX, sint32 effectiveSrcY, sint32 srcSlice,
	LatteTextureVk* dstVk, sint32 dstMip, sint32 effectiveDstX, sint32 effectiveDstY, sint32 dstSlice,
	sint32 effectiveCopyWidth, sint32 effectiveCopyHeight, sint32 srcDepth)
{
	if (!WyG2BCopyDeferEnabled() || s_wyG2BFlushingCopies)
		return false;
	CachedFBOVk* l_fbo = m_state.activeRenderpassFBO;
	if (!l_fbo || !srcVk || !dstVk || srcVk == dstVk || !m_state.currentCommandBuffer)
		return false;
	if (srcVk->WyIsPpAltActive() || dstVk->WyIsPpAltActive())
		return false;
	if (s_wyG2BPendingCopies.size() >= kWyG2BPendingCopyMax)
		return false;
	VKRObjectTexture* srcObj = srcVk->GetImageObj();
	VKRObjectTexture* dstObj = dstVk->GetImageObj();
	if (!srcObj || !dstObj || srcObj->m_image == VK_NULL_HANDLE || dstObj->m_image == VK_NULL_HANDLE)
		return false;
	if (srcObj->m_image == dstObj->m_image)
		return false;
	const bool srcComp = Latte::IsCompressedFormat(srcVk->format);
	const bool dstComp = Latte::IsCompressedFormat(dstVk->format);
	if (!srcComp && dstComp)
	{
		const sint32 mipW = std::max(dstVk->width >> dstMip, 1);
		const sint32 mipH = std::max(dstVk->height >> dstMip, 1);
		if (mipW < 4 || mipH < 4)
			return false;
	}
	uint32 sStart = 0, sEnd = 0, dStart = 0, dEnd = 0;
	if (!WyG2BCopySubresourceRange(srcVk, srcMip, srcSlice, srcDepth, sStart, sEnd) ||
		!WyG2BCopySubresourceRange(dstVk, dstMip, dstSlice, srcDepth, dStart, dEnd))
		return false;
	// Must not alias any attachment of the currently open render pass.
	auto overlapsFbo = [&](uint32 rStart, uint32 rEnd) -> bool {
		for (int i = 0; i < 8; ++i)
		{
			if (!l_fbo->colorBuffer[i].texture)
				continue;
			bool valid = false;
			if (WyG2BViewRangeOverlaps(l_fbo->colorBuffer[i].texture, rStart, rEnd, valid) || !valid)
				return true;
		}
		if (l_fbo->depthBuffer.texture)
		{
			bool valid = false;
			if (WyG2BViewRangeOverlaps(l_fbo->depthBuffer.texture, rStart, rEnd, valid) || !valid)
				return true;
		}
		return false;
	};
	if (overlapsFbo(sStart, sEnd) || overlapsFbo(dStart, dEnd))
		return false;
	// G-2B Round 36 (G25): Only block copy deferral if a pending clear targets the SAME VkImage
	// as src or dst (disjoint MEM1 scratch-pool aliases cannot conflict in Vulkan).
	for (const auto& pc : s_wyG2BPendingClears)
	{
		if (pc.tex && pc.tex != srcVk && pc.tex != dstVk &&
			pc.tex->GetImageObj() != srcObj && pc.tex->GetImageObj() != dstObj)
			continue;
		uint32 pa = 0, pb = 0;
		if (!WyG2BPendingEntryRange(pc, pa, pb))
			return false;
		if ((sStart < pb && pa < sEnd) || (dStart < pb && pa < dEnd))
			return false;
	}
	WyG2BPendingCopy item{};
	item.srcVk = srcVk;
	item.srcMip = srcMip;
	item.effectiveSrcX = effectiveSrcX;
	item.effectiveSrcY = effectiveSrcY;
	item.srcSlice = srcSlice;
	item.dstVk = dstVk;
	item.dstMip = dstMip;
	item.effectiveDstX = effectiveDstX;
	item.effectiveDstY = effectiveDstY;
	item.dstSlice = dstSlice;
	item.effectiveCopyWidth = effectiveCopyWidth;
	item.effectiveCopyHeight = effectiveCopyHeight;
	item.srcDepth = srcDepth;
	item.srcRangeStart = sStart;
	item.srcRangeEnd = sEnd;
	item.dstRangeStart = dStart;
	item.dstRangeEnd = dEnd;
	s_wyG2BPendingCopies.push_back(item);
	s_wyG2BPendingCopiesGen++;
	// fix15h: accepted deferred copy writes foreign (non-own-RAM) content into dst.
	LatteTexture_WyMarkContentNotFromOwnRam(dstVk, WY_FOREIGN_SRC_COPY);
	s_wyG2BCopyDefCnt.fetch_add(1, std::memory_order_relaxed);
	return true;
}

void VulkanRenderer::wyFlushG2BPendingCopies(const char* why)
{
	if (s_wyG2BPendingCopies.empty() || s_wyG2BFlushingCopies)
		return;
	s_wyG2BFlushingCopies = true;
	if (m_state.activeRenderpassFBO)
		draw_endRenderPass(WyFboBrkCopy);
	std::vector<WyG2BPendingCopy> local;
	local.swap(s_wyG2BPendingCopies);
	s_wyG2BPendingCopiesGen++;
	if (why)
		s_wyG2BCopyGdCnt.fetch_add(1, std::memory_order_relaxed);
	// G-2B Round 37 (G26): Batch barriers for >=2 mutually disjoint deferred copies into
	// 1 pre + 1 post vkCmdPipelineBarrier instead of 2*N separate barriers.
	if (local.size() >= 2 && WyG2BNarrowBarrierEnabled() && UseG2BOptLayout() &&
		!WyPerf_CopyShadowEnabled() && !WyPerf_CopySampleEnabled() && !WyPerf_ClrBreakProfEnabled())
	{
		bool canBatch = true;
		std::vector<VkImage> seenDsts;
		std::vector<VkImage> seenSrcs;
		seenDsts.reserve(local.size());
		seenSrcs.reserve(local.size());
		for (const auto& c : local)
		{
			if (!c.srcVk || !c.dstVk) { canBatch = false; break; }
			VkImage si = c.srcVk->GetImageObj()->m_image;
			VkImage di = c.dstVk->GetImageObj()->m_image;
			if (si == di) { canBatch = false; break; }
			if (!Latte::IsCompressedFormat(c.srcVk->format) && Latte::IsCompressedFormat(c.dstVk->format))
			{
				const sint32 mw = std::max(c.dstVk->width >> c.dstMip, 1);
				const sint32 mh = std::max(c.dstVk->height >> c.dstMip, 1);
				if (mw < 4 || mh < 4) { canBatch = false; break; }
			}
			for (VkImage d : seenDsts) if (d == di || d == si) { canBatch = false; break; }
			if (!canBatch) break;
			for (VkImage s : seenSrcs) if (s == di) { canBatch = false; break; }
			if (!canBatch) break;
			seenDsts.push_back(di);
			seenSrcs.push_back(si);
		}
		if (canBatch)
		{
			for (const auto& c : local)
			{
				wyFlushAttachClears(4, c.srcVk);
				wyFlushAttachClears(4, c.dstVk);
				wyG2BAnyPendingOverlapsTexture(c.srcVk, "image-copy-src");
				wyDropG2BPendingClearsCoveredByCopy(c.srcVk, c.dstVk, c.dstMip, c.dstSlice, c.srcDepth, c.effectiveDstX, c.effectiveDstY, c.effectiveCopyWidth, c.effectiveCopyHeight);
				wyG2BAnyPendingOverlapsTexture(c.dstVk, "image-copy-dst");
			}
			const uint32 n = (uint32)local.size();
			std::vector<VkImageMemoryBarrier> pre;
			std::vector<VkImageMemoryBarrier> post;
			std::vector<VkImageCopy> regions;
			pre.reserve(n * 2);
			post.reserve(n * 2);
			regions.reserve(n);
			VkPipelineStageFlags preSrcMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
			VkPipelineStageFlags postDstMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

			for (const auto& c : local)
			{
				s_wyG2BCopyFlCnt.fetch_add(1, std::memory_order_relaxed);
				VKRObjectTexture* srcVkObj = c.srcVk->GetImageObj();
				VKRObjectTexture* dstVkObj = c.dstVk->GetImageObj();
				srcVkObj->flagForCurrentCommandBuffer();
				dstVkObj->flagForCurrentCommandBuffer();

				VkImageCopy region{};
				region.srcOffset.x = c.effectiveSrcX;
				region.srcOffset.y = c.effectiveSrcY;
				region.dstOffset.x = c.effectiveDstX;
				region.dstOffset.y = c.effectiveDstY;
				region.extent.width = c.effectiveCopyWidth;
				region.extent.height = c.effectiveCopyHeight;
				region.extent.depth = 1;
				if (c.srcVk->Is3DTexture())
				{
					region.srcOffset.z = c.srcSlice;
					region.extent.depth = c.srcDepth;
					region.srcSubresource.baseArrayLayer = 0;
					region.srcSubresource.layerCount = 1;
				}
				else
				{
					region.srcSubresource.baseArrayLayer = c.srcSlice;
					region.srcSubresource.layerCount = c.srcDepth;
				}
				if (c.dstVk->Is3DTexture())
				{
					region.dstOffset.z = c.dstSlice;
					region.dstSubresource.baseArrayLayer = 0;
					region.dstSubresource.layerCount = 1;
				}
				else
				{
					region.dstSubresource.baseArrayLayer = c.dstSlice;
					region.dstSubresource.layerCount = c.srcDepth;
				}
				region.srcSubresource.mipLevel = c.srcMip;
				region.srcSubresource.aspectMask = c.srcVk->GetImageAspect();
				region.dstSubresource.mipLevel = c.dstMip;
				region.dstSubresource.aspectMask = c.dstVk->GetImageAspect();
				regions.push_back(region);

				if (WyPerf_Depth720TrackEnabled() && (c.srcVk->isDepth || c.dstVk->isDepth))
				{
					const bool src720 = c.srcVk->isDepth && c.srcVk->width == 1280 && c.srcVk->height == 720;
					const bool dst720 = c.dstVk->isDepth && c.dstVk->width == 1280 && c.dstVk->height == 720;
					if (src720 || dst720)
					{
						performanceMonitor.wyD720Copy++;
						if (dst720)
						{
							if (!c.dstVk->wyD720Tracked) c.dstVk->wyD720InitTracking();
							c.dstVk->wyD720MarkWrite(c.dstMip, 1, c.dstSlice, c.srcDepth);
							performanceMonitor.wyD720WrCopy++;
						}
					}
				}

				VkImageSubresourceRange srcRange{};
				srcRange.aspectMask = region.srcSubresource.aspectMask;
				srcRange.baseMipLevel = region.srcSubresource.mipLevel;
				srcRange.levelCount = 1;
				srcRange.baseArrayLayer = region.srcSubresource.baseArrayLayer;
				srcRange.layerCount = region.srcSubresource.layerCount;
				VkImageSubresourceRange dstRange{};
				dstRange.aspectMask = region.dstSubresource.aspectMask;
				dstRange.baseMipLevel = region.dstSubresource.mipLevel;
				dstRange.levelCount = 1;
				dstRange.baseArrayLayer = region.dstSubresource.baseArrayLayer;
				dstRange.layerCount = region.dstSubresource.layerCount;

				sint32 dstMipW = 0, dstMipH = 0;
				c.dstVk->GetEffectiveSize(dstMipW, dstMipH, c.dstMip);
				const sint32 dstMipD = c.dstVk->Is3DTexture() ? std::max(c.dstVk->depth >> c.dstMip, 1) : 1;
				const bool fullDst = (c.effectiveDstX == 0 && c.effectiveDstY == 0 &&
					c.effectiveCopyWidth >= dstMipW && c.effectiveCopyHeight >= dstMipH &&
					(!c.dstVk->Is3DTexture() || (region.dstOffset.z == 0 && (sint32)region.extent.depth >= dstMipD)));

				const bool srcIsDepth = c.srcVk->isDepth;
				const bool dstIsDepth = c.dstVk->isDepth;
				const VkPipelineStageFlags srcAttStg = srcIsDepth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				const VkPipelineStageFlags dstAttStg = dstIsDepth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				const VkAccessFlags srcAttWr = srcIsDepth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				const VkAccessFlags dstAttWr = dstIsDepth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				const VkAccessFlags srcAttAcc = srcIsDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
				const VkAccessFlags dstAttAcc = dstIsDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
				preSrcMask |= srcAttStg | dstAttStg;
				postDstMask |= srcAttStg | dstAttStg;

				VkImageMemoryBarrier pb{};
				pb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				pb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				pb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				pb.image = srcVkObj->m_image;
				pb.subresourceRange = srcRange;
				pb.oldLayout = c.srcVk->GetImageLayout(srcRange);
				pb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				pb.srcAccessMask = srcAttWr | VK_ACCESS_TRANSFER_WRITE_BIT;
				pb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				pre.push_back(pb);

				pb.image = dstVkObj->m_image;
				pb.subresourceRange = dstRange;
				pb.oldLayout = fullDst ? VK_IMAGE_LAYOUT_UNDEFINED : c.dstVk->GetImageLayout(dstRange);
				pb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				pb.srcAccessMask = dstAttWr | VK_ACCESS_TRANSFER_WRITE_BIT;
				pb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				pre.push_back(pb);

				VkImageMemoryBarrier qb{};
				qb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
				qb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				qb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				qb.image = srcVkObj->m_image;
				qb.subresourceRange = srcRange;
				qb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				qb.newLayout = c.srcVk->GetDefaultLayout();
				qb.srcAccessMask = 0;
				qb.dstAccessMask = srcAttAcc | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
				post.push_back(qb);

				qb.image = dstVkObj->m_image;
				qb.subresourceRange = dstRange;
				qb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				qb.newLayout = c.dstVk->GetDefaultLayout();
				qb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				qb.dstAccessMask = dstAttAcc | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
				post.push_back(qb);

				c.srcVk->SetImageLayout(srcRange, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
				c.dstVk->SetImageLayout(dstRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			}

			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				preSrcMask, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, nullptr, 0, nullptr, (uint32)pre.size(), pre.data());

			for (uint32 i = 0; i < n; ++i)
			{
				const auto& c = local[i];
				const sint32 l_wyProbe = wyGpuProbeBegin(0xFE000002u);
				vkCmdCopyImage(m_state.currentCommandBuffer,
					c.srcVk->GetImageObj()->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					c.dstVk->GetImageObj()->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					1, &regions[i]);
				wyGpuProbeEnd(l_wyProbe);
			}

			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				VK_PIPELINE_STAGE_TRANSFER_BIT, postDstMask,
				0, 0, nullptr, 0, nullptr, (uint32)post.size(), post.data());
			const uint64 l_tSeq = ++m_state.wyTransferWriteSeq;
			for (const auto& c : local)
				c.dstVk->m_wyTransferWriteSeq = l_tSeq;

			for (uint32 i = 0; i < n; ++i)
			{
				const auto& c = local[i];
				c.srcVk->SetImageLayout(post[i * 2].subresourceRange, c.srcVk->GetDefaultLayout());
				c.dstVk->SetImageLayout(post[i * 2 + 1].subresourceRange, c.dstVk->GetDefaultLayout());
			}
			s_wyG2BFlushingCopies = false;
			return;
		}
	}
	for (const auto& c : local)
	{
		s_wyG2BCopyFlCnt.fetch_add(1, std::memory_order_relaxed);
		texture_copyImageSubData(c.srcVk, c.srcMip, c.effectiveSrcX, c.effectiveSrcY, c.srcSlice,
			c.dstVk, c.dstMip, c.effectiveDstX, c.effectiveDstY, c.dstSlice,
			c.effectiveCopyWidth, c.effectiveCopyHeight, c.srcDepth);
	}
	s_wyG2BFlushingCopies = false;
}

bool VulkanRenderer::wyG2BPendingCopiesOverlapTexture(LatteTexture* tex, bool checkSrc, bool checkDst, const char* why)
{
	if (s_wyG2BPendingCopies.empty() || s_wyG2BFlushingCopies)
		return false;
	bool hazard = !tex || !tex->sliceMipInfo;
	if (!hazard)
	{
		for (const auto& c : s_wyG2BPendingCopies)
		{
			bool valid = false;
			if (checkSrc && (WyG2BTextureRangeOverlaps(tex, c.srcRangeStart, c.srcRangeEnd, valid) || !valid))
			{
				hazard = true;
				break;
			}
			if (checkDst && (WyG2BTextureRangeOverlaps(tex, c.dstRangeStart, c.dstRangeEnd, valid) || !valid))
			{
				hazard = true;
				break;
			}
		}
	}
	if (hazard && why)
		wyFlushG2BPendingCopies(why);
	return hazard;
}

void WyG2BGetCopyDeferStats(uint64& defCnt, uint64& flCnt, uint64& gdCnt)
{
	defCnt = s_wyG2BCopyDefCnt.load(std::memory_order_relaxed);
	flCnt = s_wyG2BCopyFlCnt.load(std::memory_order_relaxed);
	gdCnt = s_wyG2BCopyGdCnt.load(std::memory_order_relaxed);
}

void VulkanRenderer::wyG2BGuardBeforeDestroy(LatteTexture* tex)
{
	if (!s_wyG2BPendingCopies.empty() && tex)
		wyG2BPendingCopiesOverlapTexture(tex, true, true, "destroy");
	if (s_wyG2BPendingClears.empty() || !tex)
		return;
	wyG2BAnyPendingOverlapsTexture(tex, "destroy");
}

static float WyClampDepthClearValue(float v)
{
	// Vulkan requires the depth clear value to be a finite value in [0,1].
	if (!(v >= 0.0f))
		return 0.0f;
	return v > 1.0f ? 1.0f : v;
}

bool VulkanRenderer::wyTryDeferG2BNonCurrentClear(LatteTextureVk* vkTexture, sint32 sliceIndex, sint32 mipIndex, uint8 kind,
	const VkClearColorValue* color, float depth, uint32 stencil, bool clearDepth, bool clearStencil)
{
	if (!wyG2BPassMergeEnabled() || s_wyG2BFlushingClears || s_wyFlushingClears || s_wyAttachFlushing)
		return false;
	if (!vkTexture || !m_state.currentCommandBuffer)
		return false;
	CachedFBOVk* l_fbo = m_state.activeRenderpassFBO;
	// G-2C.3: clears issued between renderpasses (no active pass) are queued too. They are
	// consumed by the next pass that binds the target as an attachment, or materialized by
	// an earlier sampling/upload/copy/readback/overwrite/submit guard.
	const bool l_noActivePass = (l_fbo == nullptr);
	if (!l_noActivePass && m_state.activeFBO != l_fbo)
		return false;
	if (!l_noActivePass && WyTexIsActiveAttachment(l_fbo, vkTexture))
		return false; // active attachment clears are handled by wyTryInPassColorClear / original path
	if (kind == 0)
		{
			if (vkTexture->isDepth || !WyG2BColorClearFormatSupported(vkTexture->GetFormat()))
				return false;
		}
		else
		{
			if (!vkTexture->isDepth)
				return false;
			depth = WyClampDepthClearValue(depth);
		}
	if (vkTexture->dim != Latte::E_DIM::DIM_2D && vkTexture->dim != Latte::E_DIM::DIM_2D_ARRAY)
		return false;
	if (sliceIndex < 0 || sliceIndex >= (sint32)vkTexture->depth || mipIndex < 0 || mipIndex >= (sint32)vkTexture->mipLevels)
		return false;
	if (vkTexture->IsCompressedFormat())
		return false;
	if (kind == 0 && vkTexture->GetImageAspect() != VK_IMAGE_ASPECT_COLOR_BIT)
		return false;
	LatteTextureSliceMipInfo* l_range = vkTexture->GetSliceMipArrayEntry(sliceIndex, mipIndex);
	if (!l_range || l_range->addrEnd <= l_range->addrStart)
		return false;
	const uint32 l_rangeStart = l_range->addrStart;
	const uint32 l_rangeEnd = l_range->addrEnd;

	// G-2C.3 invariant: queued clear ranges are pairwise disjoint. If the new target overlaps
	// or aliases a different queued entry (or its range is unknown), materialize the old FIFO
	// first and take the original path. If it is the exact same queued target/kind, the new
	// clear simply replaces the old pending value: no read/write can have observed the old
	// value because every touch guard would have flushed the queue first.
	int l_replaceIdx = -1;
	bool l_hasAliasConflict = false;
	for (int i = 0; i < (int)s_wyG2BPendingClears.size(); ++i)
	{
		const auto& l_pc = s_wyG2BPendingClears[i];
		uint32 l_pa = 0, l_pb = 0;
		if (!WyG2BPendingEntryRange(l_pc, l_pa, l_pb))
		{
			performanceMonitor.wyClrDefGd++;
			wyFlushG2BPendingClears(WyFboBrkClear);
			return false;
		}
		if (l_rangeStart < l_pb && l_pa < l_rangeEnd)
		{
			if (l_pc.tex == vkTexture && l_pc.kind == kind && l_pc.slice == (uint32)sliceIndex && l_pc.mip == (uint32)mipIndex)
			{
				l_replaceIdx = i;
				continue;
			}
			// G-2B Round 18 (G13): distinct VkImages do not conflict in Vulkan; keeping disjoint
			// MEM1 scratch-pool clears deferred avoids ~712 pending-alias standalone clears/pass breaks
			// and lets unused clears coalesce or convert into zero-load LOAD_OP_CLEAR.
			if (l_pc.tex != vkTexture && l_pc.tex && l_pc.tex->GetImageObj() != vkTexture->GetImageObj())
				continue;
			l_hasAliasConflict = true;
			break;
		}
	}
	if (l_hasAliasConflict)
	{
		// G-2B Round 6: flush ONLY conflicting MEM1-aliased pending clears, then STILL defer the
		// new clear so the upcoming render pass can consume it via loadOp=CLEAR instead of breaking
		// out to vkCmdClearColorImage + loadOp=LOAD.
		performanceMonitor.wyClrDefGd++;
		static std::atomic<uint32> s_pendAliasLog{ 0 };
		const uint32 idx = s_pendAliasLog.fetch_add(1);
		if (idx < 24 || (idx % 200) == 0)
			cemuLog_log(LogType::Force, "VKDefColorClearGuard #{}: f={} why=pending-alias target={:08x}-{:08x} pending={}",
				idx, LatteGPUState.frameCounter, l_rangeStart, l_rangeEnd, (uint32)s_wyG2BPendingClears.size());
		if (LatteGPUState.frameCounter >= 4500)
		{
			static uint32 s_paDetail = 0;
			if (s_paDetail < 16)
			{
				for (const auto& pc : s_wyG2BPendingClears)
				{
					uint32 pa = 0, pb = 0;
					if (WyG2BPendingEntryRange(pc, pa, pb) && l_rangeStart < pb && pa < l_rangeEnd && s_paDetail < 16)
					{
						s_paDetail++;
						cemuLog_log(LogType::Force, "WYPA #{}: f={} OLD(phys={:08x} {}x{} fmt={} k={} rng={:08x}-{:08x}) NEW(phys={:08x} {}x{} fmt={} k={} rng={:08x}-{:08x})",
							s_paDetail, LatteGPUState.frameCounter,
							pc.tex ? pc.tex->physAddress : 0, pc.tex ? pc.tex->width : 0, pc.tex ? pc.tex->height : 0, pc.tex ? (uint32)pc.tex->format : 0, (uint32)pc.kind, pa, pb,
							vkTexture->physAddress, vkTexture->width, vkTexture->height, (uint32)vkTexture->format, (uint32)kind, l_rangeStart, l_rangeEnd);
					}
				}
			}
		}
		wyFlushG2BConflictingClearsForRange(l_rangeStart, l_rangeEnd, WyFboBrkClear);
		l_fbo = m_state.activeRenderpassFBO;
		l_replaceIdx = -1;
	}
	if (l_replaceIdx >= 0)
	{
		auto& l_pc = s_wyG2BPendingClears[l_replaceIdx];
		s_wyG2BPendingClearsGen++;
		if (kind == 0)
			l_pc.color = color ? *color : VkClearColorValue{};
		else
		{
			// Merge per aspect: a newer stencil-only clear must not drop an older pending depth clear.
			if (clearDepth)
			{
				l_pc.depth = depth;
				l_pc.clearDepth = true;
			}
			if (clearStencil && vkTexture->hasStencil)
			{
				l_pc.stencil = stencil;
				l_pc.clearStencil = true;
			}
		}
		performanceMonitor.wyClrDef++;
		return true;
	}

	// Target layout must be the default layout (or UNDEFINED for a newly-created/discarded image):
	// all layout transitions of a pending target are guarded explicitly and flush before happening.
	VkImageSubresource l_sub{};
	l_sub.aspectMask = vkTexture->GetImageAspect();
	l_sub.mipLevel = (uint32)mipIndex;
	l_sub.arrayLayer = (uint32)sliceIndex;
	const VkImageLayout l_curLay = vkTexture->GetImageLayout(l_sub);
	if (l_curLay != vkTexture->GetDefaultLayout() && l_curLay != VK_IMAGE_LAYOUT_UNDEFINED)
		return false;
	VKRObjectTexture* l_imgObj = vkTexture->GetImageObj();
	if (!l_imgObj || l_imgObj->m_image == VK_NULL_HANDLE)
		return false;

	// Every attachment of the current FBO must have a known phys range and must not alias the target.
	if (l_fbo)
	{
		for (int i = 0; i < 8; ++i)
		{
			if (!l_fbo->colorBuffer[i].texture)
				continue;
			bool valid = false;
			const bool overlap = WyG2BViewRangeOverlaps(l_fbo->colorBuffer[i].texture, l_rangeStart, l_rangeEnd, valid);
			if (!valid || overlap)
				return false;
		}
		if (l_fbo->depthBuffer.texture)
		{
			bool valid = false;
			const bool overlap = WyG2BViewRangeOverlaps(l_fbo->depthBuffer.texture, l_rangeStart, l_rangeEnd, valid);
			if (!valid || overlap)
				return false;
		}
	}

	if (s_wyG2BPendingClears.size() >= kWyG2BPendingMax)
	{
		// Overflow: materialize the old FIFO in order, then let the new clear take the old path.
		performanceMonitor.wyClrDefGd++;
		static std::atomic<uint32> s_ovfLog{ 0 };
		const uint32 idx = s_ovfLog.fetch_add(1);
		if (idx < 24 || (idx % 200) == 0)
			cemuLog_log(LogType::Force, "VKDefColorClearGuard #{}: f={} why=overflow n={}", idx, LatteGPUState.frameCounter, (uint32)s_wyG2BPendingClears.size());
		wyFlushG2BPendingClears(WyFboBrkClear);
		return false;
	}

	WyG2BPendingClear pc{};
	pc.id = s_wyG2BNextClearId++;
	pc.tex = vkTexture;
	pc.slice = (uint32)sliceIndex;
	pc.mip = (uint32)mipIndex;
	pc.kind = kind;
	if (kind == 0)
	{
		if (color)
			pc.color = *color;
		else
			pc.color = {};
	}
	else
	{
		pc.depth = depth;
		pc.stencil = stencil;
		pc.clearDepth = clearDepth;
		pc.clearStencil = clearStencil && vkTexture->hasStencil;
	}
	s_wyG2BPendingClears.push_back(pc);
	s_wyG2BPendingClearsGen++;
	performanceMonitor.wyClrDef++;
	static std::atomic<uint32> s_defLog{ 0 };
	const uint32 l_idx = s_defLog.fetch_add(1);
	if (l_idx < 40 || (l_idx % 500) == 0)
		cemuLog_log(LogType::Force, "VKDefColorClear #{}: f={} kind={} phys={:08x} range={:08x}-{:08x} q={}",
			l_idx, LatteGPUState.frameCounter, (uint32)kind, vkTexture->physAddress, l_rangeStart, l_rangeEnd, (uint32)s_wyG2BPendingClears.size());
	return true;
}

static bool WyG2BFormatCompatibleForClear(VkFormat baseFmt, VkFormat viewFmt, const VkClearColorValue* color)
{
	if (viewFmt == baseFmt)
		return true;
	if (!color)
		return false;
	const bool isUnormSrgbPair =
		(baseFmt == VK_FORMAT_R8G8B8A8_UNORM && viewFmt == VK_FORMAT_R8G8B8A8_SRGB) ||
		(baseFmt == VK_FORMAT_R8G8B8A8_SRGB && viewFmt == VK_FORMAT_R8G8B8A8_UNORM) ||
		(baseFmt == VK_FORMAT_B8G8R8A8_UNORM && viewFmt == VK_FORMAT_B8G8R8A8_SRGB) ||
		(baseFmt == VK_FORMAT_B8G8R8A8_SRGB && viewFmt == VK_FORMAT_B8G8R8A8_UNORM);
	if (!isUnormSrgbPair)
		return false;
	// 0.0f and 1.0f encode to the exact same 8-bit values (0x00 / 0xFF) in both UNORM and SRGB.
	for (int c = 0; c < 4; ++c)
	{
		const float v = color->float32[c];
		if (v != 0.0f && v != 1.0f)
			return false;
	}
	return true;
}

static bool WyG2BConsumeWholeTargetValid(LatteTextureVk* base, LatteTextureView* view, uint32 slice, uint32 mip, uint32 areaW, uint32 areaH, const VkClearColorValue* colorForFmtCheck, uint32* outFailMask = nullptr)
{
	uint32 fail = 0;
	if (!base || !view || view->baseTexture != base)
	{
		if (outFailMask) *outFailMask = 1u << 0;
		return false;
	}
	if (base->dim != Latte::E_DIM::DIM_2D && base->dim != Latte::E_DIM::DIM_2D_ARRAY)
		fail |= 1u << 1;
	if (slice >= (uint32)base->depth || mip >= (uint32)base->mipLevels)
		fail |= 1u << 2;
	// VKRObjectFramebuffer always creates with layers=1 and dynamic rendering uses layerCount=1,
	// so loadOp=CLEAR on the framebuffer clears exactly layer firstSlice (even when view->numSlice > 1).
	if (view->firstSlice != (sint32)slice || view->numSlice < 1 || view->firstMip != (sint32)mip || view->numMip != 1)
		fail |= 1u << 3;
	if (base->IsCompressedFormat())
		fail |= 1u << 4;
	if (base->m_wyImageSamples != (uint32)VK_SAMPLE_COUNT_1_BIT)
		fail |= 1u << 5;
	if (base->m_wyImageExtentW == 0 || base->m_wyImageExtentH == 0)
		fail |= 1u << 6;
	sint32 l_effW = 0, l_effH = 0;
	base->GetEffectiveSize(l_effW, l_effH, (sint32)mip);
	if (l_effW <= 0 || l_effH <= 0)
		fail |= 1u << 7;
	if (mip == 0 && ((uint32)l_effW != base->m_wyImageExtentW || (uint32)l_effH != base->m_wyImageExtentH))
		fail |= 1u << 7;
	if (areaW != (uint32)l_effW || areaH != (uint32)l_effH)
		fail |= 1u << 8;
	LatteTextureViewVk* l_vkView = static_cast<LatteTextureViewVk*>(view);
	if (!l_vkView || !WyG2BFormatCompatibleForClear(base->GetFormat(), l_vkView->GetFormat(), colorForFmtCheck))
		fail |= 1u << 9;
	VkImageSubresource l_sub{};
	l_sub.aspectMask = base->GetImageAspect();
	l_sub.mipLevel = mip;
	l_sub.arrayLayer = slice;
	const VkImageLayout l_curLay = base->GetImageLayout(l_sub);
	if (l_curLay != base->GetDefaultLayout() && l_curLay != VK_IMAGE_LAYOUT_UNDEFINED)
		fail |= 1u << 10;
	VKRObjectTexture* l_imgObj = base->GetImageObj();
	if (!l_imgObj || l_imgObj->m_image == VK_NULL_HANDLE)
		fail |= 1u << 11;
	if (outFailMask) *outFailMask = fail;
	return fail == 0;
}

bool VulkanRenderer::wyG2BPeekColorClear(LatteTexture* tex, LatteTextureView* view, uint32 slice, uint32 mip, uint32 areaW, uint32 areaH,
	VkClearColorValue& out, uint64& token, uint64& bytes)
{
	token = 0;
	bytes = 0;
	if (!wyG2BPassMergeEnabled() || s_wyG2BPendingClears.empty())
		return false;
	LatteTextureVk* base = static_cast<LatteTextureVk*>(tex);
	if (!base || base->isDepth || base->GetImageAspect() != VK_IMAGE_ASPECT_COLOR_BIT)
		return false;
	if (!WyG2BColorClearFormatSupported(base->GetFormat()))
		return false;
	int l_found = -1;
	for (int i = 0; i < (int)s_wyG2BPendingClears.size(); ++i)
	{
		const auto& pc = s_wyG2BPendingClears[i];
		if (pc.tex == base && pc.kind == 0 && pc.slice == slice && pc.mip == mip)
		{
			l_found = i;
			break;
		}
	}
	if (l_found < 0)
		return false;
	const auto& pc = s_wyG2BPendingClears[l_found];
	uint32 l_failMask = 0;
	if (!WyG2BConsumeWholeTargetValid(base, view, slice, mip, areaW, areaH, &pc.color, &l_failMask))
	{
		static std::atomic<uint32> s_missLog{ 0 };
		const uint32 mi = s_missLog.fetch_add(1, std::memory_order_relaxed);
		if (mi < 16)
		{
			auto* l_vkView = static_cast<LatteTextureViewVk*>(view);
			VkImageSubresource l_sub{ base->GetImageAspect(), mip, slice };
			sint32 l_ew = 0, l_eh = 0;
			base->GetEffectiveSize(l_ew, l_eh, (sint32)mip);
			cemuLog_log(LogType::Force, "VKDefPeekMissC #{}: fail=0x{:x} phys={:08x} area={}x{} img={}x{} eff={}x{} bfmt={} vfmt={} sl={}/{}(n={}) ml={}/{}(n={}) samp={} lay={}/{}",
				mi, l_failMask, base->physAddress, areaW, areaH, base->m_wyImageExtentW, base->m_wyImageExtentH, l_ew, l_eh,
				(uint32)base->GetFormat(), l_vkView ? (uint32)l_vkView->GetFormat() : 0u,
				slice, view ? view->firstSlice : -1, view ? view->numSlice : -1,
				mip, view ? view->firstMip : -1, view ? view->numMip : -1,
				base->m_wyImageSamples, (uint32)base->GetImageLayout(l_sub), (uint32)base->GetDefaultLayout());
		}
		return false;
	}
	LatteTextureSliceMipInfo* l_r = base->GetSliceMipArrayEntry((sint32)slice, (sint32)mip);
	if (!l_r || l_r->addrEnd <= l_r->addrStart)
		return false;
	const uint32 l_start = l_r->addrStart, l_end = l_r->addrEnd;
	// Revalidate that no other pending clear targeting the SAME VkImage overlaps this subresource.
	// Distinct VkImages in a MEM1 scratch pool do not conflict in Vulkan (matches wyTryDeferG2BNonCurrentClear
	// and wyG2BAnyPendingOverlapsTexture exact-image guard).
	for (int i = 0; i < (int)s_wyG2BPendingClears.size(); ++i)
	{
		if (i == l_found)
			continue;
		const auto& other = s_wyG2BPendingClears[i];
		if (other.tex && other.tex != base && other.tex->GetImageObj() != base->GetImageObj())
			continue;
		uint32 a = 0, b = 0;
		if (!WyG2BPendingEntryRange(other, a, b))
			return false;
		if (l_start < b && a < l_end)
			return false;
	}
	out = pc.color;
	token = pc.id;
	bytes = (uint64)areaW * (uint64)areaH * (uint64)WyVkFormatBpp(base->GetFormat());
	return true;
}

bool VulkanRenderer::wyG2BPeekDepthClear(LatteTexture* tex, LatteTextureView* view, uint32 slice, uint32 mip, uint32 areaW, uint32 areaH,
	VkClearDepthStencilValue& out, bool& outClearDepth, bool& outClearStencil, uint64& token, uint64& bytes)
{
	token = 0;
	bytes = 0;
	outClearDepth = false;
	outClearStencil = false;
	if (!wyG2BPassMergeEnabled() || s_wyG2BPendingClears.empty())
		return false;
	LatteTextureVk* base = static_cast<LatteTextureVk*>(tex);
	if (!base || !base->isDepth || (base->GetImageAspect() & VK_IMAGE_ASPECT_COLOR_BIT) != 0)
		return false;
	int l_found = -1;
	for (int i = 0; i < (int)s_wyG2BPendingClears.size(); ++i)
	{
		const auto& pc = s_wyG2BPendingClears[i];
		if (pc.tex == base && pc.kind == 1 && pc.slice == slice && pc.mip == mip)
		{
			l_found = i;
			break;
		}
	}
	if (l_found < 0)
		return false;
	if (!WyG2BConsumeWholeTargetValid(base, view, slice, mip, areaW, areaH, nullptr))
		return false;
	LatteTextureSliceMipInfo* l_r = base->GetSliceMipArrayEntry((sint32)slice, (sint32)mip);
	if (!l_r || l_r->addrEnd <= l_r->addrStart)
		return false;
	const uint32 l_start = l_r->addrStart, l_end = l_r->addrEnd;
	for (int i = 0; i < (int)s_wyG2BPendingClears.size(); ++i)
	{
		if (i == l_found)
			continue;
		const auto& other = s_wyG2BPendingClears[i];
		if (other.tex && other.tex != base && other.tex->GetImageObj() != base->GetImageObj())
			continue;
		uint32 a = 0, b = 0;
		if (!WyG2BPendingEntryRange(other, a, b))
			return false;
		if (l_start < b && a < l_end)
			return false;
	}
	const auto& pc = s_wyG2BPendingClears[l_found];
	// RenderPass / dynamic rendering support independent depth and stencil loadOp=CLEAR.
	if (base->hasStencil)
	{
		if (!pc.clearDepth && !pc.clearStencil)
			return false;
		outClearDepth = pc.clearDepth;
		outClearStencil = pc.clearStencil;
	}
	else
	{
		if (!pc.clearDepth)
			return false;
		outClearDepth = true;
		outClearStencil = false;
	}
	out.depth = pc.depth;
	out.stencil = pc.stencil;
	token = pc.id;
	bytes = (uint64)areaW * (uint64)areaH * (uint64)WyVkFormatBpp(base->GetFormat());
	return true;
}

static std::atomic<uint64> s_wyG2BClrDefHitTotal{ 0 };

uint64 WyG2BGetClrDefHitTotal()
{
	return s_wyG2BClrDefHitTotal.load(std::memory_order_relaxed);
}

bool VulkanRenderer::wyG2BCommitConsumed(uint64 token, uint64 bytes)
{
	if (token == 0)
		return false;
	for (size_t i = 0; i < s_wyG2BPendingClears.size(); ++i)
	{
		if (s_wyG2BPendingClears[i].id == token)
		{
			if (s_wyG2BPendingClears[i].tex)
			{
				LatteTextureVk* l_tex = s_wyG2BPendingClears[i].tex;
				VkImageSubresourceRange l_sr{};
				l_sr.aspectMask = l_tex->GetImageAspect();
				l_sr.baseMipLevel = s_wyG2BPendingClears[i].mip;
				l_sr.levelCount = 1;
				l_sr.baseArrayLayer = s_wyG2BPendingClears[i].slice;
				l_sr.layerCount = 1;
				l_tex->SetImageLayout(l_sr, l_tex->GetDefaultLayout());
			}
			s_wyG2BPendingClears.erase(s_wyG2BPendingClears.begin() + i);
			s_wyG2BPendingClearsGen++;
			performanceMonitor.wyClrDefHit++;
			performanceMonitor.wyClrDefHitBytes += bytes;
			s_wyG2BClrDefHitTotal.fetch_add(1, std::memory_order_relaxed);
			static std::atomic<uint32> s_consumeLog{ 0 };
			const uint32 idx = s_consumeLog.fetch_add(1);
			if (idx < 40 || (idx % 500) == 0)
				cemuLog_log(LogType::Force, "VKDefColorClearConsume #{}: f={} bytes={} q={}",
					idx, LatteGPUState.frameCounter, bytes, (uint32)s_wyG2BPendingClears.size());
			return true;
		}
	}
	return false;
}

bool VulkanRenderer::wyG2BAnyPendingOverlapsExactTexture(LatteTexture* tex)
{
	if (!tex || s_wyG2BPendingClears.empty())
		return false;
	for (const auto& pc : s_wyG2BPendingClears)
		if (pc.tex == tex)
			return true;
	return false;
}

void VulkanRenderer::wyFlushDeferredClears()
{
	if (s_wyPendingClears.empty() || s_wyFlushingClears)
		return;
	s_wyFlushingClears = true;
	draw_endRenderPass(WyFboBrkClear); // OE381v: 确保当前没有打开的 pass；draw_endRenderPass 里的再次调用会被 s_wyFlushingClears 挡掉
	std::vector<WyPendingClear> local;
	local.swap(s_wyPendingClears);
	for (auto& c : local)
	{
		if (c.kind == 0)
			ClearColorImage(c.tex, c.slice, c.mip, c.color, c.tex->GetDefaultLayout());
		else
			texture_clearDepthSlice(c.tex, c.slice, (sint32)c.mip, c.clearDepth, c.clearStencil, c.depth, c.stencil);
	}
	s_wyFlushingClears = false;
}

bool VulkanRenderer::wyHasPendingAttachClear(LatteTexture* tex)
{
	if (s_wyAttachClears.empty() || !tex)
		return false;
	for (const auto& c : s_wyAttachClears)
		if (c.tex == tex)
			return true;
	return false;
}

bool VulkanRenderer::wyHasAnyPendingAttachClear() const
{
	return !s_wyAttachClears.empty();
}

bool VulkanRenderer::wyConsumePendingColorClear(LatteTexture* tex, uint32 slice, VkClearColorValue& out)
{
	if (!tex)
		return false;
	for (size_t i = 0; i < s_wyAttachClears.size(); ++i)
	{
		if (s_wyAttachClears[i].tex == tex && s_wyAttachClears[i].kind == 0 && s_wyAttachClears[i].slice == slice && s_wyAttachClears[i].mip == 0)
		{
			out = s_wyAttachClears[i].color;
			s_wyAttachClears.erase(s_wyAttachClears.begin() + i);
			performanceMonitor.wyClrLoadColor++;
			return true;
		}
	}
	return false;
}

bool VulkanRenderer::wyConsumePendingDepthClear(LatteTexture* tex, uint32 slice, VkClearDepthStencilValue& out, bool& clearDepth, bool& clearStencil)
{
	if (!tex)
		return false;
	for (size_t i = 0; i < s_wyAttachClears.size(); ++i)
	{
		if (s_wyAttachClears[i].tex == tex && s_wyAttachClears[i].kind == 1 && s_wyAttachClears[i].slice == slice && s_wyAttachClears[i].mip == 0)
		{
			out.depth = s_wyAttachClears[i].depth;
			out.stencil = s_wyAttachClears[i].stencil;
			clearDepth = s_wyAttachClears[i].clearDepth;
			clearStencil = s_wyAttachClears[i].clearStencil;
			s_wyAttachClears.erase(s_wyAttachClears.begin() + i);
			performanceMonitor.wyClrLoadDepth++;
			return true;
		}
	}
	return false;
}

void VulkanRenderer::wyFlushAttachClears(int reason, LatteTexture* onlyTex)
{
	if (s_wyAttachClears.empty() || s_wyAttachFlushing)
		return;
	std::vector<WyAttachClear> local;
	if (onlyTex)
	{
		for (size_t i = 0; i < s_wyAttachClears.size();)
		{
			if (s_wyAttachClears[i].tex == onlyTex)
			{
				local.push_back(s_wyAttachClears[i]);
				s_wyAttachClears.erase(s_wyAttachClears.begin() + i);
			}
			else
				++i;
		}
		if (local.empty())
			return;
	}
	else
	{
		local.swap(s_wyAttachClears);
	}
	s_wyAttachFlushing = true;
	if (m_state.activeRenderpassFBO)
		draw_endRenderPass(WyFboBrkClear);
	{
		static std::atomic<uint32> s_clrFlushLog{0};
		static std::atomic<uint64> s_clrFlushTotal{0};
		uint64 total = s_clrFlushTotal.fetch_add(local.size()) + local.size();
		uint32 li = s_clrFlushLog.fetch_add(1);
		if (li < 24 || (li % 2000) == 0)
			cemuLog_log(LogType::Force, "CLRLOADFLUSH reason={} n={} total={}", reason, (uint32)local.size(), (uint64)total);
		static std::atomic<uint32> s_clrRCall[10]{};
		static std::atomic<uint32> s_clrRN[10]{};
		const uint32 l_ri = (reason >= 0 && reason < 10) ? (uint32)reason : 9u;
		uint32 l_callNo = s_clrRCall[l_ri].fetch_add(1) + 1;
		s_clrRN[l_ri].fetch_add((uint32)local.size());
		if ((l_callNo % 200) == 0)
			cemuLog_log(LogType::Force, "CLRLOADRSUM r1={}/{} r3={}/{} r4={}/{} r5={}/{} r6={}/{} r7={}/{}",
				s_clrRCall[1].load(), s_clrRN[1].load(), s_clrRCall[3].load(), s_clrRN[3].load(),
				s_clrRCall[4].load(), s_clrRN[4].load(), s_clrRCall[5].load(), s_clrRN[5].load(),
				s_clrRCall[6].load(), s_clrRN[6].load(), s_clrRCall[7].load(), s_clrRN[7].load());
	}
	for (auto& c : local)
	{
		performanceMonitor.wyClrLoadFlushed++;
		if (c.kind == 0)
			ClearColorImage(static_cast<LatteTextureVk*>(c.tex), c.slice, c.mip, c.color, static_cast<LatteTextureVk*>(c.tex)->GetDefaultLayout());
		else
			texture_clearDepthSlice(c.tex, c.slice, (sint32)c.mip, c.clearDepth, c.clearStencil, c.depth, c.stencil);
	}
	s_wyAttachFlushing = false;
}

void VulkanRenderer::wyDiscardPendingClears(LatteTexture* tex)
{
	if (!tex)
		return;
	auto rem = [&](auto& vec) {
		for (size_t i = 0; i < vec.size();)
		{
			if (vec[i].tex == tex)
				vec.erase(vec.begin() + i);
			else
				++i;
		}
	};
	rem(s_wyPendingClears);
	rem(s_wyAttachClears);
}

bool VulkanRenderer::wyFlushClearsIfSampled()
{
	if (s_wyG2BPendingCopies.empty() && s_wyG2BPendingClears.empty() && s_wyPendingClears.empty() && s_wyAttachClears.empty())
		return false;
	if (!s_wyG2BPendingCopies.empty() && !s_wyG2BFlushingCopies)
	{
		static uint64 s_cachedCopiesGen = 0;
		static const VkDescriptorSetInfo* s_cachedCopyVds = nullptr;
		static const VkDescriptorSetInfo* s_cachedCopyGds = nullptr;
		static const VkDescriptorSetInfo* s_cachedCopyPds = nullptr;
		static uint64 s_cachedCopyVdsEpoch = 0;
		static uint64 s_cachedCopyGdsEpoch = 0;
		static uint64 s_cachedCopyPdsEpoch = 0;
		const uint64 l_copyVdsEpoch = m_state.activeVertexDS ? m_state.activeVertexDS->wyContentEpoch : 0;
		const uint64 l_copyGdsEpoch = m_state.activeGeometryDS ? m_state.activeGeometryDS->wyContentEpoch : 0;
		const uint64 l_copyPdsEpoch = m_state.activePixelDS ? m_state.activePixelDS->wyContentEpoch : 0;
		const bool l_copyCacheHit = (s_cachedCopiesGen == s_wyG2BPendingCopiesGen &&
			s_cachedCopyVds == m_state.activeVertexDS && s_cachedCopyVdsEpoch == l_copyVdsEpoch &&
			s_cachedCopyGds == m_state.activeGeometryDS && s_cachedCopyGdsEpoch == l_copyGdsEpoch &&
			s_cachedCopyPds == m_state.activePixelDS && s_cachedCopyPdsEpoch == l_copyPdsEpoch);
		if (!l_copyCacheHit)
		{
			const VkDescriptorSetInfo* l_dsListC[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
			bool copyHaz = false;
			for (const VkDescriptorSetInfo* l_ds : l_dsListC)
			{
				if (!l_ds)
					continue;
				for (LatteTextureView* v : l_ds->list_referencedViews)
				{
					if (v && v->baseTexture && wyG2BPendingCopiesOverlapTexture(v->baseTexture, false, true, nullptr))
					{
						copyHaz = true;
						break;
					}
				}
				if (copyHaz)
					break;
				for (const auto& tb : l_ds->wyTexBindings)
				{
					LatteTexture* t = tb.view ? tb.view->baseTexture : (LatteTexture*)tb.baseTexture;
					if (t && wyG2BPendingCopiesOverlapTexture(t, false, true, nullptr))
					{
						copyHaz = true;
						break;
					}
				}
				if (copyHaz)
					break;
			}
			if (copyHaz)
			{
				wyFlushG2BPendingCopies("draw-sample-dst");
			}
			else
			{
				s_cachedCopiesGen = s_wyG2BPendingCopiesGen;
				s_cachedCopyVds = m_state.activeVertexDS;
				s_cachedCopyVdsEpoch = l_copyVdsEpoch;
				s_cachedCopyGds = m_state.activeGeometryDS;
				s_cachedCopyGdsEpoch = l_copyGdsEpoch;
				s_cachedCopyPds = m_state.activePixelDS;
				s_cachedCopyPdsEpoch = l_copyPdsEpoch;
			}
		}
	}
	if (s_wyFlushingClears || s_wyAttachFlushing)
		return false;
	if (wyG2BPassMergeEnabled() && !s_wyG2BPendingClears.empty() && !s_wyG2BFlushingClears)
	{
		bool g2bFlushAll = false;
		bool l_pcHit[kWyG2BPendingMax]{};
		bool l_anyPcHit = false;
		const char* g2bWhy = nullptr;
		// G-2B Round 6: precompute pending clear ranges & bounding box once per call so non-overlapping
		// MEM2 textures and vertex/index buffers reject in O(1) without nested mip/slice walks.
		uint32 l_pcStarts[kWyG2BPendingMax];
		uint32 l_pcEnds[kWyG2BPendingMax];
		const uint32 l_pcCount = std::min<uint32>((uint32)s_wyG2BPendingClears.size(), kWyG2BPendingMax);
		uint32 l_pendMin = UINT32_MAX;
		uint32 l_pendMax = 0;
		static uint64 s_cachedClearsGen = 0;
		static const VkDescriptorSetInfo* s_cachedVds = nullptr;
		static const VkDescriptorSetInfo* s_cachedGds = nullptr;
		static const VkDescriptorSetInfo* s_cachedPds = nullptr;
		static uint64 s_cachedVdsEpoch = 0;
		static uint64 s_cachedGdsEpoch = 0;
		static uint64 s_cachedPdsEpoch = 0;
		static uint32 s_cachedPendMin = UINT32_MAX;
		static uint32 s_cachedPendMax = 0;
		const uint64 l_vdsEpoch = m_state.activeVertexDS ? m_state.activeVertexDS->wyContentEpoch : 0;
		const uint64 l_gdsEpoch = m_state.activeGeometryDS ? m_state.activeGeometryDS->wyContentEpoch : 0;
		const uint64 l_pdsEpoch = m_state.activePixelDS ? m_state.activePixelDS->wyContentEpoch : 0;
		const bool l_dsCacheHit = (s_cachedClearsGen == s_wyG2BPendingClearsGen &&
			s_cachedVds == m_state.activeVertexDS && s_cachedVdsEpoch == l_vdsEpoch &&
			s_cachedGds == m_state.activeGeometryDS && s_cachedGdsEpoch == l_gdsEpoch &&
			s_cachedPds == m_state.activePixelDS && s_cachedPdsEpoch == l_pdsEpoch);
		bool l_rangesFilled = false;
		auto ensureRanges = [&]() {
			if (l_rangesFilled)
				return true;
			l_pendMin = UINT32_MAX;
			l_pendMax = 0;
			for (uint32 k = 0; k < l_pcCount; ++k)
			{
				if (!WyG2BPendingEntryRange(s_wyG2BPendingClears[k], l_pcStarts[k], l_pcEnds[k]))
					return false;
				if (l_pcStarts[k] < l_pendMin) l_pendMin = l_pcStarts[k];
				if (l_pcEnds[k] > l_pendMax) l_pendMax = l_pcEnds[k];
			}
			l_rangesFilled = true;
			return true;
		};
		if (l_dsCacheHit)
		{
			l_pendMin = s_cachedPendMin;
			l_pendMax = s_cachedPendMax;
		}
		else
		{
			if (!ensureRanges())
			{
				g2bFlushAll = true;
				g2bWhy = "draw-unknown";
			}
			else if (s_wyG2BPendingClears.size() > kWyG2BPendingMax)
			{
				g2bFlushAll = true;
				g2bWhy = "draw-overflow";
			}
		}
		// Sampled shader textures only read their own VkImage; match exact VkImage (distinct MEM1-aliased
		// VkImages synchronize via image-copy/sync guards) and selectively flush only conflicting clears.
		if (!g2bFlushAll)
		{
			if (!l_dsCacheHit)
			{
			const VkDescriptorSetInfo* l_dsList[3] = { m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS };
			for (const VkDescriptorSetInfo* l_ds : l_dsList)
			{
				if (!l_ds)
					continue;
				auto markTex = [&](LatteTexture* tex, const char* why) {
					if (!tex)
						return;
					auto* l_bt = static_cast<LatteTextureVk*>(tex);
					VKRObjectTexture* l_imgObj = l_bt->GetImageObj();
					for (uint32 k = 0; k < l_pcCount; ++k)
					{
						if (l_pcHit[k])
							continue;
						const auto& pc = s_wyG2BPendingClears[k];
						if (!pc.tex || (pc.tex != l_bt && pc.tex->GetImageObj() != l_imgObj))
							continue;
						l_pcHit[k] = true;
						l_anyPcHit = true;
						if (!g2bWhy) g2bWhy = why;
					}
				};
				auto markView = [&](LatteTextureView* view, const char* why) {
					if (!view || !view->baseTexture)
						return;
					auto* l_bt = static_cast<LatteTextureVk*>(view->baseTexture);
					VKRObjectTexture* l_imgObj = l_bt->GetImageObj();
					for (uint32 k = 0; k < l_pcCount; ++k)
					{
						if (l_pcHit[k])
							continue;
						const auto& pc = s_wyG2BPendingClears[k];
						if (!pc.tex || (pc.tex != l_bt && pc.tex->GetImageObj() != l_imgObj))
							continue;
						// Same VkImage: only conflict if the view covers the cleared mip/slice
						if (pc.tex == l_bt &&
							((sint32)pc.mip < view->firstMip || (sint32)pc.mip >= view->firstMip + view->numMip ||
							 (sint32)pc.slice < view->firstSlice || (sint32)pc.slice >= view->firstSlice + view->numSlice))
							continue;
						l_pcHit[k] = true;
						l_anyPcHit = true;
						if (!g2bWhy) g2bWhy = why;
					}
				};
				for (LatteTextureView* v : l_ds->list_referencedViews)
					markView(v, "draw-view");
				for (const auto& tb : l_ds->wyTexBindings)
				{
					if (tb.view)
						markView(tb.view, "draw-binding");
					else
						markTex(tb.baseTexture, "draw-binding");
				}
				markTex(l_ds->wyShadowTarget, "draw-shadow");
				markTex(l_ds->wyShadowMirrorTarget, "draw-shadow");
			}
			if (!l_anyPcHit)
			{
				s_cachedClearsGen = s_wyG2BPendingClearsGen;
				s_cachedVds = m_state.activeVertexDS;
				s_cachedGds = m_state.activeGeometryDS;
				s_cachedPds = m_state.activePixelDS;
				s_cachedVdsEpoch = l_vdsEpoch;
				s_cachedGdsEpoch = l_gdsEpoch;
				s_cachedPdsEpoch = l_pdsEpoch;
				s_cachedPendMin = l_pendMin;
				s_cachedPendMax = l_pendMax;
			}
			}
			// Bound vertex/index buffer guest ranges must be disjoint from pending targets.
			for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS; ++i)
			{
				if (!m_state.wyVertexBoundValid[i])
					continue;
				const uint32 a = m_state.wyVertexBoundGuestAddr[i];
				const uint32 sz = m_state.wyVertexBoundCacheSize[i];
				if (sz == 0)
					continue;
				const uint64 aEnd = (uint64)a + sz;
				if (aEnd <= (uint64)l_pendMin || a >= l_pendMax)
					continue;
				if (!ensureRanges())
				{
					g2bFlushAll = true;
					g2bWhy = "draw-unknown";
					break;
				}
				for (uint32 k = 0; k < l_pcCount; ++k)
				{
					if (!l_pcHit[k] && a < l_pcEnds[k] && (uint64)l_pcStarts[k] < aEnd)
					{
						l_pcHit[k] = true;
						l_anyPcHit = true;
						if (!g2bWhy) g2bWhy = "draw-vbuffer";
					}
				}
			}
			if (!g2bFlushAll && m_state.wyIndexBindValid && m_state.wyIndexBoundGuestSize != 0)
			{
				const uint32 a = m_state.wyIndexBoundGuestAddr;
				const uint32 sz = m_state.wyIndexBoundGuestSize;
				const uint64 aEnd = (uint64)a + sz;
				if (!(aEnd <= (uint64)l_pendMin || a >= l_pendMax))
				{
					if (!ensureRanges())
					{
						g2bFlushAll = true;
						g2bWhy = "draw-unknown";
					}
					else
					{
						for (uint32 k = 0; k < l_pcCount; ++k)
						{
							if (!l_pcHit[k] && a < l_pcEnds[k] && (uint64)l_pcStarts[k] < aEnd)
							{
								l_pcHit[k] = true;
								l_anyPcHit = true;
								if (!g2bWhy) g2bWhy = "draw-ibuffer";
							}
						}
					}
				}
			}
		}
		if (g2bFlushAll || l_anyPcHit)
		{
			performanceMonitor.wyClrDefGd++;
			static std::atomic<uint32> s_gdDrawLog{ 0 };
			const uint32 idx = s_gdDrawLog.fetch_add(1);
			if (idx < 24 || (idx % 200) == 0)
				cemuLog_log(LogType::Force, "VKDefColorClearGuard #{}: f={} why={} pending={}",
					idx, LatteGPUState.frameCounter, g2bWhy ? g2bWhy : "draw", (uint32)s_wyG2BPendingClears.size());
			if (g2bFlushAll)
			{
				wyFlushG2BPendingClears(WyFboBrkClear);
			}
			else
			{
				// Selectively materialize ONLY the conflicting pending clears so unrelated clears stay deferred
				// and fold into loadOp=CLEAR when their render passes open.
				std::vector<WyG2BPendingClear> toFlush;
				std::vector<WyG2BPendingClear> remaining;
				remaining.reserve(s_wyG2BPendingClears.size());
				for (uint32 k = 0; k < (uint32)s_wyG2BPendingClears.size(); ++k)
				{
					if (k < l_pcCount && l_pcHit[k])
						toFlush.push_back(s_wyG2BPendingClears[k]);
					else
						remaining.push_back(s_wyG2BPendingClears[k]);
				}
				s_wyG2BPendingClears.swap(remaining);
				s_wyG2BPendingClearsGen++;
				if (!toFlush.empty())
				{
					if (m_state.activeRenderpassFBO)
						draw_endRenderPass(WyFboBrkClear);
					s_wyG2BFlushingClears = true;
					s_wyFlushingClears = true;
					for (const auto& c : toFlush)
					{
						if (!c.tex)
							continue;
						performanceMonitor.wyClrDefFl++;
						if (c.kind == 0)
							ClearColorImage(c.tex, c.slice, c.mip, c.color, c.tex->GetDefaultLayout());
						else
							texture_clearDepthSlice(c.tex, c.slice, (sint32)c.mip, c.clearDepth, c.clearStencil, c.depth, c.stencil);
					}
					s_wyFlushingClears = false;
					s_wyG2BFlushingClears = false;
				}
			}
			return true;
		}
	}
	auto checkDS = [](VkDescriptorSetInfo* ds, LatteTexture* tex) -> bool {
		if (!ds)
			return false;
		for (auto& tb : ds->wyTexBindings)
			if ((LatteTexture*)tb.baseTexture == tex)
				return true;
		for (LatteTextureView* v : ds->list_referencedViews)
			if (v && v->baseTexture == tex)
				return true;
		return false;
	};
	bool needDefer = false;
	for (auto& p : s_wyPendingClears)
	{
		if (checkDS(m_state.activeVertexDS, p.tex) || checkDS(m_state.activePixelDS, p.tex) || checkDS(m_state.activeGeometryDS, p.tex))
		{
			needDefer = true;
			break;
		}
	}
	std::vector<LatteTexture*> matchedAttach;
	for (auto& c : s_wyAttachClears)
	{
		if (!(checkDS(m_state.activeVertexDS, c.tex) || checkDS(m_state.activePixelDS, c.tex) || checkDS(m_state.activeGeometryDS, c.tex)))
			continue;
		bool seen = false;
		for (LatteTexture* t : matchedAttach)
			if (t == c.tex) { seen = true; break; }
		if (!seen)
			matchedAttach.push_back(c.tex);
	}
	if (needDefer)
		wyFlushDeferredClears();
	for (LatteTexture* t : matchedAttach)
		wyFlushAttachClears(1, t);
	return needDefer || !matchedAttach.empty();
}

// OE383: 清屏打断当前 pass 的归因日志（debug.andwellu.clrbreak=1）
static uint8 WyClrProfClassifyAlias(CachedFBOVk* fbo, LatteTexture* tex, sint32 sliceIndex, sint32 mipIndex, uint32& rangeStart, uint32& rangeEnd)
{
	rangeStart = 0;
	rangeEnd = 0;
	if (!fbo || !tex || sliceIndex < 0 || sliceIndex >= tex->depth || mipIndex < 0 || mipIndex >= tex->mipLevels || !tex->sliceMipInfo)
		return 0;
	LatteTextureSliceMipInfo* l_ci = tex->GetSliceMipArrayEntry(sliceIndex, mipIndex);
	if (!l_ci || l_ci->addrEnd <= l_ci->addrStart)
		return 0;
	rangeStart = l_ci->addrStart;
	rangeEnd = l_ci->addrEnd;
	auto l_checkView = [&](LatteTextureView* v) -> uint8
	{
		if (!v || !v->baseTexture)
			return 1; // no attachment in this slot
		LatteTexture* l_bt = v->baseTexture;
		if (v->numMip <= 0 || v->numSlice <= 0 || v->firstMip < 0 || v->firstSlice < 0)
			return 0;
		for (sint32 m = v->firstMip; m < v->firstMip + v->numMip; ++m)
		{
			if (m < 0 || m >= l_bt->mipLevels)
				return 0;
			const sint32 l_sliceCount = l_bt->Is3DTexture() ? std::max(1, l_bt->depth >> m) : l_bt->depth;
			for (sint32 s = v->firstSlice; s < v->firstSlice + v->numSlice; ++s)
			{
				if (s < 0 || s >= l_sliceCount)
					return 0;
				LatteTextureSliceMipInfo* l_ai = l_bt->GetSliceMipArrayEntry(s, m);
				if (!l_ai || l_ai->addrEnd <= l_ai->addrStart)
					return 0;
				if (rangeStart < l_ai->addrEnd && l_ai->addrStart < rangeEnd)
					return 2;
			}
		}
		return 1;
	};
	uint8 l_result = 1;
	for (int i = 0; i < 8; ++i)
	{
		if (!fbo->colorBuffer[i].texture)
			continue;
		uint8 l_r = l_checkView(fbo->colorBuffer[i].texture);
		if (l_r == 2)
			return 2;
		if (l_r == 0)
			l_result = 0;
	}
	if (fbo->depthBuffer.texture)
	{
		uint8 l_r = l_checkView(fbo->depthBuffer.texture);
		if (l_r == 2)
			return 2;
		if (l_r == 0)
			l_result = 0;
	}
	return l_result;
}

// OE383d: simulate whether a clear call would qualify for deferral against the shadow pass FBO
// (the real active FBO may already be null because an earlier clear in the same sequence closed it).
static uint8 WyClrProfShadowClearMode(LatteTexture* tex, sint32 sliceIndex, sint32 mipIndex, uint32& outFbo, uint8& outAlias, uint32& outRangeStart, uint32& outRangeEnd)
{
	outFbo = 0;
	outAlias = 0;
	outRangeStart = 0;
	outRangeEnd = 0;
	if (!WyPerf_ClrBreakProfEnabled())
		return 0;
	outFbo = WyPerf_ClrProfShadowFbo();
	if (s_wyFlushingClears)
		return 0;
	const uint64 l_sf = WyPerf_ClrProfShadowFboFull();
	if (l_sf == 0)
		return 0;
	CachedFBOVk* l_fbo = (CachedFBOVk*)(uintptr_t)l_sf;
	if (!tex || !l_fbo)
		return 2;
	if (WyTexIsActiveAttachment((LatteCachedFBO*)l_fbo, tex))
		return 0;
	uint32 l_rs = 0, l_re = 0;
	const uint8 l_alias = WyClrProfClassifyAlias(l_fbo, tex, sliceIndex, mipIndex, l_rs, l_re);
	outAlias = l_alias;
	outRangeStart = l_rs;
	outRangeEnd = l_re;
	if (l_alias == 2)
		return 0;
	if (l_alias == 0)
		return 2;
	if (!WyPerf_ClrProfShadowCapacityOk())
		return 0;
	return 1;
}

static uint32 WyClrProfShadowEnterForClear(LatteTexture* tex, sint32 sliceIndex, sint32 mipIndex)
{
	uint32 l_fbo = 0, l_rs = 0, l_re = 0;
	uint8 l_alias = 0;
	const uint8 l_mode = WyClrProfShadowClearMode(tex, sliceIndex, mipIndex, l_fbo, l_alias, l_rs, l_re);
	return WyPerf_ClrProfShadowClearEnter(l_mode, l_fbo,
		tex ? tex->physAddress : 0, tex ? tex->width : 0, tex ? tex->height : 0,
		tex ? (uint32)tex->format : 0, sliceIndex, mipIndex, l_alias, l_rs, l_re);
}

struct WyClrProfShadowClearScope
{
	uint32 token{ 0 };
	~WyClrProfShadowClearScope()
	{
		if (token != 0)
			WyPerf_ClrProfShadowClearLeave(token);
	}
};

static uint32 WyLogClearBreak(VulkanRenderer* r, CachedFBOVk* fbo, const char* kind, LatteTexture* tex, sint32 sliceIndex, sint32 mipIndex)
{
	uint32 l_callId = 0;
#ifdef __ANDROID__
	if (!fbo)
		return 0;
	bool self = false;
	const bool profOn = WyPerf_ClrBreakProfEnabled();
	const VkExtent2D e = fbo->GetExtend();
	if (profOn)
	{
		for (int i = 0; i < 8; ++i)
			if (fbo->colorBuffer[i].texture && fbo->colorBuffer[i].texture->baseTexture == tex) self = true;
		if (fbo->depthBuffer.texture && fbo->depthBuffer.texture->baseTexture == tex) self = true;
		// OE383b: targeted 1280x720 color-only FBO (format split handled per FBO slot)
		const bool l_target = (e.width == 1280 && e.height == 720 && fbo->depthBuffer.texture == nullptr &&
			fbo->colorBuffer[0].texture != nullptr);
		if (l_target)
		{
			uint32 l_rangeStart = 0;
			uint32 l_rangeEnd = 0;
			const uint8 l_alias = WyClrProfClassifyAlias(fbo, tex, sliceIndex, mipIndex, l_rangeStart, l_rangeEnd);
			l_callId = WyPerf_ClrProfBeginCall((uint32)((uintptr_t)fbo & 0xFFFFFFFFu), kind[0] == 'D', self,
				(uint32)tex->physAddress, (uint32)tex->width, (uint32)tex->height, (uint32)tex->format,
				sliceIndex, mipIndex, l_alias, l_rangeStart, l_rangeEnd);
		}
	}
	static uint32 s_cnt = 0;
	if (s_cnt >= 160)
		return l_callId;
	char p[PROP_VALUE_MAX] = { 0 };
	if (__system_property_get("debug.andwellu.clrbreak", p) == 0 || p[0] != '1')
		return l_callId;
	if (!profOn)
	{
		for (int i = 0; i < 8; ++i)
			if (fbo->colorBuffer[i].texture && fbo->colorBuffer[i].texture->baseTexture == tex) self = true;
		if (fbo->depthBuffer.texture && fbo->depthBuffer.texture->baseTexture == tex) self = true;
	}
	s_cnt++;
	cemuLog_log(LogType::Force, "OE371CLRB f={} kind={} fbo={:08x} ext={}x{} self={} tex={:08x} {}x{} fmt={:04x} sl={} ml={}",
		LatteGPUState.frameCounter, kind, (uint32)((uintptr_t)fbo & 0xFFFFFFFFu), e.width, e.height, self ? 1 : 0,
		tex->physAddress, tex->width, tex->height, (uint32)tex->format, sliceIndex, mipIndex);
#else
	(void)r; (void)fbo; (void)kind; (void)tex; (void)sliceIndex; (void)mipIndex;
#endif
	return l_callId;
}

struct WyClrProfCallScope
{
	uint32 callId{ 0 };
	~WyClrProfCallScope()
	{
		if (callId != 0)
			WyPerf_ClrProfEndCall(callId);
	}
};

void VulkanRenderer::texture_clearSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex)
{
	if (m_wyBatchUploadTex == (LatteTextureVk*)hostTexture)
	{
		m_wyZeroCopyActive = false;
		m_wyZeroCopyTex = nullptr;
		wyFlushBatchUpload();
	}
	if (hostTexture && !hostTexture->enableReadback && LatteTexture_IsDrcTrackable(hostTexture))
	{
		uint32 l_clrStart = 0, l_clrSize = 0;
		LatteTexture_GetPhysicalRange(hostTexture, l_clrStart, l_clrSize);
		if (WyDrcSkip_CanSkipPhys(l_clrStart, l_clrSize, LatteGPUState.frameCounter))
			return;
	}
	auto vkTexture = (LatteTextureVk*)hostTexture;
	WyClrProfShadowClearScope l_wyShScope;
	l_wyShScope.token = WyClrProfShadowEnterForClear(hostTexture, sliceIndex, mipIndex);
#ifdef __ANDROID__
	// OE371: 非当前 FBO 附件的 clear 延迟，避免无谓打断当前 pass
	if (!s_wyFlushingClears && !s_wyAttachFlushing && !wyG2BPassMergeEnabled() && WyDeferClearEnabled() && m_state.activeRenderpassFBO && !WyTexIsActiveAttachment(m_state.activeRenderpassFBO, hostTexture) && s_wyPendingClears.size() < 64)
	{
		WyPendingClear pc{};
		pc.tex = vkTexture; pc.slice = (uint32)sliceIndex; pc.mip = (uint32)mipIndex;
		if (vkTexture->isDepth) { pc.kind = 1; pc.depth = 0.0f; pc.stencil = 0; pc.clearDepth = true; pc.clearStencil = vkTexture->hasStencil; }
		else { pc.kind = 0; pc.color = {}; }
		s_wyPendingClears.push_back(pc);
		return;
	}
#endif
	if (vkTexture->isDepth)
	{
		if (wyTryDeferG2BNonCurrentClear(vkTexture, sliceIndex, mipIndex, 1, nullptr, 0.0f, 0, true, vkTexture->hasStencil))
			return;
		draw_endRenderPass(WyFboBrkClear); // OE381v
		if (wyG2BPassMergeEnabled())
			wyG2BAnyPendingOverlapsTexture(hostTexture, "depth-clear");
		texture_clearDepthSlice(hostTexture, sliceIndex, mipIndex, true, vkTexture->hasStencil, 0.0f, 0);
	}
	else
	{
		cemu_assert_debug(vkTexture->dim != Latte::E_DIM::DIM_3D);
		// texture_clearColorSlice now owns in-pass / deferred / standalone ordering.
		texture_clearColorSlice(hostTexture, sliceIndex, mipIndex, 0.0f, 0.0f, 0.0f, 0.0f);
	}
}

void VulkanRenderer::texture_clearColorSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex, float r, float g, float b, float a)
{
	if (hostTexture && !hostTexture->enableReadback && LatteTexture_IsDrcTrackable(hostTexture))
	{
		uint32 l_clrStart = 0, l_clrSize = 0;
		LatteTexture_GetPhysicalRange(hostTexture, l_clrStart, l_clrSize);
		if (WyDrcSkip_CanSkipPhys(l_clrStart, l_clrSize, LatteGPUState.frameCounter))
			return;
	}
	if (!s_wyG2BPendingCopies.empty())
		wyG2BPendingCopiesOverlapTexture(hostTexture, true, true, "color-clear");
	auto vkTexture = (LatteTextureVk*)hostTexture;
	// G-2C: if the target is the active color attachment of the currently open renderpass,
	// clear it in-pass instead of ending the pass and issuing a standalone transfer clear.
	if (wyTryInPassColorClear(vkTexture, sliceIndex, mipIndex, r, g, b, a))
		return;
	{
		VkClearColorValue l_g2bColor{};
		l_g2bColor.float32[0] = r; l_g2bColor.float32[1] = g; l_g2bColor.float32[2] = b; l_g2bColor.float32[3] = a;
		if (wyTryDeferG2BNonCurrentClear(vkTexture, sliceIndex, mipIndex, 0, &l_g2bColor, 0.0f, 0, false, false))
			return;
	}
	WyClrProfShadowClearScope l_wyShScope;
	l_wyShScope.token = WyClrProfShadowEnterForClear(hostTexture, sliceIndex, mipIndex);
	WyClrProfCallScope l_wyClrScope;
	l_wyClrScope.callId = WyLogClearBreak(this, (CachedFBOVk*)m_state.activeRenderpassFBO, "C", hostTexture, sliceIndex, mipIndex); // OE371/383b
#ifdef __ANDROID__
	if (!s_wyFlushingClears && !s_wyAttachFlushing && !wyG2BPassMergeEnabled() && !vkTexture->isDepth && WyDeferClearEnabled() && m_state.activeRenderpassFBO && !WyTexIsActiveAttachment(m_state.activeRenderpassFBO, hostTexture) && s_wyPendingClears.size() < 64)
	{
		WyPendingClear pc{};
		pc.tex = vkTexture; pc.slice = (uint32)sliceIndex; pc.mip = (uint32)mipIndex; pc.kind = 0;
		pc.color.float32[0] = r; pc.color.float32[1] = g; pc.color.float32[2] = b; pc.color.float32[3] = a;
		s_wyPendingClears.push_back(pc);
		return;
	}
#endif
	if (!s_wyFlushingClears && !s_wyAttachFlushing && !wyG2BPassMergeEnabled() && wyClrLoadEnabled() && !vkTexture->isDepth &&
		vkTexture->dim == Latte::E_DIM::DIM_2D && vkTexture->mipLevels == 1 &&
		sliceIndex >= 0 && sliceIndex < (sint32)vkTexture->depth && mipIndex == 0 && !vkTexture->IsCompressedFormat())
	{
		if (m_state.activeRenderpassFBO && WyTexIsActiveAttachment(m_state.activeRenderpassFBO, hostTexture))
			draw_endRenderPass(WyFboBrkClear);
		WyAttachClear ac{};
		ac.tex = hostTexture; ac.kind = 0; ac.slice = (uint32)sliceIndex; ac.mip = 0;
		ac.color.float32[0] = r; ac.color.float32[1] = g; ac.color.float32[2] = b; ac.color.float32[3] = a;
		bool replaced = false;
		for (auto& e : s_wyAttachClears)
			if (e.tex == hostTexture && e.kind == 0 && e.slice == (uint32)sliceIndex) { e = ac; replaced = true; break; }
		if (!replaced)
			s_wyAttachClears.push_back(ac);
		if (s_wyAttachClears.size() > 64)
		{
			// keep bounded: materialize the oldest entry so it cannot be lost
			wyFlushAttachClears(7);
		}
		return;
	}
	if (wyClrLoadEnabled())
	{
		static std::atomic<uint32> s_clrLoadFallLog{0};
		uint32 n = s_clrLoadFallLog.fetch_add(1);
		if (n < 12 || (n % 1000) == 0)
			cemuLog_log(LogType::Force, "CLRLOADFALL #{} dim={} dep={} mips={} sl={} ml={} {}x{} fmt={:04x} comp={} fl={}",
				n, (uint32)vkTexture->dim, vkTexture->depth, vkTexture->mipLevels, sliceIndex, mipIndex,
				hostTexture->width, hostTexture->height, (uint32)hostTexture->format,
				vkTexture->IsCompressedFormat() ? 1 : 0, s_wyFlushingClears || s_wyAttachFlushing ? 1 : 0);
	}
	// AndWellU diagnostic (read-only): rate limited log of color clears reaching the backend
	{
		static std::atomic<uint32> s_colorClearLogCount{0};
		uint32 clearIndex = s_colorClearLogCount.fetch_add(1);
		if (clearIndex < 40 || (clearIndex % 100) == 0)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "VKColorClear #{}: f={} phys={:08x} {}x{}x{} fmt={:04x} mip={} slice={} rgba=({:.3f},{:.3f},{:.3f},{:.3f})",
				clearIndex, LatteGPUState.frameCounter, hostTexture->physAddress, hostTexture->width, hostTexture->height, hostTexture->depth,
				(uint32)hostTexture->format, mipIndex, sliceIndex, (double)r, (double)g, (double)b, (double)a);
	}
	if(vkTexture->dim == Latte::E_DIM::DIM_3D)
	{
		cemu_assert_unimplemented();
	}
	if (wyG2BPassMergeEnabled())
		wyG2BAnyPendingOverlapsTexture(hostTexture, "color-clear");
	ClearColorImage(vkTexture, sliceIndex, mipIndex, {r, g, b, a}, vkTexture->GetDefaultLayout());
}

void VulkanRenderer::texture_clearDepthSlice(LatteTexture* hostTexture, uint32 sliceIndex, sint32 mipIndex, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue)
{
	// AndWellU: GX2 games may pass depth clear values outside [0,1], NaN or infinite.
	// vkCmdClearDepthStencilImage requires a finite depth in [0,1] (The Binding of Isaac
	// clears with -1000.0, which made Adreno lose the whole scene). Clamp before any
	// in-pass / deferred / standalone path consumes the value.
	const float effectiveDepthValue = WyClampDepthClearValue(depthValue);
	if (!s_wyG2BPendingCopies.empty())
		wyG2BPendingCopiesOverlapTexture(hostTexture, true, true, "depth-clear");
	if (wyTryInPassDepthClear((LatteTextureVk*)hostTexture, (sint32)sliceIndex, mipIndex, clearDepth, clearStencil, effectiveDepthValue, stencilValue))
		return;
	if (wyTryDeferG2BNonCurrentClear((LatteTextureVk*)hostTexture, (sint32)sliceIndex, mipIndex, 1, nullptr, effectiveDepthValue, stencilValue, clearDepth, clearStencil))
		return;
	WyClrProfShadowClearScope l_wyShScope;
	l_wyShScope.token = WyClrProfShadowEnterForClear(hostTexture, (sint32)sliceIndex, mipIndex);
	WyClrProfCallScope l_wyClrScope;
	l_wyClrScope.callId = WyLogClearBreak(this, (CachedFBOVk*)m_state.activeRenderpassFBO, "D", hostTexture, (sint32)sliceIndex, mipIndex); // OE371/383b
#ifdef __ANDROID__
	if (!s_wyFlushingClears && !s_wyAttachFlushing && !wyG2BPassMergeEnabled() && hostTexture->isDepth && WyDeferClearEnabled() && m_state.activeRenderpassFBO && !WyTexIsActiveAttachment(m_state.activeRenderpassFBO, hostTexture) && s_wyPendingClears.size() < 64)
	{
		WyPendingClear pc{};
		pc.tex = (LatteTextureVk*)hostTexture; pc.slice = sliceIndex; pc.mip = (uint32)mipIndex; pc.kind = 1;
		pc.depth = effectiveDepthValue; pc.stencil = stencilValue; pc.clearDepth = clearDepth; pc.clearStencil = clearStencil;
		s_wyPendingClears.push_back(pc);
		return;
	}
#endif
	auto vkTexture = (LatteTextureVk*)hostTexture;

	if (!s_wyFlushingClears && !s_wyAttachFlushing && !wyG2BPassMergeEnabled() && wyClrLoadEnabled() && hostTexture->isDepth &&
		vkTexture->dim == Latte::E_DIM::DIM_2D && vkTexture->mipLevels == 1 &&
		sliceIndex < vkTexture->depth && mipIndex == 0)
	{
		if (m_state.activeRenderpassFBO && WyTexIsActiveAttachment(m_state.activeRenderpassFBO, hostTexture))
			draw_endRenderPass(WyFboBrkClear);
		WyAttachClear ac{};
		ac.tex = hostTexture; ac.kind = 1; ac.slice = sliceIndex; ac.mip = 0;
		ac.depth = effectiveDepthValue; ac.stencil = stencilValue;
		ac.clearDepth = clearDepth; ac.clearStencil = clearStencil && vkTexture->hasStencil;
		bool replaced = false;
		for (auto& e : s_wyAttachClears)
		{
			if (e.tex == hostTexture && e.kind == 1 && e.slice == sliceIndex)
			{
				// Merge per aspect instead of overwriting a pending depth clear with a stencil-only one (or vice versa).
				if (clearDepth)
				{
					e.depth = effectiveDepthValue;
					e.clearDepth = true;
				}
				if (clearStencil && vkTexture->hasStencil)
				{
					e.stencil = stencilValue;
					e.clearStencil = true;
				}
				replaced = true;
				break;
			}
		}
		if (!replaced)
			s_wyAttachClears.push_back(ac);
		if (WyPerf_Depth720TrackEnabled() && hostTexture->width == 1280 && hostTexture->height == 720)
		{
			performanceMonitor.wyD720Clear++;
			if (!vkTexture->wyD720Tracked)
				vkTexture->wyD720InitTracking();
			vkTexture->wyD720MarkWrite(mipIndex, 1, (sint32)sliceIndex, 1);
			performanceMonitor.wyD720WrClear++;
		}
		debug_noteDepthClearFrame(hostTexture->physAddress);
		if (s_wyAttachClears.size() > 64)
			wyFlushAttachClears(7);
		return;
	}
	if (wyG2BPassMergeEnabled())
		wyG2BAnyPendingOverlapsTexture(hostTexture, "depth-clear-old");
	draw_endRenderPass(WyFboBrkClear); // OE381v: vkCmdClearDepthStencilImage must not be inside renderpass
	if (WyPerf_Depth720TrackEnabled() && hostTexture->isDepth && hostTexture->width == 1280 && hostTexture->height == 720)
	{
		auto* l_wyTex = (LatteTextureVk*)hostTexture;
		performanceMonitor.wyD720Clear++;
		if (!l_wyTex->wyD720Tracked)
			l_wyTex->wyD720InitTracking();
		l_wyTex->wyD720MarkWrite(mipIndex, 1, (sint32)sliceIndex, 1);
		performanceMonitor.wyD720WrClear++;
	}

	// AndWellU diagnostic (read-only): rate limited log of every depth clear reaching the backend
	{
		static std::atomic<uint32> s_depthClearLogCount{0};
		uint32 clearIndex = s_depthClearLogCount.fetch_add(1);
		if (clearIndex < 2000 || (clearIndex % 200) == 0)
			cemuLog_log(LogType::Force, "VKDepthClear #{}: f={} phys={:08x} {}x{}x{} fmt={:04x} mip={} slice={} texObj={:p} depth={} val={:.6g} clamped={:.6g} stencil={} val={}",
				clearIndex, LatteGPUState.frameCounter, hostTexture->physAddress, hostTexture->width, hostTexture->height, hostTexture->depth,
				(uint32)hostTexture->format, mipIndex, sliceIndex, (const void*)hostTexture, clearDepth ? 1 : 0, (double)depthValue, (double)effectiveDepthValue, clearStencil ? 1 : 0, stencilValue);
	}
	// OE325: unconditional windowed log (rate limiter hides the compose-frame clears)
	{
		const uint32 fNow = LatteGPUState.frameCounter;
		if (fNow >= 7000 && fNow <= 8200)
			cemuLog_log(LogType::Force, "VKDepthClearW: f={} phys={:08x} val={:.6g} clamped={:.6g} d={} s={}",
				fNow, hostTexture->physAddress, (double)depthValue, (double)effectiveDepthValue, clearDepth ? 1 : 0, clearStencil ? 1 : 0);
	}

	VkImageAspectFlags imageAspect = vkTexture->GetImageAspect();

	VkImageAspectFlags aspectMask = 0;
	if (clearDepth && (imageAspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0)
		aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
	if (clearStencil && (imageAspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0)
		aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;

	auto imageObj = vkTexture->GetImageObj();
	imageObj->flagForCurrentCommandBuffer();

	VkImageSubresourceLayers subresourceRange{};
	subresourceRange.aspectMask = vkTexture->GetImageAspect();
	subresourceRange.mipLevel = mipIndex;
	subresourceRange.baseArrayLayer = sliceIndex;
	subresourceRange.layerCount = 1;
	const VkImageLayout l_clrDepthLayout = UseG2BOptLayout() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
	const bool l_clrAllDepthAspects = clearDepth && (!vkTexture->hasStencil || clearStencil);
	VkImageSubresourceRange l_depthFullRange{};
	l_depthFullRange.aspectMask = vkTexture->GetImageAspect();
	l_depthFullRange.baseMipLevel = mipIndex;
	l_depthFullRange.levelCount = 1;
	l_depthFullRange.baseArrayLayer = sliceIndex;
	l_depthFullRange.layerCount = 1;
	if (WyG2BNarrowBarrierEnabled())
	{
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = imageObj->m_image;
		b.subresourceRange = l_depthFullRange;
		b.oldLayout = l_clrAllDepthAspects ? VK_IMAGE_LAYOUT_UNDEFINED : vkTexture->GetImageLayout(l_depthFullRange);
		b.newLayout = l_clrDepthLayout;
		b.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 1, &b);
		vkTexture->SetImageLayout(l_depthFullRange, l_clrDepthLayout);
	}
	else
	{
		barrier_image<ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE, ANY_TRANSFER>(vkTexture, subresourceRange, l_clrDepthLayout);
	}

	VkClearDepthStencilValue depthStencilValue{};
	depthStencilValue.depth = effectiveDepthValue;
	depthStencilValue.stencil = stencilValue;

	VkImageSubresourceRange range{};
	range.baseMipLevel = mipIndex;
	range.levelCount = 1;
	range.baseArrayLayer = sliceIndex;
	range.layerCount = 1;

	range.aspectMask = aspectMask;

	G2B::Clear((uint64_t)(uintptr_t)imageObj->m_image, 0, (uint32_t)aspectMask, 0, 0, 0, 0, mipIndex, 1, sliceIndex, 1, "ClearDepthStencilImage", 0);
	vkCmdClearDepthStencilImage(m_state.currentCommandBuffer, imageObj->m_image, l_clrDepthLayout, &depthStencilValue, 1, &range);
	if (WyPerf_B1ShadowEnabled())
		WyPerf_B1ShadowNoteClear((uint64)(uintptr_t)vkTexture, sliceIndex, mipIndex, 2,
			(clearDepth && (aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0) ? 1 : 0);

	if (WyG2BNarrowBarrierEnabled())
	{
		VkImageMemoryBarrier b{};
		b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = imageObj->m_image;
		b.subresourceRange = l_depthFullRange;
		b.oldLayout = l_clrDepthLayout;
		b.newLayout = vkTexture->GetDefaultLayout();
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
			VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 1, &b);
		vkTexture->SetImageLayout(l_depthFullRange, vkTexture->GetDefaultLayout());
		vkTexture->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq;
	}
	else
	{
		barrier_image<ANY_TRANSFER, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkTexture, subresourceRange, vkTexture->GetDefaultLayout());
	}

	// AndWellU fix: record pending clear for in-pass re-issue (see texture_setPendingDepthClear)
	// Gated by debug.andwellu.inpassclear. Mode 0 keeps only the out-of-pass
	// vkCmdClearDepthStencilImage above, i.e. the upstream behaviour.
	if (wyInPassClearMode() != 0)
		texture_setPendingDepthClear(hostTexture, effectiveDepthValue, stencilValue);

	debug_noteDepthClearFrame(hostTexture->physAddress);
}

// AndWellU fix: pending depth clears re-issued as in-pass vkCmdClearAttachments
namespace AndWellUPendingDepthClear
{
static std::mutex s_mutex;
struct Entry { float depthValue; uint32 stencilValue; uint32 frame; };
static std::unordered_map<LatteTexture*, Entry> s_map;
}

int VulkanRenderer::wyInPassClearMode()
{
	static const int s_mode = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		int v = 1;
		if (__system_property_get("debug.andwellu.inpassclear", p) > 0 && p[0] >= '0' && p[0] <= '2')
			v = p[0] - '0';
		return v;
	}();
	return s_mode;
}

void VulkanRenderer::texture_setPendingDepthClear(LatteTexture* hostTexture, float depthValue, uint32 stencilValue)
{
	std::lock_guard<std::mutex> lock(AndWellUPendingDepthClear::s_mutex);
	// Bound the map: entries are only ever consumed by the pass that binds this texture as
	// depth, so anything left over is stale. Mode 0 never records in the first place.
	if (AndWellUPendingDepthClear::s_map.size() > 64)
		AndWellUPendingDepthClear::s_map.clear();
	AndWellUPendingDepthClear::s_map[hostTexture] = { depthValue, stencilValue, LatteGPUState.frameCounter };
}

bool VulkanRenderer::texture_takePendingDepthClear(LatteTexture* hostTexture, float& depthValue, uint32& stencilValue)
{
	std::lock_guard<std::mutex> lock(AndWellUPendingDepthClear::s_mutex);
	auto itr = AndWellUPendingDepthClear::s_map.find(hostTexture);
	if (itr == AndWellUPendingDepthClear::s_map.end())
		return false;
	// Mode 2 (strict): a re-issued attachment clear lands on whatever depth slice the
	// consuming pass happens to bind, and only the base texture is matched here. Honour an
	// entry only while it is still current, otherwise the game's deliberately kept depth
	// content of a later frame gets wiped for one whole frame.
	if (wyInPassClearMode() == 2 && (LatteGPUState.frameCounter - itr->second.frame) > 1u)
	{
		AndWellUPendingDepthClear::s_map.erase(itr);
		performanceMonitor.wyClrDSkip++;
		return false;
	}
	depthValue = itr->second.depthValue;
	stencilValue = itr->second.stencilValue;
	AndWellUPendingDepthClear::s_map.erase(itr);
	return true;
}



// AndWellU diagnostic: track the frame counter of the last depth clear per depth texture
namespace AndWellUDepthClearTrace
{
static std::mutex s_depthClearFrameMutex;
static std::unordered_map<uint32, uint32> s_depthClearFrameMap;
}

uint32 VulkanRenderer::debug_lookupDepthClearFrame(uint32 physAddress)
{
	std::lock_guard<std::mutex> lock(AndWellUDepthClearTrace::s_depthClearFrameMutex);
	auto itr = AndWellUDepthClearTrace::s_depthClearFrameMap.find(physAddress);
	if (itr == AndWellUDepthClearTrace::s_depthClearFrameMap.end())
		return 0xFFFFFFFF;
	return itr->second;
}

void VulkanRenderer::debug_noteDepthClearFrame(uint32 physAddress)
{
	std::lock_guard<std::mutex> lock(AndWellUDepthClearTrace::s_depthClearFrameMutex);
	AndWellUDepthClearTrace::s_depthClearFrameMap[physAddress] = LatteGPUState.frameCounter;
}

void VulkanRenderer::texture_beginBatchUpload(LatteTexture* hostTexture)
{
	if (!hostTexture || WyBc2Astc::Enabled())
		return;
	if (m_wyBatchUploadTex != nullptr && m_wyBatchUploadTex != (LatteTextureVk*)hostTexture)
		wyFlushBatchUpload();
	m_wyBatchUploadTex = (LatteTextureVk*)hostTexture;
	m_wyBatchUploadPrepped = false;
	m_wyBatchUploadBuf = VK_NULL_HANDLE;
	m_wyBatchUploadMem = VK_NULL_HANDLE;
	m_wyBatchUploadFlushMin = 0xFFFFFFFFu;
	m_wyBatchUploadFlushMax = 0;
	FormatInfoVK texFormatInfo;
	GetTextureFormatInfoVK(hostTexture->format, hostTexture->isDepth, hostTexture->dim, 0, 0, &texFormatInfo);
	m_wyBatchUploadAspect = texFormatInfo.vkImageAspect;
	m_wyBatchUploadRegions.clear();
}

void VulkanRenderer::texture_endBatchUpload(LatteTexture* hostTexture)
{
	if (m_wyBatchUploadTex == (LatteTextureVk*)hostTexture)
	{
		m_wyZeroCopyActive = false;
		m_wyZeroCopyTex = nullptr;
		wyFlushBatchUpload();
		wyFlushBcGpuBatch();
		m_wyBatchUploadTex = nullptr;
		m_wyBatchUploadPrepped = false;
		// Non-blocking early staging submit: overlap GPU vkCmdCopyBufferToImage for
		// already-decoded texture chunks with CPU decoding of the next chunk, instead
		// of letting the GPU sit idle until the 192 MB ring fills and stalls on a fence.
		const uint64 l_earlyBytes = WyStagingEarlySubmitThresholdBytes();
		if (l_earlyBytes > 0 && s_wyStagingBytesSinceSubmit >= l_earlyBytes && m_state.activeRenderpassFBO == nullptr)
		{
			const uint64 l_mb = (s_wyStagingBytesSinceSubmit + (1024ull * 1024ull - 1)) / (1024ull * 1024ull);
			const uint32 l_finBefore = m_countCommandBufferFinished;
			s_wyStagingBytesSinceSubmit = 0;
			SubmitCommandBuffer();
			ProcessFinishedCommandBuffers();
			static std::atomic<uint32> s_earlyLog{ 0 };
			const uint32 l_en = s_earlyLog.fetch_add(1, std::memory_order_relaxed) + 1;
			if (l_en <= 24 || (l_en % 64) == 0)
				cemuLog_log(LogType::Force, "[STAGINGSUB] #{} f={} mb={} retired={} cnt={}",
					l_en, LatteGPUState.frameCounter, l_mb, m_countCommandBufferFinished - l_finBefore, l_en);
		}
	}
}

void* VulkanRenderer::texture_beginZeroCopyUpload(LatteTexture* hostTexture, uint32 uploadSize)
{
#ifdef __ANDROID__
	static const bool s_zcEnabled = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.zc", p) == 0 || p[0] != '0';
	}();
	if (!s_zcEnabled)
		return nullptr;
#endif
	if (!hostTexture || uploadSize == 0 || WyBc2Astc::Enabled() || m_wyZeroCopyActive)
		return nullptr;
	auto vkTexture = (LatteTextureVk*)hostTexture;
	if (m_wyBatchUploadTex != vkTexture)
		return nullptr;
	if (m_wyBatchUploadAspect != VK_IMAGE_ASPECT_COLOR_BIT && m_wyBatchUploadAspect != VK_IMAGE_ASPECT_DEPTH_BIT)
		return nullptr;

	if (!m_wyBatchUploadPrepped)
	{
		if (!s_wyG2BPendingCopies.empty())
			wyG2BPendingCopiesOverlapTexture(hostTexture, true, true, "texture-upload");
		wyG2BAnyPendingOverlapsTexture(hostTexture, "texture-upload");
		wyFlushAttachClears(3, hostTexture);
		if (vkTexture->WyIsAstcSwapped())
		{
			vkTexture->WyRevertFromAstcToRgba8();
			WyBc2Astc::NotifyTextureInvalidated(vkTexture->wyD720TextureId);
		}
		if (vkTexture->WyIsPpAltActive())
			wyPpMaterialize(vkTexture);
		draw_endRenderPass();
		m_wyBatchUploadPrepped = true;
	}

	constexpr uint32 uploadAlignment = 64u;
	VKRSynchronizedRingAllocator& vkMemAllocator = memoryManager->getStagingAllocator();
	if (!m_wyBatchUploadRegions.empty() && !vkMemAllocator.CanAllocateWithinBudget(uploadSize, uploadAlignment))
		wyFlushBatchUpload();
	if (!m_wyBcGpuPending.empty() && !vkMemAllocator.CanAllocateWithinBudget(uploadSize, uploadAlignment))
		wyFlushBcGpuBatch();
	if (!WyEnsureStagingCapacity(uploadSize, uploadAlignment))
		return nullptr;
	auto uploadResv = vkMemAllocator.AllocateBufferMemory(uploadSize, uploadAlignment);
	if (!VKRSynchronizedRingAllocator::IsValidReservation(uploadResv) || !uploadResv.memPtr)
		return nullptr;
	m_wyZeroCopyActive = true;
	m_wyZeroCopyTex = vkTexture;
	m_wyZeroCopySize = uploadSize;
	m_wyZeroCopyResv = uploadResv;
	return uploadResv.memPtr;
}

void VulkanRenderer::wyFlushBatchUpload()
{
	// Invariant: any pending zero-copy decode reservation must be committed or discarded before flushing.
	cemu_assert_debug(!m_wyZeroCopyActive || m_wyZeroCopyTex == m_wyBatchUploadTex);
	m_wyZeroCopyActive = false;
	m_wyZeroCopyTex = nullptr;
	if (!m_wyBatchUploadTex || m_wyBatchUploadRegions.empty())
	{
		m_wyBatchUploadRegions.clear();
		m_wyBatchUploadBuf = VK_NULL_HANDLE;
		m_wyBatchUploadMem = VK_NULL_HANDLE;
		m_wyBatchUploadFlushMin = 0xFFFFFFFFu;
		m_wyBatchUploadFlushMax = 0;
		return;
	}
	if (m_wyBatchUploadMem != VK_NULL_HANDLE && m_wyBatchUploadFlushMax > m_wyBatchUploadFlushMin)
	{
		VkMappedMemoryRange mr{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
		mr.memory = m_wyBatchUploadMem;
		mr.offset = m_wyBatchUploadFlushMin;
		mr.size = m_wyBatchUploadFlushMax - m_wyBatchUploadFlushMin;
		vkFlushMappedMemoryRanges(m_logicalDevice, 1, &mr);
	}
	LatteTextureVk* vkTexture = m_wyBatchUploadTex;
	auto vkImageObj = vkTexture->GetImageObj();
	const VkImageAspectFlags aspect = m_wyBatchUploadAspect;
	uint32 minMip = 0xFFFFFFFFu, maxMip = 0;
	uint32 minLayer = 0xFFFFFFFFu, maxLayer = 0;
	bool is3DTexture = vkTexture->Is3DTexture();
	for (const auto& r : m_wyBatchUploadRegions)
	{
		minMip = std::min(minMip, r.imageSubresource.mipLevel);
		maxMip = std::max(maxMip, r.imageSubresource.mipLevel);
		minLayer = std::min(minLayer, r.imageSubresource.baseArrayLayer);
		maxLayer = std::max(maxLayer, r.imageSubresource.baseArrayLayer);
	}
	const uint32 mipCount = maxMip - minMip + 1;
	const uint32 layerCount = maxLayer - minLayer + 1;
	const bool contiguousRect = !is3DTexture && (m_wyBatchUploadRegions.size() == (size_t)mipCount * (size_t)layerCount);
	bool singleOldLayout = false;
	VkImageLayout commonOldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (contiguousRect)
	{
		singleOldLayout = true;
		for (uint32 m = minMip; m <= maxMip && singleOldLayout; ++m)
		{
			for (uint32 l = minLayer; l <= maxLayer; ++l)
			{
				VkImageSubresourceRange one{ aspect, m, 1, l, 1 };
				const VkImageLayout lay = vkTexture->GetImageLayout(one);
				if (m == minMip && l == minLayer)
					commonOldLayout = lay;
				else if (lay != commonOldLayout)
				{
					singleOldLayout = false;
					break;
				}
			}
		}
	}

	if (contiguousRect && singleOldLayout)
	{
		VkImageSubresourceRange fullRange{ aspect, minMip, mipCount, minLayer, layerCount };
		barrier_image<ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE | HOST_WRITE, ANY_TRANSFER>(vkImageObj->m_image, fullRange, commonOldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		vkTexture->SetImageLayout(fullRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		vkCmdCopyBufferToImage(m_state.currentCommandBuffer, m_wyBatchUploadBuf, vkImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32)m_wyBatchUploadRegions.size(), m_wyBatchUploadRegions.data());
		barrier_image<ANY_TRANSFER, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkImageObj->m_image, fullRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, vkTexture->GetDefaultLayout());
		vkTexture->SetImageLayout(fullRange, vkTexture->GetDefaultLayout());
	}
	else
	{
		for (const auto& r : m_wyBatchUploadRegions)
		{
			VkImageSubresourceLayers bsr = r.imageSubresource;
			barrier_image<ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE | HOST_WRITE, ANY_TRANSFER>(vkTexture, bsr, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		}
		vkCmdCopyBufferToImage(m_state.currentCommandBuffer, m_wyBatchUploadBuf, vkImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32)m_wyBatchUploadRegions.size(), m_wyBatchUploadRegions.data());
		for (const auto& r : m_wyBatchUploadRegions)
		{
			VkImageSubresourceLayers bsr = r.imageSubresource;
			barrier_image<ANY_TRANSFER, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkTexture, bsr, vkTexture->GetDefaultLayout());
		}
	}
	vkTexture->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq;
	m_wyBatchUploadRegions.clear();
	m_wyBatchUploadBuf = VK_NULL_HANDLE;
	m_wyBatchUploadMem = VK_NULL_HANDLE;
	m_wyBatchUploadFlushMin = 0xFFFFFFFFu;
	m_wyBatchUploadFlushMax = 0;
}

bool VulkanRenderer::wyBcGpuEnsureInit()
{
	if (m_wyBcGpuInitTried)
		return m_wyBcGpuReady;
	m_wyBcGpuInitTried = true;
	if (!WyBcGpu::IsEnabled())
		return false;

	VkPhysicalDeviceProperties props{};
	vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
	VkFormatProperties fmtProps{};
	vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_R8G8B8A8_UINT, &fmtProps);
	uint32 qfCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &qfCount, nullptr);
	std::vector<VkQueueFamilyProperties> qfProps(qfCount);
	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &qfCount, qfProps.data());
	const bool queueHasCompute = m_indices.graphicsFamily >= 0 && (uint32)m_indices.graphicsFamily < qfCount &&
		(qfProps[m_indices.graphicsFamily].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
	const bool hasStorageImg = (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
	if (!queueHasCompute || !hasStorageImg ||
		props.limits.maxPushConstantsSize < 28 ||
		props.limits.maxComputeWorkGroupSize[0] < 8 ||
		props.limits.maxComputeWorkGroupSize[1] < 8 ||
		props.limits.maxPerStageDescriptorStorageBuffers < 1 ||
		props.limits.maxPerStageDescriptorStorageImages < 1)
	{
		cemuLog_log(LogType::Force, "[BCGPU] disabled: computeQ={} storageImg={} maxPC={} maxSSBO={} wg={}x{}",
			queueHasCompute ? 1 : 0, hasStorageImg ? 1 : 0, props.limits.maxPushConstantsSize,
			props.limits.maxStorageBufferRange, props.limits.maxComputeWorkGroupSize[0], props.limits.maxComputeWorkGroupSize[1]);
		return false;
	}
	m_wyBcGpuOffsetAlign = std::max<VkDeviceSize>(4, props.limits.minStorageBufferOffsetAlignment);
	m_wyBcGpuMaxRange = std::min<VkDeviceSize>(props.limits.maxStorageBufferRange, 64ull * 1024ull * 1024ull);

	VkDescriptorSetLayoutBinding bindings[2]{};
	bindings[0].binding = 0;
	bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	bindings[0].descriptorCount = 1;
	bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	bindings[1].binding = 1;
	bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	bindings[1].descriptorCount = 1;
	bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	VkDescriptorSetLayoutCreateInfo dslCi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	dslCi.bindingCount = 2;
	dslCi.pBindings = bindings;
	if (vkCreateDescriptorSetLayout(m_logicalDevice, &dslCi, nullptr, &m_wyBcGpuDSL) != VK_SUCCESS)
	{
		wyBcGpuShutdown();
		return false;
	}
	VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 28 };
	VkPipelineLayoutCreateInfo plCi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	plCi.setLayoutCount = 1;
	plCi.pSetLayouts = &m_wyBcGpuDSL;
	plCi.pushConstantRangeCount = 1;
	plCi.pPushConstantRanges = &pcr;
	if (vkCreatePipelineLayout(m_logicalDevice, &plCi, nullptr, &m_wyBcGpuPipeLayout) != VK_SUCCESS)
	{
		wyBcGpuShutdown();
		return false;
	}
	VkShaderModuleCreateInfo smCi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	smCi.codeSize = sizeof(kWyBcGpuDecodeSpv);
	smCi.pCode = kWyBcGpuDecodeSpv;
	if (vkCreateShaderModule(m_logicalDevice, &smCi, nullptr, &m_wyBcGpuMod) != VK_SUCCESS)
	{
		wyBcGpuShutdown();
		return false;
	}
	VkComputePipelineCreateInfo cpCi{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	cpCi.stage.module = m_wyBcGpuMod;
	cpCi.stage.pName = "main";
	cpCi.layout = m_wyBcGpuPipeLayout;
	if (vkCreateComputePipelines(m_logicalDevice, VK_NULL_HANDLE, 1, &cpCi, nullptr, &m_wyBcGpuPipe) != VK_SUCCESS)
	{
		wyBcGpuShutdown();
		return false;
	}
	m_wyBcGpuReady = true;
	cemuLog_log(LogType::Force, "[BCGPU] ready: align={} maxRangeMB={} storageImgUint=1 minDecKB={}",
		(unsigned long long)m_wyBcGpuOffsetAlign, (unsigned long long)(m_wyBcGpuMaxRange / (1024ull * 1024ull)),
		(unsigned long long)(WyBcGpu::MinDecodedBytes() / 1024ull));
	return true;
}

void VulkanRenderer::wyBcGpuRecycle(uint64 finishedCmdBufId)
{
	if (!m_wyBcGpuRetiredViews.empty())
	{
		size_t write = 0;
		for (size_t i = 0; i < m_wyBcGpuRetiredViews.size(); ++i)
		{
			if (m_wyBcGpuRetiredViews[i].cmdBufId < finishedCmdBufId)
				vkDestroyImageView(m_logicalDevice, m_wyBcGpuRetiredViews[i].view, nullptr);
			else
				m_wyBcGpuRetiredViews[write++] = m_wyBcGpuRetiredViews[i];
		}
		m_wyBcGpuRetiredViews.resize(write);
	}
	size_t writeP = 0;
	for (size_t i = 0; i < m_wyBcGpuPools.size(); ++i)
	{
		auto& p = m_wyBcGpuPools[i];
		if (p.used >= p.capacity && p.lastCmdBufId < finishedCmdBufId)
			vkDestroyDescriptorPool(m_logicalDevice, p.pool, nullptr);
		else
			m_wyBcGpuPools[writeP++] = p;
	}
	m_wyBcGpuPools.resize(writeP);
}

void VulkanRenderer::wyBcGpuShutdown()
{
	m_wyBcGpuReady = false;
	m_wyBcGpuPending.clear();
	for (auto& v : m_wyBcGpuRetiredViews)
		vkDestroyImageView(m_logicalDevice, v.view, nullptr);
	m_wyBcGpuRetiredViews.clear();
	for (auto& p : m_wyBcGpuPools)
		vkDestroyDescriptorPool(m_logicalDevice, p.pool, nullptr);
	m_wyBcGpuPools.clear();
	if (m_wyBcGpuPipe) { vkDestroyPipeline(m_logicalDevice, m_wyBcGpuPipe, nullptr); m_wyBcGpuPipe = VK_NULL_HANDLE; }
	if (m_wyBcGpuMod) { vkDestroyShaderModule(m_logicalDevice, m_wyBcGpuMod, nullptr); m_wyBcGpuMod = VK_NULL_HANDLE; }
	if (m_wyBcGpuPipeLayout) { vkDestroyPipelineLayout(m_logicalDevice, m_wyBcGpuPipeLayout, nullptr); m_wyBcGpuPipeLayout = VK_NULL_HANDLE; }
	if (m_wyBcGpuDSL) { vkDestroyDescriptorSetLayout(m_logicalDevice, m_wyBcGpuDSL, nullptr); m_wyBcGpuDSL = VK_NULL_HANDLE; }
}

VkDescriptorSet VulkanRenderer::wyBcGpuAllocDescriptorSet()
{
	const uint64 curCmdId = GetCurrentCommandBufferId();
	wyBcGpuRecycle(m_countCommandBufferFinished);
	WyBcGpuPool* chosen = nullptr;
	for (auto& p : m_wyBcGpuPools)
	{
		if (p.used < p.capacity)
		{
			chosen = &p;
			break;
		}
	}
	if (!chosen)
	{
		constexpr uint32 kPoolCap = 512;
		VkDescriptorPoolSize poolSizes[2]{
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kPoolCap },
			{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kPoolCap }
		};
		VkDescriptorPoolCreateInfo dpCi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
		dpCi.maxSets = kPoolCap;
		dpCi.poolSizeCount = 2;
		dpCi.pPoolSizes = poolSizes;
		VkDescriptorPool newPool = VK_NULL_HANDLE;
		if (vkCreateDescriptorPool(m_logicalDevice, &dpCi, nullptr, &newPool) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		m_wyBcGpuPools.push_back({ newPool, 0, kPoolCap, curCmdId });
		chosen = &m_wyBcGpuPools.back();
	}
	VkDescriptorSetAllocateInfo dsAi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	dsAi.descriptorPool = chosen->pool;
	dsAi.descriptorSetCount = 1;
	dsAi.pSetLayouts = &m_wyBcGpuDSL;
	VkDescriptorSet ds = VK_NULL_HANDLE;
	if (vkAllocateDescriptorSets(m_logicalDevice, &dsAi, &ds) != VK_SUCCESS)
		return VK_NULL_HANDLE;
	chosen->used++;
	chosen->lastCmdBufId = curCmdId;
	return ds;
}

bool VulkanRenderer::texture_supportsBcGpuDecode(LatteTexture* hostTexture, sint32 width, sint32 height)
{
	if (!hostTexture || !WyBcGpu::IsEnabled() || WyBc2Astc::Enabled())
		return false;
	auto vkTexture = (LatteTextureVk*)hostTexture;
	if (!vkTexture->WyBcGpuEligible() || m_wyBatchUploadTex != vkTexture)
		return false;
	if (width <= 0 || height <= 0)
		return false;
	if (m_wyZeroCopyActive)
		return false;
	return wyBcGpuEnsureInit();
}

bool VulkanRenderer::texture_loadSliceBcGpu(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedBytes, bool isBc3)
{
	auto vkTexture = (LatteTextureVk*)hostTexture;
	if (!vkTexture || !vkTexture->WyBcGpuEligible() || m_wyBatchUploadTex != vkTexture || !m_wyBcGpuReady)
		return false;
	if (!m_wyBatchUploadPrepped)
	{
		if (!s_wyG2BPendingCopies.empty())
			wyG2BPendingCopiesOverlapTexture(hostTexture, true, true, "texture-upload");
		wyG2BAnyPendingOverlapsTexture(hostTexture, "texture-upload");
		wyFlushAttachClears(3, hostTexture);
		if (vkTexture->WyIsAstcSwapped())
		{
			vkTexture->WyRevertFromAstcToRgba8();
			WyBc2Astc::NotifyTextureInvalidated(vkTexture->wyD720TextureId);
		}
		if (vkTexture->WyIsPpAltActive())
			wyPpMaterialize(vkTexture);
		draw_endRenderPass();
		m_wyBatchUploadPrepped = true;
	}
	if (!m_wyBatchUploadRegions.empty())
		wyFlushBatchUpload();

	const uint32 align = (uint32)std::max<VkDeviceSize>(64, m_wyBcGpuOffsetAlign);
	VKRSynchronizedRingAllocator& vkMemAllocator = memoryManager->getStagingAllocator();
	const bool l_zeroCopyHit = m_wyZeroCopyActive && (m_wyZeroCopyTex == vkTexture) &&
		(pixelData == m_wyZeroCopyResv.memPtr) && (compressedBytes == m_wyZeroCopySize);
	VKRSynchronizedRingAllocator::AllocatorReservation_t uploadResv{};
	if (l_zeroCopyHit)
	{
		uploadResv = m_wyZeroCopyResv;
		m_wyZeroCopyActive = false;
		m_wyZeroCopyTex = nullptr;
		vkTexture->GetImageObj()->flagForCurrentCommandBuffer();
	}
	else
	{
		if (m_wyZeroCopyActive)
		{
			m_wyZeroCopyActive = false;
			m_wyZeroCopyTex = nullptr;
		}
		if (!m_wyBcGpuPending.empty() && !vkMemAllocator.CanAllocateWithinBudget(compressedBytes, align))
			wyFlushBcGpuBatch();
		if (!WyEnsureStagingCapacity(compressedBytes, align))
			return false;
		uploadResv = vkMemAllocator.AllocateBufferMemory(compressedBytes, align);
		if (!VKRSynchronizedRingAllocator::IsValidReservation(uploadResv))
			return false;
		vkTexture->GetImageObj()->flagForCurrentCommandBuffer();
		memcpy(uploadResv.memPtr, pixelData, compressedBytes);
	}

	WyBcGpuPendingSlice s{};
	s.vkBuffer = uploadResv.vkBuffer;
	s.vkMem = uploadResv.vkMem;
	s.bufferOffset = uploadResv.bufferOffset;
	s.size = uploadResv.size;
	s.mipIndex = (uint32)mipIndex;
	s.sliceIndex = (uint32)sliceIndex;
	s.width = (uint32)width;
	s.height = (uint32)height;
	s.blkW = ((uint32)width + 3u) >> 2;
	s.blkH = ((uint32)height + 3u) >> 2;
	s.isBc3 = isBc3 ? 1u : 0u;
	m_wyBcGpuPending.push_back(s);
	s_wyStagingBytesSinceSubmit += uploadResv.size;
	m_wyBcGpuBytesIn += compressedBytes;
	m_wyBcGpuPixelsOut += (uint64)width * (uint64)height;

	// If a single array texture fills the mid-texture early-submit threshold, flush & submit now.
	const uint64 l_earlyBytes = WyStagingEarlySubmitThresholdBytes();
	if (l_earlyBytes > 0 && s_wyStagingBytesSinceSubmit >= l_earlyBytes && m_state.activeRenderpassFBO == nullptr)
	{
		const auto l_t0 = std::chrono::steady_clock::now();
		wyFlushBcGpuBatch();
		const auto l_t1 = std::chrono::steady_clock::now();
		s_wyStagingBytesSinceSubmit = 0;
		SubmitCommandBuffer();
		ProcessFinishedCommandBuffers();
		const auto l_t2 = std::chrono::steady_clock::now();
		const double l_flMs = std::chrono::duration<double, std::milli>(l_t1 - l_t0).count();
		const double l_sbMs = std::chrono::duration<double, std::milli>(l_t2 - l_t1).count();
		if (l_flMs >= 2.0 || l_sbMs >= 2.0)
			cemuLog_log(LogType::Force, "[BCGPU-MID] f={} mip={} sl={} flMs={:.2f} sbMs={:.2f}",
				LatteGPUState.frameCounter, mipIndex, sliceIndex, l_flMs, l_sbMs);
	}
	return true;
}

void VulkanRenderer::wyFlushBcGpuBatch()
{
	if (!m_wyBatchUploadTex || m_wyBcGpuPending.empty() || !m_wyBcGpuReady)
	{
		m_wyBcGpuPending.clear();
		return;
	}
	const auto l_fbt0 = std::chrono::steady_clock::now();
	const size_t l_fbSlices = m_wyBcGpuPending.size();
	LatteTextureVk* vkTexture = m_wyBatchUploadTex;
	auto vkImageObj = vkTexture->GetImageObj();
	vkImageObj->flagForCurrentCommandBuffer();
	const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
	const uint32 numLayers = (uint32)std::max(1, vkTexture->depth);
	const uint64 curCmdId = GetCurrentCommandBufferId();

	// Sort by (mipIndex, vkBuffer) so each mip uses 1 uimage2DArray view.
	// Preserve slice order inside each mip.
	std::stable_sort(m_wyBcGpuPending.begin(), m_wyBcGpuPending.end(),
		[](const WyBcGpuPendingSlice& a, const WyBcGpuPendingSlice& b) {
			if (a.mipIndex != b.mipIndex) return a.mipIndex < b.mipIndex;
			return a.vkBuffer < b.vkBuffer;
		});

	// Coalesce non-coherent cache flushes per VkDeviceMemory range instead of flushing per slice
	// (reduces ~913 vkFlushMappedMemoryRanges driver calls on 1024x1024x83 to 1-2 calls).
	{
		std::vector<std::pair<VkDeviceMemory, std::pair<uint32, uint32>>> flushRanges;
		for (const auto& sl : m_wyBcGpuPending)
		{
			const uint32 slEnd = sl.bufferOffset + sl.size;
			bool merged = false;
			for (auto& fr : flushRanges)
			{
				if (fr.first == sl.vkMem)
				{
					fr.second.first = std::min(fr.second.first, sl.bufferOffset);
					fr.second.second = std::max(fr.second.second, slEnd);
					merged = true;
					break;
				}
			}
			if (!merged)
				flushRanges.push_back({ sl.vkMem, { sl.bufferOffset, slEnd } });
		}
		for (const auto& fr : flushRanges)
		{
			VkMappedMemoryRange mr{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
			mr.memory = fr.first;
			mr.offset = fr.second.first;
			mr.size = fr.second.second - fr.second.first;
			vkFlushMappedMemoryRanges(m_logicalDevice, 1, &mr);
		}
	}

	vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_wyBcGpuPipe);

	size_t idx = 0;
	while (idx < m_wyBcGpuPending.size())
	{
		const uint32 mip = m_wyBcGpuPending[idx].mipIndex;
		size_t mipEnd = idx;
		while (mipEnd < m_wyBcGpuPending.size() && m_wyBcGpuPending[mipEnd].mipIndex == mip)
			mipEnd++;

		// Transition all layers referenced in this mip to GENERAL.
		VkImageSubresourceRange fullMipRange{ aspect, mip, 1, 0, numLayers };
		bool sameLayout = true;
		VkImageSubresourceRange one0{ aspect, mip, 1, 0, 1 };
		VkImageLayout oldLayout = vkTexture->GetImageLayout(one0);
		for (uint32 l = 1; l < numLayers; ++l)
		{
			VkImageSubresourceRange one{ aspect, mip, 1, l, 1 };
			if (vkTexture->GetImageLayout(one) != oldLayout) { sameLayout = false; break; }
		}
		if (sameLayout)
		{
			VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
			b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			b.oldLayout = oldLayout;
			b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
			b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = vkImageObj->m_image;
			b.subresourceRange = fullMipRange;
			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
			vkTexture->SetImageLayout(fullMipRange, VK_IMAGE_LAYOUT_GENERAL);
		}
		else
		{
			for (size_t k = idx; k < mipEnd; ++k)
			{
				VkImageSubresourceRange one{ aspect, mip, 1, m_wyBcGpuPending[k].sliceIndex, 1 };
				VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
				b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
				b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				b.oldLayout = vkTexture->GetImageLayout(one);
				b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
				b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.image = vkImageObj->m_image;
				b.subresourceRange = one;
				vkCmdPipelineBarrier(m_state.currentCommandBuffer,
					VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
				vkTexture->SetImageLayout(one, VK_IMAGE_LAYOUT_GENERAL);
			}
		}

		VkImageViewCreateInfo ivCi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		ivCi.image = vkImageObj->m_image;
		ivCi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
		ivCi.format = VK_FORMAT_R8G8B8A8_UINT;
		ivCi.subresourceRange = fullMipRange;
		VkImageView mipView = VK_NULL_HANDLE;
		if (vkCreateImageView(m_logicalDevice, &ivCi, nullptr, &mipView) == VK_SUCCESS)
		{
			m_wyBcGpuRetiredViews.push_back({ mipView, curCmdId });
			size_t k = idx;
			while (k < mipEnd)
			{
				const VkBuffer curBuf = m_wyBcGpuPending[k].vkBuffer;
				size_t bufEnd = k;
				uint32 minOff = 0xFFFFFFFFu;
				uint32 maxEnd = 0;
				while (bufEnd < mipEnd && m_wyBcGpuPending[bufEnd].vkBuffer == curBuf)
				{
					const auto& sl = m_wyBcGpuPending[bufEnd];
					const uint32 slBytes = sl.blkW * sl.blkH * (sl.isBc3 ? 16u : 8u);
					minOff = std::min(minOff, sl.bufferOffset);
					maxEnd = std::max(maxEnd, sl.bufferOffset + slBytes);
					bufEnd++;
				}
				const VkDeviceSize alignedBase = (VkDeviceSize)(minOff - (minOff % (uint32)m_wyBcGpuOffsetAlign));
				const VkDeviceSize rangeBytes = (VkDeviceSize)maxEnd - alignedBase;
				if (rangeBytes <= m_wyBcGpuMaxRange)
				{
					VkDescriptorSet ds = wyBcGpuAllocDescriptorSet();
					if (ds != VK_NULL_HANDLE)
					{
						VkDescriptorBufferInfo bi{ curBuf, alignedBase, rangeBytes };
						VkDescriptorImageInfo ii{ VK_NULL_HANDLE, mipView, VK_IMAGE_LAYOUT_GENERAL };
						VkWriteDescriptorSet ws[2]{};
						ws[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
						ws[0].dstSet = ds;
						ws[0].dstBinding = 0;
						ws[0].descriptorCount = 1;
						ws[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
						ws[0].pBufferInfo = &bi;
						ws[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
						ws[1].dstSet = ds;
						ws[1].dstBinding = 1;
						ws[1].descriptorCount = 1;
						ws[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
						ws[1].pImageInfo = &ii;
						vkUpdateDescriptorSets(m_logicalDevice, 2, ws, 0, nullptr);
						vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_wyBcGpuPipeLayout, 0, 1, &ds, 0, nullptr);
						for (size_t j = k; j < bufEnd; ++j)
						{
							const auto& sl = m_wyBcGpuPending[j];
							struct { uint32 srcWordOffset, blkW, blkH, width, height, isBc3, dstLayer; } pc{
								(uint32)((sl.bufferOffset - (uint32)alignedBase) >> 2),
								sl.blkW, sl.blkH, sl.width, sl.height, sl.isBc3, sl.sliceIndex
							};
							vkCmdPushConstants(m_state.currentCommandBuffer, m_wyBcGpuPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
							vkCmdDispatch(m_state.currentCommandBuffer, (sl.blkW + 7u) >> 3, (sl.blkH + 7u) >> 3, 1);
							m_wyBcGpuDispatches++;
						}
					}
				}
				else
				{
					// Slice span exceeds maxStorageBufferRange: bind each slice individually.
					for (size_t j = k; j < bufEnd; ++j)
					{
						const auto& sl = m_wyBcGpuPending[j];
						const uint32 slBytes = sl.blkW * sl.blkH * (sl.isBc3 ? 16u : 8u);
						const VkDeviceSize sBase = (VkDeviceSize)(sl.bufferOffset - (sl.bufferOffset % (uint32)m_wyBcGpuOffsetAlign));
						VkDescriptorSet ds = wyBcGpuAllocDescriptorSet();
						if (ds == VK_NULL_HANDLE)
							continue;
						VkDescriptorBufferInfo bi{ curBuf, sBase, (VkDeviceSize)(sl.bufferOffset + slBytes) - sBase };
						VkDescriptorImageInfo ii{ VK_NULL_HANDLE, mipView, VK_IMAGE_LAYOUT_GENERAL };
						VkWriteDescriptorSet ws[2]{};
						ws[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
						ws[0].dstSet = ds;
						ws[0].dstBinding = 0;
						ws[0].descriptorCount = 1;
						ws[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
						ws[0].pBufferInfo = &bi;
						ws[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
						ws[1].dstSet = ds;
						ws[1].dstBinding = 1;
						ws[1].descriptorCount = 1;
						ws[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
						ws[1].pImageInfo = &ii;
						vkUpdateDescriptorSets(m_logicalDevice, 2, ws, 0, nullptr);
						vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_wyBcGpuPipeLayout, 0, 1, &ds, 0, nullptr);
						struct { uint32 srcWordOffset, blkW, blkH, width, height, isBc3, dstLayer; } pc{
							(uint32)((sl.bufferOffset - (uint32)sBase) >> 2),
							sl.blkW, sl.blkH, sl.width, sl.height, sl.isBc3, sl.sliceIndex
						};
						vkCmdPushConstants(m_state.currentCommandBuffer, m_wyBcGpuPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
						vkCmdDispatch(m_state.currentCommandBuffer, (sl.blkW + 7u) >> 3, (sl.blkH + 7u) >> 3, 1);
						m_wyBcGpuDispatches++;
					}
				}
				k = bufEnd;
			}
		}

		// Transition back to texture default layout after compute writes.
		const VkImageLayout dstLay = vkTexture->GetDefaultLayout();
		if (sameLayout)
		{
			VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
			b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			b.newLayout = dstLay;
			b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = vkImageObj->m_image;
			b.subresourceRange = fullMipRange;
			vkCmdPipelineBarrier(m_state.currentCommandBuffer,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
			vkTexture->SetImageLayout(fullMipRange, dstLay);
		}
		else
		{
			for (size_t k = idx; k < mipEnd; ++k)
			{
				VkImageSubresourceRange one{ aspect, mip, 1, m_wyBcGpuPending[k].sliceIndex, 1 };
				VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
				b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
				b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
				b.newLayout = dstLay;
				b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.image = vkImageObj->m_image;
				b.subresourceRange = one;
				vkCmdPipelineBarrier(m_state.currentCommandBuffer,
					VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
					VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
				vkTexture->SetImageLayout(one, dstLay);
			}
		}
		idx = mipEnd;
	}

	vkTexture->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq;
	m_wyBcGpuPending.clear();
	const double l_fbMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_fbt0).count();
	if (l_fbMs >= 2.0)
		cemuLog_log(LogType::Force, "[BCGPU-FLUSH] f={} tex={:p} {}x{}x{} slices={} ms={:.2f}",
			LatteGPUState.frameCounter, (const void*)vkTexture, vkTexture->width, vkTexture->height, vkTexture->depth, l_fbSlices, l_fbMs);
}

void VulkanRenderer::texture_verifyBcGpuSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 sliceIndex, sint32 mipIndex, const void* cpuGoldRgba8, uint32 byteSize)
{
	if (!hostTexture || !cpuGoldRgba8 || byteSize == 0 || !m_wyBcGpuReady)
		return;
	auto vkTexture = (LatteTextureVk*)hostTexture;
	auto vkImageObj = vkTexture->GetImageObj();
	// Flush pending compute dispatches for this slice so image has decoded pixels.
	wyFlushBcGpuBatch();
	VkBuffer rbBuf = VK_NULL_HANDLE;
	VkDeviceMemory rbMem = VK_NULL_HANDLE;
	if (!memoryManager->CreateBuffer(byteSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, rbBuf, rbMem))
	{
		cemuLog_log(LogType::Force, "[BCGPU-VERIFY] alloc failed dim={} fmt=0x{:x} {}x{} bytes={}", (int)hostTexture->dim, (int)hostTexture->format, width, height, byteSize);
		return;
	}
	VkImageSubresourceRange one{ VK_IMAGE_ASPECT_COLOR_BIT, (uint32)mipIndex, 1, (uint32)sliceIndex, 1 };
	VkImageLayout oldLay = vkTexture->GetImageLayout(one);
	VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	b.oldLayout = oldLay;
	b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = vkImageObj->m_image;
	b.subresourceRange = one;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);

	VkBufferImageCopy region{};
	region.bufferOffset = 0;
	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.mipLevel = (uint32)mipIndex;
	region.imageSubresource.baseArrayLayer = (uint32)sliceIndex;
	region.imageSubresource.layerCount = 1;
	region.imageExtent = { (uint32)width, (uint32)height, 1 };
	vkCmdCopyImageToBuffer(m_state.currentCommandBuffer, vkImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf, 1, &region);

	b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b.newLayout = oldLay;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer,
		VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);

	const uint64 waitId = GetCurrentCommandBufferId();
	SubmitCommandBuffer();
	WaitCommandBufferFinished(waitId);

	void* mapped = nullptr;
	if (vkMapMemory(m_logicalDevice, rbMem, 0, byteSize, 0, &mapped) == VK_SUCCESS && mapped)
	{
		const uint8* gold = (const uint8*)cpuGoldRgba8;
		const uint8* got = (const uint8*)mapped;
		uint32 mismatch = 0;
		uint32 firstOff = 0xFFFFFFFFu;
		for (uint32 i = 0; i < byteSize; ++i)
		{
			if (gold[i] != got[i])
			{
				if (firstOff == 0xFFFFFFFFu)
					firstOff = i;
				mismatch++;
			}
		}
		if (mismatch == 0)
			cemuLog_log(LogType::Force, "[BCGPU-VERIFY] PASS dim={} fmt=0x{:x} {}x{} mip={} sl={} bytes={} mismatch=0",
				(int)hostTexture->dim, (int)hostTexture->format, width, height, mipIndex, sliceIndex, byteSize);
		else
		{
			const uint32 pxOff = firstOff & ~3u;
			uint32 cPx = 0, gPx = 0;
			if (pxOff + 4 <= byteSize)
			{
				memcpy(&cPx, gold + pxOff, 4);
				memcpy(&gPx, got + pxOff, 4);
			}
			cemuLog_log(LogType::Force, "[BCGPU-VERIFY] FAIL dim={} fmt=0x{:x} {}x{} mip={} sl={} bytes={} mismatch={} firstOff={} cpu=0x{:08x} gpu=0x{:08x}",
				(int)hostTexture->dim, (int)hostTexture->format, width, height, mipIndex, sliceIndex, byteSize, mismatch, firstOff, cPx, gPx);
		}
		vkUnmapMemory(m_logicalDevice, rbMem);
	}
	memoryManager->DeleteBuffer(rbBuf, rbMem);
}

bool VulkanRenderer::texture_loadSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedImageSize)
{
	auto vkTexture = (LatteTextureVk*)hostTexture;
	const bool l_batchActive = (m_wyBatchUploadTex == vkTexture) && !WyBc2Astc::Enabled();
	if (l_batchActive && !m_wyBatchUploadPrepped)
	{
		if (!s_wyG2BPendingCopies.empty())
			wyG2BPendingCopiesOverlapTexture(hostTexture, true, true, "texture-upload");
		wyG2BAnyPendingOverlapsTexture(hostTexture, "texture-upload");
		wyFlushAttachClears(3, hostTexture);
		if (vkTexture->WyIsAstcSwapped())
		{
			vkTexture->WyRevertFromAstcToRgba8();
			WyBc2Astc::NotifyTextureInvalidated(vkTexture->wyD720TextureId);
		}
		if (vkTexture->WyIsPpAltActive())
			wyPpMaterialize(vkTexture);
		draw_endRenderPass();
		m_wyBatchUploadPrepped = true;
	}
	else if (!l_batchActive)
	{
		if (!s_wyG2BPendingCopies.empty())
			wyG2BPendingCopiesOverlapTexture(hostTexture, true, true, "texture-upload");
		wyG2BAnyPendingOverlapsTexture(hostTexture, "texture-upload");
		wyFlushAttachClears(3, hostTexture);
	}
	if (WyPerf_ClrBreakProfEnabled())
		WyPerf_ClrProfTouchTexture(hostTexture, sliceIndex, mipIndex, WYCLR_EV_UPLOAD, GetCurrentCommandBufferId());
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowTouchExternalTexture(hostTexture, sliceIndex, mipIndex, false, WyCopyShadowExtResource, GetCurrentCommandBufferId());
	if (!l_batchActive)
	{
		if (vkTexture->WyIsAstcSwapped())
		{
			// R2 re-upload invalidation: guest is re-uploading RGBA8 data into a previously
			// ASTC-swapped texture; revert cleanly to RGBA8 before copying and re-transcode.
			vkTexture->WyRevertFromAstcToRgba8();
			WyBc2Astc::NotifyTextureInvalidated(vkTexture->wyD720TextureId);
		}
		if (vkTexture->WyIsPpAltActive())
		{
			// CPU upload writes the base image; materialize the current pp mirror first so
			// earlier rendered content is preserved and the base image becomes authoritative.
			wyPpMaterialize(vkTexture);
		}
	}
	auto vkImageObj = vkTexture->GetImageObj();

	if (!l_batchActive)
		draw_endRenderPass();

	uint32 uploadSize = compressedImageSize;
	// Per Vulkan spec, VkBufferImageCopy::bufferOffset only requires alignment to the texel block size
	// (max 16 bytes for BCn/RGBA32F; use 64 bytes for cache-line friendliness). Querying the VkImage's
	// memRequirements.alignment (up to 64KB on Mali) wasted staging ring space and triggered extra
	// driver calls + ring wraps on every small mip level during streaming rotation.
	constexpr uint32 uploadAlignment = 64u;

	VKRSynchronizedRingAllocator& vkMemAllocator = memoryManager->getStagingAllocator();
	const bool l_zeroCopyHit = m_wyZeroCopyActive && (m_wyZeroCopyTex == vkTexture) &&
		(pixelData == m_wyZeroCopyResv.memPtr) && (compressedImageSize == m_wyZeroCopySize);
	VKRSynchronizedRingAllocator::AllocatorReservation_t uploadResv{};
	if (l_zeroCopyHit)
	{
		uploadResv = m_wyZeroCopyResv;
		m_wyZeroCopyActive = false;
		m_wyZeroCopyTex = nullptr;
		vkImageObj->flagForCurrentCommandBuffer();
		if (!l_batchActive)
			vkMemAllocator.FlushReservation(uploadResv);
	}
	else
	{
		if (m_wyZeroCopyActive)
		{
			m_wyZeroCopyActive = false;
			m_wyZeroCopyTex = nullptr;
		}
		if (l_batchActive && !m_wyBatchUploadRegions.empty() && !vkMemAllocator.CanAllocateWithinBudget(uploadSize, uploadAlignment))
			wyFlushBatchUpload();
		// Safe boundary: rotation may submit the current command buffer, so every object
		// reference for the copy below must be registered on the new command buffer afterwards.
		if (!WyEnsureStagingCapacity(uploadSize, uploadAlignment))
			return false;
		uploadResv = vkMemAllocator.AllocateBufferMemory(uploadSize, uploadAlignment);
		if (!VKRSynchronizedRingAllocator::IsValidReservation(uploadResv))
			return false;
		vkImageObj->flagForCurrentCommandBuffer();
		memcpy(uploadResv.memPtr, pixelData, compressedImageSize);
		if (!l_batchActive)
			vkMemAllocator.FlushReservation(uploadResv);
	}

	FormatInfoVK texFormatInfo;
	GetTextureFormatInfoVK(hostTexture->format, hostTexture->isDepth, hostTexture->dim, 0, 0, &texFormatInfo);

	bool is3DTexture = hostTexture->Is3DTexture();

	if (l_batchActive && (texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_COLOR_BIT || texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_DEPTH_BIT))
	{
		if (!m_wyBatchUploadRegions.empty() && (m_wyBatchUploadBuf != uploadResv.vkBuffer || m_wyBatchUploadAspect != texFormatInfo.vkImageAspect))
			wyFlushBatchUpload();
		m_wyBatchUploadBuf = uploadResv.vkBuffer;
		m_wyBatchUploadMem = uploadResv.vkMem;
		m_wyBatchUploadFlushMin = std::min(m_wyBatchUploadFlushMin, uploadResv.bufferOffset);
		m_wyBatchUploadFlushMax = std::max(m_wyBatchUploadFlushMax, uploadResv.bufferOffset + uploadResv.size);
		m_wyBatchUploadAspect = texFormatInfo.vkImageAspect;

		VkBufferImageCopy region{};
		region.bufferOffset = uploadResv.bufferOffset;
		region.imageExtent.width = width;
		region.imageExtent.height = height;
		region.imageExtent.depth = 1;
		region.imageOffset.z = is3DTexture ? sliceIndex : 0;
		region.imageSubresource.mipLevel = mipIndex;
		region.imageSubresource.aspectMask = texFormatInfo.vkImageAspect;
		region.imageSubresource.baseArrayLayer = is3DTexture ? 0 : sliceIndex;
		region.imageSubresource.layerCount = 1;
		m_wyBatchUploadRegions.push_back(region);
		s_wyStagingBytesSinceSubmit += uploadResv.size;

		if (WyPerf_Depth720TrackEnabled() && hostTexture->isDepth && hostTexture->width == 1280 && hostTexture->height == 720)
		{
			if (!vkTexture->wyD720Tracked)
				vkTexture->wyD720InitTracking();
			vkTexture->wyD720MarkWrite(mipIndex, 1, sliceIndex, 1);
			performanceMonitor.wyD720WrLoad++;
		}
		// Mid-texture non-blocking early submit: split single huge array textures
		// (e.g. 63-117 MB) into ~32 MB pipelined chunks so GPU executes copies in
		// parallel instead of blocking on a full-ring fence wait.
		const uint64 l_earlyBytes = WyStagingEarlySubmitThresholdBytes();
		if (l_earlyBytes > 0 && s_wyStagingBytesSinceSubmit >= l_earlyBytes && m_state.activeRenderpassFBO == nullptr)
		{
			wyFlushBatchUpload();
			const uint64 l_mb = (s_wyStagingBytesSinceSubmit + (1024ull * 1024ull - 1)) / (1024ull * 1024ull);
			const uint32 l_finBefore = m_countCommandBufferFinished;
			s_wyStagingBytesSinceSubmit = 0;
			SubmitCommandBuffer();
			ProcessFinishedCommandBuffers();
			m_wyBatchUploadPrepped = false;
			static std::atomic<uint32> s_earlyMidLog{ 0 };
			const uint32 l_en = s_earlyMidLog.fetch_add(1, std::memory_order_relaxed) + 1;
			if (l_en <= 24 || (l_en % 64) == 0)
				cemuLog_log(LogType::Force, "[STAGINGSUB-MID] #{} f={} mb={} retired={} cnt={}",
					l_en, LatteGPUState.frameCounter, l_mb, m_countCommandBufferFinished - l_finBefore, l_en);
		}
		return true;
	}
	if (l_batchActive && !m_wyBatchUploadRegions.empty())
		wyFlushBatchUpload();
	if (l_batchActive)
		vkMemAllocator.FlushReservation(uploadResv);

	VkImageSubresourceLayers barrierSubresourceRange{};
	barrierSubresourceRange.aspectMask = texFormatInfo.vkImageAspect;
	barrierSubresourceRange.mipLevel = mipIndex;
	barrierSubresourceRange.baseArrayLayer = is3DTexture ? 0 : sliceIndex;
	barrierSubresourceRange.layerCount = 1;
	barrier_image<ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE | HOST_WRITE, ANY_TRANSFER>(vkTexture, barrierSubresourceRange, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	VkBufferImageCopy imageRegion[2]{};
	sint32 imageRegionCount = 0;
	if (texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_COLOR_BIT || texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_DEPTH_BIT)
	{
		imageRegion[0].bufferOffset = uploadResv.bufferOffset;
		imageRegion[0].imageExtent.width = width;
		imageRegion[0].imageExtent.height = height;
		imageRegion[0].imageExtent.depth = 1;
		imageRegion[0].imageOffset.z = is3DTexture ? sliceIndex : 0;

		imageRegion[0].imageSubresource.mipLevel = mipIndex;
		imageRegion[0].imageSubresource.aspectMask = texFormatInfo.vkImageAspect;
		imageRegion[0].imageSubresource.baseArrayLayer = is3DTexture ? 0 : sliceIndex;
		imageRegion[0].imageSubresource.layerCount = 1;
		imageRegionCount = 1;
	}
	else if (texFormatInfo.vkImageAspect == VK_IMAGE_ASPECT_DEPTH_BIT)
	{
		if (is3DTexture)
			cemu_assert_debug(false);

		// depth only copy
		imageRegion[0].bufferOffset = uploadResv.bufferOffset;
		imageRegion[0].imageExtent.width = width;
		imageRegion[0].imageExtent.height = height;
		imageRegion[0].imageExtent.depth = 1;

		imageRegion[0].imageSubresource.mipLevel = mipIndex;
		imageRegion[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		imageRegion[0].imageSubresource.baseArrayLayer = sliceIndex;
		imageRegion[0].imageSubresource.layerCount = 1;

		imageRegionCount = 1;
	}
	else if (texFormatInfo.vkImageAspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
	{
		if (is3DTexture)
			cemu_assert_debug(false);

		// depth copy
		imageRegion[0].bufferOffset = uploadResv.bufferOffset;
		imageRegion[0].imageExtent.width = width;
		imageRegion[0].imageExtent.height = height;
		imageRegion[0].imageExtent.depth = 1;

		imageRegion[0].imageSubresource.mipLevel = mipIndex;
		imageRegion[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		imageRegion[0].imageSubresource.baseArrayLayer = sliceIndex;
		imageRegion[0].imageSubresource.layerCount = 1;

		// stencil copy
		imageRegion[1].bufferOffset = uploadResv.bufferOffset;
		imageRegion[1].imageExtent.width = width;
		imageRegion[1].imageExtent.height = height;
		imageRegion[1].imageExtent.depth = 1;

		imageRegion[1].imageSubresource.mipLevel = mipIndex;
		imageRegion[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
		imageRegion[1].imageSubresource.baseArrayLayer = sliceIndex;
		imageRegion[1].imageSubresource.layerCount = 1;

		imageRegionCount = 2;
	}
	else
		cemu_assert_debug(false);

	vkCmdCopyBufferToImage(m_state.currentCommandBuffer, uploadResv.vkBuffer, vkImageObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, imageRegionCount, imageRegion);
	vkTexture->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq; // R134 T2-4: CPU upload invalidates snapshots

	if (WyPerf_Depth720TrackEnabled() && hostTexture->isDepth && hostTexture->width == 1280 && hostTexture->height == 720)
	{
		if (!vkTexture->wyD720Tracked)
			vkTexture->wyD720InitTracking();
		vkTexture->wyD720MarkWrite(mipIndex, 1, sliceIndex, 1);
		performanceMonitor.wyD720WrLoad++;
	}

	barrier_image<ANY_TRANSFER, ANY_TRANSFER | IMAGE_READ | IMAGE_WRITE>(vkTexture, barrierSubresourceRange, vkTexture->GetDefaultLayout());
	if (WyBc2Astc::Enabled() && !hostTexture->isDepth && !is3DTexture)
		WyBc2Astc::NotifySliceUploaded(this, vkTexture, (uint32)sliceIndex, (uint32)mipIndex, (uint32)width, (uint32)height, pixelData, compressedImageSize);
	return true;
}

LatteTexture* VulkanRenderer::texture_createTextureEx(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels,
	uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth)
{
	if (wyG2BPassMergeEnabled())
		wyFlushG2BPendingClears(WyFboBrkClear);
	return new LatteTextureVk(this, dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth);
}

void VulkanRenderer::texture_setLatteTexture(LatteTextureView* textureView, uint32 textureUnit)
{
	m_state.boundTexture[textureUnit] = static_cast<LatteTextureViewVk*>(textureView);
}

void VulkanRenderer::texture_copyImageSubData(LatteTexture* src, sint32 srcMip, sint32 effectiveSrcX, sint32 effectiveSrcY, sint32 srcSlice, LatteTexture* dst, sint32 dstMip, sint32 effectiveDstX, sint32 effectiveDstY, sint32 dstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight, sint32 srcDepth)
{
	if (!src || !dst || effectiveCopyWidth <= 0 || effectiveCopyHeight <= 0 || srcDepth <= 0)
		return;
	// Both sides are live for this copy; keep the texture GC from evicting them mid-use
	LatteTC_MarkTextureStillInUse(src);
	LatteTC_MarkTextureStillInUse(dst);
	LatteTexture_WyDiagOnDrawTexture(src, true);
	LatteTexture_WyDiagOnDrawTexture(dst, true);
	if (LatteTexture_HasAnyDeferredRtSync())
		LatteTexture_FlushAllDeferredRtSyncs(nullptr);
	if (WyDrcSkip_GetState().activeTrackedCount.load(std::memory_order_relaxed) > 0)
	{
		const uint32 l_drcFc = LatteGPUState.frameCounter;
		uint32 l_dstStart = 0, l_dstSize = 0, l_srcStart = 0, l_srcSize = 0;
		LatteTexture_GetPhysicalRange(dst, l_dstStart, l_dstSize);
		LatteTexture_GetPhysicalRange(src, l_srcStart, l_srcSize);
		const bool l_dstCanSkip = !dst->enableReadback && LatteTexture_IsDrcTrackable(dst) &&
			WyDrcSkip_CanSkipPhys(l_dstStart, l_dstSize, l_drcFc);
		const bool l_srcCovered = (l_srcStart == l_dstStart && l_srcSize == l_dstSize) ||
			(!src->enableReadback && LatteTexture_IsDrcTrackable(src) &&
				WyDrcSkip_CanSkipPhys(l_srcStart, l_srcSize, l_drcFc));
		if (l_dstCanSkip && l_srcCovered)
		{
			WyDrcSkip_GetState().skipCopies.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (l_srcStart != l_dstStart || l_srcSize != l_dstSize)
			WyDrcSkip_NoteNonDrcRead(l_srcStart, l_srcSize, l_drcFc);
	}
	if (src->overwriteInfo.hasResolutionOverwrite || dst->overwriteInfo.hasResolutionOverwrite)
	{
		sint32 srcEffW = 0, srcEffH = 0, dstEffW = 0, dstEffH = 0;
		src->GetEffectiveSize(srcEffW, srcEffH, srcMip);
		dst->GetEffectiveSize(dstEffW, dstEffH, dstMip);
		const sint32 origW = effectiveCopyWidth;
		const sint32 origH = effectiveCopyHeight;
		if (effectiveSrcX < 0 || effectiveSrcY < 0 || effectiveDstX < 0 || effectiveDstY < 0 ||
			effectiveSrcX >= srcEffW || effectiveSrcY >= srcEffH ||
			effectiveDstX >= dstEffW || effectiveDstY >= dstEffH)
			return;
		const sint32 maxW = std::min(srcEffW - effectiveSrcX, dstEffW - effectiveDstX);
		const sint32 maxH = std::min(srcEffH - effectiveSrcY, dstEffH - effectiveDstY);
		if (effectiveCopyWidth > maxW || effectiveCopyHeight > maxH)
		{
			static std::atomic<uint32> s_wyClampLog{ 0 };
			const uint32 ci = s_wyClampLog.fetch_add(1, std::memory_order_relaxed);
			if (ci < 24 || (ci % 1000) == 0)
				cemuLog_log(LogType::Force, "WyCopyClamp #{}: src={:08x}({}x{} m{}) dst={:08x}({}x{} m{}) req={}x{} -> {}x{}",
					ci, src->physAddress, srcEffW, srcEffH, srcMip, dst->physAddress, dstEffW, dstEffH, dstMip,
					origW, origH, std::min(effectiveCopyWidth, maxW), std::min(effectiveCopyHeight, maxH));
			effectiveCopyWidth = std::min(effectiveCopyWidth, maxW);
			effectiveCopyHeight = std::min(effectiveCopyHeight, maxH);
			if (effectiveCopyWidth <= 0 || effectiveCopyHeight <= 0)
				return;
		}
	}
	if (WyDeadStoreCensus::Enabled())
	{
		const uint32_t l_dscFrame = LatteGPUState.frameCounter;
		WyDeadStoreCensus::OnRead(src, (uint32)srcMip, 1, (uint32)srcSlice, 1, l_dscFrame);
		sint32 dscDstW = 0, dscDstH = 0;
		dst->GetEffectiveSize(dscDstW, dscDstH, dstMip);
		const bool l_dscFullDst = effectiveDstX == 0 && effectiveDstY == 0 &&
			effectiveCopyWidth >= dscDstW && effectiveCopyHeight >= dscDstH;
		WyDeadStoreCensus::OnCopyDst(dst, (uint32)dstMip, (uint32)dstSlice, l_dscFullDst, l_dscFrame);
	}
	const uint64 l_cpProfCpyT0 = WyPerf_GetThreadCpuNs();
	// G-2B Round 4: defer non-current-FBO image copies so they don't split the active render pass!
	if (wyTryDeferG2BCopyImage(static_cast<LatteTextureVk*>(src), srcMip, effectiveSrcX, effectiveSrcY, srcSlice,
		static_cast<LatteTextureVk*>(dst), dstMip, effectiveDstX, effectiveDstY, dstSlice,
		effectiveCopyWidth, effectiveCopyHeight, srcDepth))
		return;
	// fix15h: this copy is about to be recorded into the command buffer; dst no longer mirrors own RAM.
	LatteTexture_WyMarkContentNotFromOwnRam(dst, WY_FOREIGN_SRC_COPY);
	if (!s_wyG2BFlushingCopies && !s_wyG2BPendingCopies.empty())
		wyFlushG2BPendingCopies("nested-copy");
	wyFlushAttachClears(4, src);
	wyFlushAttachClears(4, dst);
	wyG2BAnyPendingOverlapsTexture(src, "image-copy-src");
	wyDropG2BPendingClearsCoveredByCopy(static_cast<LatteTextureVk*>(src), static_cast<LatteTextureVk*>(dst), dstMip, dstSlice, srcDepth, effectiveDstX, effectiveDstY, effectiveCopyWidth, effectiveCopyHeight);
	wyG2BAnyPendingOverlapsTexture(dst, "image-copy-dst");
	if (WyPerf_ClrBreakProfEnabled())
	{
		const uint64 l_cmdId = GetCurrentCommandBufferId();
		WyPerf_ClrProfTouchTexture(src, srcSlice, srcMip, WYCLR_EV_COPY_SRC, l_cmdId);
		WyPerf_ClrProfTouchTexture(dst, dstSlice, dstMip, WYCLR_EV_COPY_DST, l_cmdId);
	}
	LatteTextureVk* srcVk = static_cast<LatteTextureVk*>(src);
	LatteTextureVk* dstVk = static_cast<LatteTextureVk*>(dst);
	if (srcVk->WyIsPpAltActive())
		wyPpMaterialize(srcVk);
	if (dstVk->WyIsPpAltActive())
		wyPpMaterialize(dstVk);

	// OE381L: bounded per-frame copy sampling for both surface copy paths (debug.andwellu.copysample=1)
	if (WyPerf_CopySampleEnabled())
	{
		static uint32 s_frame = 0xFFFFFFFFu;
		static uint32 s_cnt = 0;
		const uint32 l_frame = LatteGPUState.frameCounter;
		if (l_frame != s_frame) { s_frame = l_frame; s_cnt = 0; }
		if (l_frame >= 4500u && (l_frame % 16u) == 0u && s_cnt < 6u)
		{
			s_cnt++;
			const LatteTextureSliceMipInfo* l_srcI = srcVk->GetSliceMipArrayEntry(srcSlice, srcMip);
			const LatteTextureSliceMipInfo* l_dstI = dstVk->GetSliceMipArrayEntry(dstSlice, dstMip);
			uint32 l_fw = 0, l_fh = 0, l_act = 0;
			if (m_state.activeRenderpassFBO)
			{
				const VkExtent2D l_e = m_state.activeRenderpassFBO->GetExtend();
				l_fw = l_e.width; l_fh = l_e.height;
				for (int l_i = 0; l_i < 8; ++l_i)
				{
					LatteTextureView* l_v = m_state.activeRenderpassFBO->colorBuffer[l_i].texture;
					if (!l_v) continue;
					if (l_v->baseTexture == srcVk) l_act |= 1u;
					if (l_v->baseTexture == dstVk) l_act |= 2u;
				}
				if (m_state.activeRenderpassFBO->depthBuffer.texture)
				{
					if (m_state.activeRenderpassFBO->depthBuffer.texture->baseTexture == srcVk) l_act |= 1u;
					if (m_state.activeRenderpassFBO->depthBuffer.texture->baseTexture == dstVk) l_act |= 2u;
				}
			}
			cemuLog_log(LogType::Force, "OE381L origin=ImgCopy f={} dc={} fbo={}x{} act={} src={:08x}/{:p} fmt={} dep={} {}x{} m{}s{} ev={}/{}/{} gpu={} -> dst={:08x}/{:p} fmt={} dep={} {}x{} m{}s{} ev={}/{}/{} gpu={} xy={},{}->{},{} wh={}x{}",
				l_frame, LatteGPUState.drawCallCounter, l_fw, l_fh, l_act,
				srcVk->physAddress, (void*)srcVk, (uint32)srcVk->format, (int)srcVk->isDepth,
				srcVk->width, srcVk->height, srcMip, srcSlice,
				(unsigned long long)l_srcI->lastDynamicUpdate, (unsigned long long)srcVk->lastWriteEventCounter, (unsigned long long)srcVk->lastUpdateEventCounter,
				(int)srcVk->isUpdatedOnGPU,
				dstVk->physAddress, (void*)dstVk, (uint32)dstVk->format, (int)dstVk->isDepth,
				dstVk->width, dstVk->height, dstMip, dstSlice,
				(unsigned long long)l_dstI->lastDynamicUpdate, (unsigned long long)dstVk->lastWriteEventCounter, (unsigned long long)dstVk->lastUpdateEventCounter,
				(int)dstVk->isUpdatedOnGPU,
				effectiveSrcX, effectiveSrcY, effectiveDstX, effectiveDstY, effectiveCopyWidth, effectiveCopyHeight);
		}
	}
	// OE367b: 按 (src 尺寸/格式 -> dst 尺寸/格式) 归类统计 vkCmdCopyImage
	{
		const uint64 l_key = ((uint64)(uint32)(src->width & 0xFFF) << 52) |
			((uint64)(uint32)(src->height & 0xFFF) << 40) |
			((uint64)(uint32)(dst->width & 0xFFF) << 28) |
			((uint64)(uint32)(dst->height & 0xFFF) << 16) |
			((uint64)((uint32)src->format & 0xFF) << 8) |
			((uint64)((uint32)dst->format & 0xFF));
		sint32 l_slot = -1;
		for (uint32 l_i = 0; l_i < performanceMonitor.wyImgCopyN; ++l_i)
			if (performanceMonitor.wyImgCopyKey[l_i] == l_key) { l_slot = (sint32)l_i; break; }
		if (l_slot < 0 && performanceMonitor.wyImgCopyN < 24)
		{
			l_slot = (sint32)performanceMonitor.wyImgCopyN++;
			performanceMonitor.wyImgCopyKey[l_slot] = l_key;
			performanceMonitor.wyImgCopyCnt[l_slot] = 0;
			performanceMonitor.wyImgCopyPix[l_slot] = 0;
		}
		if (l_slot >= 0)
		{
			performanceMonitor.wyImgCopyCnt[l_slot]++;
			performanceMonitor.wyImgCopyPix[l_slot] += (uint64)std::max(effectiveCopyWidth, 0) * (uint64)std::max(effectiveCopyHeight, 0);
		}
	}

	// OE370/OE372: 实验性诊断（默认关，只读取一次属性，避免热路径属性查询）
#ifdef __ANDROID__
	{
		static const uint32 s_wyDiagMode = []() -> uint32 {
			char l_p[PROP_VALUE_MAX] = { 0 };
			uint32 m = 0;
			if (__system_property_get("debug.andwellu.aliasskip", l_p) > 0 && l_p[0] == '1') m |= 1;
			if (__system_property_get("debug.andwellu.copylog", l_p) > 0 && l_p[0] == '1') m |= 2;
			return m;
		}();
		if (s_wyDiagMode != 0 && src->isDepth && !dst->isDepth && src->format == dst->format &&
			src->physAddress == dst->physAddress)
		{
			if ((s_wyDiagMode & 1) && src->width == 640 && src->height == 368 && dst->width == 640 && dst->height == 360)
				return;
			if ((s_wyDiagMode & 2) && m_state.activeRenderpassFBO != nullptr)
			{
				static std::atomic<uint32> s_wyFboLog{0};
				if (s_wyFboLog.fetch_add(1) < 60)
				{
					const VkExtent2D l_ext = m_state.activeRenderpassFBO->GetExtend();
					cemuLog_log(LogType::Force, "OE370Fbo f={} fbo={:p} ext={}x{} src={:08x} copy={}x{}",
						LatteGPUState.frameCounter, (void*)m_state.activeRenderpassFBO, l_ext.width, l_ext.height,
						src->physAddress, effectiveCopyWidth, effectiveCopyHeight);
				}
			}
		}
	}
#endif

	// OE383i/j: A/B's own barrier/copy group ends at this function's exit; early returns cancel.
	bool l_wyCsA = false;
	bool l_wyCsB = false;
	struct WyCsOwnCopyGuard
	{
		bool active = false;
		~WyCsOwnCopyGuard()
		{
			if (active)
				WyPerf_CopyShadowOwnCopyEnd();
		}
	} l_wyCsGuard;
	struct WyCsOwnCopyGuardB
	{
		bool active = false;
		~WyCsOwnCopyGuardB()
		{
			if (active)
				WyPerf_CopyShadowBOwnCopyEnd();
		}
	} l_wyCsGuardB;
	{
		const WyCopyBreakAttr* l_wyCopyAttr = nullptr;
		WyCopyBreakAttr l_wyCopyAttrStorage;
		if (WyPerf_CopyAttrEnabled() || WyPerf_CopyShadowEnabled())
		{
			WyFillCopyBreakImageAttr(WyCopyEntryImgCopy, l_wyCopyAttrStorage, m_state.activeRenderpassFBO,
				srcVk, srcMip, srcSlice, effectiveSrcX, effectiveSrcY,
				dstVk, dstMip, dstSlice, effectiveDstX, effectiveDstY,
				effectiveCopyWidth, effectiveCopyHeight, srcDepth);
			l_wyCopyAttr = &l_wyCopyAttrStorage;
			if (WyPerf_CopyShadowEnabled() && m_state.activeRenderpassFBO)
			{
				const VkExtent2D l_wyCsExt = m_state.activeRenderpassFBO->GetExtend();
				const bool l_wyCsTargetPass = (l_wyCsExt.width == 1280 && l_wyCsExt.height == 720 &&
					m_state.activeRenderpassFBO->depthBuffer.texture == nullptr &&
					m_state.activeRenderpassFBO->colorBuffer[0].texture != nullptr);
				l_wyCsA = WyPerf_CopyShadowIsTargetA(l_wyCopyAttr, l_wyCsTargetPass);
				l_wyCsB = WyPerf_CopyShadowIsTargetB(l_wyCopyAttr, l_wyCsTargetPass);
			}
		}
		draw_endRenderPass(WyFboBrkCopy, l_wyCopyAttr); // OE381v: vkCmdCopyImage must be called outside of a renderpass
		wySubpassReorderCheckConflictTex(src, false, "cpy_src");
		wySubpassReorderCheckConflictTex(dst, true, "cpy_dst");
		if (l_wyCsA)
		{
			l_wyCsGuard.active = true;
			WyPerf_CopyShadowOwnCopyBegin();
		}
		if (l_wyCsB)
		{
			l_wyCsGuardB.active = true;
			WyPerf_CopyShadowBOwnCopyBegin();
		}
	}

	VKRObjectTexture* srcVkObj = srcVk->GetImageObj();
	VKRObjectTexture* dstVkObj = dstVk->GetImageObj();
	srcVkObj->flagForCurrentCommandBuffer();
	dstVkObj->flagForCurrentCommandBuffer();

	VkImageCopy region{};
	region.srcOffset.x = effectiveSrcX;
	region.srcOffset.y = effectiveSrcY;
	region.dstOffset.x = effectiveDstX;
	region.dstOffset.y = effectiveDstY;
	region.extent.width = effectiveCopyWidth;
	region.extent.height = effectiveCopyHeight;
	region.extent.depth = 1;

	if (src->Is3DTexture())
	{
		region.srcOffset.z = srcSlice;
		region.extent.depth = srcDepth;
		region.srcSubresource.baseArrayLayer = 0;
		region.srcSubresource.layerCount = 1;
	}
	else
	{
		region.srcOffset.z = 0;
		region.extent.depth = 1;
		region.srcSubresource.baseArrayLayer = srcSlice;
		region.srcSubresource.layerCount = srcDepth;
	}

	if (dst->Is3DTexture())
	{
		region.dstOffset.z = dstSlice;
		region.dstSubresource.baseArrayLayer = 0;
		region.dstSubresource.layerCount = 1;
	}
	else
	{
		region.dstOffset.z = 0;
		region.dstSubresource.baseArrayLayer = dstSlice;
		region.dstSubresource.layerCount = srcDepth;
	}

	region.srcSubresource.mipLevel = srcMip;
	region.srcSubresource.aspectMask = srcVk->GetImageAspect();

	region.dstSubresource.mipLevel = dstMip;
	region.dstSubresource.aspectMask = dstVk->GetImageAspect();

	bool srcIsCompressed = Latte::IsCompressedFormat(srcVk->format);
	bool dstIsCompressed = Latte::IsCompressedFormat(dstVk->format);

	if (!srcIsCompressed && dstIsCompressed)
	{
		// handle the special case where the destination is compressed and not a multiple of the texel size (4)
		sint32 mipWidth = std::max(dst->width >> dstMip, 1);
		sint32 mipHeight = std::max(dst->height >> dstMip, 1);

		if (mipWidth < 4 || mipHeight < 4)
		{
			cemuLog_logDebug(LogType::Force, "vkCmdCopyImage - blocked copy for unsupported uncompressed->compressed copy with dst smaller than 4x4");
			if (l_wyCsA)
				WyPerf_CopyShadowDeferredSkipped();
			if (l_wyCsB)
				WyPerf_CopyShadowBDeferredSkipped();
			return;
		}
	}

	if (WyPerf_Depth720TrackEnabled() && (src->isDepth || dst->isDepth))
	{
		const bool src720 = src->isDepth && src->width == 1280 && src->height == 720;
		const bool dst720 = dst->isDepth && dst->width == 1280 && dst->height == 720;
		if (src720 || dst720)
		{
			performanceMonitor.wyD720Copy++;
			if (dst720)
			{
				if (!dstVk->wyD720Tracked)
					dstVk->wyD720InitTracking();
				dstVk->wyD720MarkWrite(dstMip, 1, dstSlice, srcDepth);
				performanceMonitor.wyD720WrCopy++;
			}
		}
	}
	const bool l_optCopy = UseG2BOptLayout() && (srcVkObj->m_image != dstVkObj->m_image);
	const VkImageLayout l_srcCopyLayout = l_optCopy ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
	const VkImageLayout l_dstCopyLayout = l_optCopy ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
	if (WyG2BNarrowBarrierEnabled() && srcVkObj->m_image != dstVkObj->m_image)
	{
		// G-2B Round 16 (G11): batch src+dst pre-copy barriers into 1 vkCmdPipelineBarrier, narrow
		// attachment stages per aspect (color vs depth), and use VK_IMAGE_LAYOUT_UNDEFINED for
		// full-mip destination overwrites (avoids UBWC/AFBC decompression on mobile TBDR GPUs).
		VkImageSubresourceRange srcRange{};
		srcRange.aspectMask = region.srcSubresource.aspectMask;
		srcRange.baseMipLevel = region.srcSubresource.mipLevel;
		srcRange.levelCount = 1;
		srcRange.baseArrayLayer = region.srcSubresource.baseArrayLayer;
		srcRange.layerCount = region.srcSubresource.layerCount;
		VkImageSubresourceRange dstRange{};
		dstRange.aspectMask = region.dstSubresource.aspectMask;
		dstRange.baseMipLevel = region.dstSubresource.mipLevel;
		dstRange.levelCount = 1;
		dstRange.baseArrayLayer = region.dstSubresource.baseArrayLayer;
		dstRange.layerCount = region.dstSubresource.layerCount;

		sint32 dstMipW = 0, dstMipH = 0;
		dstVk->GetEffectiveSize(dstMipW, dstMipH, dstMip);
		const sint32 dstMipD = dstVk->Is3DTexture() ? std::max(dst->depth >> dstMip, 1) : 1;
		const bool l_fullDstOverwrite = (effectiveDstX == 0 && effectiveDstY == 0 &&
			effectiveCopyWidth >= dstMipW && effectiveCopyHeight >= dstMipH &&
			(!dstVk->Is3DTexture() || (region.dstOffset.z == 0 && (sint32)region.extent.depth >= dstMipD)));

		const bool srcIsDepth = srcVk->isDepth;
		const bool dstIsDepth = dstVk->isDepth;
		const VkPipelineStageFlags srcAttStg = srcIsDepth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		const VkPipelineStageFlags dstAttStg = dstIsDepth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		const VkAccessFlags srcAttWr = srcIsDepth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		const VkAccessFlags dstAttWr = dstIsDepth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		VkImageMemoryBarrier pre[2]{};
		pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[0].image = srcVkObj->m_image;
		pre[0].subresourceRange = srcRange;
		pre[0].oldLayout = srcVk->GetImageLayout(srcRange);
		pre[0].newLayout = l_srcCopyLayout;
		pre[0].srcAccessMask = srcAttWr | VK_ACCESS_TRANSFER_WRITE_BIT;
		pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

		pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		pre[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre[1].image = dstVkObj->m_image;
		pre[1].subresourceRange = dstRange;
		pre[1].oldLayout = l_fullDstOverwrite ? VK_IMAGE_LAYOUT_UNDEFINED : dstVk->GetImageLayout(dstRange);
		pre[1].newLayout = l_dstCopyLayout;
		pre[1].srcAccessMask = dstAttWr | VK_ACCESS_TRANSFER_WRITE_BIT;
		pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			srcAttStg | dstAttStg | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 2, pre);
		srcVk->SetImageLayout(srcRange, l_srcCopyLayout);
		dstVk->SetImageLayout(dstRange, l_dstCopyLayout);
	}
	else
	{
		// make sure all write operations to the src image have finished
		barrier_image<SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER, SYNC_OP::ANY_TRANSFER>(srcVk, region.srcSubresource, l_srcCopyLayout);
		// make sure all read and write operations to the dst image have finished
		barrier_image<SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER, SYNC_OP::ANY_TRANSFER>(dstVk, region.dstSubresource, l_dstCopyLayout);
	}

	// OE367b: 统计 vkCmdCopyImage 本身的 GPU 耗时（[Q] 中 id=fe000002）
	const sint32 l_wyProbe = wyGpuProbeBegin(0xFE000002u);
	if (l_wyCsA)
		WyPerf_CopyShadowDeferredIssued();
	if (l_wyCsB)
		WyPerf_CopyShadowBDeferredIssued();
	G2B::Copy((uint64_t)(uintptr_t)srcVkObj->m_image, (uint64_t)(uintptr_t)dstVkObj->m_image,
		(uint32_t)srcVkObj->m_format, (uint32_t)dstVkObj->m_format,
		(int32_t)srcVk->width, (int32_t)srcVk->height, (int32_t)dstVk->width, (int32_t)dstVk->height,
		effectiveSrcX, effectiveSrcY, effectiveDstX, effectiveDstY, effectiveCopyWidth, effectiveCopyHeight,
		srcMip, dstMip, srcSlice, dstSlice, "GX2CopySurface");
	vkCmdCopyImage(m_state.currentCommandBuffer, srcVkObj->m_image, l_srcCopyLayout, dstVkObj->m_image, l_dstCopyLayout, 1, &region);
	wyGpuProbeEnd(l_wyProbe);

	// make sure the transfer is finished before the image is read or written
	if (WyG2BNarrowBarrierEnabled() && srcVkObj->m_image != dstVkObj->m_image)
	{
		VkImageSubresourceRange srcRange{};
		srcRange.aspectMask = region.srcSubresource.aspectMask;
		srcRange.baseMipLevel = region.srcSubresource.mipLevel;
		srcRange.levelCount = 1;
		srcRange.baseArrayLayer = region.srcSubresource.baseArrayLayer;
		srcRange.layerCount = region.srcSubresource.layerCount;
		VkImageSubresourceRange dstRange{};
		dstRange.aspectMask = region.dstSubresource.aspectMask;
		dstRange.baseMipLevel = region.dstSubresource.mipLevel;
		dstRange.levelCount = 1;
		dstRange.baseArrayLayer = region.dstSubresource.baseArrayLayer;
		dstRange.layerCount = region.dstSubresource.layerCount;

		const bool srcIsDepth = srcVk->isDepth;
		const bool dstIsDepth = dstVk->isDepth;
		const VkPipelineStageFlags srcAttStg = srcIsDepth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		const VkPipelineStageFlags dstAttStg = dstIsDepth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		const VkAccessFlags srcAttAcc = srcIsDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
		const VkAccessFlags dstAttAcc = dstIsDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

		VkImageMemoryBarrier post[2]{};
		post[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		post[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[0].image = srcVkObj->m_image;
		post[0].subresourceRange = srcRange;
		post[0].oldLayout = l_srcCopyLayout;
		post[0].newLayout = srcVk->GetDefaultLayout();
		post[0].srcAccessMask = 0; // src was only read by TRANSFER_READ
		post[0].dstAccessMask = srcAttAcc | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

		post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		post[1].image = dstVkObj->m_image;
		post[1].subresourceRange = dstRange;
		post[1].oldLayout = l_dstCopyLayout;
		post[1].newLayout = dstVk->GetDefaultLayout();
		post[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		post[1].dstAccessMask = dstAttAcc | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			srcAttStg | dstAttStg | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			0, 0, nullptr, 0, nullptr, 2, post);
		srcVk->SetImageLayout(srcRange, srcVk->GetDefaultLayout());
		dstVk->SetImageLayout(dstRange, dstVk->GetDefaultLayout());
	}
	else
	{
		barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(srcVk, region.srcSubresource, srcVk->GetDefaultLayout());
		barrier_image<SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(dstVk, region.dstSubresource, dstVk->GetDefaultLayout());
	}
	dstVk->m_wyTransferWriteSeq = ++m_state.wyTransferWriteSeq; // R134 T2-3: bump for both narrow and legacy barrier paths
	{
		const uint64 l_cpProfCpyT1 = WyPerf_GetThreadCpuNs();
		if (l_cpProfCpyT0 != kWyCpuNsInvalid && l_cpProfCpyT1 != kWyCpuNsInvalid && l_cpProfCpyT1 >= l_cpProfCpyT0)
			WyCpProfAddCopyClrNs(l_cpProfCpyT1 - l_cpProfCpyT0);
	}
}

LatteTextureReadbackInfo* VulkanRenderer::texture_createReadback(LatteTextureView* textureView, LatteTextureReadbackCreateResult& resultOut)
{
	resultOut = LatteTextureReadbackCreateResult::Unsupported;
	if (!s_wyG2BPendingCopies.empty())
		wyFlushG2BPendingCopies("readback");
	if (WyPerf_ClrBreakProfEnabled())
		WyPerf_ClrProfTouchView(textureView, WYCLR_EV_READBACK, GetCurrentCommandBufferId());
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowTouchExternalView(textureView, true, WyCopyShadowExtResource, GetCurrentCommandBufferId());
	auto* result = new LatteTextureReadbackInfoVk(m_logicalDevice, textureView);
	const uint32 linearImageSize = result->GetImageSize();
	const uint32 transferSize = result->GetTransferSize();
	if (linearImageSize == 0 || transferSize == 0)
	{
		delete result;
		return nullptr;
	}
	if ((uint64)transferSize + 256ull > (uint64)TEXTURE_READBACK_SIZE)
	{
		static std::atomic<uint32> s_wyReadbackOversizeLog{ 0 };
		const uint32 n = s_wyReadbackOversizeLog.fetch_add(1, std::memory_order_relaxed);
		if (n < 8 || (n % 500) == 0)
			cemuLog_log(LogType::Force, "Vulkan readback buffer too small: requested {} bytes (guest {}), capacity {} (log #{})", transferSize, linearImageSize, (uint32)TEXTURE_READBACK_SIZE, n);
		resultOut = LatteTextureReadbackCreateResult::Oversized;
		delete result;
		return nullptr;
	}

	// Allocate a non-overlapping ring slot. Do not reuse bytes belonging to an in-flight or
	// not-yet-consumed readback: the previous wrap logic only reset the write index and could
	// overwrite an earlier large readback's buffer while it was still pending on the GPU/CPU.
	const uint32 uploadAlignment = 256; // todo - use Vk optimalBufferCopyOffsetAlignment
	uint32 uploadBufferOffset = UINT32_MAX;
	{
		std::lock_guard<std::mutex> l_readbackLock(m_textureReadbackMutex);
		uint32 candidate = (m_textureReadbackBufferWriteIndex + uploadAlignment - 1) & ~(uploadAlignment - 1);
		auto tryCandidate = [&](uint32 startOffset, uint32& chosen) -> bool
		{
			const uint64 aligned = ((uint64)startOffset + uploadAlignment - 1ull) & ~((uint64)uploadAlignment - 1ull);
			if (aligned + (uint64)transferSize + 256ull > (uint64)TEXTURE_READBACK_SIZE)
				return false;
			const uint64 end = aligned + transferSize;
			for (const auto& a : m_textureReadbackActive)
			{
				const uint64 aEnd = (uint64)a.offset + a.size;
				if (aligned < aEnd && ((uint64)a.offset < end))
					return false;
			}
			chosen = (uint32)aligned;
			return true;
		};
		if (!tryCandidate(candidate, uploadBufferOffset))
		{
			uploadBufferOffset = UINT32_MAX;
			std::vector<TextureReadbackAllocation> l_sorted = m_textureReadbackActive;
			std::sort(l_sorted.begin(), l_sorted.end(), [](const TextureReadbackAllocation& a, const TextureReadbackAllocation& b) { return a.offset < b.offset; });
			uint32 probe = 0;
			for (const auto& a : l_sorted)
			{
				const uint32 aligned = (probe + uploadAlignment - 1) & ~(uploadAlignment - 1);
				if ((uint64)aligned + (uint64)transferSize + 256ull <= (uint64)a.offset)
				{
					uploadBufferOffset = aligned;
					break;
				}
				probe = std::max(probe, a.offset + a.size);
			}
			if (uploadBufferOffset == UINT32_MAX)
			{
				const uint32 aligned = (probe + uploadAlignment - 1) & ~(uploadAlignment - 1);
				if ((uint64)aligned + (uint64)transferSize + 256ull <= (uint64)TEXTURE_READBACK_SIZE)
					uploadBufferOffset = aligned;
			}
		}
		if (uploadBufferOffset == UINT32_MAX)
		{
			resultOut = LatteTextureReadbackCreateResult::Busy;
			static std::atomic<uint32> s_wyReadbackBusyLog{ 0 };
			const uint32 n = s_wyReadbackBusyLog.fetch_add(1, std::memory_order_relaxed);
			if (n < 8 || (n % 500) == 0)
				cemuLog_log(LogType::Force, "Vulkan readback ring exhausted: requested {} bytes with {} active ranges (log #{})", transferSize, (uint32)m_textureReadbackActive.size(), n);
			delete result;
			return nullptr;
		}
		m_textureReadbackActive.push_back({ uploadBufferOffset, transferSize });
		m_textureReadbackBufferWriteIndex = uploadBufferOffset + transferSize;
	}

	result->SetBuffer(m_textureReadbackBuffer, m_textureReadbackBufferPtr, uploadBufferOffset);
	{
		auto* l_tv = static_cast<LatteTextureVk*>(textureView->baseTexture);
		auto* l_viewObj = static_cast<LatteTextureViewVk*>(textureView)->GetIdentityView();
		G2B::Readback(LatteGPUState.frameCounter, GetCurrentCommandBufferId(),
			(uint64_t)(uintptr_t)l_tv->GetImageObj()->m_image, l_viewObj ? (uint64_t)(uintptr_t)l_viewObj->m_textureImageView : 0,
			(uint32_t)l_tv->width, (uint32_t)l_tv->height, (uint32_t)l_tv->GetFormat(), uploadBufferOffset);
	}

	resultOut = LatteTextureReadbackCreateResult::Success;
	return result;
}

void VulkanRenderer::texture_releaseReadbackBuffer(uint32 offset)
{
	std::lock_guard<std::mutex> l_readbackLock(m_textureReadbackMutex);
	for (size_t i = 0; i < m_textureReadbackActive.size(); ++i)
	{
		if (m_textureReadbackActive[i].offset == offset)
		{
			m_textureReadbackActive[i] = m_textureReadbackActive.back();
			m_textureReadbackActive.pop_back();
			return;
		}
	}
}

uint32 s_vkCurrentUniqueId = 0;

uint64 VulkanRenderer::GenUniqueId()
{
	s_vkCurrentUniqueId++;
	return s_vkCurrentUniqueId;
}

void VulkanRenderer::streamout_setupXfbBuffer(uint32 bufferIndex, sint32 ringBufferOffset, uint32 rangeAddr, uint32 rangeSize)
{
	if (!m_wyPendingStreamoutCopies.empty() && ringBufferOffset >= 0 && rangeSize > 0)
		wyFlushStreamoutIfSrcOverlaps((uint32)ringBufferOffset, rangeSize);
	VkDeviceSize tfBufferOffset = ringBufferOffset;
	m_streamoutState.buffer[bufferIndex].enabled = true;
	m_streamoutState.buffer[bufferIndex].ringBufferOffset = ringBufferOffset;
}

void VulkanRenderer::streamout_begin()
{
}

void VulkanRenderer::streamout_rendererFinishDrawcall()
{
	m_streamoutState.buffer[0].enabled = false;
	m_streamoutState.buffer[1].enabled = false;
	m_streamoutState.buffer[2].enabled = false;
	m_streamoutState.buffer[3].enabled = false;
}

void VulkanRenderer::buffer_bindVertexBuffers(std::span<BindBufferParam> bindings)
{
	const bool l_wyProfOn = WyCpProfIsActive();
	const uint64 l_wyProfT0 = l_wyProfOn ? PPCTimer_getRawTsc() : 0;
	struct WyBindVbProfGuard
	{
		uint64 t0;
		bool on;
		~WyBindVbProfGuard()
		{
			if (!on) return;
			const uint64 t1 = PPCTimer_getRawTsc();
			if (t1 >= t0)
				WyCpProfAddBindVbNs(t1 - t0);
		}
	} l_wyProfGuard{ l_wyProfT0, l_wyProfOn };
	const bool l_c1stats = WyCmdStatsEnabled();
	if (l_c1stats)
		performanceMonitor.c1VbBindCalls.fetch_add(1, std::memory_order_relaxed);
	cemu_assert_debug(!m_useHostMemoryForCache);
	if (!m_wyPendingStreamoutCopies.empty())
	{
		for (const auto& b : bindings)
		{
			if (b.bindSize > 0)
				wyFlushStreamoutIfDstOverlaps(b.bindOffset, b.bindSize);
			if (m_wyPendingStreamoutCopies.empty())
				break;
		}
	}
	const bool l_prof = WyPerf_DrawProfEnabled();
	const uint64 l_profT0 = l_prof ? PPCTimer_getRawTsc() : 0;
	uint64 l_profResNs = 0, l_profAsmNs = 0, l_profSpillNs = 0, l_profShadowNs = 0, l_profVkNs = 0;
	uint32 l_profResOk = 0, l_profResMiss = 0, l_profAsmOk = 0, l_profAsmMiss = 0, l_profSpill = 0, l_profNoRing = 0;
	uint32 l_profOwnerHit = 0, l_profExactHit = 0, l_profChanged = 0, l_profDedup = 0, l_profRuns = 0;
	uint64 l_profOwnerUnits = 0, l_profRecScan = 0;
	uint32 l_profPrevIndex = 0;
	bool l_profHasPrev = false;
	// G-2B Round 6: batch consecutive changed vertex buffer bindings into single vkCmdBindVertexBuffers calls,
	// bypass ring resolve/assemble/spill in O(1) for pure-mirror ranges, and hit direct-mapped L1 resolve cache.
	const bool l_fastMirrorBypass = m_wyRingActive && !m_wyRingAlias && WyPerf_VtxSnapFastEnabled() && WyPerf_VtxSnapMirrorSkipEnabled();
	const bool l_useVtxL1 = m_wyRingActive && !m_wyRingAlias && WyPerf_VtxSnapFastEnabled() && !l_prof;
	const uint32 l_curRecCount = (uint32)m_wyRingRecs.size();
	struct PendingVbBind { uint32 index; VkBuffer buffer; VkDeviceSize offset; };
	PendingVbBind l_pendingBinds[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS];
	uint32 l_pendingBindCount = 0;
	for (auto& binding : bindings)
	{
		if (l_c1stats)
		{
			performanceMonitor.c1VbBindings.fetch_add(1, std::memory_order_relaxed);
			performanceMonitor.c1VbBindBytes.fetch_add(binding.bindSize, std::memory_order_relaxed);
		}
		// OE349o66: bind the ring slot when only the ring holds the newest bytes
		VkBuffer useBuffer = m_bufferCache;
		uint32 useOffset = binding.bindOffset;
		bool fromMirror = true;
		uint32 l_boundRecId = 0;
		if (m_wyRingActive)
		{
			bool l_l1Hit = false;
			WyRingVtxResolveL1Entry* l_l1Entry = nullptr;
			if (l_useVtxL1 && binding.bindSize != 0)
			{
				const uint32 l_l1Idx = ((binding.bindOffset >> 6) ^ (binding.bindSize >> 4) ^ (binding.bindOffset >> 15)) & (kWyRingVtxResolveL1Size - 1u);
				l_l1Entry = &m_wyRingVtxResolveL1[l_l1Idx];
				if (l_l1Entry->gen == m_wyRingGen && l_l1Entry->invSeq == m_wyRingInvalidateSeq &&
					l_l1Entry->cacheOff == binding.bindOffset && l_l1Entry->size == binding.bindSize)
				{
					bool l_backingAlive = false;
					if (l_l1Entry->snapSlot < kWyRingVtxSnapCount)
					{
						const WyRingVertexSnap& l_s = m_wyRingVtxSnaps[l_l1Entry->snapSlot];
						l_backingAlive = (l_s.gen == m_wyRingGen && l_s.invSeq == m_wyRingInvalidateSeq &&
							l_s.cacheOff == binding.bindOffset && l_s.size == binding.bindSize &&
							l_s.directHitBlocked == 0 && l_s.ringOff == l_l1Entry->ringOff);
					}
					else if (l_l1Entry->recId != 0 && l_l1Entry->recId <= l_curRecCount)
					{
						const WyRingRec& l_r = m_wyRingRecs[l_l1Entry->recId - 1];
						l_backingAlive = (l_r.len != 0 && l_r.gen == m_wyRingGen);
					}
					else
					{
						l_backingAlive = (l_l1Entry->dropSeq == m_wyRingDropSeq);
					}
					if (l_backingAlive &&
						(l_l1Entry->validatedRecCount == l_curRecCount ||
						!wyRingRangeOverlapsLiveRecord(binding.bindOffset, binding.bindSize, l_l1Entry->validatedRecCount)))
					{
						l_l1Entry->validatedRecCount = l_curRecCount;
						useBuffer = m_wyRing;
						useOffset = l_l1Entry->ringOff;
						fromMirror = false;
						l_boundRecId = l_l1Entry->recId;
						l_l1Hit = true;
					}
					else
					{
						l_l1Entry->gen = 0xFFFFFFFFu;
					}
				}
			}
			if (l_l1Hit)
			{
				// Fast O(1) L1 ring resolve hit (no wyRingOwner scan, no exact map, no VtxSnapMap).
			}
			else if (l_fastMirrorBypass && !wyRingHasAnyLiveRecord(binding.bindOffset, binding.bindSize))
			{
				// Pure mirror: no live current-gen ring record touches any 4KB page in this range.
				useBuffer = m_bufferCache;
				useOffset = binding.bindOffset;
				fromMirror = true;
			}
			else
			{
			uint32 ringOff = 0;
			WyRingFindDbg l_fdbg{};
			const uint64 l_resT0 = l_prof ? PPCTimer_getRawTsc() : 0;
			const bool l_resOk = wyRingResolve(binding.bindOffset, binding.bindSize, useBuffer, ringOff, l_prof ? &l_fdbg : nullptr, &l_boundRecId);
			if (l_prof)
			{
				l_profResNs += PPCTimer_getRawTsc() - l_resT0;
				l_profOwnerUnits += l_fdbg.ownerUnits;
				l_profRecScan += l_fdbg.recScan;
				if (l_fdbg.path == 1)
					l_profOwnerHit++;
				else if (l_fdbg.path == 2)
					l_profExactHit++;
			}
			if (l_resOk)
			{
				if (l_prof)
					l_profResOk++;
				useOffset = ringOff;
				fromMirror = false;
				if (l_l1Entry && useBuffer == m_wyRing)
				{
					l_l1Entry->cacheOff = binding.bindOffset;
					l_l1Entry->size = binding.bindSize;
					l_l1Entry->ringOff = ringOff;
					l_l1Entry->gen = m_wyRingGen;
					l_l1Entry->invSeq = m_wyRingInvalidateSeq;
					l_l1Entry->dropSeq = m_wyRingDropSeq;
					l_l1Entry->validatedRecCount = (uint32)m_wyRingRecs.size();
					l_l1Entry->recId = l_boundRecId;
					l_l1Entry->snapSlot = 0xFFFFFFFFu;
				}
			}
			else
			{
				if (l_prof)
					l_profResMiss++;
				// OE375c: bindings that span multiple CPU upload records can be assembled into an immutable
				// ring snapshot on the CPU without ending the render pass. Only do this when every byte is
				// provably owned by a current-generation ring record; otherwise keep the conservative spill.
				uint32 l_snapOff = 0;
				uint32 l_asmSnapSlot = 0xFFFFFFFFu;
				const uint64 l_asmT0 = l_prof ? PPCTimer_getRawTsc() : 0;
				const bool l_asmOk = wyRingAssembleVertexRange(binding.bindOffset, binding.bindSize, l_snapOff, true, 0, &l_asmSnapSlot);
				if (l_prof)
					l_profAsmNs += PPCTimer_getRawTsc() - l_asmT0;
				if (l_asmOk)
				{
					if (l_prof)
						l_profAsmOk++;
					useBuffer = m_wyRing;
					useOffset = l_snapOff;
					fromMirror = false;
					if (l_l1Entry)
					{
						l_l1Entry->cacheOff = binding.bindOffset;
						l_l1Entry->size = binding.bindSize;
						l_l1Entry->ringOff = l_snapOff;
						l_l1Entry->gen = m_wyRingGen;
						l_l1Entry->invSeq = m_wyRingInvalidateSeq;
						l_l1Entry->dropSeq = m_wyRingDropSeq;
						l_l1Entry->validatedRecCount = (uint32)m_wyRingRecs.size();
						l_l1Entry->recId = 0;
						l_l1Entry->snapSlot = l_asmSnapSlot;
					}
				}
				else
				{
					if (l_prof)
					{
						l_profAsmMiss++;
						l_profSpill++;
					}
					// descriptors/binds that cannot read the ring get the ring ranges spilled back
					const uint64 l_spillT0 = l_prof ? PPCTimer_getRawTsc() : 0;
					wyRingSpillIfNeeded(binding.bindOffset, binding.bindSize, 0); // site0: vertex bind range resolve failed
					if (l_prof)
						l_profSpillNs += PPCTimer_getRawTsc() - l_spillT0;
					useBuffer = m_bufferCache;
					useOffset = binding.bindOffset;
				}
			}
			}
		}
		else if (l_prof)
		{
			l_profNoRing++;
		}
		// AndWellU/OE375: shadow the live binding and its original cache range. A later orphaned
		// rebind must re-resolve the cache range against the current ring generation; replaying a
		// previously resolved ring offset could read overwritten bytes after region rotation.
		const uint64 l_shadowT0 = l_prof ? PPCTimer_getRawTsc() : 0;
		m_state.wyVertexBoundValid[binding.index] = true;
		m_state.wyVertexBoundCacheOffset[binding.index] = binding.bindOffset;
		m_state.wyVertexBoundCacheSize[binding.index] = binding.bindSize;
		m_state.wyVertexBoundOffset[binding.index] = useOffset;
		m_state.wyVertexBoundBuffer[binding.index] = useBuffer;
		m_state.wyVertexBoundRingGen[binding.index] = m_wyRingGen;
		m_state.wyVertexBoundFromMirror[binding.index] = fromMirror ? 1 : 0;
		m_state.wyVertexBoundGuestAddr[binding.index] = binding.guestAddress;
		m_state.wyVertexBoundStride[binding.index] = binding.stride;
		m_state.wyVertexBoundRingRecId[binding.index] = l_boundRecId;
		if (l_prof)
			l_profShadowNs += PPCTimer_getRawTsc() - l_shadowT0;
		if (m_state.currentVertexBinding[binding.index].offset == useOffset && m_state.currentVertexBinding[binding.index].buffer == useBuffer)
		{
			if (l_prof)
				l_profDedup++;
			continue;
		}
		if (l_prof)
		{
			l_profChanged++;
			if (!l_profHasPrev || (uint32)binding.index != l_profPrevIndex + 1)
				l_profRuns++;
			l_profPrevIndex = binding.index;
			l_profHasPrev = true;
		}
		m_state.currentVertexBinding[binding.index].offset = useOffset;
		m_state.currentVertexBinding[binding.index].buffer = useBuffer;
		l_pendingBinds[l_pendingBindCount++] = { binding.index, useBuffer, (VkDeviceSize)useOffset };
	}
	if (l_pendingBindCount > 0)
	{
		const uint64 l_vkT0 = l_prof ? PPCTimer_getRawTsc() : 0;
		if (l_pendingBindCount == 1)
		{
			vkCmdBindVertexBuffers(m_state.currentCommandBuffer, l_pendingBinds[0].index, 1, &l_pendingBinds[0].buffer, &l_pendingBinds[0].offset);
		}
		else
		{
			// Insertion-sort by binding index (tiny N <= 16) so contiguous runs batch cleanly
			for (uint32 i = 1; i < l_pendingBindCount; ++i)
			{
				PendingVbBind key = l_pendingBinds[i];
				uint32 j = i;
				while (j > 0 && l_pendingBinds[j - 1].index > key.index)
				{
					l_pendingBinds[j] = l_pendingBinds[j - 1];
					--j;
				}
				l_pendingBinds[j] = key;
			}
			VkBuffer runBufs[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS];
			VkDeviceSize runOffs[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS];
			uint32 i = 0;
			while (i < l_pendingBindCount)
			{
				const uint32 startIdx = l_pendingBinds[i].index;
				uint32 runLen = 0;
				while (i < l_pendingBindCount && l_pendingBinds[i].index == startIdx + runLen)
				{
					runBufs[runLen] = l_pendingBinds[i].buffer;
					runOffs[runLen] = l_pendingBinds[i].offset;
					++runLen;
					++i;
				}
				vkCmdBindVertexBuffers(m_state.currentCommandBuffer, startIdx, runLen, runBufs, runOffs);
			}
		}
		if (l_prof)
			l_profVkNs += PPCTimer_getRawTsc() - l_vkT0;
	}
	if (l_prof)
	{
		const uint32 l_n = (uint32)bindings.size();
		performanceMonitor.wyVbCallNs += PPCTimer_getRawTsc() - l_profT0;
		performanceMonitor.wyVbCallN++;
		performanceMonitor.wyVbBindN += l_n;
		performanceMonitor.wyVbHist[l_n >= 4 ? 4 : l_n]++;
		performanceMonitor.wyVbChangedN += l_profChanged;
		performanceMonitor.wyVbDedupN += l_profDedup;
		performanceMonitor.wyVbRunsN += l_profRuns;
		performanceMonitor.wyVbNoRingN += l_profNoRing;
		performanceMonitor.wyVbResolveOkN += l_profResOk;
		performanceMonitor.wyVbResolveMissN += l_profResMiss;
		performanceMonitor.wyVbAssembleOkN += l_profAsmOk;
		performanceMonitor.wyVbAssembleMissN += l_profAsmMiss;
		performanceMonitor.wyVbSpillN += l_profSpill;
		performanceMonitor.wyVbResolveNs += l_profResNs;
		performanceMonitor.wyVbAssembleNs += l_profAsmNs;
		performanceMonitor.wyVbSpillNs += l_profSpillNs;
		performanceMonitor.wyVbShadowNs += l_profShadowNs;
		performanceMonitor.wyVbVkBindNs += l_profVkNs;
		performanceMonitor.wyVbResOwnerHit += l_profOwnerHit;
		performanceMonitor.wyVbResExactHit += l_profExactHit;
		performanceMonitor.wyVbResOwnerUnits += l_profOwnerUnits;
		performanceMonitor.wyVbResRecScan += l_profRecScan;
	}
}

// VtxDirty: prove the previously recorded vertex binding is still live in the current command
// buffer and backed by one current-generation ring record covering the whole fixedBufferSize range.
bool VulkanRenderer::buffer_wyVertexBindingStillValid(uint32 index, uint32 cacheOffset, uint32 fixedBufferSize, uint32 guestAddress, uint32 stride)
{
	if (!m_wyRingActive || m_wyRingOwner.empty() || m_wyRingRecs.empty())
		return false;
	if (index >= Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS || fixedBufferSize == 0)
		return false;
	const bool l_stats = WyCmdStatsEnabled();
	WyVtxDirtyPolicy::BindingProof in{};
	in.ringActive = m_wyRingActive;
	in.shadowValid = m_state.wyVertexBoundValid[index];
	in.shadowFromMirror = m_state.wyVertexBoundFromMirror[index] != 0;
	const auto& cur = m_state.currentVertexBinding[index];
	in.shadowBufferIsRing = (m_state.wyVertexBoundBuffer[index] == m_wyRing) &&
		(cur.buffer == m_state.wyVertexBoundBuffer[index]) &&
		(cur.offset == m_state.wyVertexBoundOffset[index]);
	in.bindGenEqual = (m_state.wyVertexBindGen == m_state.wyBindGeneration);
	in.ringGenEqual = (m_state.wyVertexBoundRingGen[index] == m_wyRingGen);
	in.shadowGuestAddress = m_state.wyVertexBoundGuestAddr[index];
	in.guestAddress = guestAddress;
	in.shadowStride = m_state.wyVertexBoundStride[index];
	in.stride = stride;
	in.shadowCacheOffset = m_state.wyVertexBoundCacheOffset[index];
	in.cacheOffset = cacheOffset;
	in.shadowCacheSize = m_state.wyVertexBoundCacheSize[index];
	in.fixedBufferSize = fixedBufferSize;
	in.shadowRingOffset = m_state.wyVertexBoundOffset[index];
	in.shadowRecId = m_state.wyVertexBoundRingRecId[index];
	in.recCount = (uint32)m_wyRingRecs.size();
	if (in.shadowRecId > 0 && in.shadowRecId <= m_wyRingRecs.size())
	{
		const WyRingRec& rec = m_wyRingRecs[in.shadowRecId - 1];
		in.recGeneration = rec.gen;
		in.recCacheOffset = rec.cacheOff;
		in.recLength = rec.len;
		in.recRingOffset = rec.ringOff;
	}
	in.currentRingGeneration = m_wyRingGen;
	in.ringCacheSize = m_wyRingCacheSize;
	in.owner = m_wyRingOwner.data();
	in.ownerUnitCount = m_wyRingOwner.size();
	in.maxOwnerUnits = 1024;
	uint32 ownerUnits = 0;
	const auto result = WyVtxDirtyPolicy::CheckBinding(in, &ownerUnits);
	if (l_stats && ownerUnits)
		performanceMonitor.vtxFastOwnerUnits.fetch_add(ownerUnits, std::memory_order_relaxed);
	if (result == WyVtxDirtyPolicy::BindingCheck::Ok)
		return true;
	if (l_stats)
	{
		if (result == WyVtxDirtyPolicy::BindingCheck::OwnerSpanReject)
		{
			performanceMonitor.vtxFastOwnerSpanReject.fetch_add(1, std::memory_order_relaxed);
			performanceMonitor.vtxFastOwnerSpanRejectBytes.fetch_add(fixedBufferSize, std::memory_order_relaxed);
		}
		else
		{
			performanceMonitor.vtxFastRingReject.fetch_add(1, std::memory_order_relaxed);
		}
	}
	return false;
}

// OE375: called before draw_setRenderPass(). If a command buffer reset/submit orphaned the recorded
// vertex binds (or a ring region rotation changed the generation), re-resolve every shadowed cache
// range now; wyRingSpillIfNeeded may end an open pass and therefore must not run after setRenderPass.
void VulkanRenderer::buffer_wyPrepareOrphanedRebind()
{
	if (m_useHostMemoryForCache)
		return;
	bool needResolve = (m_state.wyVertexBindGen != m_state.wyBindGeneration);
	if (!needResolve && m_wyRingActive)
	{
		for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS; i++)
		{
			if (!m_state.wyVertexBoundValid[i] || m_state.wyVertexBoundFromMirror[i])
				continue;
			if (m_state.wyVertexBoundRingGen[i] != m_wyRingGen)
			{
				needResolve = true;
				m_state.wyVertexBindGen = ~m_state.wyBindGeneration; // force rebind of all shadowed binds
				break;
			}
		}
	}
	if (!needResolve)
		return;
	const bool l_fastMirrorBypass = m_wyRingActive && !m_wyRingAlias && WyPerf_VtxSnapFastEnabled() && WyPerf_VtxSnapMirrorSkipEnabled();
	for (uint32 i = 0; i < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS; i++)
	{
		if (!m_state.wyVertexBoundValid[i])
			continue;
		const uint32 cacheOff = m_state.wyVertexBoundCacheOffset[i];
		const uint32 cacheSize = m_state.wyVertexBoundCacheSize[i];
		VkBuffer useBuffer = m_bufferCache;
		uint32 useOffset = cacheOff;
		bool fromMirror = true;
		uint32 l_rebindRecId = 0;
		if (m_wyRingActive && !(l_fastMirrorBypass && !wyRingHasAnyLiveRecord(cacheOff, cacheSize)))
		{
			uint32 ringOff = 0;
			if (wyRingResolve(cacheOff, cacheSize, useBuffer, ringOff, nullptr, &l_rebindRecId))
			{
				useOffset = ringOff;
				fromMirror = false;
			}
			else
			{
				uint32 l_snapOff = 0;
				if (wyRingAssembleVertexRange(cacheOff, cacheSize, l_snapOff, true, 1))
				{
					useBuffer = m_wyRing;
					useOffset = l_snapOff;
					fromMirror = false;
				}
				else
				{
					wyRingSpillIfNeeded(cacheOff, cacheSize, 1); // site1: orphaned vertex rebind resolve failed
					useBuffer = m_bufferCache;
					useOffset = cacheOff;
				}
			}
		}
		m_state.wyVertexBoundBuffer[i] = useBuffer;
		m_state.wyVertexBoundOffset[i] = useOffset;
		m_state.wyVertexBoundRingGen[i] = m_wyRingGen;
		m_state.wyVertexBoundFromMirror[i] = fromMirror ? 1 : 0;
		m_state.wyVertexBoundRingRecId[i] = l_rebindRecId;
	}
}

// AndWellU: if a command buffer submit happened between the vertex/index binds and the draw,
// the draw would otherwise execute in a fresh command buffer with no vertex/index buffer
// bound (undefined behavior; Adreno silently rasterizes nothing). Re-record the shadowed
// bindings into the current command buffer. buffer_wyPrepareOrphanedRebind() must already have
// refreshed ring-resolved offsets before setRenderPass.
void VulkanRenderer::buffer_wyRebindIfOrphaned()
{
	if (m_useHostMemoryForCache)
		return; // host-memory path reads vertex data via descriptors, not bound buffers
	if (m_state.wyVertexBindGen != m_state.wyBindGeneration)
	{
		VkBuffer runBufs[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS];
		VkDeviceSize runOffs[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS];
		uint32 i = 0;
		while (i < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS)
		{
			if (!m_state.wyVertexBoundValid[i])
			{
				++i;
				continue;
			}
			const uint32 startIdx = i;
			uint32 runLen = 0;
			while (i < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS && m_state.wyVertexBoundValid[i])
			{
				VkBuffer buffer = (m_state.wyVertexBoundBuffer[i] != VK_NULL_HANDLE) ? m_state.wyVertexBoundBuffer[i] : m_bufferCache;
				runBufs[runLen] = buffer;
				runOffs[runLen] = m_state.wyVertexBoundOffset[i];
				m_state.currentVertexBinding[i].offset = m_state.wyVertexBoundOffset[i];
				m_state.currentVertexBinding[i].buffer = buffer;
				++runLen;
				++i;
			}
			vkCmdBindVertexBuffers(m_state.currentCommandBuffer, startIdx, runLen, runBufs, runOffs);
		}
		m_state.wyVertexBindGen = m_state.wyBindGeneration;
	}
	if (m_state.wyIndexBindValid && m_state.wyIndexBindGen != m_state.wyBindGeneration)
	{
		vkCmdBindIndexBuffer(m_state.currentCommandBuffer, m_state.wyIndexBoundBuffer, m_state.wyIndexBoundOffset, m_state.wyIndexBoundType);
		m_state.activeIndexType = (m_state.wyIndexBoundType == VK_INDEX_TYPE_UINT16) ? INDEX_TYPE::U16 : INDEX_TYPE::U32;
		m_state.activeIndexBufferOffset = m_state.wyIndexBoundOffset;
		m_state.activeIndexBufferIndex = m_state.wyIndexBoundBufferIndex;
		m_state.wyIndexBindGen = m_state.wyBindGeneration;
	}
}

void VulkanRenderer::buffer_bindVertexStrideWorkaroundBuffer(VkBuffer fixedBuffer, uint32 offset, uint32 bufferIndex, uint32 size)
{
	cemu_assert_debug(bufferIndex < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS);
	m_state.currentVertexBinding[bufferIndex].offset = 0xFFFFFFFF;
	VkBuffer attrBuffer = fixedBuffer;
	VkDeviceSize attrOffset = offset;
	vkCmdBindVertexBuffers(m_state.currentCommandBuffer, bufferIndex, 1, &attrBuffer, &attrOffset);
}

std::pair<VkBuffer, uint32> VulkanRenderer::buffer_genStrideWorkaroundVertexBuffer(MPTR buffer, uint32 size, uint32 oldStride)
{
	cemu_assert_debug(oldStride % 4 != 0);

	std::span<uint8> old_buffer{memory_getPointerFromPhysicalOffset(buffer), size};

	//new stride is the nearest multiple of 4
	uint32 newStride = oldStride + (4-(oldStride % 4));
	uint32 newSize = size / oldStride * newStride;

	auto new_buffer_alloc = memoryManager->getMetalStrideWorkaroundAllocator().AllocateBufferMemory(newSize, 128);

	std::span<uint8> new_buffer{new_buffer_alloc.memPtr, new_buffer_alloc.size};

	for(size_t elem = 0; elem < size / oldStride; elem++)
	{
		memcpy(&new_buffer[elem * newStride], &old_buffer[elem * oldStride], oldStride);
	}
	return {new_buffer_alloc.vkBuffer, new_buffer_alloc.bufferOffset};
}

void VulkanRenderer::buffer_bindUniformBuffer(LatteConst::ShaderType shaderType, uint32 bufferIndex, uint32 offset, uint32 size)
{
	cemu_assert_debug(!m_useHostMemoryForCache);
	if (!m_wyPendingStreamoutCopies.empty() && size > 0)
		wyFlushStreamoutIfDstOverlaps(offset, size);
	// OE349o67b: the uniform descriptor bakes the ring buffer in when the ring is active, but the
	// dynamic offset is resolved live at draw time (draw_prepareDynamicOffsetsForDescriptorSet) so
	// a bind that persists across draws always serves the newest bytes, like the mirror did.
	// Here we only record the cache offset and size of the binding.
	cemu_assert_debug(bufferIndex < 16);
	switch (shaderType)
	{
	case LatteConst::ShaderType::Vertex:
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX].uniformBufferOffset[bufferIndex] = offset;
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX].uniformBufferSize[bufferIndex] = size; // OE349o67b
		break;
	case LatteConst::ShaderType::Geometry:
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY].uniformBufferOffset[bufferIndex] = offset;
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY].uniformBufferSize[bufferIndex] = size; // OE349o67b
		break;
	case LatteConst::ShaderType::Pixel:
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT].uniformBufferOffset[bufferIndex] = offset;
		dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT].uniformBufferSize[bufferIndex] = size; // OE349o67b
		break;
	default:
		cemu_assert_debug(false);
	}
}

void VulkanRenderer::bufferCache_init(const sint32 bufferSize)
{
	m_importedMemBaseAddress = 0x10000000;
	size_t hostAllocationSize = 0x40000000ull;
	// todo - get size of allocation
	/*
	bool configUseHostMemory = false; // todo - replace this with a config option
	m_useHostMemoryForCache = false;
	if (m_featureControl.deviceExtensions.external_memory_host && configUseHostMemory)
	{
		m_useHostMemoryForCache = memoryManager->CreateBufferFromHostMemory(memory_getPointerFromVirtualOffset(m_importedMemBaseAddress), hostAllocationSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, m_importedMem, m_importedMemMemory);
		if (!m_useHostMemoryForCache)
		{
			cemuLog_log(LogType::Force, "Unable to import host memory to Vulkan buffer. Use default cache system instead");
		}
	}
	*/
	char l_bcHost[PROP_VALUE_MAX] = { 0 }; // OE349o68b
	// Default ON on Android (opt-out via debug.andwellu.bchost=0): bypasses the broken m_wyRing
	// indirection (which caused 360-deg vertex corruption on Mali-G925) and eliminates ~48/f
	// mid-pass bufferCache_upload render-pass breaks, achieving ~21 ms/f (61-66% GPU) with 360-deg
	// clean visuals (ag_t10). Caveat: no per-range in-flight lock across frames; monitor for
	// flicker in future scenes and keep debug.andwellu.bchost=0 available as a fallback.
#if defined(__ANDROID__)
	// §95: Default OFF on Android (opt-in via debug.andwellu.bchost=1).
	// Unsynchronized host-visible bufferCache writes race with in-flight GPU draws on Mali-G925,
	// causing exploding triangles / vertical curtain artifacts during 360-degree camera rotation
	// (wy_rot.mp4, wy_verify_360.mp4 vs spotless wy_bchost0.mp4).
	m_bchost = (__system_property_get("debug.andwellu.bchost", l_bcHost) > 0 && l_bcHost[0] == '1');
#else
	m_bchost = (__system_property_get("debug.andwellu.bchost", l_bcHost) > 0 && l_bcHost[0] == '1');
#endif
	if(!m_useHostMemoryForCache)
	{
		bool l_created = false;
		if (m_bchost)
			l_created = memoryManager->CreateBuffer(bufferSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, m_bufferCache, m_bufferCacheMemory);
		if (!l_created)
		{
			if (m_bchost)
				cemuLog_log(LogType::Force, "OE349o68b: host-visible cache alloc failed, falling back to device-local + ring");
			m_bchost = false;
			VkBufferUsageFlags bcUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
#if defined(__ANDROID__)
			{
				char l_rs[PROP_VALUE_MAX] = { 0 };
				if (__system_property_get("debug.andwellu.ringscatter", l_rs) > 0 && l_rs[0] == '1')
					bcUsage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
			}
#endif
			memoryManager->CreateBuffer(bufferSize, bcUsage, 0, m_bufferCache, m_bufferCacheMemory);
		}
		else
		{
			void* mapped = nullptr;
			if (vkMapMemory(GetLogicalDevice(), m_bufferCacheMemory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || mapped == nullptr)
			{
				cemuLog_log(LogType::Force, "OE349o68b: cache map failed, falling back to device-local + ring");
				m_bchost = false;
			}
			else
			{
				m_bchPtr = (uint8*)mapped;
				m_bchSize = (uint32)bufferSize;
				m_bchPageCount = (uint32)(bufferSize / kWyRingPageSize); // OE349fix2-diag
				m_bchPageFrame = new uint16[m_bchPageCount]{};
				cemuLog_log(LogType::Force, "OE349o68b: host-visible bufferCache ON (%u MB, no upload copies, no ring)", (uint32)(bufferSize / (1024 * 1024)));
			}
		}
	}
	if (!m_bchost)
		wyRingInit(bufferSize); // OE349o66
	wyCpuShadowInit((uint32)bufferSize); // OE401
}

// OE349o66
void VulkanRenderer::wyRingInit(sint32 bufferSize)
{
	char propVal[PROP_VALUE_MAX] = { 0 };
	// Host-visible upload ring is opt-in on Android (debug.andwellu.bcring=1) until the
	// deterministic vertex-binding corruption observed on Mali-G925 during 360-degree rotation
	// (ag_t2..ag_t8 vs spotless ag_t1/ag_t9 with bcring=0) is root-caused and fixed.
	if (!(__system_property_get("debug.andwellu.bcring", propVal) > 0 && propVal[0] == '1'))
		return;
	if (bufferSize <= 0 || m_bufferCache == VK_NULL_HANDLE)
		return;
	// OE349o68: alias mode gives the ring the full cache extent, so an upload lands at its own cache
	// offset and neither fill nor spill has anything to reconcile. debug.andwellu.bcalias=1
	char l_aliasVal[PROP_VALUE_MAX] = { 0 };
	const bool l_alias = (__system_property_get("debug.andwellu.bcalias", l_aliasVal) > 0 && l_aliasVal[0] == '1');
	const uint64 l_allocSize = l_alias ? ((uint64)(uint32)bufferSize + kWyRingSlack) : (kWyRingSize + kWyRingSlack);
	const bool l_a3diag = WyA3DiagEnabled();
	uint32 l_wyRingMemType = ~0u;
	// OE402-A: prefer coherent+cached host memory for faster CPU fills; never use non-coherent cached
	// without full invalidate coverage, so fall back to the existing coherent uncached type.
	bool l_wyRingCached = false;
	VkBufferUsageFlags l_ringUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
#if defined(__ANDROID__)
	{
		char l_rs[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.ringscatter", l_rs) > 0 && l_rs[0] == '1')
				l_ringUsage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	}
#endif
	bool l_wyRingCreated = memoryManager->CreateBuffer(l_allocSize, // OE349o67: +64KB so a descriptor fixed range at the last slot stays in-bounds
			l_ringUsage,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, m_wyRing, m_wyRingMemory, &l_wyRingMemType);
	if (l_wyRingCreated)
		l_wyRingCached = true;
	else
		l_wyRingCreated = memoryManager->CreateBuffer(l_allocSize,
			l_ringUsage,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, m_wyRing, m_wyRingMemory, &l_wyRingMemType);
	if (!l_wyRingCreated)
	{
		m_wyRing = VK_NULL_HANDLE;
		cemuLog_log(LogType::Force, "OE349o66: host-visible ring allocation failed, staying on the copy path");
		return;
	}
	if (l_a3diag)
	{
		VkMemoryRequirements l_wyRingReq{};
		vkGetBufferMemoryRequirements(GetLogicalDevice(), m_wyRing, &l_wyRingReq);
		WyA3DiagRingInit(l_wyRingMemType, l_wyRingReq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, GetPhysicalDevice());
	}
	void* mapped = nullptr;
	if (vkMapMemory(GetLogicalDevice(), m_wyRingMemory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || mapped == nullptr)
	{
		memoryManager->DeleteBuffer(m_wyRing, m_wyRingMemory);
		m_wyRing = VK_NULL_HANDLE;
		m_wyRingMemory = VK_NULL_HANDLE;
		cemuLog_log(LogType::Force, "OE349o66: ring map failed, staying on the copy path");
		return;
	}
	m_wyRingPtr = (uint8*)mapped;
	m_wyRingCached = l_wyRingCached;
	char l_shadowFill[PROP_VALUE_MAX] = { 0 };
	m_wyRingCpuFill = (__system_property_get("debug.andwellu.ringshadow", l_shadowFill) > 0 && l_shadowFill[0] == '1');
	m_wyRingAlias = l_alias; // OE349o68
	m_wyRingCacheSize = (uint32)bufferSize; // OE349o66b
	m_wyRingAllocSize = l_allocSize;
	m_wyRingPageCount = (uint32)(((uint64)bufferSize) / kWyRingPageSize);
	m_wyRingLapLimit = kWyRingScratchSize + kWyRingRegionSize; // OE374: 区域 0 的上限
	m_wyRingCur = kWyRingScratchSize; // OE373e: 头部留给 uniform 失败兜底 scratch 槽
	m_wyRingCurRegion = 0;
	for (uint32 i = 0; i < kWyRingRegionCount; ++i)
	{
		m_wyRingRegionLastUse[i] = 0;
		m_wyRingRegionUsed[i] = false;
	}
	m_wyRingScratchAllocFrame = ~0ull;
	m_wyRingScratchUsed = 0;
	m_wyRingVtxSnapCur = 0;
	m_wyRingInvalidateSeq = 0;
	const bool l_vtxSnapFast = WyPerf_VtxSnapFastEnabled();
	m_wyRingVtxSnapMap.clear();
	if (l_vtxSnapFast)
		m_wyRingVtxSnapMap.reserve(kWyRingVtxSnapCount * 2);
	m_wyRingVtxSnapCpuMap.clear();
	if (l_vtxSnapFast)
		m_wyRingVtxSnapCpuMap.reserve(kWyRingVtxSnapCount * 2);
	m_wyRingVtxSnapPending.clear();
	m_wyRingVtxSnapPendingHead = 0;
	m_wyRingVtxSnapSerial = 0;
	for (uint32 i = 0; i < kWyRingVtxSnapCount; ++i)
	{
		m_wyRingVtxSnaps[i].cacheOff = 0;
		m_wyRingVtxSnaps[i].size = 0;
		m_wyRingVtxSnaps[i].ringOff = 0;
		m_wyRingVtxSnaps[i].gen = 0xFFFFFFFFu;
		m_wyRingVtxSnaps[i].builtRecCount = 0;
		m_wyRingVtxSnaps[i].validatedRecCount = 0;
		m_wyRingVtxSnaps[i].directHitBlocked = 0;
		m_wyRingVtxSnaps[i].invSeq = 0;
		m_wyRingVtxSnaps[i].cpuReadable = 0;
		m_wyRingVtxSnaps[i].gpuCopyPending = 0;
		m_wyRingVtxSnaps[i].builtFrameNo = 0;
		m_wyRingVtxSnaps[i].builtCmdBufferId = 0;
		m_wyRingVtxSnaps[i].serial = 0;
	}
	m_wyRingFrameNo = 0;
	m_wyRingPages = new WyRingPage[m_wyRingPageCount]{};
	// OE373: 256B 归属表 + 精确上传记录 + G-2B Round 6: 4KB live bitmap & 16KB spatial buckets
	const uint32 l_ownerCount = (uint32)(((uint64)(uint32)bufferSize + (1u << kWyRingOwnerShift) - 1) >> kWyRingOwnerShift);
	m_wyRingOwner.assign(l_ownerCount, 0);
	const uint32 l_livePageCount = (uint32)(((uint64)(uint32)bufferSize + (1u << kWyRingLivePageShift) - 1) >> kWyRingLivePageShift);
	m_wyRingPageLiveCnt.assign(l_livePageCount, 0);
	m_wyRingPageLiveBits.assign((l_livePageCount + 63u) >> 6, 0ull);
	const uint32 l_bucketCount = (uint32)(((uint64)(uint32)bufferSize + (1u << kWyRingBucketShift) - 1) >> kWyRingBucketShift);
	m_wyRingBucketHead.assign(l_bucketCount, UINT32_MAX);
	m_wyRingBucketNodes.clear();
	m_wyRingBucketNodes.reserve(32768);
	m_wyRingVtxSnapActiveCount = 0;
	m_wyRingExact.clear();
	m_wyRingRecs.clear();
	m_wyRingPendingRecs.clear();
	m_wyRingPending.clear();
	m_wyRingRecs.reserve(16384);
	m_wyRingActive = true;
	wyRingShadowInit(); // B-1R: default-on CPU mirror of record-upload ring slots (vtxshadowsrc=0 disables)
	{ extern uint32_t g_wyRingOn; g_wyRingOn = 1; }
	g_wyRingGenSerial = m_wyRingGen;
	cemuLog_log(LogType::Force, "OE373: bufferCache ring active (%u owner units, %llu MB, %u MB cache, OE402A=%u cached=%u)", l_ownerCount, (unsigned long long)(kWyRingSize / (1024 * 1024)), (uint32)(bufferSize / (1024 * 1024)), m_wyRingCpuFill ? 1u : 0u, m_wyRingCached ? 1u : 0u);
	wyRingScatterInit();
	wyBcGpuEnsureInit();
}

void VulkanRenderer::wyRingScatterInit()
{
#if defined(__ANDROID__)
	char l_rs[PROP_VALUE_MAX] = { 0 };
	const bool l_optIn = (__system_property_get("debug.andwellu.ringscatter", l_rs) > 0 && l_rs[0] == '1');
	if (!l_optIn)
	{
		// Universal default: merged vkCmdCopyBuffer path. No vendor/device/driver matching.
		return;
	}
	if (!m_wyRingActive || m_wyRing == VK_NULL_HANDLE || m_bufferCache == VK_NULL_HANDLE)
		return;
	VkPhysicalDeviceProperties props{};
	vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
	cemuLog_log(LogType::Force, "WYRINGSCATTER opt-in diagnostic enabled by debug.andwellu.ringscatter=1");
	const uint64 ringRange = m_wyRingAllocSize ? m_wyRingAllocSize : (kWyRingSize + kWyRingSlack);
	const VkDeviceSize spanBytes = (VkDeviceSize)kWyRingScatterSpanCap * 16ull;
	const uint64 maxRange = std::max<uint64>({ ringRange, (uint64)m_wyRingCacheSize, (uint64)spanBytes });
	uint32_t qfCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &qfCount, nullptr);
	std::vector<VkQueueFamilyProperties> qfProps(qfCount);
	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &qfCount, qfProps.data());
	const bool queueHasCompute = m_indices.graphicsFamily >= 0 && (uint32)m_indices.graphicsFamily < qfCount &&
		(qfProps[m_indices.graphicsFamily].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
	if (!queueHasCompute ||
		m_wyRingCacheSize > props.limits.maxStorageBufferRange || ringRange > props.limits.maxStorageBufferRange ||
		maxRange > props.limits.maxStorageBufferRange || props.limits.maxPushConstantsSize < 8 ||
		props.limits.maxComputeWorkGroupSize[0] < 64 || props.limits.maxComputeWorkGroupInvocations < 64 ||
		props.limits.maxPerStageDescriptorStorageBuffers < 3)
	{
		cemuLog_log(LogType::Force, "WYRINGSCATTER disabled: capability limits computeQ={} maxSSBO={} maxRange={} maxPC={} wg={}/{} ssboBind={}",
			queueHasCompute ? 1 : 0, props.limits.maxStorageBufferRange, maxRange, props.limits.maxPushConstantsSize,
			props.limits.maxComputeWorkGroupSize[0], props.limits.maxComputeWorkGroupInvocations, props.limits.maxPerStageDescriptorStorageBuffers);
		return;
	}
	if (!memoryManager->CreateBuffer(spanBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			m_wyRingScatterSpanBuf, m_wyRingScatterSpanMem))
	{
		cemuLog_log(LogType::Force, "WYRINGSCATTER span buffer alloc failed");
		return;
	}
	void* mapped = nullptr;
	if (vkMapMemory(m_logicalDevice, m_wyRingScatterSpanMem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || !mapped)
	{
		wyRingScatterShutdown();
		return;
	}
	m_wyRingScatterSpanPtr = (uint32*)mapped;
	m_wyRingScatterSpanCur = 0;

	VkDescriptorSetLayoutBinding bindings[3]{};
	for (uint32 i = 0; i < 3; ++i)
	{
		bindings[i].binding = i;
		bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[i].descriptorCount = 1;
		bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo dslCi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	dslCi.bindingCount = 3;
	dslCi.pBindings = bindings;
	if (vkCreateDescriptorSetLayout(m_logicalDevice, &dslCi, nullptr, &m_wyRingScatterDSL) != VK_SUCCESS)
	{
		wyRingScatterShutdown();
		return;
	}
	VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 8 };
	VkPipelineLayoutCreateInfo plCi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	plCi.setLayoutCount = 1;
	plCi.pSetLayouts = &m_wyRingScatterDSL;
	plCi.pushConstantRangeCount = 1;
	plCi.pPushConstantRanges = &pcr;
	if (vkCreatePipelineLayout(m_logicalDevice, &plCi, nullptr, &m_wyRingScatterPipeLayout) != VK_SUCCESS)
	{
		wyRingScatterShutdown();
		return;
	}
	VkShaderModuleCreateInfo smCi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	smCi.codeSize = sizeof(kWyRingScatterSpv);
	smCi.pCode = kWyRingScatterSpv;
	if (vkCreateShaderModule(m_logicalDevice, &smCi, nullptr, &m_wyRingScatterMod) != VK_SUCCESS)
	{
		wyRingScatterShutdown();
		return;
	}
	VkComputePipelineCreateInfo cpCi{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	cpCi.stage.module = m_wyRingScatterMod;
	cpCi.stage.pName = "main";
	cpCi.layout = m_wyRingScatterPipeLayout;
	if (vkCreateComputePipelines(m_logicalDevice, VK_NULL_HANDLE, 1, &cpCi, nullptr, &m_wyRingScatterPipe) != VK_SUCCESS)
	{
		wyRingScatterShutdown();
		return;
	}
	VkDescriptorPoolSize poolSz{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
	VkDescriptorPoolCreateInfo dpCi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	dpCi.maxSets = 1;
	dpCi.poolSizeCount = 1;
	dpCi.pPoolSizes = &poolSz;
	if (vkCreateDescriptorPool(m_logicalDevice, &dpCi, nullptr, &m_wyRingScatterPool) != VK_SUCCESS)
	{
		wyRingScatterShutdown();
		return;
	}
	VkDescriptorSetAllocateInfo dsAi{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	dsAi.descriptorPool = m_wyRingScatterPool;
	dsAi.descriptorSetCount = 1;
	dsAi.pSetLayouts = &m_wyRingScatterDSL;
	if (vkAllocateDescriptorSets(m_logicalDevice, &dsAi, &m_wyRingScatterDS) != VK_SUCCESS)
	{
		wyRingScatterShutdown();
		return;
	}
	VkDescriptorBufferInfo bi[3]{};
	bi[0] = { m_wyRing, 0, ringRange };
	bi[1] = { m_bufferCache, 0, m_wyRingCacheSize };
	bi[2] = { m_wyRingScatterSpanBuf, 0, spanBytes };
	VkWriteDescriptorSet ws[3]{};
	for (uint32 i = 0; i < 3; ++i)
	{
		ws[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		ws[i].dstSet = m_wyRingScatterDS;
		ws[i].dstBinding = i;
		ws[i].descriptorCount = 1;
		ws[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		ws[i].pBufferInfo = &bi[i];
	}
	vkUpdateDescriptorSets(m_logicalDevice, 3, ws, 0, nullptr);
	m_wyRingScatterReady = true;
	cemuLog_log(LogType::Force, "WYRINGSCATTER ready: cap={} spans maxSSBO={} cache={}MB ring={}MB rangeExact=1 computeQ=1",
		kWyRingScatterSpanCap, props.limits.maxStorageBufferRange, m_wyRingCacheSize / (1024 * 1024), (uint32)(ringRange / (1024 * 1024)));
#endif
}

void VulkanRenderer::wyRingScatterShutdown()
{
	m_wyRingScatterReady = false;
	if (m_wyRingScatterPool) { vkDestroyDescriptorPool(m_logicalDevice, m_wyRingScatterPool, nullptr); m_wyRingScatterPool = VK_NULL_HANDLE; m_wyRingScatterDS = VK_NULL_HANDLE; }
	if (m_wyRingScatterPipe) { vkDestroyPipeline(m_logicalDevice, m_wyRingScatterPipe, nullptr); m_wyRingScatterPipe = VK_NULL_HANDLE; }
	if (m_wyRingScatterMod) { vkDestroyShaderModule(m_logicalDevice, m_wyRingScatterMod, nullptr); m_wyRingScatterMod = VK_NULL_HANDLE; }
	if (m_wyRingScatterPipeLayout) { vkDestroyPipelineLayout(m_logicalDevice, m_wyRingScatterPipeLayout, nullptr); m_wyRingScatterPipeLayout = VK_NULL_HANDLE; }
	if (m_wyRingScatterDSL) { vkDestroyDescriptorSetLayout(m_logicalDevice, m_wyRingScatterDSL, nullptr); m_wyRingScatterDSL = VK_NULL_HANDLE; }
	if (m_wyRingScatterSpanBuf != VK_NULL_HANDLE && m_wyRingScatterSpanPtr)
		vkUnmapMemory(m_logicalDevice, m_wyRingScatterSpanMem);
	if (m_wyRingScatterSpanBuf != VK_NULL_HANDLE)
		memoryManager->DeleteBuffer(m_wyRingScatterSpanBuf, m_wyRingScatterSpanMem);
	m_wyRingScatterSpanBuf = VK_NULL_HANDLE;
	m_wyRingScatterSpanMem = VK_NULL_HANDLE;
	m_wyRingScatterSpanPtr = nullptr;
	m_wyRingScatterSpanCur = 0;
}

// OE401: CPU shadow of m_bufferCache for snapshot mirror gaps.
void VulkanRenderer::wyCpuShadowInit(uint32 bufferSize)
{
	if (!m_wyRingActive || m_wyRingAlias || m_bchost || bufferSize == 0)
		return;
	char l_val[PROP_VALUE_MAX] = { 0 };
	// OE401: CPU bufferCache shadow default ON when ring is active (opt-out via debug.andwellu.bushadow=0).
	if (__system_property_get("debug.andwellu.bushadow", l_val) > 0 && l_val[0] == '0')
		return;
	m_wyCpuShadow = (uint8*)malloc(bufferSize);
	const uint32 l_words = (bufferSize >> 2) + 1;
	m_wyCpuShadowBitWords = (l_words + 63) >> 6;
	m_wyCpuShadowBits = (uint64*)calloc(m_wyCpuShadowBitWords, sizeof(uint64));
	if (m_wyCpuShadow == nullptr || m_wyCpuShadowBits == nullptr)
	{
		wyCpuShadowShutdown();
		return;
	}
	m_wyCpuShadowSize = bufferSize;
	cemuLog_log(LogType::Force, "OE401: CPU bufferCache shadow ON ({} MB, bitmap {} KB)", (uint32)(bufferSize / (1024 * 1024)), (uint32)((uint64)m_wyCpuShadowBitWords * 8 / 1024));
}

void VulkanRenderer::wyCpuShadowShutdown()
{
	if (m_wyCpuShadow) { free(m_wyCpuShadow); m_wyCpuShadow = nullptr; }
	if (m_wyCpuShadowBits) { free(m_wyCpuShadowBits); m_wyCpuShadowBits = nullptr; }
	m_wyCpuShadowSize = 0;
	m_wyCpuShadowBitWords = 0;
}

void VulkanRenderer::wyCpuShadowWrite(const uint8* data, uint32 size, uint32 bufferOffset)
{
	// OE402-A: bulk copy + 64-bit word bitmap update. Only fully covered 4-byte words are marked valid.
	// B-1: logic lives in WyCpuShadowBits.h so directed tests exercise the exact production code.
	WyCpuShadowBits::Write(m_wyCpuShadow, m_wyCpuShadowBits, m_wyCpuShadowSize, data, size, bufferOffset);
}

void VulkanRenderer::wyCpuShadowInvalidate(uint32 bufferOffset, uint32 size)
{
	WyCpuShadowBits::Invalidate(m_wyCpuShadow, m_wyCpuShadowBits, m_wyCpuShadowSize, bufferOffset, size);
}

void VulkanRenderer::wyCpuShadowMarkValid(uint32 bufferOffset, uint32 size)
{
	WyCpuShadowBits::MarkValid(m_wyCpuShadow, m_wyCpuShadowBits, m_wyCpuShadowSize, bufferOffset, size);
}

bool VulkanRenderer::wyCpuShadowRangeValid(uint32 bufferOffset, uint32 size) const
{
	return WyCpuShadowBits::RangeValid(m_wyCpuShadow, m_wyCpuShadowBits, m_wyCpuShadowSize, bufferOffset, size);
}

// B-1R: ring-offset-addressed CPU mirror. Default on when ring is active (vtxshadowsrc=0 disables) and
// never in alias/bchost mode. The mirror is written before the ring from the same upload
// bytes and its validity bitmap is updated before a record is published.
void VulkanRenderer::wyRingShadowInit()
{
	wyRingShadowShutdown();
	if (s_wyRingShadowProcessBanned.load(std::memory_order_relaxed))
		return;
	if (!m_wyRingActive || m_wyRingAlias || m_bchost)
		return;
	if (!WyPerf_VtxShadowSrcEnabled())
		return;
	m_wyRingShadowSize = (uint32)kWyRingSize;
	m_wyRingShadowSampleSeq = 0;
	const uint32 l_words = WyRingShadowBits::WordCount(m_wyRingShadowSize);
	bool l_forceAllocFail = false;
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
	l_forceAllocFail = WyRingShadowAllocFailEnabled();
#endif
	m_wyRingShadow = l_forceAllocFail ? nullptr : (uint8*)malloc(m_wyRingShadowSize);
	m_wyRingShadowBits = l_forceAllocFail ? nullptr : (uint64*)calloc(l_words, sizeof(uint64));
	if (m_wyRingShadow == nullptr || m_wyRingShadowBits == nullptr)
	{
		wyRingShadowShutdown();
		cemuLog_log(LogType::Force, "OE403 B-1R: ring shadow allocation failed ({} MB) -> staying on ring mapping", (uint32)(kWyRingSize / (1024 * 1024)));
		return;
	}
	cemuLog_log(LogType::Force, "OE403 B-1R: ring shadow ON ({} MB, {} KB 256B bitmap)", (uint32)(m_wyRingShadowSize / (1024 * 1024)), (uint32)((uint64)l_words * 8 / 1024));
}

void VulkanRenderer::wyRingShadowShutdown()
{
	if (m_wyRingShadow) { free(m_wyRingShadow); m_wyRingShadow = nullptr; }
	if (m_wyRingShadowBits) { free(m_wyRingShadowBits); m_wyRingShadowBits = nullptr; }
	m_wyRingShadowSize = 0;
	m_wyRingShadowSampleSeq = 0;
}

bool VulkanRenderer::wyRingShadowActive() const
{
	return m_wyRingShadow != nullptr && m_wyRingShadowBits != nullptr && m_wyRingShadowSize != 0 &&
		!m_wyRingAlias && !m_wyRingShadowBanned &&
		!s_wyRingShadowProcessBanned.load(std::memory_order_relaxed);
}

bool VulkanRenderer::wyRingShadowSampleDue(bool diag)
{
	// Independent monotonic clock: coalescing many pieces must not skip a 64th/8th sample.
	const uint64 l_seq = ++m_wyRingShadowSampleSeq;
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
	// Diagnostic-only A/B control: keep the shadow active but disable periodic sampling so
	// the inject build can measure 1/64 sampling overhead directly. Production always samples.
	if (WyRingShadowSampleOffEnabled())
		return false;
#endif
	return (l_seq & (diag ? 7ull : 63ull)) == 0ull;
}

void VulkanRenderer::wyRingShadowMarkRange(uint32 ringOff, uint32 size)
{
	if (!wyRingShadowActive())
		return;
	WyRingShadowBits::MarkRange(m_wyRingShadowBits, m_wyRingShadowSize, ringOff, size);
}

void VulkanRenderer::wyRingShadowClearRange(uint32 ringOff, uint32 size)
{
	if (m_wyRingShadowBits == nullptr || m_wyRingShadowSize == 0)
		return;
	WyRingShadowBits::ClearRange(m_wyRingShadowBits, m_wyRingShadowSize, ringOff, size);
}

bool VulkanRenderer::wyRingShadowRangeValid(uint32 ringOff, uint32 size) const
{
	if (!wyRingShadowActive())
		return false;
	return WyRingShadowBits::RangeValid(m_wyRingShadowBits, m_wyRingShadowSize, ringOff, size);
}

void VulkanRenderer::wyRingShadowOnGpuWrite(uint32 ringOff, uint32 size)
{
	if (m_wyRingShadowBits == nullptr || m_wyRingShadowSize == 0 || size == 0)
		return;
	if (ringOff >= m_wyRingShadowSize)
		return;
	const uint64 l_end = std::min<uint64>((uint64)ringOff + (uint64)size, (uint64)m_wyRingShadowSize);
	if (l_end <= ringOff)
		return;
	WyRingShadowBits::ClearRange(m_wyRingShadowBits, m_wyRingShadowSize, ringOff, size);
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
	bool l_injected = false;
	if (WyRingShadowMissClearEnabled() && !s_wyRingShadowMissGpuDone.exchange(true, std::memory_order_relaxed))
	{
		// Diagnostic-build only: leave one cleared unit marked valid so AnyValid() must observe it.
		const uint32 l_u0 = ringOff >> WyRingShadowBits::kUnitShift;
		m_wyRingShadowBits[l_u0 >> 6] |= (uint64(1) << (l_u0 & 63u));
		l_injected = true;
		cemuLog_log(LogType::Force, "[US] diag missed-clear injected gpu ringOff=0x{:x} len={}", ringOff, (uint32)(l_end - ringOff));
	}
#endif
	if (WyRingShadowBits::AnyValid(m_wyRingShadowBits, m_wyRingShadowSize, ringOff, (uint32)(l_end - ringOff)))
	{
		performanceMonitor.wyRingShadowGpuBad++;
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
		if (l_injected)
			WyRingShadowBits::ClearRange(m_wyRingShadowBits, m_wyRingShadowSize, ringOff, size);
#endif
	}
	performanceMonitor.wyRingShadowGpuWrites++;
	const uint32 l_u0 = ringOff >> WyRingShadowBits::kUnitShift;
	const uint32 l_u1 = (uint32)((l_end + WyRingShadowBits::kUnitSize - 1u) >> WyRingShadowBits::kUnitShift);
	performanceMonitor.wyRingShadowGpuUnits += (uint64)(l_u1 > l_u0 ? l_u1 - l_u0 : 0);
}

void VulkanRenderer::wyRingShadowBanProcess(uint32 ringOff, uint32 size, bool coalesce)
{
	m_wyRingShadowBanned = true;
	if (s_wyRingShadowProcessBanned.exchange(true, std::memory_order_relaxed))
		return;
	cemuLog_log(LogType::Force, "[US] ring shadow mismatch ({}) ringOff=0x{:x} len={} -> ring fallback, B-1R disabled for process", coalesce ? "coalesce" : "piece", ringOff, size);
}

void VulkanRenderer::wyRingShutdown()
{
	wyRingScatterShutdown();
	wyBcGpuShutdown();
	if (m_wyRing != VK_NULL_HANDLE && m_wyRingPtr != nullptr)
		vkUnmapMemory(GetLogicalDevice(), m_wyRingMemory);
	if (m_wyRing != VK_NULL_HANDLE)
		memoryManager->DeleteBuffer(m_wyRing, m_wyRingMemory);
	m_wyRing = VK_NULL_HANDLE;
	m_wyRingMemory = VK_NULL_HANDLE;
	m_wyRingPtr = nullptr;
	delete[] m_wyRingPages;
	m_wyRingPages = nullptr;
	m_wyRingRecs.clear();
	m_wyRingOwner.clear();
	m_wyRingPageLiveCnt.clear();
	m_wyRingPageLiveBits.clear();
	m_wyRingBucketHead.clear();
	m_wyRingBucketNodes.clear();
	m_wyRingVtxSnapActiveCount = 0;
	m_wyRingExact.clear();
	m_wyRingVtxSnapMap.clear();
	m_wyRingVtxSnapCpuMap.clear();
	m_wyRingVtxSnapPending.clear();
	m_wyRingVtxSnapPendingHead = 0;
	m_wyRingPendingRecs.clear();
	m_wyRingPending.clear();
	m_wyRingActive = false;
	wyRingShadowShutdown(); // B-1R
	wyCpuShadowShutdown(); // OE401
}

void VulkanRenderer::wyRingIndexRecordAdd(uint32 recIdx, uint32 cacheOff, uint32 len)
{
	if (len == 0 || m_wyRingPageLiveCnt.empty() || m_wyRingBucketHead.empty())
		return;
	const uint64 l_end = (uint64)cacheOff + (uint64)len;
	const uint32 l_p0 = cacheOff >> kWyRingLivePageShift;
	if (l_p0 >= m_wyRingPageLiveCnt.size())
		return;
	const uint32 l_p1 = std::min<uint32>((uint32)((l_end - 1ull) >> kWyRingLivePageShift), (uint32)m_wyRingPageLiveCnt.size() - 1u);
	for (uint32 p = l_p0; p <= l_p1; ++p)
	{
		if (m_wyRingPageLiveCnt[p]++ == 0)
			m_wyRingPageLiveBits[p >> 6] |= (1ull << (p & 63u));
	}
	const uint32 l_b0 = cacheOff >> kWyRingBucketShift;
	if (l_b0 >= m_wyRingBucketHead.size())
		return;
	const uint32 l_b1 = std::min<uint32>((uint32)((l_end - 1ull) >> kWyRingBucketShift), (uint32)m_wyRingBucketHead.size() - 1u);
	for (uint32 b = l_b0; b <= l_b1; ++b)
	{
		const uint32 nodeIdx = (uint32)m_wyRingBucketNodes.size();
		m_wyRingBucketNodes.push_back({ recIdx, m_wyRingBucketHead[b] });
		m_wyRingBucketHead[b] = nodeIdx;
	}
}

void VulkanRenderer::wyRingIndexRecordDrop(uint32 cacheOff, uint32 len)
{
	if (len == 0 || m_wyRingPageLiveCnt.empty())
		return;
	const uint64 l_end = (uint64)cacheOff + (uint64)len;
	const uint32 l_p0 = cacheOff >> kWyRingLivePageShift;
	if (l_p0 >= m_wyRingPageLiveCnt.size())
		return;
	const uint32 l_p1 = std::min<uint32>((uint32)((l_end - 1ull) >> kWyRingLivePageShift), (uint32)m_wyRingPageLiveCnt.size() - 1u);
	for (uint32 p = l_p0; p <= l_p1; ++p)
	{
		if (m_wyRingPageLiveCnt[p] > 0 && --m_wyRingPageLiveCnt[p] == 0)
			m_wyRingPageLiveBits[p >> 6] &= ~(1ull << (p & 63u));
	}
}

bool VulkanRenderer::wyRingHasAnyLiveRecord(uint32 cacheOff, uint32 size) const
{
	if (size == 0 || m_wyRingPageLiveBits.empty())
		return false;
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	const uint32 l_maxPage = (uint32)m_wyRingPageLiveCnt.size() - 1u;
	const uint32 l_p0 = cacheOff >> kWyRingLivePageShift;
	if (l_p0 > l_maxPage)
		return false;
	const uint32 l_p1 = std::min<uint32>((uint32)((l_end - 1ull) >> kWyRingLivePageShift), l_maxPage);
	const uint32 l_w0 = l_p0 >> 6;
	const uint32 l_w1 = l_p1 >> 6;
	if (l_w0 == l_w1)
	{
		const uint32 l_lo = l_p0 & 63u;
		const uint32 l_hi = l_p1 & 63u;
		const uint64 l_mask = ((l_hi == 63u) ? ~0ull : ((1ull << (l_hi + 1u)) - 1ull)) & (~0ull << l_lo);
		return (m_wyRingPageLiveBits[l_w0] & l_mask) != 0;
	}
	const uint64 l_firstMask = ~0ull << (l_p0 & 63u);
	if ((m_wyRingPageLiveBits[l_w0] & l_firstMask) != 0)
		return true;
	for (uint32 w = l_w0 + 1u; w < l_w1; ++w)
	{
		if (m_wyRingPageLiveBits[w] != 0)
			return true;
	}
	const uint32 l_hi = l_p1 & 63u;
	const uint64 l_lastMask = (l_hi == 63u) ? ~0ull : ((1ull << (l_hi + 1u)) - 1ull);
	return (m_wyRingPageLiveBits[l_w1] & l_lastMask) != 0;
}

bool VulkanRenderer::wyRingRangeOverlapsLiveRecord(uint32 cacheOff, uint32 size, uint32 minRecIdx, uint64* outScans) const
{
	if (!wyRingHasAnyLiveRecord(cacheOff, size) || m_wyRingBucketHead.empty())
		return false;
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	const uint32 l_b0 = cacheOff >> kWyRingBucketShift;
	const uint32 l_b1 = std::min<uint32>((uint32)((l_end - 1ull) >> kWyRingBucketShift), (uint32)m_wyRingBucketHead.size() - 1u);
	for (uint32 b = l_b0; b <= l_b1; ++b)
	{
		uint32 nodeIdx = m_wyRingBucketHead[b];
		while (nodeIdx != UINT32_MAX)
		{
			const WyRingBucketNode& node = m_wyRingBucketNodes[nodeIdx];
			if (node.recIdx < minRecIdx)
				break; // buckets are strictly descending by recIdx
			if (outScans)
				(*outScans)++;
			const WyRingRec& rec = m_wyRingRecs[node.recIdx];
			if (rec.gen == m_wyRingGen && rec.len != 0 &&
				(uint64)rec.cacheOff < l_end && (uint64)cacheOff < (uint64)rec.cacheOff + rec.len)
				return true;
			nodeIdx = node.next;
		}
	}
	return false;
}

void VulkanRenderer::wyRingCollectOverlappingRecs(uint32 cacheOff, uint32 size, uint32 minRecIdx, bool ascending, std::vector<uint32>& outRecs, uint64* outScans) const
{
	outRecs.clear();
	if (!wyRingHasAnyLiveRecord(cacheOff, size) || m_wyRingBucketHead.empty())
		return;
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	const uint32 l_b0 = cacheOff >> kWyRingBucketShift;
	const uint32 l_b1 = std::min<uint32>((uint32)((l_end - 1ull) >> kWyRingBucketShift), (uint32)m_wyRingBucketHead.size() - 1u);
	if (l_b0 == l_b1)
	{
		uint32 nodeIdx = m_wyRingBucketHead[l_b0];
		while (nodeIdx != UINT32_MAX)
		{
			const WyRingBucketNode& node = m_wyRingBucketNodes[nodeIdx];
			if (node.recIdx < minRecIdx)
				break;
			if (outScans)
				(*outScans)++;
			const WyRingRec& rec = m_wyRingRecs[node.recIdx];
			if (rec.gen == m_wyRingGen && rec.len != 0 &&
				(uint64)rec.cacheOff < l_end && (uint64)cacheOff < (uint64)rec.cacheOff + rec.len)
				outRecs.push_back(node.recIdx);
			nodeIdx = node.next;
		}
		if (ascending && outRecs.size() > 1)
			std::reverse(outRecs.begin(), outRecs.end());
		return;
	}
	for (uint32 b = l_b0; b <= l_b1; ++b)
	{
		uint32 nodeIdx = m_wyRingBucketHead[b];
		while (nodeIdx != UINT32_MAX)
		{
			const WyRingBucketNode& node = m_wyRingBucketNodes[nodeIdx];
			if (node.recIdx < minRecIdx)
				break;
			if (outScans)
				(*outScans)++;
			const WyRingRec& rec = m_wyRingRecs[node.recIdx];
			if (rec.gen == m_wyRingGen && rec.len != 0 &&
				(uint64)rec.cacheOff < l_end && (uint64)cacheOff < (uint64)rec.cacheOff + rec.len)
				outRecs.push_back(node.recIdx);
			nodeIdx = node.next;
		}
	}
	if (outRecs.size() > 1)
	{
		if (ascending)
			std::sort(outRecs.begin(), outRecs.end());
		else
			std::sort(outRecs.begin(), outRecs.end(), std::greater<uint32>());
		outRecs.erase(std::unique(outRecs.begin(), outRecs.end()), outRecs.end());
	}
}

// OE373: 查找完整覆盖 [cacheOff, cacheOff+size) 的最新 CPU 上传记录。
// 256B 归属表避免同页多次局部上传互相覆盖记录；任何一段被更新上传碰到都保守回退。
uint32 VulkanRenderer::wyRingFindRecordForRange(uint32 cacheOff, uint32 size, WyRingFindDbg* dbg) const
{
	uint32 l_dbgPath = 0;
	uint32 l_dbgOwnerUnits = 0;
	uint64 l_dbgRecScan = 0;
	const auto finish = [&](uint32 result) -> uint32
	{
		if (dbg)
		{
			dbg->path = l_dbgPath;
			dbg->ownerUnits = l_dbgOwnerUnits;
			dbg->recScan = l_dbgRecScan;
		}
		return result;
	};
	if (!m_wyRingActive || size == 0)
		return finish(0);
	if ((uint64)cacheOff + (uint64)size > (uint64)m_wyRingCacheSize)
		return finish(0);
	if (!wyRingHasAnyLiveRecord(cacheOff, size))
		return finish(0);
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	// 快路径：256B 归属表全范围一致
	if (!m_wyRingOwner.empty())
	{
		const uint32 l_unitSize = 1u << kWyRingOwnerShift;
		const uint32 l_u0 = cacheOff >> kWyRingOwnerShift;
		const uint32 l_u1 = (uint32)((l_end + l_unitSize - 1) >> kWyRingOwnerShift);
		if (l_u0 < l_u1 && l_u1 <= m_wyRingOwner.size())
		{
			l_dbgOwnerUnits = 1;
			const uint32 l_recId = m_wyRingOwner[l_u0];
			if (l_recId != 0 && l_recId <= (uint32)m_wyRingRecs.size())
			{
				bool allSame = true;
				for (uint32 u = l_u0 + 1; u < l_u1; ++u)
				{
					l_dbgOwnerUnits++;
					if (m_wyRingOwner[u] != l_recId)
					{
						allSame = false;
						break;
					}
				}
				if (allSame)
				{
					const WyRingRec& r = m_wyRingRecs[l_recId - 1];
					if (r.gen == m_wyRingGen && r.len != 0 && cacheOff >= r.cacheOff && l_end <= (uint64)r.cacheOff + r.len)
					{
						// 所有覆盖单元的归属仍指向同一条记录 => 之后没有上传碰过该范围，直接命中
						l_dbgPath = 1;
						return finish(l_recId);
					}
				}
			}
		}
	}
	// OE373: 精确 (offset,size) 映射兜底；小 uniform 或同 256B 单元内的非重叠上传不会导致误 spill
	const uint64 l_key = ((uint64)cacheOff << 32) | (uint64)size;
	auto it = m_wyRingExact.find(l_key);
	if (it == m_wyRingExact.end())
		return finish(0);
	const uint32 l_recId = it->second;
	if (l_recId == 0 || l_recId > (uint32)m_wyRingRecs.size())
		return finish(0);
	const WyRingRec& r = m_wyRingRecs[l_recId - 1];
	if (r.gen != m_wyRingGen || r.len == 0 || r.cacheOff != cacheOff || r.len != size)
		return finish(0);
	if (wyRingRangeOverlapsLiveRecord(cacheOff, size, l_recId, &l_dbgRecScan))
		return finish(0);
	l_dbgPath = 2;
	return finish(l_recId);
}

void VulkanRenderer::wyRingOwnerSet(uint32 cacheOff, uint32 size, uint32 recId)
{
	if (m_wyRingOwner.empty() || size == 0)
		return;
	const uint32 l_unitSize = 1u << kWyRingOwnerShift;
	const uint32 l_u0 = cacheOff >> kWyRingOwnerShift;
	const uint32 l_u1 = (uint32)(((uint64)cacheOff + (uint64)size + l_unitSize - 1) >> kWyRingOwnerShift);
	if (l_u1 > m_wyRingOwner.size())
		return;
	for (uint32 u = l_u0; u < l_u1; ++u)
		m_wyRingOwner[u] = recId;
}

void VulkanRenderer::wyRingOwnerClear(uint32 cacheOff, uint32 size)
{
	if (m_wyRingOwner.empty() || size == 0)
		return;
	const uint32 l_unitSize = 1u << kWyRingOwnerShift;
	const uint32 l_u0 = cacheOff >> kWyRingOwnerShift;
	const uint32 l_u1 = (uint32)(((uint64)cacheOff + (uint64)size + l_unitSize - 1) >> kWyRingOwnerShift);
	if (l_u1 > m_wyRingOwner.size())
		return;
	for (uint32 u = l_u0; u < l_u1; ++u)
		m_wyRingOwner[u] = 0;
}

void VulkanRenderer::wyRingClearGenRecords()
{
	m_wyRingInvalidateSeq++; // OE375c: invalidate assembled vertex snapshots
	m_wyRingVtxSnapMap.clear(); // OE381: snapshot index must follow generation invalidation
	m_wyRingVtxSnapCpuMap.clear();
	m_wyRingVtxSnapPending.clear();
	m_wyRingVtxSnapPendingHead = 0;
	m_wyRingRecs.clear();
	m_wyRingPendingRecs.clear();
	m_wyRingPending.clear();
	m_wyRingExact.clear();
	std::fill(m_wyRingOwner.begin(), m_wyRingOwner.end(), 0);
	std::fill(m_wyRingPageLiveCnt.begin(), m_wyRingPageLiveCnt.end(), 0);
	std::fill(m_wyRingPageLiveBits.begin(), m_wyRingPageLiveBits.end(), 0ull);
	std::fill(m_wyRingBucketHead.begin(), m_wyRingBucketHead.end(), UINT32_MAX);
	m_wyRingBucketNodes.clear();
	m_wyRingVtxSnapActiveCount = 0;
	m_wyRingVtxSnapLiveSlots.clear();
	m_wyRingDropSeq++;
}

// OE375: buffer copy synchronization for ring/mirror transfers. The old code only ordered
// transfer->transfer, which misses:
//  - earlier vertex/shader reads before a transfer overwrites mirror bytes (WAR),
//  - overlap ordering between multiple copy commands in one batch (transfer write -> transfer write),
//  - visibility of the copy result to later vertex/shader reads (RAW).
void VulkanRenderer::wyBarrierRingCopyBegin()
{
	VkMemoryBarrier mb{};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	if (WyG2BNarrowBarrierEnabled())
	{
		// G-2B Round 9: buffer-only copy barrier — never stall Adreno/Mali TBDR color/depth
		// attachment output or fragment tests while copying between m_wyRing and m_bufferCache.
		VkPipelineStageFlags srcStage =
			VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
			VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
			VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
			VK_PIPELINE_STAGE_TRANSFER_BIT |
			VK_PIPELINE_STAGE_HOST_BIT;
		mb.srcAccessMask =
			VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
			VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
			VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
			VK_ACCESS_HOST_WRITE_BIT;
		mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
		return;
	}
	mb.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_HOST_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void VulkanRenderer::wyBarrierRingCopyDone()
{
	VkMemoryBarrier mb{};
	mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	if (WyG2BNarrowBarrierEnabled())
	{
		VkPipelineStageFlags dstStage =
			VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
			VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
			VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
			VK_PIPELINE_STAGE_TRANSFER_BIT |
			VK_PIPELINE_STAGE_HOST_BIT;
		mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		mb.dstAccessMask =
			VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
			VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
			VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
			VK_ACCESS_HOST_READ_BIT;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
			VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, 0, 1, &mb, 0, nullptr, 0, nullptr);
		return;
	}
	mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_HOST_READ_BIT; // OE381g: make copied bytes visible to CPU promotion reads
	vkCmdPipelineBarrier(m_state.currentCommandBuffer,
		VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
		0, 1, &mb, 0, nullptr, 0, nullptr);
}

// OE373b: 按上传时间顺序把 pending 记录全部回写到 m_bufferCache。
	// 不能跳过 stale==0 的记录：旧记录 A 可能只部分 spill 过（仍 stale），较新的重叠记录 B 已整条 spill（stale==0），
	// 若只回写 A 会把 B 的新字节覆盖回旧值；按记录顺序完整重放 A、B 才能保证最终 mirror 是最后一次写入。
	void VulkanRenderer::wyRingFlushPending()
	{
		if (!m_wyRingActive || m_wyRingPendingRecs.empty())
			return;
		static const bool s_wyRingCoalesce = []() {
#if defined(__ANDROID__)
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.ringcoalesce", p) > 0 && p[0] == '0')
				return false;
			return true;
#else
			return false;
#endif
		}();
		const uint32 l_n = (uint32)m_wyRingPendingRecs.size();
		struct CopiedRange { uint64 begin; uint64 end; };
		static thread_local std::vector<CopiedRange> l_copied;
		static thread_local std::vector<VkBufferCopy> l_batch;
		static thread_local std::vector<VkBufferCopy> l_merged;
		l_copied.clear();
		l_batch.clear();
		l_merged.clear();
		if (l_copied.capacity() < l_n) l_copied.reserve(l_n);
		if (l_batch.capacity() < l_n) l_batch.reserve(l_n);
		static uint32 s_wyRfLog = 0;
		const bool l_logThis = (LatteGPUState.frameCounter >= 6400 && s_wyRfLog < 10);
		if (s_wyRingCoalesce)
		{
			// Reverse-order interval subtraction (latest write wins) + sort & adjacent coalesce:
			// guarantees pairwise-disjoint dst ranges so ALL pending ring->mirror writebacks execute
			// in ONE vkCmdCopyBuffer with ZERO TRANSFER->TRANSFER overlap barriers and zero wasted overwrites.
			uint64 l_rawBytes = 0, l_dedupBytes = 0;
			uint32 l_validRecs = 0;
			for (size_t i = m_wyRingPendingRecs.size(); i-- > 0;)
			{
				const uint32 recIdx = m_wyRingPendingRecs[i];
				if (recIdx >= (uint32)m_wyRingRecs.size())
					continue;
				WyRingRec& rec = m_wyRingRecs[recIdx];
				if (rec.len == 0 || rec.gen != m_wyRingGen)
					continue;
				if ((uint64)rec.cacheOff + rec.len > m_wyRingCacheSize)
					continue;
				l_validRecs++;
				const uint64 l_begin = rec.cacheOff;
				const uint64 l_end = l_begin + rec.len;
				l_rawBytes += rec.len;
				// First claimed interval with end > l_begin
				auto it = std::lower_bound(l_copied.begin(), l_copied.end(), l_begin,
					[](const CopiedRange& cr, uint64 val) { return cr.end < val; });
				// Emit only sub-ranges NOT already covered by a newer record
				uint64 l_cursor = l_begin;
				auto scan = it;
				while (scan != l_copied.end() && scan->begin < l_end)
				{
					if (l_cursor < scan->begin)
					{
						const uint64 l_segLen = scan->begin - l_cursor;
						VkBufferCopy r{};
						r.srcOffset = rec.ringOff + (l_cursor - l_begin);
						r.dstOffset = l_cursor;
						r.size = l_segLen;
						l_batch.push_back(r);
						l_dedupBytes += l_segLen;
					}
					if (scan->end > l_cursor)
						l_cursor = scan->end;
					++scan;
				}
				if (l_cursor < l_end)
				{
					const uint64 l_segLen = l_end - l_cursor;
					VkBufferCopy r{};
					r.srcOffset = rec.ringOff + (l_cursor - l_begin);
					r.dstOffset = l_cursor;
					r.size = l_segLen;
					l_batch.push_back(r);
					l_dedupBytes += l_segLen;
				}
				// Merge [l_begin, l_end] into sorted disjoint l_copied (including touching neighbors)
				uint64 l_mBegin = l_begin;
				uint64 l_mEnd = l_end;
				auto mEnd = it;
				while (mEnd != l_copied.end() && mEnd->begin <= l_end)
				{
					if (mEnd->begin < l_mBegin) l_mBegin = mEnd->begin;
					if (mEnd->end > l_mEnd) l_mEnd = mEnd->end;
					++mEnd;
				}
				if (it == mEnd)
				{
					l_copied.insert(it, { l_mBegin, l_mEnd });
				}
				else
				{
					it->begin = l_mBegin;
					it->end = l_mEnd;
					if (it + 1 != mEnd)
						l_copied.erase(it + 1, mEnd);
				}
				rec.stale = 0;
			}
			if (!l_batch.empty())
			{
				std::sort(l_batch.begin(), l_batch.end(), [](const VkBufferCopy& a, const VkBufferCopy& b) {
					return a.dstOffset < b.dstOffset;
				});
				if (l_merged.capacity() < l_batch.size()) l_merged.reserve(l_batch.size());
				for (const VkBufferCopy& r : l_batch)
				{
					if (!l_merged.empty() &&
						l_merged.back().dstOffset + l_merged.back().size == r.dstOffset &&
						l_merged.back().srcOffset + l_merged.back().size == r.srcOffset)
					{
						l_merged.back().size += r.size;
					}
					else
					{
						l_merged.push_back(r);
					}
				}
				bool l_usedScatter = false;
				if (m_wyRingScatterReady && m_wyRingScatterSpanCur != 0 &&
					HasCommandBufferFinished(m_wyRingScatterLastCmdId))
				{
					m_wyRingScatterSpanCur = 0;
					m_wyRingScatterSpanResets++;
				}
				if (m_wyRingScatterReady && m_state.activeRenderpassFBO != nullptr)
						m_wyRingScatterPassOpenSkips++;
					if (m_wyRingScatterReady && m_state.activeRenderpassFBO == nullptr && m_wyRingScatterSpanCur < kWyRingScatterSpanCap)
				{
					static thread_local std::vector<uint32> l_spans;
					static thread_local std::vector<VkBufferCopy> l_unaligned;
					l_spans.clear();
					l_unaligned.clear();
					for (const VkBufferCopy& r : l_merged)
					{
						if (((r.srcOffset | r.dstOffset | r.size) & 3ull) == 0ull && r.size > 0)
						{
							uint64 sOff = r.srcOffset, dOff = r.dstOffset, rem = r.size;
							while (rem > 0)
							{
								const uint64 chunk = std::min<uint64>(rem, 4096ull);
								l_spans.push_back((uint32)(sOff >> 2));
								l_spans.push_back((uint32)(dOff >> 2));
								l_spans.push_back((uint32)(chunk >> 2));
								l_spans.push_back(0u);
								sOff += chunk;
								dOff += chunk;
								rem -= chunk;
							}
						}
						else if (r.size > 0)
						{
							l_unaligned.push_back(r);
						}
					}
					const uint32 l_spanCnt = (uint32)(l_spans.size() / 4);
					if (l_spanCnt > 0 && l_spanCnt <= kWyRingScatterSpanCap - m_wyRingScatterSpanCur)
					{
						l_usedScatter = true;
						// Do not reuse spans until the last command buffer referencing them finishes.
						const uint32 l_spanBase = m_wyRingScatterSpanCur;
						memcpy(m_wyRingScatterSpanPtr + (size_t)l_spanBase * 4u, l_spans.data(), (size_t)l_spans.size() * sizeof(uint32));
						m_wyRingScatterSpanCur += l_spanCnt;
						m_wyRingScatterLastCmdId = GetCurrentCommandBufferId();
						m_wyRingScatterDispatchCalls++;
						m_wyRingScatterDispatchSpans += l_spanCnt;
						if (m_wyRingScatterSpanCur > m_wyRingScatterMaxSpanCur)
							m_wyRingScatterMaxSpanCur = m_wyRingScatterSpanCur;

						// Pre-barrier: make prior graphics/transfer accesses and host writes visible to compute scatter (+ transfer if unaligned tail)
						VkMemoryBarrier mbPre{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
						mbPre.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
							VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
							VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
							VK_ACCESS_HOST_WRITE_BIT;
						mbPre.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | (l_unaligned.empty() ? 0u : (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT));
						const VkPipelineStageFlags preSrc = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
							VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
							VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
						const VkPipelineStageFlags preDst = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (l_unaligned.empty() ? 0u : VK_PIPELINE_STAGE_TRANSFER_BIT);
						vkCmdPipelineBarrier(m_state.currentCommandBuffer, preSrc, preDst, 0, 1, &mbPre, 0, nullptr, 0, nullptr);

						const sint32 p1 = wyGpuProbeBegin(0xFE000011u);
						vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_wyRingScatterPipe);
						vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_wyRingScatterPipeLayout, 0, 1, &m_wyRingScatterDS, 0, nullptr);
						uint32 l_off = 0;
						while (l_off < l_spanCnt)
						{
							const uint32 l_batchCnt = std::min<uint32>(l_spanCnt - l_off, 65535u);
							const uint32 pc[2] = { l_spanBase + l_off, l_batchCnt };
							vkCmdPushConstants(m_state.currentCommandBuffer, m_wyRingScatterPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
							vkCmdDispatch(m_state.currentCommandBuffer, l_batchCnt, 1, 1);
							l_off += l_batchCnt;
						}
						if (!l_unaligned.empty())
							vkCmdCopyBuffer(m_state.currentCommandBuffer, m_wyRing, m_bufferCache, (uint32)l_unaligned.size(), l_unaligned.data());
						wyGpuProbeEnd(p1);

						VkMemoryBarrier mbPost{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
						mbPost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | (l_unaligned.empty() ? 0u : VK_ACCESS_TRANSFER_WRITE_BIT);
						mbPost.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
							VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
							VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
							VK_ACCESS_HOST_READ_BIT;
						const VkPipelineStageFlags postSrc = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (l_unaligned.empty() ? 0u : VK_PIPELINE_STAGE_TRANSFER_BIT);
						const VkPipelineStageFlags postDst = VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
							VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
							VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
						vkCmdPipelineBarrier(m_state.currentCommandBuffer, postSrc, postDst, 0, 1, &mbPost, 0, nullptr, 0, nullptr);
					}
				}
				if (!l_usedScatter)
				{
					if (m_wyRingScatterReady)
						m_wyRingScatterFallbackCalls++;
					wyBarrierRingCopyBegin();
					const sint32 p1 = wyGpuProbeBegin(0xFE000011u);
					vkCmdCopyBuffer(m_state.currentCommandBuffer, m_wyRing, m_bufferCache, (uint32)l_merged.size(), l_merged.data());
					wyGpuProbeEnd(p1);
					wyBarrierRingCopyDone();
				}
				if (m_wyRingScatterReady && LatteGPUState.frameCounter >= m_wyRingScatterStatFrame + 300)
				{
					m_wyRingScatterStatFrame = LatteGPUState.frameCounter;
					cemuLog_log(LogType::Force, "WYRINGSCAT f={} calls={} spans={} resets={} fallback={} passSkip={} maxSpan={} cur={}",
						LatteGPUState.frameCounter, m_wyRingScatterDispatchCalls, m_wyRingScatterDispatchSpans,
						m_wyRingScatterSpanResets, m_wyRingScatterFallbackCalls, m_wyRingScatterPassOpenSkips,
						m_wyRingScatterMaxSpanCur, m_wyRingScatterSpanCur);
				}
			}
			if (l_logThis)
			{
				s_wyRfLog++;
				cemuLog_log(LogType::Force, "WYRINGFLUSH mode=coalesce f={} recs={} valid={} rawB={} dedupB={} parts={} merged={}",
					LatteGPUState.frameCounter, l_n, l_validRecs, l_rawBytes, l_dedupBytes, (uint32)l_batch.size(), (uint32)l_merged.size());
			}
			m_wyRingPendingRecs.clear();
			performanceMonitor.wyRingFlush++;
			performanceMonitor.wyRingFlushItems += l_n;
			return;
		}
		wyBarrierRingCopyBegin();
		bool anyCopied = false;
		uint32 l_oldSplits = 0, l_oldRegions = 0;
		uint64 l_oldBytes = 0;
		auto l_flushBatch = [&]() {
			if (!l_batch.empty())
			{
				vkCmdCopyBuffer(m_state.currentCommandBuffer, m_wyRing, m_bufferCache, (uint32)l_batch.size(), l_batch.data());
				l_batch.clear();
				anyCopied = true;
			}
		};
		for (uint32 recIdx : m_wyRingPendingRecs)
		{
			if (recIdx >= (uint32)m_wyRingRecs.size())
				continue;
			WyRingRec& rec = m_wyRingRecs[recIdx];
			if (rec.len == 0 || rec.gen != m_wyRingGen)
				continue;
			if ((uint64)rec.cacheOff + rec.len > m_wyRingCacheSize)
				continue;
			const uint64 l_begin = rec.cacheOff;
			const uint64 l_end = l_begin + rec.len;
			bool l_overlaps = false;
			for (const auto& cr : l_copied)
			{
				if (l_begin < cr.end && cr.begin < l_end)
				{
					l_overlaps = true;
					break;
				}
			}
			if (l_overlaps)
			{
				l_oldSplits++;
				l_flushBatch();
				if (anyCopied)
				{
					VkMemoryBarrier tmb{};
					tmb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
					tmb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					tmb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					vkCmdPipelineBarrier(m_state.currentCommandBuffer,
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
						0, 1, &tmb, 0, nullptr, 0, nullptr);
				}
				l_copied.clear();
			}
			VkBufferCopy region{};
			region.srcOffset = rec.ringOff;
			region.dstOffset = rec.cacheOff;
			region.size = rec.len;
			l_batch.push_back(region);
			l_copied.push_back({ l_begin, l_end });
			l_oldRegions++;
			l_oldBytes += rec.len;
			rec.stale = 0;
		}
		l_flushBatch();
		if (anyCopied)
			wyBarrierRingCopyDone();
		if (l_logThis)
		{
			s_wyRfLog++;
			cemuLog_log(LogType::Force, "WYRINGFLUSH mode=legacy f={} recs={} rawB={} regions={} splits={}",
				LatteGPUState.frameCounter, l_n, l_oldBytes, l_oldRegions, l_oldSplits);
		}
		m_wyRingPendingRecs.clear();
		performanceMonitor.wyRingFlush++;
		performanceMonitor.wyRingFlushItems += l_n;
	}

void VulkanRenderer::wyRingFlushIfPossible()
{
	if (!m_wyRingActive || m_wyRingPendingRecs.empty())
		return;
	if (m_state.activeRenderpassFBO != nullptr)
		return;
	wyRingFlushPending();
}

// OE349fix2-diag: bookkeeping for the host-visible buffer cache fast path. m_bchPtr is the exact
// buffer every in-flight draw binds, so a plain memcpy here replaces bytes a frame that has been
// submitted but not finished may still read: the draw is not dropped, it just consumes the wrong
// vertices/matrices for that frame. Page granularity matches the cache page size.
void VulkanRenderer::bchTrackWrite(uint32 off, uint32 size)
{
	if (m_bchPageFrame == nullptr || size == 0)
		return;
	const uint32 l_first = off / kWyRingPageSize;
	const uint32 l_last = (off + size + kWyRingPageSize - 1) / kWyRingPageSize;
	if (l_last > m_bchPageCount)
		return;
	// Note: diagnostic-only page tracking; uint16 frame stamp wraps every 65536 frames.
	const uint16 l_now = (uint16)m_wyRingFrameNo;
	const uint16 l_window = (uint16)(m_wyInflightDepth + 1);
	for (uint32 i = l_first; i < l_last; ++i)
	{
		const uint16 l_prev = m_bchPageFrame[i];
		if (l_prev == l_now)
			performanceMonitor.wyBchSame++;
		else if (l_prev != 0 && (uint16)(l_now - l_prev) <= l_window)
			performanceMonitor.wyBchInflight++;
		m_bchPageFrame[i] = l_now;
	}
}

// OE349fix: first byte of the ring range that may still be referenced by in-flight draws.
// Present() waits for the command buffer of frame (F-1-depth) at the end of frame F-1, so while the
// CPU records frame F every frame <= F-1-depth is finished on the GPU. The frames that may still
// read ring bytes are therefore F-depth .. F-1, i.e. everything written since the cursor stood at
// base(F-depth). UINT32_MAX means "the live range reaches into an older lap and the current lap
// head is live too" -> no byte may be reused yet.
uint32 VulkanRenderer::wyRingInflightBegin() const
{
	if (m_wyInflightDepth == 0)
		return 0;
	if (m_wyRingFrameNo < m_wyInflightDepth)
		return 0; // ramp-up: every upload so far can still be in flight
	const uint32 l_idx = (uint32)((m_wyRingFrameNo - m_wyInflightDepth) & 15);
	if (m_wyRingFrameLap[l_idx] != m_wyRingGen)
		return UINT32_MAX;
	return m_wyRingFrameBase[l_idx];
}

// OE374: 切换到下一个 ring 区域。只在没有 open pass、且目标区域最后一次被使用已经超过
// inflight 深度时允许，保证已录制（在途帧或当前帧早先 draw）引用的旧槽不会被覆盖。
bool VulkanRenderer::wyRingTryRotateRegion()
{
	if (!m_wyRingActive || m_wyRingPtr == nullptr)
		return false;
	if (m_state.activeRenderpassFBO != nullptr)
		return false; // flush pending 需要 copy command，不能在 pass 内做
	const uint32 l_next = (m_wyRingCurRegion + 1) % kWyRingRegionCount;
	// OE375: frame 0 is a valid lastUse, so a separate "used" flag is required.
	if (m_wyRingRegionUsed[l_next] && m_wyRingFrameNo <= (uint64)m_wyRingRegionLastUse[l_next] + m_wyInflightDepth)
	{
		performanceMonitor.wyRingDecline++;
		return false;
	}
	// B-1R: recyclable region is about to re-enter service; drop every old bitmap unit so
	// no stale valid bit can survive across a ring lap before new uploads re-mark their slots.
	const uint64 l_nextBase = (uint64)kWyRingScratchSize + (uint64)l_next * kWyRingRegionSize;
	if (l_nextBase < (uint64)kWyRingSize)
	{
		const uint32 l_clrSize = (uint32)std::min<uint64>(kWyRingRegionSize, (uint64)kWyRingSize - l_nextBase);
		wyRingShadowClearRange((uint32)l_nextBase, l_clrSize);
		if (m_wyRingShadowBits != nullptr && m_wyRingShadowSize != 0)
		{
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT

			bool l_injected = false;
			if (WyRingShadowMissClearEnabled() && !s_wyRingShadowMissWrapDone.exchange(true, std::memory_order_relaxed))
			{
				const uint32 l_u0 = (uint32)l_nextBase >> WyRingShadowBits::kUnitShift;
				m_wyRingShadowBits[l_u0 >> 6] |= (uint64(1) << (l_u0 & 63u));
				l_injected = true;
				cemuLog_log(LogType::Force, "[US] diag missed-clear injected wrap ringOff=0x{:x} len={}", (uint32)l_nextBase, l_clrSize);
			}
#endif
			performanceMonitor.wyRingShadowWrapClears++;
			if (WyRingShadowBits::AnyValid(m_wyRingShadowBits, m_wyRingShadowSize, (uint32)l_nextBase, l_clrSize))
			{
				performanceMonitor.wyRingShadowWrapBad++;
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
				if (l_injected)
					wyRingShadowClearRange((uint32)l_nextBase, l_clrSize);
#endif
			}
		}
	}
	// 当前区域离开前把尚未镜像的记录按顺序回写，保证以后无法解析旧记录时 mirror 是最新的
	m_wyRingRegionLastUse[m_wyRingCurRegion] = (uint32)m_wyRingFrameNo;
	m_wyRingRegionUsed[m_wyRingCurRegion] = true;
	wyRingFlushPending();
	m_wyRingGen++; // 旧代记录/fill snapshot 全部失效；旧区域内容保留到轮转回来时才复用
	g_wyRingGenSerial = m_wyRingGen;
	wyRingClearGenRecords();
	m_wyRingCurRegion = l_next;
	m_wyRingCur = (uint64)kWyRingScratchSize + (uint64)l_next * kWyRingRegionSize;
	m_wyRingLapLimit = (uint32)std::min<uint64>(kWyRingSize, m_wyRingCur + kWyRingRegionSize);
	performanceMonitor.wyRingWrap++;
	performanceMonitor.wyRingHop++;
	return true;
}

// OE349fix: hand out `aligned` ring bytes for a CPU memcpy without ever overwriting a byte that a
// submitted-but-unfinished frame may still read. OE374: 分配限制在当前轮转区域内，区域满时尝试切到
// 下一个已确认安全的区域；无法轮转时回退 staging allocator（queue-ordered）。
bool VulkanRenderer::wyRingReserve(uint64 aligned, uint32& outOff)
{
	if (!m_wyRingActive || m_wyRingPtr == nullptr || aligned == 0 || aligned > kWyRingRegionSize)
		return false;
	const uint32 l_need = (uint32)aligned;
	for (uint32 l_attempt = 0; l_attempt < kWyRingRegionCount; ++l_attempt)
	{
		// 轮转目标区域从 scratch 之后开始，留出对齐余量后仍要能容纳本次分配
		if (m_wyRingCur + l_need <= m_wyRingLapLimit)
		{
			outOff = (uint32)m_wyRingCur;
			m_wyRingCur += l_need;
			return true;
		}
		if (!wyRingTryRotateRegion())
		{
			performanceMonitor.wyRingDecline++;
			return false;
		}
	}
	performanceMonitor.wyRingDecline++;
	return false;
}

// A bind can use a ring slot only if the entire range lies inside ONE upload of the current
// generation whose mirror copy is stale (if the mirror is fresh, binding it is just as good).
bool VulkanRenderer::wyRingResolve(uint32 cacheOff, uint32 size, VkBuffer& outBuf, uint32& outOff, WyRingFindDbg* dbg, uint32* outRecId)
{
	// OE373: 用精确上传记录+256B 归属表解析完整 binding，避免同页其他上传覆盖元数据后错误 spill
	const uint32 l_recId = wyRingFindRecordForRange(cacheOff, size, dbg);
	if (outRecId)
		*outRecId = 0;
	if (l_recId == 0)
		return false;
	const WyRingRec& rec = m_wyRingRecs[l_recId - 1];
	outBuf = m_wyRing;
	outOff = rec.ringOff + (cacheOff - rec.cacheOff);
	if (outRecId)
		*outRecId = l_recId;
	return true;
}

// OE375c: build an immutable CPU snapshot for a vertex binding whose range is fully covered by one or
// more current-generation CPU upload records but does not fit in a single record.  Ring memory is
// host-visible/coherent, so the copy is a plain memcpy into fresh ring space and does not end the
// render pass.  Any range byte whose newest authority is not a valid ring record (mirror/GPU writes,
// partial overlap within a 256B unit, old generation) fails conservatively and keeps the spill path.
bool VulkanRenderer::wyRingAssembleVertexRange(uint32 cacheOff, uint32 size, uint32& outRingOff, bool allowMirrorOnlySkip, uint32 wyAsmSource, uint32* outSnapSlot)
{
	if (outSnapSlot)
		*outSnapSlot = 0xFFFFFFFFu;
	if (WyCmdStatsEnabled())
		performanceMonitor.c1AsmCalls.fetch_add(1, std::memory_order_relaxed);
	const bool l_prof = WyPerf_DrawProfEnabled();
	const bool l_asmProf = WyPerf_VtxAsmProfEnabled();
	const uint32 l_asmSrc = wyAsmSource < 3u ? wyAsmSource : 2u;
	// OE384: read-only per-call outcome buckets (no clocks). outcome: 0=exact hit, 1=single direct,
	// 2=actual rebuild, 3=mirror-only skip fallback, 4=other failure.
	uint32 l_asmOutcome = 4;
	uint32 l_asmTry = 0;
	uint32 l_asmMixMask = 0;
	uint32 l_asmCpuCopyCalls = 0;
	uint64 l_asmCpuCopyBytes = 0;
	uint64 l_asmGpuCopyBytes = 0;
	const bool l_fast = WyPerf_VtxSnapFastEnabled();
	const bool l_vtxSnapGuard = WyPerf_VtxSnapGuardEnabled();
	// B-1 gate (Copilot blocker 1): only vertex-buffer assembly (source 0/1) may use the CPU
	// shadow source; uniform snapshots (source 2) stay on the original ring path.
	const bool l_shadowSrc = WyPerf_VtxShadowSrcEnabled() && wyAsmSource < 2u;
	const bool l_ringShadow = l_shadowSrc && wyRingShadowActive(); // B-1R: ring-addressed shadow (legacy guest-shadow record source retired)
	const bool l_shadowDiag = l_ringShadow && WyPerf_VtxShadowDiagEnabled();
	const bool l_baseDiag = WyPerf_VtxBaseDiagEnabled();
	performanceMonitor.wyVtxSnapLastMirrorOnly = 0;
	// OE381g: index-off mode keeps the original 2048-slot scan window and performs no map maintenance,
	// so debug.andwellu.vtxsnapfast=0 is again a meaningful A/B baseline.
	const uint32 l_snapCap = l_fast ? kWyRingVtxSnapCount : 2048u;
	uint64 l_snapScans = 0;
	uint64 l_recScans = 0;
	const auto finish = [&](bool result) -> bool
	{
		if (l_prof)
		{
			performanceMonitor.wyVbAsmSnapScan += l_snapScans;
			performanceMonitor.wyVbAsmRecScan += l_recScans;
		}
		if (l_asmProf)
		{
			auto& l_pm = performanceMonitor;
			l_pm.wyAsmProfSrcCalls[l_asmSrc]++;
			if (l_asmTry)
			{
				l_pm.wyAsmProfTry++;
				l_pm.wyAsmProfSrcTry[l_asmSrc]++;
			}
			else
			{
				l_pm.wyAsmProfInvalid++;
			}
			l_pm.wyAsmProfOut[l_asmSrc][l_asmOutcome]++;
			l_pm.wyAsmProfCpuCopyCalls[l_asmSrc][l_asmOutcome] += l_asmCpuCopyCalls;
			l_pm.wyAsmProfCpuCopyBytes[l_asmSrc][l_asmOutcome] += l_asmCpuCopyBytes;
			l_pm.wyAsmProfGpuCopyBytes[l_asmSrc][l_asmOutcome] += l_asmGpuCopyBytes;
			l_pm.wyAsmProfRecScans[l_asmSrc][l_asmOutcome] += l_recScans;
			if (l_asmOutcome == 2)
			{
				const uint32 l_m = l_asmMixMask & 7u;
				l_pm.wyAsmProfMixCalls[l_asmSrc][l_m]++;
				l_pm.wyAsmProfMixBytes[l_asmSrc][l_m] += size;
				l_pm.wyAsmProfMixCpuCopyCalls[l_asmSrc][l_m] += l_asmCpuCopyCalls;
				l_pm.wyAsmProfMixCpuCopyBytes[l_asmSrc][l_m] += l_asmCpuCopyBytes;
				l_pm.wyAsmProfMixGpuCopyBytes[l_asmSrc][l_m] += l_asmGpuCopyBytes;
			}
		}
		return result;
	};
	if (!m_wyRingActive || m_wyRingPtr == nullptr || size == 0 || m_wyRingOwner.empty())
		return finish(false);
	if ((uint64)cacheOff + (uint64)size > (uint64)m_wyRingCacheSize)
		return finish(false);
	l_asmTry = 1;
	performanceMonitor.wyVtxSnapTry++;
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	const uint64 l_key = ((uint64)cacheOff << 32) | (uint64)size;
	// OE381c: promote completed GPU-copy snapshots in build order. Newest slots can be rebuilt every
	// frame before their own fence window elapses; queued older slots still become CPU-readable bases.
	const auto l_drainPending = [&]()
	{
		while (m_wyRingVtxSnapPendingHead < m_wyRingVtxSnapPending.size())
		{
			const WyRingVtxSnapPending e = m_wyRingVtxSnapPending[m_wyRingVtxSnapPendingHead];
			if (e.slot >= kWyRingVtxSnapCount)
			{
				m_wyRingVtxSnapPendingHead++;
				continue;
			}
			WyRingVertexSnap& snap = m_wyRingVtxSnaps[e.slot];
			if (snap.serial != e.serial || snap.gen != m_wyRingGen || snap.gpuCopyPending == 0)
			{
				m_wyRingVtxSnapPendingHead++;
				continue;
			}
			// OE381g: promote only after the exact command buffer holding the mirror copy has
			// actually completed (fence-polled count), not merely after a frame-count estimate.
			if (!HasCommandBufferFinished(snap.builtCmdBufferId))
				break;
			m_wyRingVtxSnapPendingHead++;
			snap.cpuReadable = 1;
			snap.gpuCopyPending = 0;
			performanceMonitor.wyVtxSnapPromoted++;
			const uint64 l_pkey = ((uint64)snap.cacheOff << 32) | (uint64)snap.size;
			auto l_cit = m_wyRingVtxSnapCpuMap.find(l_pkey);
			bool l_set = true;
			if (l_cit != m_wyRingVtxSnapCpuMap.end() && l_cit->second < kWyRingVtxSnapCount)
			{
				const WyRingVertexSnap& cs = m_wyRingVtxSnaps[l_cit->second];
				if (cs.cpuReadable != 0 && cs.gen == m_wyRingGen && cs.cacheOff == snap.cacheOff &&
					cs.size == snap.size && cs.invSeq == snap.invSeq && cs.builtRecCount >= snap.builtRecCount)
					l_set = false;
			}
			if (l_set)
				m_wyRingVtxSnapCpuMap[l_pkey] = e.slot;
		}
		if (m_wyRingVtxSnapPendingHead > 256 &&
			m_wyRingVtxSnapPendingHead * 2 >= m_wyRingVtxSnapPending.size())
		{
			m_wyRingVtxSnapPending.erase(m_wyRingVtxSnapPending.begin(),
				m_wyRingVtxSnapPending.begin() + (ptrdiff_t)m_wyRingVtxSnapPendingHead);
			m_wyRingVtxSnapPendingHead = 0;
		}
	};
	if (l_fast)
		l_drainPending();
	// OE381: opt-in O(1) lookup + incremental newer-record validation for direct hits.
	// Misses/invalid candidates still fall through to the original full scan and base selection,
	// so single-slot index loss can only cost time, never correctness.
	uint32 l_fastSlot = kWyRingVtxSnapCount;
	WyRingVertexSnap* l_fastSnap = nullptr;
	bool l_fastMapEntry = false;
	if (l_fast)
	{
		auto l_mpIt = m_wyRingVtxSnapMap.find(l_key);
		if (l_mpIt != m_wyRingVtxSnapMap.end() && l_mpIt->second < kWyRingVtxSnapCount)
		{
			l_fastMapEntry = true;
			WyRingVertexSnap& snap = m_wyRingVtxSnaps[l_mpIt->second];
			if (snap.gen == m_wyRingGen && snap.cacheOff == cacheOff && snap.size == size &&
				snap.invSeq == m_wyRingInvalidateSeq && snap.builtRecCount <= (uint32)m_wyRingRecs.size() &&
				snap.validatedRecCount >= snap.builtRecCount && snap.validatedRecCount <= (uint32)m_wyRingRecs.size())
			{
				l_fastSlot = l_mpIt->second;
				l_fastSnap = &snap;
				if (snap.directHitBlocked == 0)
				{
					const bool touched = (snap.validatedRecCount < (uint32)m_wyRingRecs.size()) &&
						wyRingRangeOverlapsLiveRecord(cacheOff, size, snap.validatedRecCount, &l_recScans);
					if (!touched)
					{
						snap.validatedRecCount = (uint32)m_wyRingRecs.size();
						performanceMonitor.wyVtxSnapHit++;
						l_asmOutcome = 0;
						outRingOff = snap.ringOff;
						if (outSnapSlot)
							*outSnapSlot = l_fastSlot;
						return finish(true);
					}
					// Keep the snapshot usable as a CPU base; it just cannot be reused as a direct hit.
					snap.directHitBlocked = 1;
				}
			}
		}
	}
	if (l_fast && l_fastSnap == nullptr)
	{
		performanceMonitor.wyVtxSnapMapMiss++;
		if (l_fastMapEntry)
			performanceMonitor.wyVtxSnapMapStale++;
		else
			performanceMonitor.wyVtxSnapMapAbsent++;
	}
	// G-2B Round 10: O(1) whole-range CPU-shadow assembly fast path.
	// When m_wyCpuShadow has valid bytes for the entire [cacheOff, cacheOff+size), it already holds
	// the exact chronological newest state (uploads + bufferCache_copy; streamout invalidates).
	// One sequential cached-RAM -> WC ring memcpy replaces bucket walks, gap splitting, and piece loops.
	if (l_fast && !m_wyRingAlias && !l_asmProf && !l_shadowDiag && !l_baseDiag &&
		m_wyCpuShadow != nullptr && wyCpuShadowRangeValid(cacheOff, size))
	{
		const uint32 l_alignedFast = (size + 255u) & ~255u;
		if (l_alignedFast <= kWyRingRegionSize && m_wyRingCur + (uint64)l_alignedFast <= (uint64)m_wyRingLapLimit)
		{
			const uint32 l_ringOffFast = (uint32)m_wyRingCur;
			m_wyRingCur += l_alignedFast;
			std::memcpy(m_wyRingPtr + l_ringOffFast, m_wyCpuShadow + cacheOff, size);
			if (l_ringShadow && wyRingShadowActive() && (uint64)l_ringOffFast + l_alignedFast <= (uint64)m_wyRingShadowSize)
				wyRingShadowClearRange(l_ringOffFast, l_alignedFast);
			const uint32 l_slotFast = m_wyRingVtxSnapCur;
			WyRingVertexSnap& snapFast = m_wyRingVtxSnaps[l_slotFast];
			if (snapFast.size != 0 && snapFast.gen == m_wyRingGen)
			{
				const uint64 l_oldKeyFast = ((uint64)snapFast.cacheOff << 32) | (uint64)snapFast.size;
				auto l_oldItFast = m_wyRingVtxSnapMap.find(l_oldKeyFast);
				if (l_oldItFast != m_wyRingVtxSnapMap.end() && l_oldItFast->second == l_slotFast)
					m_wyRingVtxSnapMap.erase(l_oldItFast);
				auto l_oldCpuItFast = m_wyRingVtxSnapCpuMap.find(l_oldKeyFast);
				if (l_oldCpuItFast != m_wyRingVtxSnapCpuMap.end() && l_oldCpuItFast->second == l_slotFast)
					m_wyRingVtxSnapCpuMap.erase(l_oldCpuItFast);
			}
			m_wyRingVtxSnapCur = (l_slotFast + 1) % l_snapCap;
			if (l_slotFast + 1 > m_wyRingVtxSnapActiveCount)
				m_wyRingVtxSnapActiveCount = l_slotFast + 1;
			const bool l_wasAlreadyLiveFast = (snapFast.size != 0 && snapFast.gen == m_wyRingGen);
			snapFast.cacheOff = cacheOff;
			snapFast.size = size;
			snapFast.ringOff = l_ringOffFast;
			snapFast.gen = m_wyRingGen;
			if (!l_wasAlreadyLiveFast)
				m_wyRingVtxSnapLiveSlots.push_back(l_slotFast);
			snapFast.builtRecCount = (uint32)m_wyRingRecs.size();
			snapFast.validatedRecCount = (uint32)m_wyRingRecs.size();
			snapFast.directHitBlocked = 0;
			snapFast.invSeq = m_wyRingInvalidateSeq;
			snapFast.cpuReadable = 1u;
			snapFast.gpuCopyPending = 0u;
			snapFast.builtFrameNo = m_wyRingFrameNo;
			snapFast.builtCmdBufferId = GetCurrentCommandBufferId();
			snapFast.serial = ++m_wyRingVtxSnapSerial;
			if (snapFast.serial == 0)
				snapFast.serial = ++m_wyRingVtxSnapSerial;
			m_wyRingVtxSnapMap[l_key] = l_slotFast;
			m_wyRingVtxSnapCpuMap[l_key] = l_slotFast;
			outRingOff = l_ringOffFast;
			if (outSnapSlot)
				*outSnapSlot = l_slotFast;
			performanceMonitor.wyVtxSnapCover++;
			performanceMonitor.wyVtxSnapOk++;
			performanceMonitor.wyVtxSnapBytes += size;
			l_asmOutcome = 2;
			return finish(true);
		}
	}
	// Cache hit: exact range, same generation, no drop/invalidate since built, and no newer valid
	// record overlapping the range. Unrelated uploads elsewhere do not invalidate the snapshot.
	// OE381: with the opt-in index enabled, map miss means a fresh build is required; rebuilding
	// from records+mirror is correct without a linear 2048/8192-slot fallback scan. Keep the original
	// linear path for the default (index-off) mode so A/B compares the untouched baseline behavior.
	if (!l_fast)
	{
		for (uint32 i = 0; i < l_snapCap; ++i)
		{
			l_snapScans++;
			WyRingVertexSnap& snap = m_wyRingVtxSnaps[i];
			if (snap.gen != m_wyRingGen || snap.cacheOff != cacheOff || snap.size != size ||
				snap.invSeq != m_wyRingInvalidateSeq || snap.builtRecCount > (uint32)m_wyRingRecs.size())
				continue;
			bool touched = false;
			for (uint32 r = snap.builtRecCount; r < (uint32)m_wyRingRecs.size(); ++r)
			{
				l_recScans++;
				const WyRingRec& rec = m_wyRingRecs[r];
				if (rec.gen == m_wyRingGen && rec.len != 0 &&
					(uint64)rec.cacheOff < l_end && (uint64)cacheOff < (uint64)rec.cacheOff + rec.len)
				{
					touched = true;
					break;
				}
			}
			if (!touched)
			{
				snap.validatedRecCount = (uint32)m_wyRingRecs.size();
				performanceMonitor.wyVtxSnapHit++;
				l_asmOutcome = 0;
				outRingOff = snap.ringOff;
				return finish(true);
			}
		}
	}
	// OE375c5: when the range is rebuilt only because newer upload records overlap it, reuse the
	// newest same-generation snapshot as the base image. Its ring slot is host-readable and still
	// immutable for all in-flight frames, so bytes not overwritten by newer records (including any
	// mirror-sourced gap bytes) are copied CPU-side with no GPU copy and no render pass break.
	// OE375c9: only CPU-written snapshots may be read back as a CPU base. A snapshot whose gaps were
	// filled by vkCmdCopyBuffer is still being written / may not have completed on the GPU yet; reading
	// its ring slot with memcpy is a race even though ring memory is host-visible and coherent.
	uint32 l_baseIdx = kWyRingVtxSnapCount;
	uint32 l_baseRecCount = 0;
	uint32 l_baseRingOff = 0;
	// OE381: index points to the newest live slot for the key; when it is CPU-readable it is the
	// same highest-builtRecCount candidate the linear scan would choose. Otherwise use the tracked
	// newest CPU-readable slot, then fall back to the full scan for safety.
	if (l_fastSnap != nullptr && l_fastSnap->cpuReadable != 0)
	{
		performanceMonitor.wyVtxSnapBaseFast++;
		l_baseIdx = l_fastSlot;
		l_baseRecCount = l_fastSnap->builtRecCount;
		l_baseRingOff = l_fastSnap->ringOff;
	}
	else
	{
		auto l_cpuIt = m_wyRingVtxSnapCpuMap.find(l_key);
		if (l_cpuIt != m_wyRingVtxSnapCpuMap.end() && l_cpuIt->second < kWyRingVtxSnapCount)
		{
			const WyRingVertexSnap& cs = m_wyRingVtxSnaps[l_cpuIt->second];
			if (cs.cpuReadable != 0 && cs.gen == m_wyRingGen && cs.cacheOff == cacheOff && cs.size == size &&
				cs.invSeq == m_wyRingInvalidateSeq && cs.builtRecCount <= (uint32)m_wyRingRecs.size())
			{
				performanceMonitor.wyVtxSnapBaseCpuMap++;
				l_baseIdx = l_cpuIt->second;
				l_baseRecCount = cs.builtRecCount;
				l_baseRingOff = cs.ringOff;
			}
		}
	}
	if (!l_fast && l_baseIdx == kWyRingVtxSnapCount)
	{
		performanceMonitor.wyVtxSnapBaseScan++;
		for (uint32 i = 0; i < l_snapCap; ++i)
		{
			l_snapScans++;
			const WyRingVertexSnap& snap = m_wyRingVtxSnaps[i];
			if (snap.cpuReadable == 0)
				continue;
			if (snap.gen != m_wyRingGen || snap.cacheOff != cacheOff || snap.size != size ||
				snap.invSeq != m_wyRingInvalidateSeq || snap.builtRecCount > (uint32)m_wyRingRecs.size())
				continue;
			if (l_baseIdx == kWyRingVtxSnapCount || snap.builtRecCount > l_baseRecCount)
			{
				l_baseIdx = i;
				l_baseRecCount = snap.builtRecCount;
				l_baseRingOff = snap.ringOff;
			}
		}
	}
	const bool l_hasBase = l_baseIdx < kWyRingVtxSnapCount;
	// Build newest-first coverage using exact upload records (not the 256B owner table, which cannot
	// represent several sub-unit uploads in one unit). Any byte not covered by a valid current-gen CPU
	// upload stays uncovered and forces the conservative mirror spill path.
	struct SnapPiece { uint32 dstOff; uint32 srcOff; uint32 len; uint32 fromMirror; uint32 shadowValid; };
	struct Gap { uint64 begin; uint64 end; };
	// C2: reuse per-thread scratch vectors across rebuilds to remove three heap allocations per call.
	// A re-entrant call (if any) falls back to local vectors so the active scratch contents are never clobbered.
	struct WyAsmVtxTlBufs { std::vector<SnapPiece> pieces; std::vector<Gap> gaps; std::vector<uint8> mirrorCpu; bool busy = false; };
	static thread_local WyAsmVtxTlBufs l_asmTl;
	struct WyAsmVtxTlScope
	{
		WyAsmVtxTlBufs* tl;
		WyAsmVtxTlScope(bool use) : tl((use && !l_asmTl.busy) ? &l_asmTl : nullptr) { if (tl) tl->busy = true; }
		~WyAsmVtxTlScope() { if (tl) tl->busy = false; }
	};
	WyAsmVtxTlScope l_asmTlScope(WyC2Enabled());
	std::vector<SnapPiece> l_fallbackPieces;
	std::vector<Gap> l_fallbackGaps;
	std::vector<uint8> l_fallbackMirrorCpu;
	std::vector<SnapPiece>& pieces = l_asmTlScope.tl ? l_asmTlScope.tl->pieces : l_fallbackPieces;
	std::vector<Gap>& gaps = l_asmTlScope.tl ? l_asmTlScope.tl->gaps : l_fallbackGaps;
	std::vector<uint8>& l_mirrorCpu = l_asmTlScope.tl ? l_asmTlScope.tl->mirrorCpu : l_fallbackMirrorCpu;
	pieces.clear();
	if (pieces.capacity() < 16)
		pieces.reserve(16);
	gaps.clear();
	gaps.push_back({ (uint64)cacheOff, l_end });
	const uint32 l_scanFloor = l_hasBase ? l_baseRecCount : 0u;
	static thread_local std::vector<uint32> l_candRecs;
	wyRingCollectOverlappingRecs(cacheOff, size, l_scanFloor, false, l_candRecs, &l_recScans);
	for (uint32 r : l_candRecs)
	{
		if (gaps.empty())
			break;
		const WyRingRec& rec = m_wyRingRecs[r];
		const uint64 rBegin = rec.cacheOff;
		const uint64 rEnd = (uint64)rec.cacheOff + rec.len;
		for (size_t g = 0; g < gaps.size(); )
		{
			const uint64 ovBegin = std::max<uint64>(gaps[g].begin, rBegin);
			const uint64 ovEnd = std::min<uint64>(gaps[g].end, rEnd);
			if (ovEnd <= ovBegin)
			{
				++g;
				continue;
			}
			pieces.push_back({ (uint32)(ovBegin - cacheOff), (uint32)rec.ringOff + (uint32)(ovBegin - rBegin), (uint32)(ovEnd - ovBegin), 0u, rec.shadowValid });
			if (ovBegin == gaps[g].begin && ovEnd == gaps[g].end)
			{
				gaps.erase(gaps.begin() + (ptrdiff_t)g);
				continue;
			}
			if (ovBegin == gaps[g].begin)
			{
				gaps[g].begin = ovEnd;
				++g;
				continue;
			}
			if (ovEnd == gaps[g].end)
			{
				gaps[g].end = ovBegin;
				++g;
				continue;
			}
			const uint64 l_oldEnd = gaps[g].end;
			gaps[g].end = ovBegin;
			gaps.insert(gaps.begin() + (ptrdiff_t)g + 1, Gap{ ovEnd, l_oldEnd });
			++g;
		}
	}
	// OE382: if the whole request is exactly one newest current-generation upload record, bind its
	// ring subrange directly. Copying that same immutable range into a fresh slot only wastes a slot
	// and a memcpy; the source record stays protected by the same in-flight ring lifetime rules.
	// Safety restrictions (Copilot review): only vertex-buffer callers (uniform dynamic offsets use
	// the same assembler but have their own alignment/rollback obligations), not alias mode where
	// uploads overwrite the record in place while draws may still be in flight, and only when the
	// recorded ring offset is aligned to the 4-byte vertex-binding requirement.
	if (WyPerf_VtxSnapDirectBindEnabled() && !m_wyRingAlias && allowMirrorOnlySkip && gaps.empty() && pieces.size() == 1 && pieces[0].fromMirror == 0u &&
		pieces[0].dstOff == 0u && pieces[0].len == size && (pieces[0].srcOff & 3u) == 0u)
	{
		performanceMonitor.wyVtxSnapCover++;
		performanceMonitor.wyVtxSnapOk++;
		performanceMonitor.wyVtxSnapSingleDirect++;
		if (WyPerf_VtxMultiDiagEnabled())
		{
			performanceMonitor.wyVtxMultiDiagSingleReq++;
			performanceMonitor.wyVtxMultiDiagSingleBytes += size;
		}
		outRingOff = pieces[0].srcOff;
		l_asmOutcome = 1;
		return finish(true);
	}
	// OE375c4: a remaining gap without a base snapshot has no valid current-gen CPU upload record,
	// so the mirror is the authoritative source for those bytes (upload fallback / copy / streamout
	// superseded any ring slot). Assemble the snapshot exactly as the conservative fallback would
	// read it: CPU-copy the ring-record pieces and GPU-copy the mirror-only gaps into it once.
	// With a base snapshot the remaining gap bytes come straight from the old snapshot ring slot.
	const bool l_hasMirrorPieces = !gaps.empty() && !l_hasBase;
	const bool l_hadRecordPieces = !pieces.empty();
	if (!gaps.empty())
	{
		for (const Gap& g : gaps)
		{
			if (g.end <= g.begin)
				return finish(false);
			const uint32 l_dstOff = (uint32)(g.begin - cacheOff);
			const uint32 l_len = (uint32)(g.end - g.begin);
			if (l_hasBase)
			{
				pieces.push_back({ l_dstOff, l_baseRingOff + l_dstOff, l_len, 2u, 0u });
				continue;
			}
			if ((g.begin & 3) != 0 || (l_len & 3) != 0 || l_len > 0x7FFFFFFFu)
				return finish(false);
			pieces.push_back({ l_dstOff, (uint32)g.begin, l_len, 1u, 0u });
		}
	}
	// OE381x: opt-in mixed-gap composition diagnostics (debug.andwellu.vtxmixdiag=1)
	static const bool s_wyVtxMixDiag = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.vtxmixdiag", p) > 0 && p[0] == '1';
#else
		return false;
#endif
	}();
	if (s_wyVtxMixDiag && l_hasMirrorPieces && l_hadRecordPieces)
	{
		if (!allowMirrorOnlySkip)
		{
			// OE381y: keep [T] vertex-only; uniform mixed builds counted separately.
			performanceMonitor.wyVtxMixUni++;
		}
		else
		{
		auto& l_mx = performanceMonitor;
		l_mx.wyVtxMixTot++;
		const bool l_mxOpen = (m_state.activeRenderpassFBO != nullptr);
		if (l_mxOpen) l_mx.wyVtxMixOpen++;
		if (!l_hasBase) l_mx.wyVtxMixNoBase++;
		sint32 l_mxSlot = -1;
		for (uint32 i = 0; i < l_mx.wyVtxMixN; ++i)
		{
			if (l_mx.wyVtxMixOff[i] == cacheOff && l_mx.wyVtxMixSize[i] == size)
			{
				l_mxSlot = (sint32)i;
				break;
			}
		}
		if (l_mxSlot < 0)
		{
			if (l_mx.wyVtxMixN < kWyVtxMixMax)
			{
				l_mxSlot = (sint32)l_mx.wyVtxMixN++;
				l_mx.wyVtxMixOff[l_mxSlot] = cacheOff;
				l_mx.wyVtxMixSize[l_mxSlot] = size;
				l_mx.wyVtxMixCnt[l_mxSlot] = 0;
				l_mx.wyVtxMixPieces[l_mxSlot] = 0;
				l_mx.wyVtxMixGaps[l_mxSlot] = 0;
				l_mx.wyVtxMixGapBytes[l_mxSlot] = 0;
				l_mx.wyVtxMixBaseCnt[l_mxSlot] = 0;
				l_mx.wyVtxMixOpenCnt[l_mxSlot] = 0;
				l_mx.wyVtxMixRecSum[l_mxSlot] = 0;
			}
		}
		if (l_mxSlot >= 0)
		{
			uint64 l_gapBytes = 0;
			for (const Gap& g : gaps) l_gapBytes += (g.end - g.begin);
			l_mx.wyVtxMixCnt[l_mxSlot]++;
			l_mx.wyVtxMixPieces[l_mxSlot] += (uint32)pieces.size();
			l_mx.wyVtxMixGaps[l_mxSlot] += (uint32)gaps.size();
			l_mx.wyVtxMixGapBytes[l_mxSlot] += l_gapBytes;
			l_mx.wyVtxMixBaseCnt[l_mxSlot] += l_hasBase ? 1u : 0u;
			l_mx.wyVtxMixOpenCnt[l_mxSlot] += l_mxOpen ? 1u : 0u;
			l_mx.wyVtxMixRecSum[l_mxSlot] += (uint32)m_wyRingRecs.size();
			if (m_state.activeRenderpassFBO)
			{
				const uint32 l_fbo = (uint32)((uintptr_t)m_state.activeRenderpassFBO & 0xFFFFFFFFu);
				const VkExtent2D l_ext = m_state.activeRenderpassFBO->GetExtend();
				VKRObjectRenderPass* l_rp = m_state.activeRenderpassFBO->GetRenderPassObj();
				l_mx.wyVtxMixFbo[l_mxSlot] = l_fbo;
				l_mx.wyVtxMixFboExt[l_mxSlot] = ((uint32)l_ext.width << 16) | (uint32)l_ext.height;
				l_mx.wyVtxMixFboFmt[l_mxSlot] = ((uint32)(l_rp ? l_rp->GetColorFormat(0) : 0) & 0xFFu) |
					(((uint32)(l_rp ? l_rp->GetDepthFormat() : 0) & 0xFFu) << 8);
			}
		}
		}
	}
	// OE381y: vertex-only window-cache shadow simulation (debug.andwellu.vtxwindiag=1)
#if 0 // OE381y2: superseded by restricted actual-mixed-copy model below
	if (allowMirrorOnlySkip && WyPerf_VtxWinDiagEnabled())
	{
		static const struct { uint32 align; uint32 maxWin; uint32 maxExpand; } s_cfg[kWyVtxWinCfgN] = {
			{ 1024u, 2048u, 3u }, { 2048u, 4096u, 3u }, { 4096u, 8192u, 3u } };
		const bool l_mixGap = l_hasMirrorPieces && l_hadRecordPieces;
		uint64 l_mixGapBytes = 0;
		if (l_mixGap)
		{
			for (const Gap& g : gaps) l_mixGapBytes += (g.end - g.begin);
		}
		auto& l_pm = performanceMonitor;
		for (uint32 c = 0; c < kWyVtxWinCfgN; ++c)
		{
			l_pm.wyVtxWinAllReq[c]++;
			if (l_mixGap) l_pm.wyVtxWinMixReq[c]++;
			const uint64 l_align = s_cfg[c].align;
			const uint64 l_winBegin = (uint64)cacheOff & ~(l_align - 1ull);
			const uint64 l_winEnd = (l_end + l_align - 1ull) & ~(l_align - 1ull);
			const uint64 l_winSize = l_winEnd - l_winBegin;
			const bool l_insideAlloc = LatteBufferCache_WyIsCacheRangeInSingleAllocation((uint32)l_winBegin, (uint32)l_winSize);
			const bool l_sizeOk = l_winEnd <= (uint64)m_wyRingCacheSize && l_winSize > 0 && l_winSize <= s_cfg[c].maxWin;
			const bool l_expandOk = l_winSize <= (uint64)size * s_cfg[c].maxExpand;
			if (!l_insideAlloc || !l_sizeOk || !l_expandOk)
			{
				l_pm.wyVtxWinAllBf[c]++;
				if (!l_insideAlloc) l_pm.wyVtxWinAllBfAlloc[c]++;
				else if (!l_sizeOk) l_pm.wyVtxWinAllBfSize[c]++;
				else l_pm.wyVtxWinAllBfExpand[c]++;
				if (l_mixGap)
				{
					l_pm.wyVtxWinMixBf[c]++;
					if (!l_insideAlloc) l_pm.wyVtxWinMixBfAlloc[c]++;
					else if (!l_sizeOk) l_pm.wyVtxWinMixBfSize[c]++;
					else l_pm.wyVtxWinMixBfExpand[c]++;
				}
				continue;
			}
			const uint64 l_wkey = (l_winBegin << 32) | l_winSize;
			auto& l_map = m_wyVtxWinShadow[c];
			auto l_it = l_map.find(l_wkey);
			const uint32 l_recCount = (uint32)m_wyRingRecs.size();
			if (l_it == l_map.end())
			{
				if (l_map.size() > 65536)
					l_map.clear();
				WyVtxWinShadow l_e;
				l_e.gen = m_wyRingGen;
				l_e.builtRecCount = l_recCount;
				l_e.validatedRecCount = l_recCount;
				l_e.invSeq = m_wyRingInvalidateSeq;
				l_map.emplace(l_wkey, l_e);
				l_pm.wyVtxWinAllMiss[c]++;
				l_pm.wyVtxWinBuildWinBytes[c] += l_winSize;
				if (l_mixGap) l_pm.wyVtxWinMixMiss[c]++;
				continue;
			}
			WyVtxWinShadow& l_e = l_it->second;
			if (l_e.gen != m_wyRingGen || l_e.invSeq != m_wyRingInvalidateSeq)
			{
				l_e.gen = m_wyRingGen;
				l_e.builtRecCount = l_recCount;
				l_e.validatedRecCount = l_recCount;
				l_e.invSeq = m_wyRingInvalidateSeq;
				l_pm.wyVtxWinAllMiss[c]++;
				l_pm.wyVtxWinBuildWinBytes[c] += l_winSize;
				if (l_mixGap) l_pm.wyVtxWinMixMiss[c]++;
				continue;
			}
			bool l_touched = false;
			for (uint32 r = l_e.validatedRecCount; r < l_recCount; ++r)
			{
				const WyRingRec& l_rec = m_wyRingRecs[r];
				if (l_rec.gen == m_wyRingGen && l_rec.len != 0 &&
					(uint64)l_rec.cacheOff < l_winEnd && l_winBegin < (uint64)l_rec.cacheOff + l_rec.len)
				{
					l_touched = true;
					break;
				}
			}
			if (l_touched)
			{
				l_e.builtRecCount = l_recCount;
				l_e.validatedRecCount = l_recCount;
				l_pm.wyVtxWinAllConf[c]++;
				l_pm.wyVtxWinBuildWinBytes[c] += l_winSize;
				if (l_mixGap) l_pm.wyVtxWinMixConf[c]++;
			}
			else
			{
				l_e.validatedRecCount = l_recCount;
				l_pm.wyVtxWinAllHit[c]++;
				if (l_mixGap)
				{
					l_pm.wyVtxWinMixHit[c]++;
					l_pm.wyVtxWinMixHitGapBytes[c] += l_mixGapBytes;
					l_pm.wyVtxWinMixHitReqBytes[c] += size;
				}
			}
		}
	}
#endif // OE381y2 old window shadow
	// OE381h: a vertex range with no base snapshot and zero covering records is pure mirror:
	// nothing to assemble. Returning false lets the caller spill (no-op) and bind m_bufferCache
	// directly instead of allocating a snapshot slot, ending the render pass, and copying
	// mirror->ring only to bind those identical bytes. Opt-in and vertex-bind only.
	if (l_hasMirrorPieces && !l_hadRecordPieces)
	{
		performanceMonitor.wyVtxSnapLastMirrorOnly = 1;
		if (allowMirrorOnlySkip && !m_wyRingAlias && l_fast && WyPerf_VtxSnapMirrorSkipEnabled())
		{
			performanceMonitor.wyVtxSnapMirrorSkip++;
			l_asmOutcome = 3;
			return finish(false);
		}
	}
	performanceMonitor.wyVtxSnapCover++;
	const uint64 l_aligned = ((uint64)size + 255ull) & ~255ull;
	if (l_aligned > kWyRingRegionSize || m_wyRingCur + l_aligned > (uint64)m_wyRingLapLimit)
	{
		performanceMonitor.wyVtxSnapFail++;
		return finish(false);
	}
	// OE383: opt-in shadow diagnostic (default off): estimate whether an existing CPU-readable base
	// could be returned instead of assembling/copying an identical range. Never changes binding or
	// cache metadata; samples 1/8 of eligible rebuilds to bound diagnostic overhead.
	if (l_baseDiag && l_hasBase && !m_wyRingAlias && allowMirrorOnlySkip)
	{
		const uint64 l_regionBegin = (uint64)kWyRingScratchSize + (uint64)m_wyRingCurRegion * kWyRingRegionSize;
		const bool l_baseSlotOk = (uint64)l_baseRingOff >= l_regionBegin &&
			(uint64)l_baseRingOff + l_aligned <= l_regionBegin + kWyRingRegionSize &&
			(uint64)l_baseRingOff + l_aligned <= (uint64)m_wyRingLapLimit;
		if (l_baseSlotOk)
		{
			const uint32 l_tryNo = ++performanceMonitor.wyVtxBaseDiagTry;
			if ((l_tryNo & 7u) == 0u)
			{
				uint32 l_recordPieces = 0;
				uint32 l_eqPieces = 0;
				uint64 l_cmpDone = 0;
				uint64 l_cmpNeed = 0;
				bool l_eq = true;
				for (const SnapPiece& pc : pieces)
				{
					if (pc.fromMirror != 0u)
						continue;
					++l_recordPieces;
					l_cmpNeed += pc.len;
					if (!l_eq)
						continue;
					l_cmpDone += pc.len;
					if (memcmp(m_wyRingPtr + pc.srcOff, m_wyRingPtr + l_baseRingOff + pc.dstOff, pc.len) != 0)
					{
						l_eq = false;
						continue;
					}
					++l_eqPieces;
				}
				performanceMonitor.wyVtxBaseDiagSampled++;
				performanceMonitor.wyVtxBaseDiagPieces += l_recordPieces;
				performanceMonitor.wyVtxBaseDiagEqPieces += l_eqPieces;
				performanceMonitor.wyVtxBaseDiagCmpBytes += l_cmpDone;
				performanceMonitor.wyVtxBaseDiagCmpNeedBytes += l_cmpNeed;
				if (l_eq)
				{
					performanceMonitor.wyVtxBaseDiagEq++;
					performanceMonitor.wyVtxBaseDiagSavedBytes += size;
				}
				else
				{
					performanceMonitor.wyVtxBaseDiagMis++;
				}
			}
		}
	}
	// OE381y2: refined vertex window shadow model. Only requests that really execute the mixed
	// GPU-copy build below are simulated (not pure-mirror / pure-record paths), and invalidation
	// mirrors wyRingDropRecords' full-record invalidation plus allocation identity changes.
	if (allowMirrorOnlySkip && l_hasMirrorPieces && l_hadRecordPieces && WyPerf_VtxWinDiagEnabled())
	{
		static const struct { uint32 align; uint32 maxWin; uint32 maxExpand; } s_cfg[kWyVtxWinCfgN] = {
			{ 1024u, 2048u, 3u }, { 2048u, 4096u, 3u } };
		auto& l_pm = performanceMonitor;
		const bool l_open = (m_state.activeRenderpassFBO != nullptr);
		uint64 l_gapBytes = 0;
		for (const Gap& g : gaps) l_gapBytes += (g.end - g.begin);
		uint32 l_fboKey = 0, l_fboExt = 0, l_fboFmt = 0;
		if (l_open)
		{
			l_fboKey = (uint32)((uintptr_t)m_state.activeRenderpassFBO & 0xFFFFFFFFu);
			const VkExtent2D l_ext = m_state.activeRenderpassFBO->GetExtend();
			l_fboExt = ((uint32)l_ext.width << 16) | (uint32)l_ext.height;
			VKRObjectRenderPass* l_rp = m_state.activeRenderpassFBO->GetRenderPassObj();
			l_fboFmt = ((uint32)(l_rp ? l_rp->GetColorFormat(0) : 0) & 0xFFu) |
				(((uint32)(l_rp ? l_rp->GetDepthFormat() : 0) & 0xFFu) << 8);
		}
		const uint32 l_recCount = (uint32)m_wyRingRecs.size();
		for (uint32 c = 0; c < kWyVtxWinCfgN; ++c)
		{
			l_pm.wyVtxWinReq[c]++;
			const uint64 l_align = s_cfg[c].align;
			const uint64 l_winBegin = (uint64)cacheOff & ~(l_align - 1ull);
			const uint64 l_winEnd = (l_end + l_align - 1ull) & ~(l_align - 1ull);
			const uint64 l_winSize = l_winEnd - l_winBegin;
			uint64 l_allocId = 0;
			const bool l_capOk = l_winEnd <= (uint64)m_wyRingCacheSize;
			const bool l_maxOk = l_winSize > 0 && l_winSize <= s_cfg[c].maxWin;
			const bool l_expandOk = l_winSize <= (uint64)size * s_cfg[c].maxExpand;
			const bool l_insideAlloc = l_capOk && l_maxOk &&
				LatteBufferCache_WyGetCacheAllocationIdentity((uint32)l_winBegin, (uint32)l_winSize, l_allocId);
			if (!l_capOk || !l_maxOk || !l_insideAlloc || !l_expandOk)
			{
				l_pm.wyVtxWinBf[c]++;
				if (!l_capOk) l_pm.wyVtxWinBfCap[c]++;
				else if (!l_maxOk) l_pm.wyVtxWinBfMax[c]++;
				else if (!l_insideAlloc) l_pm.wyVtxWinBfAlloc[c]++;
				else l_pm.wyVtxWinBfExpand[c]++;
				continue;
			}
			const uint64 l_wkey = (l_winBegin << 32) | l_winSize;
			auto& l_map = m_wyVtxWinShadow[c];
			auto l_it = l_map.find(l_wkey);
			bool l_build = false;
			bool l_conf = false;
			bool l_hit = false;
			if (l_it == l_map.end())
			{
				if (l_map.size() > 65536)
					l_map.clear();
				WyVtxWinShadow l_e;
				l_e.gen = m_wyRingGen;
				l_e.builtRecCount = l_recCount;
				l_e.validatedRecCount = l_recCount;
				l_e.invSeq = m_wyRingInvalidateSeq;
				l_e.allocId = l_allocId;
				l_map.emplace(l_wkey, l_e);
				l_build = true;
			}
			else
			{
				WyVtxWinShadow& l_e = l_it->second;
				if (l_e.allocId != l_allocId)
				{
					l_pm.wyVtxWinAllocChg[c]++;
					l_e.gen = m_wyRingGen;
					l_e.builtRecCount = l_recCount;
					l_e.validatedRecCount = l_recCount;
					l_e.invSeq = m_wyRingInvalidateSeq;
					l_e.allocId = l_allocId;
					l_build = true;
				}
				else if (l_e.gen != m_wyRingGen || l_e.invSeq != m_wyRingInvalidateSeq)
				{
					l_e.gen = m_wyRingGen;
					l_e.builtRecCount = l_recCount;
					l_e.validatedRecCount = l_recCount;
					l_e.invSeq = m_wyRingInvalidateSeq;
					l_build = true;
				}
				else
				{
					bool l_touched = false;
					for (uint32 r = l_e.validatedRecCount; r < l_recCount; ++r)
					{
						const WyRingRec& l_rec = m_wyRingRecs[r];
						if (l_rec.gen == m_wyRingGen && l_rec.len != 0 &&
							(uint64)l_rec.cacheOff < l_winEnd && l_winBegin < (uint64)l_rec.cacheOff + l_rec.len)
						{
							l_touched = true;
							break;
						}
					}
					if (l_touched)
					{
						l_e.builtRecCount = l_recCount;
						l_e.validatedRecCount = l_recCount;
						l_conf = true;
						l_build = true;
					}
					else
					{
						l_e.validatedRecCount = l_recCount;
						l_hit = true;
						l_pm.wyVtxWinHit[c]++;
						l_pm.wyVtxWinHitGapBytes[c] += l_gapBytes;
						l_pm.wyVtxWinHitReqBytes[c] += size;
						if (l_open) l_pm.wyVtxWinHitOpen[c]++;
					}
				}
			}
			if (l_build)
			{
				l_pm.wyVtxWinBuildWinBytes[c] += l_winSize;
				if (l_conf)
				{
					l_pm.wyVtxWinConf[c]++;
					if (l_open) l_pm.wyVtxWinConfOpen[c]++;
				}
				else
				{
					l_pm.wyVtxWinBuild[c]++;
					if (l_open) l_pm.wyVtxWinBuildOpen[c]++;
				}
			}
			if (l_open && (l_hit || l_build))
			{
				uint32 l_slot = kWyVtxWinFboTopN;
				for (uint32 i = 0; i < kWyVtxWinFboTopN; ++i)
				{
					if (l_pm.wyVtxWinFboKey[c][i] == 0 || l_pm.wyVtxWinFboKey[c][i] == l_fboKey)
					{
						l_slot = i;
						break;
					}
				}
				if (l_slot < kWyVtxWinFboTopN)
				{
					if (l_pm.wyVtxWinFboKey[c][l_slot] == 0)
					{
						l_pm.wyVtxWinFboKey[c][l_slot] = l_fboKey;
						l_pm.wyVtxWinFboExt[c][l_slot] = l_fboExt;
						l_pm.wyVtxWinFboFmt[c][l_slot] = l_fboFmt;
					}
					if (l_hit) l_pm.wyVtxWinFboOpenHit[c][l_slot]++;
					else l_pm.wyVtxWinFboOpenBuild[c][l_slot]++;
				}
			}
		}
	}
	// OE383f: opt-in shadow diagnostic for multi-piece contiguous ring direct-bind
	// (debug.andwellu.vtxmultidiag=1, default off). Pure accounting only; never changes the binding,
	// capacity decisions or copy loop below. Only requests that are actually about to execute the
	// CPU memcpy loop are measured; single-record direct-bind eligible requests are reported separately.
	if (WyPerf_VtxMultiDiagEnabled())
	{
		auto& l_md = performanceMonitor;
		uint32 l_asmCalls = 0;
		uint64 l_asmBytes = 0;
		uint32 l_sumLen = 0;
		bool l_allRecord = true;
		for (const SnapPiece& pc : pieces)
		{
			if (pc.fromMirror != 1u)
			{
				++l_asmCalls;
				l_asmBytes += pc.len;
			}
			else
			{
				l_allRecord = false;
			}
			l_sumLen += pc.len;
		}
		l_md.wyVtxMultiDiagAsmCalls += l_asmCalls;
		l_md.wyVtxMultiDiagAsmBytes += l_asmBytes;
		if (allowMirrorOnlySkip && !m_wyRingAlias)
		{
			if (pieces.size() == 1 && gaps.empty() && pieces[0].fromMirror == 0u &&
				pieces[0].dstOff == 0u && pieces[0].len == size && (pieces[0].srcOff & 3u) == 0u)
			{
				// Existing OE382 single-record direct bind; reported separately and never counted as multi savings.
				l_md.wyVtxMultiDiagSingleReq++;
				l_md.wyVtxMultiDiagSingleBytes += size;
			}
			else if (pieces.size() >= 2)
			{
				if (!l_allRecord || !gaps.empty())
				{
					l_md.wyVtxMultiDiagFailRec++;
				}
				else
				{
					bool l_cov = (l_sumLen == size);
					if (l_cov)
					{
						for (const SnapPiece& pc : pieces)
						{
							if (pc.dstOff > size || pc.len > size - pc.dstOff)
							{
								l_cov = false;
								break;
							}
						}
					}
					if (l_cov)
					{
						for (size_t i = 0; i < pieces.size() && l_cov; ++i)
						{
							const uint32 a0 = pieces[i].dstOff;
							const uint32 a1 = a0 + pieces[i].len;
							for (size_t j = i + 1; j < pieces.size(); ++j)
							{
								const uint32 b0 = pieces[j].dstOff;
								const uint32 b1 = b0 + pieces[j].len;
								if (a0 < b1 && b0 < a1)
								{
									l_cov = false;
									break;
								}
							}
						}
					}
					if (!l_cov)
					{
						l_md.wyVtxMultiDiagFailCov++;
					}
					else
					{
						const int64_t l_delta = (int64_t)pieces[0].srcOff - (int64_t)pieces[0].dstOff;
						bool l_deltaOk = l_delta >= 0;
						for (const SnapPiece& pc : pieces)
						{
							if ((int64_t)pc.srcOff - (int64_t)pc.dstOff != l_delta)
							{
								l_deltaOk = false;
								break;
							}
						}
						if (!l_deltaOk)
						{
							l_md.wyVtxMultiDiagFailDelta++;
						}
						else if (((uint64_t)l_delta & 3ull) != 0ull)
						{
							l_md.wyVtxMultiDiagFailAlign++;
						}
						else
						{
							const uint64_t l_regionBegin = (uint64_t)kWyRingScratchSize +
								(uint64_t)m_wyRingCurRegion * kWyRingRegionSize;
							const uint64_t l_srcBegin = (uint64_t)l_delta;
							const uint64_t l_srcEnd = l_srcBegin + (uint64_t)size;
							if (l_srcBegin < l_regionBegin || l_srcEnd > (uint64_t)m_wyRingCur ||
								l_srcEnd > (uint64_t)m_wyRingLapLimit)
							{
								l_md.wyVtxMultiDiagFailLife++;
							}
							else if (l_hasBase)
							{
								// Base exists but newer records fully cover the request; reported separately as extra info.
								l_md.wyVtxMultiDiagCandBaseReq++;
								l_md.wyVtxMultiDiagCandBaseBytes += size;
							}
							else
							{
								l_md.wyVtxMultiDiagCandReq++;
								l_md.wyVtxMultiDiagCandCalls += (uint32)pieces.size();
								l_md.wyVtxMultiDiagCandBytes += size;
								if (pieces.size() == 2) l_md.wyVtxMultiDiagCand2++;
								else if (pieces.size() == 3) l_md.wyVtxMultiDiagCand3++;
								else l_md.wyVtxMultiDiagCand4++;
							}
						}
					}
				}
			}
		}
	}
	const uint32 l_ringOff = (uint32)m_wyRingCur;
	m_wyRingCur += l_aligned;
	uint64 l_cpuCopyBytes = 0;
	l_mirrorCpu.assign(pieces.size(), 0);
	uint32 l_gpuMirrorPieces = 0;
	if (l_ringShadow)
	{
		// Fresh snapshot slot: start with no valid shadow units for the whole slot.
		wyRingShadowClearRange(l_ringOff, l_aligned);
	}
	bool l_coalesceShadow = l_ringShadow && !pieces.empty();
	if (l_coalesceShadow)
	{
		// Copilot/AG B-1R: a single shadow->ring memcpy is legal only when every piece is a
		// shadow-valid record piece, destinations cover [0,size) contiguously, and every piece
		// has the same physical ring delta (srcOff - dstOff), so the shadow source is contiguous too.
		const int64_t l_delta0 = (int64_t)pieces[0].srcOff - (int64_t)pieces[0].dstOff;
		uint64 l_cov = 0;
		for (const SnapPiece& pc : pieces)
		{
			if (pc.fromMirror != 0u || pc.shadowValid == 0u || (uint64)pc.dstOff != l_cov ||
				!WyRingShadowBits::SameSourceDelta(l_delta0, pc.srcOff, pc.dstOff))
			{
				l_coalesceShadow = false;
				break;
			}
			l_cov += pc.len;
		}
		if (l_cov != (uint64)size || l_delta0 < 0)
			l_coalesceShadow = false;
		if (l_coalesceShadow && !wyRingShadowRangeValid(pieces[0].srcOff, size))
			l_coalesceShadow = false;
	}
	if (l_coalesceShadow)
	{
		// B-1R: one sequential shadow->ring copy for a full request covered by record pieces.
		// Sampling verification compares shadow vs ring source; any mismatch falls back to the
		// originally selected ring source and permanently disables B-1R for this process.
		const uint32 l_srcBase = pieces[0].srcOff;
		bool l_useShadow = true;
		if (wyRingShadowSampleDue(l_shadowDiag))
		{
			performanceMonitor.wyVtxShadowDiagCmp++;
			if (WY_RING_SHADOW_SAMPLE_MEMCMP(m_wyRingShadow + l_srcBase, m_wyRingPtr + l_srcBase, size) != 0)
			{
				performanceMonitor.wyVtxShadowDiagUnsafe++;
				wyRingShadowBanProcess(l_srcBase, size, true);
				l_useShadow = false;
			}
		}
		if (l_useShadow)
		{
			performanceMonitor.wyVtxShadowSrcHit += (uint32)pieces.size();
			performanceMonitor.wyVtxShadowSrcBytes += size;
			performanceMonitor.wyVtxShadowSrcCoalesce++;
			memcpy(m_wyRingPtr + l_ringOff, m_wyRingShadow + l_srcBase, size);
			if (WyPerf_VtxShadowSrcEnabled() && wyRingShadowActive())
				memcpy(m_wyRingShadow + l_ringOff, m_wyRingShadow + l_srcBase, size);
		}
		else
		{
			performanceMonitor.wyVtxShadowSrcFallback += (uint32)pieces.size();
			for (const SnapPiece& pc : pieces)
				memcpy(m_wyRingPtr + l_ringOff + pc.dstOff, m_wyRingPtr + pc.srcOff, pc.len);
		}
		l_cpuCopyBytes += size;
		if (l_asmProf)
		{
			l_asmCpuCopyCalls++;
			l_asmCpuCopyBytes += size;
		}
	}
	else
	{
		uint32 l_pcHits = 0;
		uint64 l_pcHitBytes = 0;
		for (size_t l_pcIdx = 0; l_pcIdx < pieces.size(); ++l_pcIdx)
		{
			const SnapPiece& pc = pieces[l_pcIdx];
			const bool l_rsActive = l_ringShadow && wyRingShadowActive();
			if (pc.fromMirror == 0u || pc.fromMirror == 2u)
			{
				bool l_useShadow = false;
				bool l_targetShadowSynced = false;
				// v2d: when the target shadow slot can be updated, read the slow WC ring source
				// once into the CPU shadow destination and copy the ring destination from it.
				// This avoids the second WC read previously caused by the target-shadow sync copy.
				const auto l_copyFromRingSource = [&]() {
					if (l_ringShadow && wyRingShadowActive() && (uint64)l_ringOff + l_aligned <= (uint64)m_wyRingShadowSize)
					{
						memcpy(m_wyRingShadow + l_ringOff + pc.dstOff, m_wyRingPtr + pc.srcOff, pc.len);
						memcpy(m_wyRingPtr + l_ringOff + pc.dstOff, m_wyRingShadow + l_ringOff + pc.dstOff, pc.len);
						l_targetShadowSynced = true;
					}
					else
					{
						memcpy(m_wyRingPtr + l_ringOff + pc.dstOff, m_wyRingPtr + pc.srcOff, pc.len);
					}
				};
				if (pc.fromMirror == 0u && l_rsActive)
				{
					if (pc.shadowValid == 0u)
					{
						performanceMonitor.wyRingShadowRecordInvalid++;
						performanceMonitor.wyVtxShadowSrcFallback++;
						l_copyFromRingSource();
					}
					else if (!wyRingShadowRangeValid(pc.srcOff, pc.len))
					{
						performanceMonitor.wyRingShadowBitmapFallback++;
						performanceMonitor.wyVtxShadowSrcFallback++;
						l_copyFromRingSource();
					}
					else
					{
						bool l_ok = true;
						if (wyRingShadowSampleDue(l_shadowDiag))
						{
#if ANDWELLU_ENABLE_RING_SHADOW_INJECT
							// Diagnostic-build only directed mismatch validation (debug.andwellu.vtxshadowpoison=1):
							// corrupt one shadow byte when a later piece is sampled after an earlier shadow-served
							// piece in the same assembly, forcing the real rebuild path.
							if (l_shadowDiag && l_pcIdx > 0u && l_pcHits > 0u && WyRingShadowPoisonEnabled() &&
								!s_wyRingShadowPoisonDone.exchange(true, std::memory_order_relaxed))
							{
								m_wyRingShadow[pc.srcOff] ^= 0xFFu;
								cemuLog_log(LogType::Force, "[US] diag poison injected pcIdx={} srcOff=0x{:x} len={} priorShadow={}", (uint32)l_pcIdx, pc.srcOff, pc.len, l_pcHits);
							}
#endif
							performanceMonitor.wyVtxShadowDiagCmp++;
							if (WY_RING_SHADOW_SAMPLE_MEMCMP(m_wyRingShadow + pc.srcOff, m_wyRingPtr + pc.srcOff, pc.len) != 0)
							{
								performanceMonitor.wyVtxShadowDiagUnsafe++;
								wyRingShadowBanProcess(pc.srcOff, pc.len, false);
								l_ok = false;
							}
						}
						if (l_ok)
						{
							l_pcHits++;
							l_pcHitBytes += pc.len;
							memcpy(m_wyRingPtr + l_ringOff + pc.dstOff, m_wyRingShadow + pc.srcOff, pc.len);
							l_useShadow = true;
						}
						else
						{
							// Copilot blocker: earlier pieces in this build were already served from
							// shadow. Rebuild every already-written CPU piece from its original ring /
							// CPU-mirror source so the slot is exactly the legacy ring-source copy.
							uint32 l_rbPieces = 0;
							uint32 l_rbBad = 0;
							for (size_t l_r = 0; l_r < l_pcIdx; ++l_r)
							{
								const SnapPiece& rp = pieces[l_r];
								if (rp.fromMirror == 0u || rp.fromMirror == 2u)
								{
									memcpy(m_wyRingPtr + l_ringOff + rp.dstOff, m_wyRingPtr + rp.srcOff, rp.len);
									if (memcmp(m_wyRingPtr + l_ringOff + rp.dstOff, m_wyRingPtr + rp.srcOff, rp.len) != 0)
										l_rbBad++;
									l_rbPieces++;
								}
								else if (rp.fromMirror == 1u && l_mirrorCpu[l_r] != 0)
								{
									memcpy(m_wyRingPtr + l_ringOff + rp.dstOff, m_wyCpuShadow + rp.srcOff, rp.len);
									if (memcmp(m_wyRingPtr + l_ringOff + rp.dstOff, m_wyCpuShadow + rp.srcOff, rp.len) != 0)
										l_rbBad++;
									l_rbPieces++;
								}
							}
							performanceMonitor.wyRingShadowRebuilds++;
							performanceMonitor.wyRingShadowRebuildPieces += l_rbPieces;
							performanceMonitor.wyRingShadowRebuildBad += l_rbBad;
							performanceMonitor.wyVtxShadowSrcFallback += l_pcHits;
							l_pcHits = 0;
							l_pcHitBytes = 0;
							performanceMonitor.wyVtxShadowSrcFallback++;
							l_copyFromRingSource();
						}
					}
				}
				else
				{
					l_copyFromRingSource();
				}
				if (l_ringShadow && wyRingShadowActive() && (uint64)l_ringOff + l_aligned <= (uint64)m_wyRingShadowSize && !l_targetShadowSynced)
				{
					const uint8* l_srcPtr = (l_useShadow && pc.fromMirror == 0u) ?
						(m_wyRingShadow + pc.srcOff) : (m_wyRingPtr + pc.srcOff);
					memcpy(m_wyRingShadow + l_ringOff + pc.dstOff, l_srcPtr, pc.len);
				}
				l_cpuCopyBytes += pc.len;
				if (l_asmProf)
				{
					l_asmCpuCopyCalls++;
					l_asmCpuCopyBytes += pc.len;
				}
			}
			else if (pc.fromMirror == 1u)
			{
				// OE401: mirror gaps covered by the CPU shadow are copied host-side into the ring slot.
				// This keeps the GPU mirror untouched, so no vkCmdCopyBuffer and no render pass break is needed.
				if (m_wyCpuShadow != nullptr && wyCpuShadowRangeValid(pc.srcOff, pc.len))
				{
					memcpy(m_wyRingPtr + l_ringOff + pc.dstOff, m_wyCpuShadow + pc.srcOff, pc.len);
					if (l_ringShadow && wyRingShadowActive() && (uint64)l_ringOff + l_aligned <= (uint64)m_wyRingShadowSize)
						memcpy(m_wyRingShadow + l_ringOff + pc.dstOff, m_wyCpuShadow + pc.srcOff, pc.len);
					l_mirrorCpu[l_pcIdx] = 1;
					performanceMonitor.wyCpuShadowGapHit++;
					performanceMonitor.wyCpuShadowBytes += pc.len;
					l_cpuCopyBytes += pc.len;
				}
				else
				{
					l_gpuMirrorPieces++;
					performanceMonitor.wyCpuShadowGapMiss++;
				}
			}
		}
		performanceMonitor.wyVtxShadowSrcHit += l_pcHits;
		performanceMonitor.wyVtxShadowSrcBytes += l_pcHitBytes;
	}
	if (l_ringShadow && wyRingShadowActive() && (uint64)l_ringOff + l_aligned <= (uint64)m_wyRingShadowSize)
	{
		const uint32 l_pad = (l_aligned > size) ? (l_aligned - size) : 0u;
		if (l_pad != 0u)
		{
			memset(m_wyRingPtr + l_ringOff + size, 0, l_pad);
			memset(m_wyRingShadow + l_ringOff + size, 0, l_pad);
		}
		if (l_gpuMirrorPieces == 0u)
			wyRingShadowMarkRange(l_ringOff, l_aligned);
	}
	if (l_hasMirrorPieces && l_gpuMirrorPieces == 0 && m_state.activeRenderpassFBO != nullptr)
		performanceMonitor.wyCpuShadowBreakSaved++;
	if (l_baseDiag)
		performanceMonitor.wyVtxBaseDiagAllCopyBytes += l_cpuCopyBytes;
	if (l_gpuMirrorPieces > 0)
	{
		performanceMonitor.wyVtxSnapGapCopy++;
		if (l_hadRecordPieces)
			performanceMonitor.wyVtxSnapMixedGap++;
		else
			performanceMonitor.wyVtxSnapMirrorOnly++;
		// vkCmdCopyBuffer cannot be recorded inside a render pass; end the pass once for this build
		// (the legacy spill path ends it on every bind), then copy the mirror-only bytes once.
		if (m_state.activeRenderpassFBO != nullptr)
		{
			performanceMonitor.wyVtxSnapPassBreak++;
			const uint32 l_brkFbo = (uint32)((uintptr_t)m_state.activeRenderpassFBO & 0xFFFFFFFFu);
			const VkExtent2D l_brkExt = m_state.activeRenderpassFBO->GetExtend();
			const uint32 l_brkExtKey = ((uint32)l_brkExt.width << 16) | (uint32)l_brkExt.height;
			VKRObjectRenderPass* l_brkRp = m_state.activeRenderpassFBO->GetRenderPassObj();
			const uint32 l_brkFmt = ((uint32)(l_brkRp ? l_brkRp->GetColorFormat(0) : 0)) |
				(((uint32)(l_brkRp ? l_brkRp->GetDepthFormat() : 0)) << 8);
			sint32 l_bkSlot = -1;
			for (uint32 l_i = 0; l_i < 8; ++l_i)
			{
				if (performanceMonitor.wyVtxSnapBrkCnt[l_i] == 0 || performanceMonitor.wyVtxSnapBrkFbo[l_i] == l_brkFbo)
				{
					l_bkSlot = (sint32)l_i;
					break;
				}
			}
			if (l_bkSlot < 0)
			{
				performanceMonitor.wyVtxSnapBrkOverflow++;
			}
			else
			{
				performanceMonitor.wyVtxSnapBrkFbo[l_bkSlot] = l_brkFbo;
				performanceMonitor.wyVtxSnapBrkExt[l_bkSlot] = l_brkExtKey;
				performanceMonitor.wyVtxSnapBrkFmt[l_bkSlot] = l_brkFmt;
				performanceMonitor.wyVtxSnapBrkCnt[l_bkSlot]++;
				if (l_hadRecordPieces)
				{
					performanceMonitor.wyVtxSnapBrkMixed[l_bkSlot]++;
					if (allowMirrorOnlySkip) performanceMonitor.wyVtxSnapBrkMV[l_bkSlot]++;
				}
				else
				{
					performanceMonitor.wyVtxSnapBrkPure[l_bkSlot]++;
					if (!allowMirrorOnlySkip) performanceMonitor.wyVtxSnapBrkPU[l_bkSlot]++;
				}
				if (allowMirrorOnlySkip)
					performanceMonitor.wyVtxSnapBrkVert[l_bkSlot]++;
				else
					performanceMonitor.wyVtxSnapBrkUni[l_bkSlot]++;
			}
			draw_endRenderPass(allowMirrorOnlySkip ? WyFboBrkVtxSnapVertex : WyFboBrkVtxSnapUniform); // OE381v/w
			performanceMonitor.wyVtxSnapBrkPendingFbo = l_brkFbo;
			performanceMonitor.wyVtxSnapBrkPendingValid = 1;
		}
		wyBarrierRingCopyBegin();
		for (size_t l_pcIdx = 0; l_pcIdx < pieces.size(); ++l_pcIdx)
		{
			const SnapPiece& pc = pieces[l_pcIdx];
			if (pc.fromMirror != 1u || l_mirrorCpu[l_pcIdx] != 0)
				continue;
			VkBufferCopy region{};
			region.srcOffset = pc.srcOff;
			region.dstOffset = (VkDeviceSize)l_ringOff + pc.dstOff;
			region.size = pc.len;
			wyRingShadowOnGpuWrite((uint32)region.dstOffset, (uint32)region.size); // B-1R: invalidate before command enqueue
			vkCmdCopyBuffer(m_state.currentCommandBuffer, m_bufferCache, m_wyRing, 1, &region);
			performanceMonitor.wyVtxSnapCopyBytes += pc.len;
			if (l_asmProf)
				l_asmGpuCopyBytes += pc.len;
		}
		wyBarrierRingCopyDone();
	}
	const uint32 l_slot = m_wyRingVtxSnapCur;
	WyRingVertexSnap& snap = m_wyRingVtxSnaps[l_slot];
	if (l_asmProf)
	{
		performanceMonitor.wyAsmProfPubSrc[l_asmSrc]++;
		if (snap.size == 0)
			performanceMonitor.wyAsmProfPubOldEmpty[l_asmSrc][l_hasMirrorPieces ? 1u : 0u]++;
	}
	if (snap.size != 0 && l_fast)
	{
		const uint32 l_oldInvState = snap.gen != m_wyRingGen ? 0u : (snap.invSeq != m_wyRingInvalidateSeq ? 1u : 2u);
		const bool l_guardWantSkip = WyVtxSnapGuard::WouldSkipOldKeyLookup(l_vtxSnapGuard, snap.gen, m_wyRingGen);
		// OE385: diagnostic mode keeps the original lookups so a proposed skip can be verified;
		// only guard-on + diagnostics-off actually omits the two old-key lookups.
		if (!l_guardWantSkip || l_asmProf)
		{
			const uint64 l_oldKey = ((uint64)snap.cacheOff << 32) | (uint64)snap.size;
			auto l_oldIt = m_wyRingVtxSnapMap.find(l_oldKey);
			const bool l_oldIsSlot = l_oldIt != m_wyRingVtxSnapMap.end() && l_oldIt->second == l_slot;
			if (l_oldIsSlot)
				m_wyRingVtxSnapMap.erase(l_oldIt);
			auto l_oldCpuIt = m_wyRingVtxSnapCpuMap.find(l_oldKey);
			const bool l_oldCpuIsSlot = l_oldCpuIt != m_wyRingVtxSnapCpuMap.end() && l_oldCpuIt->second == l_slot;
			if (l_oldCpuIsSlot)
				m_wyRingVtxSnapCpuMap.erase(l_oldCpuIt);
			if (l_asmProf)
			{
				if (l_guardWantSkip)
				{
					performanceMonitor.wyAsmGuardSkip[l_asmSrc]++;
					if (l_oldIsSlot || l_oldCpuIsSlot)
						performanceMonitor.wyAsmGuardErr[l_asmSrc]++;
				}
				const uint32 l_ptrMask = (l_oldIsSlot ? 1u : 0u) | (l_oldCpuIsSlot ? 2u : 0u);
				performanceMonitor.wyAsmProfPubBucket[l_asmSrc][l_oldKey == l_key ? 1u : 0u]
					[l_hasMirrorPieces ? 1u : 0u][l_ptrMask]++;
				performanceMonitor.wyAsmProfPubInvSrc[l_asmSrc][l_oldInvState]++;
				performanceMonitor.wyAsmProfPubInvPtr[l_asmSrc][l_oldInvState][l_ptrMask]++;
			}
		}
	}
	else if (l_asmProf && snap.size != 0)
	{
		performanceMonitor.wyAsmProfPubNoFast[l_asmSrc]++;
	}
	m_wyRingVtxSnapCur = (l_slot + 1) % l_snapCap;
	if (l_slot + 1 > m_wyRingVtxSnapActiveCount)
		m_wyRingVtxSnapActiveCount = l_slot + 1;
	const bool l_wasAlreadyLive = (snap.size != 0 && snap.gen == m_wyRingGen);
	snap.cacheOff = cacheOff;
	snap.size = size;
	snap.ringOff = l_ringOff;
	snap.gen = m_wyRingGen;
	if (!l_wasAlreadyLive)
		m_wyRingVtxSnapLiveSlots.push_back(l_slot);
	snap.builtRecCount = (uint32)m_wyRingRecs.size();
	snap.validatedRecCount = (uint32)m_wyRingRecs.size();
	snap.directHitBlocked = 0;
	snap.invSeq = m_wyRingInvalidateSeq;
	snap.cpuReadable = (l_gpuMirrorPieces == 0) ? 1u : 0u;
	snap.gpuCopyPending = (l_gpuMirrorPieces != 0) ? 1u : 0u;
	snap.builtFrameNo = m_wyRingFrameNo;
	snap.builtCmdBufferId = GetCurrentCommandBufferId();
	snap.serial = ++m_wyRingVtxSnapSerial;
	if (snap.serial == 0)
		snap.serial = ++m_wyRingVtxSnapSerial;
	if (l_fast)
	{
		m_wyRingVtxSnapMap[l_key] = l_slot;
		if (snap.cpuReadable != 0)
			m_wyRingVtxSnapCpuMap[l_key] = l_slot;
		else
			m_wyRingVtxSnapPending.push_back({ l_slot, snap.serial });
	}
	outRingOff = l_ringOff;
	if (outSnapSlot)
		*outSnapSlot = l_slot;
	performanceMonitor.wyVtxSnapOk++;
	performanceMonitor.wyVtxSnapBytes += size;
	l_asmOutcome = 2;
	if (l_asmProf)
	{
		uint32 l_m = 0;
		for (const SnapPiece& pc : pieces)
		{
			if (pc.fromMirror == 0u)
				l_m |= 1u; // record
			else if (pc.fromMirror == 2u)
				l_m |= 2u; // base snapshot
			else if (pc.fromMirror == 1u)
				l_m |= 4u; // mirror (GPU copy)
		}
		l_asmMixMask = l_m;
	}
	return finish(true);
}

void VulkanRenderer::wyRingMarkFresh(uint32 cacheOff, uint32 size)
{
	if (!m_wyRingActive || m_wyRingPages == nullptr || size == 0)
		return;
	const uint32 first = cacheOff / kWyRingPageSize;
	const uint32 last = (cacheOff + size + kWyRingPageSize - 1) / kWyRingPageSize;
	for (uint32 i = first; i < last && i < m_wyRingPageCount; ++i)
		m_wyRingPages[i].mirrorStale = 0;
}

// OE381y2: mirror wyRingDropRecords invalidation semantics for shadow windows: direct overlap
// with the written range, plus indirect invalidation for windows built before a dropped record
// whose full extent overlaps the window (the record disappears from newer-record checks).
void VulkanRenderer::wyVtxWinShadowDropRecords(uint32 cacheOff, uint32 size)
{
	if (size == 0 || !WyPerf_VtxWinDiagEnabled())
		return;
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	for (uint32 c = 0; c < kWyVtxWinCfgN; ++c)
	{
		auto& l_map = m_wyVtxWinShadow[c];
		for (auto l_it = l_map.begin(); l_it != l_map.end(); )
		{
			const uint64 l_winOff = (l_it->first >> 32) & 0xFFFFFFFFull;
			const uint64 l_winSize = l_it->first & 0xFFFFFFFFull;
			if (l_winOff < l_end && (uint64)cacheOff < l_winOff + l_winSize)
				l_it = l_map.erase(l_it);
			else
				++l_it;
		}
		for (uint32 r = 0; r < (uint32)m_wyRingRecs.size(); ++r)
		{
			const WyRingRec& l_rec = m_wyRingRecs[r];
			if (l_rec.len == 0)
				continue;
			const uint64 l_rBegin = l_rec.cacheOff;
			const uint64 l_rEnd = (uint64)l_rec.cacheOff + l_rec.len;
			if (!(l_rBegin < l_end && (uint64)cacheOff < l_rEnd))
				continue;
			for (auto l_it = l_map.begin(); l_it != l_map.end(); )
			{
				const uint64 l_winOff = (l_it->first >> 32) & 0xFFFFFFFFull;
				const uint64 l_winSize = l_it->first & 0xFFFFFFFFull;
				if (l_it->second.builtRecCount <= r && l_winOff < l_rEnd && l_rBegin < l_winOff + l_winSize)
					l_it = l_map.erase(l_it);
				else
					++l_it;
			}
		}
	}
}

void VulkanRenderer::wyRingDropRecords(uint32 cacheOff, uint32 size)
{
	if (!m_wyRingActive || size == 0)
		return;
	m_wyRingDropSeq++;
	const bool l_c1stats = WyCmdStatsEnabled();
	if (l_c1stats)
	{
		performanceMonitor.c1DropCalls.fetch_add(1, std::memory_order_relaxed);
		performanceMonitor.c1DropRecScan.fetch_add(m_wyRingRecs.size(), std::memory_order_relaxed);
	}
	wyVtxWinShadowDropRecords(cacheOff, size);
	// OE375c5: invalidate only the assembled vertex snapshots that actually include this range;
	// a global sequence invalidation would discard every cached range on every mirror update.
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	// OE381g: index-off mode only uses the original 2048-slot window and has no maps.
	const bool l_snapFast = WyPerf_VtxSnapFastEnabled();
	const uint32 l_snapCap = l_snapFast ? kWyRingVtxSnapCount : 2048u;
	const auto l_eraseSnapMap = [this, l_snapFast](uint32 idx, const WyRingVertexSnap& snap)
	{
		if (!l_snapFast || snap.size == 0)
			return;
		auto l_key = ((uint64)snap.cacheOff << 32) | (uint64)snap.size;
		auto it = m_wyRingVtxSnapMap.find(l_key);
		if (it != m_wyRingVtxSnapMap.end() && it->second == idx)
			m_wyRingVtxSnapMap.erase(it);
		auto cpuIt = m_wyRingVtxSnapCpuMap.find(l_key);
		if (cpuIt != m_wyRingVtxSnapCpuMap.end() && cpuIt->second == idx)
			m_wyRingVtxSnapCpuMap.erase(cpuIt);
	};
	// C2: collect records overlapping the dropped range once, then scan snapshots once.
	// A live snapshot is invalidated if it directly overlaps the dropped range, or if it was built
	// before an overlapping record (builtRecCount <= r) and its full range overlaps that record.
	const bool l_c2 = WyC2Enabled();
	if (l_c2)
	{
		struct WyDropRecRange { uint32 recIdx; uint64 begin; uint64 end; };
		static thread_local std::vector<WyDropRecRange> l_overlapRecs;
		static thread_local std::vector<uint32> l_dropCandRecs;
		l_overlapRecs.clear();
		if (l_overlapRecs.capacity() < 64)
			l_overlapRecs.reserve(64);
		wyRingCollectOverlappingRecs(cacheOff, size, 0u, true, l_dropCandRecs);
		for (uint32 r : l_dropCandRecs)
		{
			WyRingRec& rec = m_wyRingRecs[r];
			if (rec.len == 0)
				continue;
			const uint64 rBegin = rec.cacheOff;
			const uint64 rEnd = (uint64)rec.cacheOff + rec.len;
			l_overlapRecs.push_back({ r, rBegin, rEnd });
			wyRingIndexRecordDrop(rec.cacheOff, rec.len);
			rec.len = 0;
		}
		if (l_c1stats)
			performanceMonitor.c2DropOverlapRecs.fetch_add(l_overlapRecs.size(), std::memory_order_relaxed);
		uint64 l_dropIndChk = 0;
		const size_t l_overlapCount = l_overlapRecs.size();
		if (l_snapFast)
		{
			if (l_c1stats)
				performanceMonitor.c1DropSnapScan.fetch_add(m_wyRingVtxSnapLiveSlots.size(), std::memory_order_relaxed);
			size_t l_writeIdx = 0;
			for (size_t idxPos = 0; idxPos < m_wyRingVtxSnapLiveSlots.size(); ++idxPos)
			{
				const uint32 i = m_wyRingVtxSnapLiveSlots[idxPos];
				WyRingVertexSnap& snap = m_wyRingVtxSnaps[i];
				if (snap.size == 0 || snap.gen != m_wyRingGen)
					continue;
				const uint64 sBegin = snap.cacheOff;
				const uint64 sEnd = sBegin + snap.size;
				bool l_invalid = (sBegin < l_end && (uint64)cacheOff < sEnd);
				if (!l_invalid && l_overlapCount != 0)
				{
					for (const WyDropRecRange& dr : l_overlapRecs)
					{
						if (snap.builtRecCount > dr.recIdx)
							continue;
						if (l_c1stats)
							++l_dropIndChk;
						if (sBegin < dr.end && dr.begin < sEnd)
						{
							l_invalid = true;
							break;
						}
					}
				}
				if (l_invalid)
				{
					snap.gen = 0xFFFFFFFFu;
					l_eraseSnapMap(i, snap);
				}
				else
				{
					m_wyRingVtxSnapLiveSlots[l_writeIdx++] = i;
				}
			}
			m_wyRingVtxSnapLiveSlots.resize(l_writeIdx);
		}
		else
		{
			if (l_c1stats)
				performanceMonitor.c1DropSnapScan.fetch_add(l_snapCap, std::memory_order_relaxed);
			for (uint32 i = 0; i < l_snapCap; ++i)
			{
				WyRingVertexSnap& snap = m_wyRingVtxSnaps[i];
				if (snap.size == 0 || snap.gen != m_wyRingGen)
					continue;
				const uint64 sBegin = snap.cacheOff;
				const uint64 sEnd = sBegin + snap.size;
				bool l_invalid = (sBegin < l_end && (uint64)cacheOff < sEnd);
				if (!l_invalid && l_overlapCount != 0)
				{
					for (const WyDropRecRange& dr : l_overlapRecs)
					{
						if (snap.builtRecCount > dr.recIdx)
							continue;
						if (l_c1stats)
							++l_dropIndChk;
						if (sBegin < dr.end && dr.begin < sEnd)
						{
							l_invalid = true;
							break;
						}
					}
				}
				if (l_invalid)
				{
					snap.gen = 0xFFFFFFFFu;
					l_eraseSnapMap(i, snap);
				}
			}
		}
		if (l_c1stats)
			performanceMonitor.c2DropIndirectChecks.fetch_add(l_dropIndChk, std::memory_order_relaxed);
	}
	else
	{
		if (l_c1stats)
			performanceMonitor.c1DropSnapScan.fetch_add(l_snapCap, std::memory_order_relaxed);
		for (uint32 i = 0; i < l_snapCap; ++i)
		{
			WyRingVertexSnap& snap = m_wyRingVtxSnaps[i];
			if (snap.size != 0 && snap.gen == m_wyRingGen &&
				(uint64)snap.cacheOff < l_end && (uint64)cacheOff < (uint64)snap.cacheOff + snap.size)
			{
				snap.gen = 0xFFFFFFFFu;
				l_eraseSnapMap(i, snap);
			}
		}
		// OE375c9: original per-overlapping-record nested scan (kept for same-APK A/B)
		for (uint32 r = 0; r < (uint32)m_wyRingRecs.size(); ++r)
		{
			WyRingRec& rec = m_wyRingRecs[r];
			if (rec.len == 0)
				continue;
			const uint64 rBegin = rec.cacheOff;
			const uint64 rEnd = (uint64)rec.cacheOff + rec.len;
			if (!(rBegin < l_end && (uint64)cacheOff < rEnd))
				continue;
			if (l_c1stats)
				performanceMonitor.c1DropSnapScan.fetch_add(l_snapCap, std::memory_order_relaxed);
			for (uint32 i = 0; i < l_snapCap; ++i)
			{
				WyRingVertexSnap& snap = m_wyRingVtxSnaps[i];
				if (snap.size == 0 || snap.gen != m_wyRingGen || snap.builtRecCount > r)
					continue;
				if ((uint64)snap.cacheOff < rEnd && rBegin < (uint64)snap.cacheOff + snap.size)
				{
					snap.gen = 0xFFFFFFFFu;
					l_eraseSnapMap(i, snap);
				}
			}
			wyRingIndexRecordDrop(rec.cacheOff, rec.len);
			rec.len = 0;
		}
	}
	wyRingOwnerClear(cacheOff, size);
	if (m_wyRingPages != nullptr)
	{
		const uint32 first = cacheOff / kWyRingPageSize;
		const uint32 last = (cacheOff + size + kWyRingPageSize - 1) / kWyRingPageSize;
		for (uint32 i = first; i < last && i < m_wyRingPageCount; ++i)
			m_wyRingPages[i].len = 0;
	}
	// OE349o67: the mirror just became the newest copy for this range, so fill snapshots holding
	// pre-refresh bytes are outdated as well
	for (auto& fe : m_wyRingFills)
		if (fe.len != 0 && fe.cacheOff < cacheOff + size && cacheOff < fe.cacheOff + fe.len)
			fe.len = 0;
}

// OE349o67: pending slot->mirror items for [cacheOff,size) would regress the mirror once it is
// newer than the slots (mirror supersession, see below)
void VulkanRenderer::wyRingDropPendingForRange(uint32 cacheOff, uint32 size)
{
	if (m_wyRingPendingRecs.empty())
		return;
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	m_wyRingPendingRecs.erase(std::remove_if(m_wyRingPendingRecs.begin(), m_wyRingPendingRecs.end(),
		[&](uint32 recIdx)
		{
			if (recIdx >= (uint32)m_wyRingRecs.size())
				return true;
			const WyRingRec& rec = m_wyRingRecs[recIdx];
			if (rec.len == 0)
				return true;
			return (uint64)rec.cacheOff < l_end && (uint64)cacheOff < (uint64)rec.cacheOff + rec.len;
		}), m_wyRingPendingRecs.end());
}

// OE349o67: the mirror just received bytes newer than any ring slot for [cacheOff,size)
// (bufferCache_copy dst, streamout dst, legacy-fallback upload). Ring records must not be
// served for uniform reads anymore and pending items must not copy old slot bytes back.
void VulkanRenderer::wyRingMirrorSupersedesRange(uint32 cacheOff, uint32 size)
{
	wyRingDropRecords(cacheOff, size);
	wyRingDropPendingForRange(cacheOff, size);
}

// OE349o67: uniform descriptors bake the ring buffer in when the ring is active, so a bind can
// use a ring slot whenever one upload record (or one fill snapshot) covers the whole range and
// the resulting dynamic offset satisfies the driver alignment. Unlike the vertex path this also
// accepts records whose mirror copy is fresh: for those the slot bytes equal the mirror bytes
// (guaranteed by wyRingMirrorSupersedesRange at every point where that would not be true).
bool VulkanRenderer::wyRingResolveUniform(uint32 cacheOff, uint32 size, VkBuffer& outBuf, uint32& outOff)
{
	// G-2B Round 6/9: O(1) L1 resolve cache for uniform buffers (handles single records, fills, and assembled snapshots).
	const uint32 l_curRecCount = (uint32)m_wyRingRecs.size();
	WyRingVtxResolveL1Entry* l_uL1 = nullptr;
	if (!m_wyRingAlias && size != 0)
	{
		const uint32 l_uIdx = ((cacheOff >> 6) ^ (size >> 4) ^ (cacheOff >> 15)) & (kWyRingVtxResolveL1Size - 1u);
		l_uL1 = &m_wyRingUnifResolveL1[l_uIdx];
		if (l_uL1->gen == m_wyRingGen && l_uL1->invSeq == m_wyRingInvalidateSeq &&
			l_uL1->cacheOff == cacheOff && l_uL1->size == size)
		{
			bool l_backingAlive = false;
			if (l_uL1->snapSlot < kWyRingVtxSnapCount)
			{
				const WyRingVertexSnap& l_s = m_wyRingVtxSnaps[l_uL1->snapSlot];
				l_backingAlive = (l_s.gen == m_wyRingGen && l_s.invSeq == m_wyRingInvalidateSeq &&
					l_s.cacheOff == cacheOff && l_s.size == size &&
					l_s.directHitBlocked == 0 && l_s.ringOff == l_uL1->ringOff);
			}
			else if (l_uL1->recId != 0 && l_uL1->recId <= l_curRecCount)
			{
				const WyRingRec& l_r = m_wyRingRecs[l_uL1->recId - 1];
				l_backingAlive = (l_r.len != 0 && l_r.gen == m_wyRingGen);
			}
			else
			{
				l_backingAlive = (l_uL1->dropSeq == m_wyRingDropSeq);
			}
			if (l_backingAlive &&
				(l_uL1->validatedRecCount == l_curRecCount ||
				!wyRingRangeOverlapsLiveRecord(cacheOff, size, l_uL1->validatedRecCount)))
			{
				l_uL1->validatedRecCount = l_curRecCount;
				outBuf = m_wyRing;
				outOff = l_uL1->ringOff;
				return true;
			}
			l_uL1->gen = 0xFFFFFFFFu;
		}
	}
	// OE373: 与 vertex 共用精确记录解析，不再依赖每页单条记录
	const uint32 l_recId = wyRingFindRecordForRange(cacheOff, size);
	if (l_recId != 0)
	{
		const WyRingRec& rec = m_wyRingRecs[l_recId - 1];
		const uint32 l_off = rec.ringOff + (cacheOff - rec.cacheOff);
		if (((VkDeviceSize)l_off & m_featureControl.limits.calcUniformBufferAlignmentM1) == 0)
		{
			if (l_uL1)
			{
				l_uL1->cacheOff = cacheOff;
				l_uL1->size = size;
				l_uL1->ringOff = l_off;
				l_uL1->gen = m_wyRingGen;
				l_uL1->invSeq = m_wyRingInvalidateSeq;
				l_uL1->dropSeq = m_wyRingDropSeq;
				l_uL1->validatedRecCount = l_curRecCount;
				l_uL1->recId = l_recId;
				l_uL1->snapSlot = 0xFFFFFFFFu;
			}
			outBuf = m_wyRing;
			outOff = l_off;
			return true;
		}
	}
	// exact-range fill snapshots taken by wyRingFillUniform()
	for (uint32 i = 0; i < kWyRingFillMax; ++i)
	{
		const WyRingFill& fe = m_wyRingFills[i];
		if (fe.len != 0 && fe.gen == m_wyRingGen && fe.cacheOff <= cacheOff && cacheOff + size <= fe.cacheOff + fe.len)
		{
			const uint32 l_off = fe.ringOff + (cacheOff - fe.cacheOff);
			if (((VkDeviceSize)l_off & m_featureControl.limits.calcUniformBufferAlignmentM1) == 0)
			{
				if (l_uL1)
				{
					l_uL1->cacheOff = cacheOff;
					l_uL1->size = size;
					l_uL1->ringOff = l_off;
					l_uL1->gen = m_wyRingGen;
					l_uL1->invSeq = m_wyRingInvalidateSeq;
					l_uL1->dropSeq = m_wyRingDropSeq;
					l_uL1->validatedRecCount = l_curRecCount;
					l_uL1->recId = 0;
					l_uL1->snapSlot = 0xFFFFFFFFu;
				}
				outBuf = m_wyRing;
				outOff = l_off;
				return true;
			}
		}
	}
	return false;
}

void VulkanRenderer::wyRingCacheUniformSnapL1(uint32 cacheOff, uint32 size, uint32 ringOff, uint32 snapSlot)
{
	if (m_wyRingAlias || size == 0)
		return;
	const uint32 l_uIdx = ((cacheOff >> 6) ^ (size >> 4) ^ (cacheOff >> 15)) & (kWyRingVtxResolveL1Size - 1u);
	WyRingVtxResolveL1Entry& l_uL1 = m_wyRingUnifResolveL1[l_uIdx];
	l_uL1.cacheOff = cacheOff;
	l_uL1.size = size;
	l_uL1.ringOff = ringOff;
	l_uL1.gen = m_wyRingGen;
	l_uL1.invSeq = m_wyRingInvalidateSeq;
	l_uL1.dropSeq = m_wyRingDropSeq;
	l_uL1.validatedRecCount = (uint32)m_wyRingRecs.size();
	l_uL1.recId = 0;
	l_uL1.snapSlot = snapSlot;
}

// OE349o67: make [cacheOff,size) readable through the ring by copying the authoritative mirror
// bytes into a fresh slot and remembering the exact-range snapshot. Runs outside a render pass
// like any other transfer, so it may end the currently open pass once.
void VulkanRenderer::wyRingFillUniform(uint32 cacheOff, uint32 size)
{
	if (m_wyRingAlias)
		return; // OE349o68: aliased ring already holds the authoritative bytes
	if (!m_wyRingActive || m_wyRingPages == nullptr || size == 0)
		return;
	if (cacheOff + size < cacheOff || cacheOff + size > m_wyRingCacheSize)
		return;
	const uint32 l_aligned = (size + 255u) & ~255u;
	if (l_aligned > kWyRingRegionSize)
		return;
	if (G2B::Enabled())
	{
		char l_g2bDetail[160];
		std::snprintf(l_g2bDetail, sizeof(l_g2bDetail), "cacheOff=%u size=%u aligned=%u ringCur=%u cpuShadowValid=%u", cacheOff, size, l_aligned, (uint32)m_wyRingCur, (m_wyCpuShadow && wyCpuShadowRangeValid(cacheOff, size)) ? 1u : 0u);
		G2B::DirectCmd(GetCurrentCommandBufferId(), (uint32)m_commandBufferIndex, "wyRingFillUniform", l_g2bDetail);
	}
	// OE402-A: if the full range is proven valid in the CPU shadow, fill a fresh ring slot host-side.
	// This avoids wyRingSpillIfNeeded + draw_endRenderPass + GPU copy; no pass is ended unless the
	// current region is full and cannot rotate (then the legacy path below handles the fallback).
	if (m_wyRingCpuFill && m_wyRingPtr != nullptr && m_wyCpuShadow != nullptr &&
		((VkDeviceSize)m_wyRingCur & 255ull) == 0 && wyCpuShadowRangeValid(cacheOff, size))
	{
		bool l_cpuSlot = false;
		uint32 l_cpuRingOff = 0;
		if (m_wyRingCur + l_aligned <= m_wyRingLapLimit)
		{
			l_cpuRingOff = (uint32)m_wyRingCur;
			m_wyRingCur += l_aligned;
			l_cpuSlot = true;
		}
		else if (m_state.activeRenderpassFBO == nullptr)
		{
			for (uint32 l_attempt = 0; l_attempt < kWyRingRegionCount; ++l_attempt)
			{
				if (!wyRingTryRotateRegion())
					break;
				if (m_wyRingCur + l_aligned <= m_wyRingLapLimit)
				{
					l_cpuRingOff = (uint32)m_wyRingCur;
					m_wyRingCur += l_aligned;
					l_cpuSlot = true;
					break;
				}
			}
		}
		if (l_cpuSlot)
		{
			if (wyRingShadowActive() && (uint64)l_cpuRingOff + l_aligned <= (uint64)m_wyRingShadowSize)
			{
				// B-1R: shadow-first CPU fill, then publish the matching ring slot.
				memcpy(m_wyRingShadow + l_cpuRingOff, m_wyCpuShadow + cacheOff, size);
				const uint32 l_pad = l_aligned - size;
				if (l_pad != 0u)
					memset(m_wyRingShadow + l_cpuRingOff + size, 0, l_pad);
				memcpy(m_wyRingPtr + l_cpuRingOff, m_wyRingShadow + l_cpuRingOff, l_aligned);
				wyRingShadowMarkRange(l_cpuRingOff, l_aligned);
				performanceMonitor.wyRingShadowCpuBytes += l_aligned;
			}
			else
			{
				memcpy(m_wyRingPtr + l_cpuRingOff, m_wyCpuShadow + cacheOff, size);
			}
			for (auto& fe : m_wyRingFills)
				if (fe.len != 0 && fe.gen == m_wyRingGen && fe.cacheOff < cacheOff + size && cacheOff < fe.cacheOff + fe.len)
					fe.len = 0;
			WyRingFill& fe = m_wyRingFills[m_wyRingFillCur];
			fe.cacheOff = cacheOff;
			fe.len = size;
			fe.ringOff = l_cpuRingOff;
			fe.gen = m_wyRingGen;
			m_wyRingFillCur = (m_wyRingFillCur + 1) % kWyRingFillMax;
			performanceMonitor.wyRingFill++;
			performanceMonitor.wyCpuShadowFillHit++;
			performanceMonitor.wyCpuShadowFillBytes += size;
			return;
		}
	}
	performanceMonitor.wyRingFill++;
	wyRingSpillIfNeeded(cacheOff, size, 2); // site2: uniform fill needs authoritative mirror
	draw_endRenderPass(); // guarded no-op when no pass is open
	wyBarrierRingCopyBegin(); // order the fill read after any spill write to the mirror
	if (m_wyRingCur + l_aligned > m_wyRingLapLimit)
	{
		bool l_rotated = false;
		for (uint32 l_attempt = 0; l_attempt < kWyRingRegionCount; ++l_attempt)
		{
			if (!wyRingTryRotateRegion())
				break;
			if (m_wyRingCur + l_aligned <= m_wyRingLapLimit)
			{
				l_rotated = true;
				break;
			}
		}
		if (!l_rotated)
			return;
	}
	const uint32 l_ringOff = (uint32)m_wyRingCur;
	VkBufferCopy region{};
	region.srcOffset = cacheOff;
	region.dstOffset = l_ringOff;
	region.size = size;
	wyRingShadowOnGpuWrite(l_ringOff, size); // B-1R: GPU fill write invalidates before enqueue
	vkCmdCopyBuffer(m_state.currentCommandBuffer, m_bufferCache, m_wyRing, 1, &region);
	wyBarrierRingCopyDone();
	m_wyRingCur += l_aligned;
	WyRingFill& fe = m_wyRingFills[m_wyRingFillCur];
	fe.cacheOff = cacheOff;
	fe.len = size;
	fe.ringOff = l_ringOff;
	fe.gen = m_wyRingGen;
	m_wyRingFillCur = (m_wyRingFillCur + 1) % kWyRingFillMax;
}

// OE373e/375: uniform 正常解析/fill 都失败时的兜底。把 mirror 的权威区间复制到当前帧独占的
// scratch 槽，返回可用的动态 offset。每帧从 0 开始 bump（最多 8 个槽），避免同帧多次 fallback
// 共享同一个槽互相覆盖；9 个帧槽位轮转，保证不与仍在 GPU 执行的帧冲突。
uint32 VulkanRenderer::wyRingFillUniformScratch(uint32 cacheOff, uint32 size)
{
	if (!m_wyRingActive || m_wyRingPtr == nullptr || size == 0 || size > kWyRingScratchSlotSize)
		return UINT32_MAX;
	if ((uint64)cacheOff + (uint64)size > (uint64)m_wyRingCacheSize)
		return UINT32_MAX;
	if (m_wyRingScratchAllocFrame != m_wyRingFrameNo)
	{
		m_wyRingScratchAllocFrame = m_wyRingFrameNo;
		m_wyRingScratchUsed = 0;
	}
	if (m_wyRingScratchUsed >= kWyRingScratchSlotsPerFrame)
	{
		performanceMonitor.wyRingScratchEx++;
		return UINT32_MAX;
	}
	const uint32 l_slot = (uint32)(m_wyRingFrameNo % kWyRingScratchSlots) * kWyRingScratchSlotsPerFrame + m_wyRingScratchUsed;
	const uint32 l_ringOff = l_slot * kWyRingScratchSlotSize;
	// OE402-A: scratch fallback served directly from the CPU shadow when the whole range is proven valid.
	if (m_wyRingCpuFill && m_wyCpuShadow != nullptr && wyCpuShadowRangeValid(cacheOff, size))
	{
		const uint32 l_aligned = (size + 255u) & ~255u;
		if (wyRingShadowActive() && l_aligned <= kWyRingScratchSlotSize &&
			(uint64)l_ringOff + l_aligned <= (uint64)m_wyRingShadowSize)
		{
			memcpy(m_wyRingShadow + l_ringOff, m_wyCpuShadow + cacheOff, size);
			const uint32 l_pad = l_aligned - size;
			if (l_pad != 0u)
				memset(m_wyRingShadow + l_ringOff + size, 0, l_pad);
			memcpy(m_wyRingPtr + l_ringOff, m_wyRingShadow + l_ringOff, l_aligned);
			wyRingShadowMarkRange(l_ringOff, l_aligned);
			performanceMonitor.wyRingShadowCpuBytes += l_aligned;
		}
		else
		{
			memcpy(m_wyRingPtr + l_ringOff, m_wyCpuShadow + cacheOff, size);
		}
		m_wyRingScratchUsed++;
		performanceMonitor.wyRingFill++;
		performanceMonitor.wyCpuShadowFillScratch++;
		performanceMonitor.wyCpuShadowFillBytes += size;
		return l_ringOff;
	}
	m_wyRingScratchUsed++;
	wyRingSpillIfNeeded(cacheOff, size, 3); // site3: uniform scratch fallback
	draw_endRenderPass();
	wyBarrierRingCopyBegin();
	VkBufferCopy region{};
	region.srcOffset = cacheOff;
	region.dstOffset = l_ringOff;
	region.size = size;
	wyRingShadowOnGpuWrite(l_ringOff, size); // B-1R: GPU scratch write invalidates before enqueue
	vkCmdCopyBuffer(m_state.currentCommandBuffer, m_bufferCache, m_wyRing, 1, &region);
	wyBarrierRingCopyDone();
	performanceMonitor.wyRingFill++;
	return l_ringOff;
}

// Copy the stale ring ranges for [cacheOff,size) back into the static mirror. This is the only place
// in the ring design that may still break the pass, and it happens only for consumers that cannot
// read the ring (uniform descriptors, bufferCache_copy).
void VulkanRenderer::wyRingSpillIfNeeded(uint32 cacheOff, uint32 size, uint32 site)
{
	if (m_wyRingAlias)
		return; // OE349o68: single backing store, nothing to write back
	if (!m_wyRingActive || size == 0)
		return;
	if ((uint64)cacheOff + (uint64)size > (uint64)m_wyRingCacheSize)
		return;
	// OE373/375: 按上传时间顺序回写与请求区间有交集的所有记录（包括 stale==0）。
	// 不能跳过 stale==0：旧记录可能只部分 spill 过，较新的重叠记录已整条 spill，跳过它会用旧字节覆盖新字节。
	const uint64 l_end = (uint64)cacheOff + (uint64)size;
	const uint32 l_site = site < 8 ? site : 7;
	if (G2B::Enabled())
	{
		char l_g2bDetail[160];
		std::snprintf(l_g2bDetail, sizeof(l_g2bDetail), "cacheOff=%u size=%u site=%u ringCacheSize=%u brokePassBefore=0", cacheOff, size, site, (uint32)m_wyRingCacheSize);
		G2B::DirectCmd(GetCurrentCommandBufferId(), (uint32)m_commandBufferIndex, "wyRingSpillIfNeeded", l_g2bDetail);
	}
	performanceMonitor.wySpillCall[l_site]++;
	if (!wyRingHasAnyLiveRecord(cacheOff, size))
		return;
	static thread_local std::vector<uint32> l_spillRecs;
	wyRingCollectOverlappingRecs(cacheOff, size, 0u, true, l_spillRecs);
	if (l_spillRecs.empty())
		return;
	bool brokePass = false;
	struct CopiedRange { uint64 begin; uint64 end; };
	static thread_local std::vector<CopiedRange> l_copied;
	l_copied.clear();
	for (uint32 recIdx : l_spillRecs)
	{
		WyRingRec& rec = m_wyRingRecs[recIdx];
		if (rec.len == 0 || rec.gen != m_wyRingGen)
			continue;
		const uint64 l_recEnd = (uint64)rec.cacheOff + (uint64)rec.len;
		const uint64 l_covBegin = std::max<uint64>((uint64)cacheOff, (uint64)rec.cacheOff);
		const uint64 l_covEnd = std::min<uint64>(l_end, l_recEnd);
		if (l_covEnd <= l_covBegin)
			continue;
		performanceMonitor.wySpillHit[l_site]++;
		if (!brokePass)
		{
			if (m_state.activeRenderpassFBO != nullptr)
				performanceMonitor.wySpillBreak[l_site]++;
			draw_endRenderPass();
			wyBarrierRingCopyBegin();
			brokePass = true;
			performanceMonitor.wyRingSpill++;
		}
		else
		{
			bool l_overlaps = false;
			for (const auto& cr : l_copied)
			{
				if (l_covBegin < cr.end && cr.begin < l_covEnd)
				{
					l_overlaps = true;
					break;
				}
			}
			if (l_overlaps)
				wyBarrierRingCopyDone(); // order overlapping copy writes
		}
		VkBufferCopy region{};
		region.srcOffset = rec.ringOff + (uint32)(l_covBegin - rec.cacheOff);
		region.dstOffset = (uint32)l_covBegin;
		region.size = (uint32)(l_covEnd - l_covBegin);
		vkCmdCopyBuffer(m_state.currentCommandBuffer, m_wyRing, m_bufferCache, 1, &region);
		l_copied.push_back({ l_covBegin, l_covEnd });
		// 只有整条记录都同步到 mirror 才能标 fresh；局部覆盖保留 stale 由后续 spill/flush 补齐
		if (l_covBegin == (uint64)rec.cacheOff && l_covEnd == l_recEnd)
			rec.stale = 0;
	}
	if (brokePass)
		wyBarrierRingCopyDone();
}

void VulkanRenderer::bufferCache_upload(const uint8* buffer, sint32 size, uint32 bufferOffset)
{
	if (size <= 0)
	{
		cemuLog_log(LogType::Force, "Invalid buffer cache upload size {}", size);
		return;
	}
	const BufferCacheUploadPart part{buffer, (uint32)size};
	bufferCache_uploadParts(std::span<const BufferCacheUploadPart>(&part, 1), bufferOffset);
}

void VulkanRenderer::bufferCache_uploadParts(std::span<const BufferCacheUploadPart> parts, uint32 bufferOffset)
{
	const bool l_wyProfOn = WyCpProfIsActive();
	const uint64 l_wyProfT0 = l_wyProfOn ? PPCTimer_getRawTsc() : 0;
	struct WyUploadPartsProfGuard
	{
		uint64 t0;
		bool on;
		~WyUploadPartsProfGuard()
		{
			if (!on) return;
			const uint64 t1 = PPCTimer_getRawTsc();
			if (t1 >= t0)
				WyCpProfAddUploadPartsNs(t1 - t0);
		}
	} l_wyProfGuard{ l_wyProfT0, l_wyProfOn };
	uint64 total = 0;
	for (const auto& part : parts)
		total += part.size;
	if (total == 0 || total > INT32_MAX)
	{
		cemuLog_log(LogType::Force, "Invalid buffer cache upload size {}", total);
		return;
	}
	if (!m_wyPendingStreamoutCopies.empty())
		wyFlushStreamoutIfDstOverlaps(bufferOffset, (uint32)total);
	// Note: bufferOffset is a Vulkan buffer-cache offset, not a Wii U guest physical address;
	// guest-address aliasing for bound vertex/index buffers is checked in wyFlushClearsIfSampled().
	if (G2B::Enabled())
	{
		char l_g2bDetail[160];
		std::snprintf(l_g2bDetail, sizeof(l_g2bDetail), "parts=%u total=%u cacheOff=%u dest=mainBuffer", (uint32)parts.size(), (uint32)total, bufferOffset);
		G2B::DirectCmd(GetCurrentCommandBufferId(), (uint32)m_commandBufferIndex, "bufferCache_uploadParts", l_g2bDetail);
	}
	if (m_wyCpuShadow) // OE401: keep CPU shadow in upload order
	{
		uint32 l_shOff = bufferOffset;
		for (const auto& part : parts)
		{
			wyCpuShadowWrite(part.data, part.size, l_shOff);
			l_shOff += part.size;
		}
	}
	const sint32 size = (sint32)total;
	auto copyParts = [&](void* destination, uint32 sourceOffset, uint32 length)
	{
		auto* dst = static_cast<uint8*>(destination);
		for (const auto& part : parts)
		{
			if (sourceOffset >= part.size)
			{
				sourceOffset -= part.size;
				continue;
			}
			uint32 copySize = std::min(length, part.size - sourceOffset);
			std::memcpy(dst, part.data + sourceOffset, copySize);
			dst += copySize;
			length -= copySize;
			sourceOffset = 0;
			if (length == 0)
				break;
		}
	};
	// OE349o64: how much cache traffic a host-visible upload ring would have to carry
	performanceMonitor.wyBcBytes += (uint64)(size > 0 ? size : 0);
	performanceMonitor.wyBcCnt++;

	// OE349o63 ceiling probe: no upload at all, so no draw_endRenderPass() at all
	{
		static const int s_o63Skip = []() { char p[PROP_VALUE_MAX] = { 0 }; return (__system_property_get("debug.andwellu.skipbcupload", p) > 0 && p[0] == '1') ? 1 : 0; }();
	if (s_o63Skip != 0)
			return;
	}

	if (m_bchost && m_bchPtr != nullptr && size > 0 && (uint64)bufferOffset + (uint64)size <= m_bchSize) // OE349o68b
	{
		bchTrackWrite(bufferOffset, (uint32)size); // OE349fix2-diag
		copyParts(m_bchPtr + bufferOffset, 0, (uint32)size);
		performanceMonitor.wyRingUp++;
		return; // CPU write only -> no copy command, no barrier, no pass break
	}

	// OE349o66: land the bytes in a host-visible ring slot instead of issuing a copy command.
	bool l_ringWrote = false; // OE349o67
	bool l_a3PassOpen = false;
	bool l_a3DoubleCopy = false;
	if (m_wyRingActive && !m_wyRingOwner.empty() && size > 0)
	{
		if (m_wyRingAlias) // OE349o68: write straight onto the aliased offset, no command -> no pass break
		{
			if (size > 0 && (uint64)bufferOffset + (uint64)size <= m_wyRingCacheSize)
			{
				copyParts(m_wyRingPtr + bufferOffset, 0, (uint32)size);
				// OE373: aliased ring 也登记精确记录，vertex/uniform bind 才能解析到 ring
				const uint32 l_aRecIdx = (uint32)m_wyRingRecs.size();
				m_wyRingRecs.push_back({ (uint32)bufferOffset, (uint32)size, (uint32)bufferOffset, m_wyRingGen, 1u, 0u });
				wyRingIndexRecordAdd(l_aRecIdx, (uint32)bufferOffset, (uint32)size);
				wyRingOwnerSet(bufferOffset, (uint32)size, l_aRecIdx + 1);
				m_wyRingExact[((uint64)(uint32)bufferOffset << 32) | (uint64)(uint32)size] = l_aRecIdx + 1;
				performanceMonitor.wyRingUp++;
				for (auto& fe : m_wyRingFills)
					if (fe.len != 0 && fe.cacheOff < (uint32)bufferOffset + (uint32)size && (uint32)bufferOffset < fe.cacheOff + fe.len)
						fe.len = 0;
				WyA3DiagUpload(true, true, false, (uint32)size);
				return;
			}
		}
		const uint64 l_aligned64 = ((uint64)size + 255ull) & ~255ull;
		const bool l_passOpen = (m_state.activeRenderpassFBO != nullptr);
		l_a3PassOpen = l_passOpen;
		// G-2B Round 8/9: batch non-pass pending ring->mirror writebacks instead of flushing on every upload
		// (cuts duplicate staging copies and per-upload GPU transfer barriers).
		if (!l_passOpen && m_wyRingPendingRecs.size() >= 512)
			wyRingFlushPending();
		uint32 l_ringOffFix = 0;
		// OE373: 不在 open pass 内执行 flush；pending 过多时走原 copy 路径，由 draw_endRenderPass 正常结束 pass
		const bool l_pendingFull = m_wyRingPendingRecs.size() >= 4096;
		if (!l_pendingFull && l_aligned64 <= kWyRingSize && wyRingReserve(l_aligned64, l_ringOffFix))
		{
			const uint32 l_ringOff = l_ringOffFix;
			const bool l_shadowUpload = wyRingShadowActive() && (uint64)l_ringOff + l_aligned64 <= (uint64)m_wyRingShadowSize;
			if (l_shadowUpload)
			{
				// B-1R Copilot/Qoder: shadow-first. Fill the 256B-aligned slot in CPU RAM
				// (zeroing padding), then copy the complete slot to the ring before publishing
				// the record. The record is marked shadowValid only after both writes complete.
				copyParts(m_wyRingShadow + l_ringOff, 0, (uint32)size);
				const uint64 l_pad = l_aligned64 - (uint64)size;
				if (l_pad != 0ull)
					memset(m_wyRingShadow + l_ringOff + size, 0, (size_t)l_pad);
				memcpy(m_wyRingPtr + l_ringOff, m_wyRingShadow + l_ringOff, (size_t)l_aligned64);
				wyRingShadowMarkRange(l_ringOff, (uint32)l_aligned64);
				performanceMonitor.wyRingShadowCpuBytes += l_aligned64;
			}
			else
			{
				copyParts(m_wyRingPtr + l_ringOff, 0, (uint32)size);
			}
			l_ringWrote = true; // OE349o67
			performanceMonitor.wyRingUp++;
			const uint32 l_recIdx = (uint32)m_wyRingRecs.size();
			m_wyRingRecs.push_back({ bufferOffset, (uint32)size, l_ringOff, m_wyRingGen, 1u, l_shadowUpload ? 1u : 0u });
			wyRingIndexRecordAdd(l_recIdx, bufferOffset, (uint32)size);
			wyRingOwnerSet(bufferOffset, (uint32)size, l_recIdx + 1);
			m_wyRingExact[((uint64)(uint32)bufferOffset << 32) | (uint64)(uint32)size] = l_recIdx + 1;
			// OE349o67: uploads supersede fill snapshots overlapping the range
			for (auto& fe : m_wyRingFills)
				if (fe.len != 0 && fe.gen == m_wyRingGen && fe.cacheOff < bufferOffset + (uint32)size && bufferOffset < fe.cacheOff + fe.len)
					fe.len = 0;
			// G-2B Round 8: queue mirror writeback for both in-pass and between-pass uploads.
			// Eliminates duplicate staging copy + per-upload GPU barrier when !l_passOpen;
			// flushed in batches by wyRingFlushPending() (at >=64 pending, draw_endRenderPass, spill, or submit).
			m_wyRingPendingRecs.push_back(l_recIdx);
			if ((uint32)m_wyRingPendingRecs.size() > performanceMonitor.wyRingPendHi)
				performanceMonitor.wyRingPendHi = (uint32)m_wyRingPendingRecs.size();
			WyA3DiagUpload(true, l_passOpen, false, (uint32)size);
			return;
		}
	}
	l_a3DoubleCopy = l_ringWrote && !l_a3PassOpen;
	WyA3DiagUpload(l_ringWrote, l_a3PassOpen, l_a3DoubleCopy, (uint32)size);

	const bool l_wyStageTiming = WyPerf_StageTimingEnabled();
	uint64 wyU0 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0; // OE347
	if (m_state.activeRenderpassFBO) performanceMonitor.wyUpBreak[performanceMonitor.wyCurSite < 8 ? performanceMonitor.wyCurSite : 0]++; // OE349o65
	draw_endRenderPass();
	// OE373: 新上传写入 mirror 前，先把同一 pass 内更早的 ring 上传按顺序回写，避免旧数据稍后覆盖新数据
	if (m_wyRingActive && !m_wyRingPendingRecs.empty())
		wyRingFlushPending();
	uint64 wyU1 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;

	VKRSynchronizedRingAllocator& vkMemAllocator = memoryManager->getStagingAllocator();

	if (!WyEnsureStagingCapacity((uint32)size, 256))
	{
		static std::atomic<uint32> s_uploadDropLog{ 0 };
		const uint32 l_n = s_uploadDropLog.fetch_add(1, std::memory_order_relaxed) + 1;
		if (l_n <= 16 || (l_n % 256) == 0)
			cemuLog_log(LogType::Force, "AndWellUUrdUploadDrop: size={}KB flush={} count={}", (size + 1023) / 1024, m_wyStagingBudgetFlush ? 1 : 0, l_n);
		return;
	}
	auto uploadResv = vkMemAllocator.AllocateBufferMemory(size, 256);
	if (!VKRSynchronizedRingAllocator::IsValidReservation(uploadResv))
		return;
	uint64 wyU2 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;
	copyParts(uploadResv.memPtr, 0, (uint32)size);
	uint64 wyU3 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;

	vkMemAllocator.FlushReservation(uploadResv);
	uint64 wyU4 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;

	barrier_bufferRange<ANY_TRANSFER | HOST_WRITE, ANY_TRANSFER,
		BUFFER_SHADER_READ, TRANSFER_WRITE>(
			uploadResv.vkBuffer, uploadResv.bufferOffset, uploadResv.size, // make sure any in-flight transfers are completed
			m_bufferCache, bufferOffset, size); // make sure all reads are completed before we overwrite the data
	uint64 wyU5 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;

	VkBufferCopy region;
	region.srcOffset = uploadResv.bufferOffset;
	region.dstOffset = bufferOffset;
	region.size = size;
	vkCmdCopyBuffer(m_state.currentCommandBuffer, uploadResv.vkBuffer, m_bufferCache, 1, &region);
	wyRingMarkFresh(bufferOffset, (uint32)size); // OE349o66 mirror is up to date again
	// OE349o67: the mirror just became the newest copy for this range
	if (l_ringWrote)
		wyRingDropPendingForRange(bufferOffset, (uint32)size); // slot holds identical bytes; pending items (older uploads) would regress
	else
		wyRingMirrorSupersedesRange(bufferOffset, (uint32)size); // slot is outdated now
	uint64 wyU6 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;

	barrier_sequentializeTransfer(); // OE347: removal measured zero gain, restored
	uint64 wyU7 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;

	if (l_wyStageTiming)
	{
		performanceMonitor.dcSubStageNs[10] += wyU1 - wyU0; // OE347 endRenderPass
		performanceMonitor.dcSubStageNs[11] += wyU2 - wyU1; // OE347 staging alloc
		performanceMonitor.dcSubStageNs[12] += wyU3 - wyU2; // OE347 memcpy
		performanceMonitor.dcSubStageNs[13] += wyU4 - wyU3; // OE347 flush reservation
		performanceMonitor.dcSubStageNs[14] += wyU5 - wyU4; // OE347 barrier bufferRange
		performanceMonitor.dcSubStageNs[15] += wyU6 - wyU5; // OE347 vkCmdCopyBuffer
		performanceMonitor.dcSubStageNs[16] += wyU7 - wyU6; // OE347 barrier sequentialize
	}
}

void VulkanRenderer::bufferCache_copy(uint32 srcOffset, uint32 dstOffset, uint32 size)
{
	if (G2B::Enabled())
	{
		char l_g2bDetail[160];
		std::snprintf(l_g2bDetail, sizeof(l_g2bDetail), "src=%u dst=%u size=%u host=%u", srcOffset, dstOffset, size, m_bchost ? 1u : 0u);
		G2B::DirectCmd(GetCurrentCommandBufferId(), (uint32)m_commandBufferIndex, "bufferCache_copy", l_g2bDetail);
	}
	if (!m_wyPendingStreamoutCopies.empty() && size > 0)
	{
		wyFlushStreamoutIfDstOverlaps(srcOffset, size);
		wyFlushStreamoutIfDstOverlaps(dstOffset, size);
	}
	if (m_bchost && m_bchPtr != nullptr && size > 0
		&& (uint64)srcOffset + (uint64)size <= m_bchSize && (uint64)dstOffset + (uint64)size <= m_bchSize) // OE349o68b
	{
		bchTrackWrite(dstOffset, size); // OE349fix2-diag
		memmove(m_bchPtr + dstOffset, m_bchPtr + srcOffset, (size_t)size);
		performanceMonitor.wyRingUp++;
		return;
	}
	cemu_assert_debug(!m_useHostMemoryForCache);
	if (m_wyCpuShadow && size > 0 &&
		(uint64)srcOffset + size <= m_wyCpuShadowSize && (uint64)dstOffset + size <= m_wyCpuShadowSize)
	{
		const bool l_srcValid = wyCpuShadowRangeValid(srcOffset, size);
		if (l_srcValid)
			memmove(m_wyCpuShadow + dstOffset, m_wyCpuShadow + srcOffset, size);
		wyCpuShadowInvalidate(dstOffset, size);
		if (l_srcValid)
			wyCpuShadowMarkValid(dstOffset, size);
	}
	wyRingSpillIfNeeded(srcOffset, size, 4); // site4: bufferCache_copy needs mirror
	{
		const WyCopyBreakAttr* l_wyCopyAttr = nullptr;
		WyCopyBreakAttr l_wyCopyAttrStorage;
		if (WyPerf_CopyAttrEnabled())
		{
			memset(&l_wyCopyAttrStorage, 0, sizeof(l_wyCopyAttrStorage));
			l_wyCopyAttrStorage.entry = WyCopyEntryBufferCopy;
			l_wyCopyAttrStorage.isImage = 0;
			l_wyCopyAttrStorage.buffer0 = (uint64)(uintptr_t)m_bufferCache;
			l_wyCopyAttrStorage.buffer1 = l_wyCopyAttrStorage.buffer0;
			l_wyCopyAttrStorage.srcOffset = srcOffset;
			l_wyCopyAttrStorage.dstOffset = dstOffset;
			l_wyCopyAttrStorage.size = size;
			l_wyCopyAttr = &l_wyCopyAttrStorage;
		}
		draw_endRenderPass(WyFboBrkCopy, l_wyCopyAttr); // OE381v
	}
	// OE373: copy 写 dst 前先把更早的 pending 上传按顺序落 mirror
	if (m_wyRingActive && !m_wyRingPendingRecs.empty())
		wyRingFlushPending();

	barrier_sequentializeTransfer();

	bool isOverlapping = (srcOffset + size) > dstOffset && (srcOffset) < (dstOffset + size);
	cemu_assert_debug(!isOverlapping);

	VkBufferCopy bufferCopy{};
	bufferCopy.srcOffset = srcOffset;
	bufferCopy.dstOffset = dstOffset;
	bufferCopy.size = size;
	vkCmdCopyBuffer(m_state.currentCommandBuffer, m_bufferCache, m_bufferCache, 1, &bufferCopy);

	barrier_sequentializeTransfer();
	wyRingMarkFresh(dstOffset, size); // OE349o66: the mirror just became the newest copy
	wyRingMirrorSupersedesRange(dstOffset, size); // OE349o67: slot bytes are outdated now
}

void VulkanRenderer::bufferCache_copyStreamoutToMainBuffer(uint32 srcOffset, uint32 dstOffset, uint32 size)
{
	if (WyStreamoutDeferEnabled() && !m_useHostMemoryForCache && m_state.activeRenderpassFBO != nullptr && size > 0 && !m_wyFlushingStreamoutCopies)
	{
		if (m_wyPendingStreamoutCopies.size() >= 64)
			wyFlushPendingStreamoutCopies();
		else
		{
			wyFlushStreamoutIfSrcOverlaps(srcOffset, size);
			wyFlushStreamoutIfDstOverlaps(dstOffset, size);
		}
		if (m_state.activeRenderpassFBO != nullptr)
		{
			m_wyPendingStreamoutCopies.push_back({ srcOffset, dstOffset, size });
			m_wyPendingStrmDstMin = std::min<uint64>(m_wyPendingStrmDstMin, dstOffset);
			m_wyPendingStrmDstMax = std::max<uint64>(m_wyPendingStrmDstMax, (uint64)dstOffset + size);
			return;
		}
	}
	if (G2B::Enabled())
	{
		char l_g2bDetail[160];
		std::snprintf(l_g2bDetail, sizeof(l_g2bDetail), "src=%u dst=%u size=%u xfbRing=1", srcOffset, dstOffset, size);
		G2B::DirectCmd(GetCurrentCommandBufferId(), (uint32)m_commandBufferIndex, "streamout_copy", l_g2bDetail);
	}
	{
		const WyCopyBreakAttr* l_wyCopyAttr = nullptr;
		WyCopyBreakAttr l_wyCopyAttrStorage;
		if (WyPerf_CopyAttrEnabled())
		{
			memset(&l_wyCopyAttrStorage, 0, sizeof(l_wyCopyAttrStorage));
			l_wyCopyAttrStorage.entry = WyCopyEntryStreamout;
			l_wyCopyAttrStorage.isImage = 0;
			l_wyCopyAttrStorage.buffer0 = (uint64)(uintptr_t)m_xfbRingBuffer;
			const VkBuffer l_dstBuffer = m_useHostMemoryForCache ? m_importedMem : m_bufferCache;
			l_wyCopyAttrStorage.buffer1 = (uint64)(uintptr_t)l_dstBuffer;
			l_wyCopyAttrStorage.srcOffset = srcOffset;
			l_wyCopyAttrStorage.dstOffset = m_useHostMemoryForCache ? (uint64)(dstOffset - m_importedMemBaseAddress) : (uint64)dstOffset;
			l_wyCopyAttrStorage.size = size;
			l_wyCopyAttr = &l_wyCopyAttrStorage;
		}
		draw_endRenderPass(WyFboBrkCopy, l_wyCopyAttr); // OE381v
	}
	// OE373: streamout 覆盖 mirror 前先回写所有更早的 pending 上传，保证 GPU 写入顺序正确
	if (m_wyRingActive && !m_wyRingPendingRecs.empty())
		wyRingFlushPending();

	VkBuffer dstBuffer;
	if (m_useHostMemoryForCache)
	{
		// in host memory mode, dstOffset is physical address instead of cache address
		dstBuffer = m_importedMem;
		dstOffset -= m_importedMemBaseAddress;
	}
	else
		dstBuffer = m_bufferCache;

	barrier_bufferRange<BUFFER_SHADER_WRITE, TRANSFER_READ,
		ANY_TRANSFER | BUFFER_SHADER_READ, TRANSFER_WRITE>(
			m_xfbRingBuffer, srcOffset, size, // wait for all writes to finish
			dstBuffer, dstOffset, size); // wait for all reads to finish

	barrier_sequentializeTransfer();

	VkBufferCopy bufferCopy{};
	bufferCopy.srcOffset = srcOffset;
	bufferCopy.dstOffset = dstOffset;
	bufferCopy.size = size;
	vkCmdCopyBuffer(m_state.currentCommandBuffer, m_xfbRingBuffer, dstBuffer, 1, &bufferCopy);

	barrier_sequentializeTransfer();
	if (m_wyCpuShadow) // OE401: streamout overwrote mirror bytes on GPU
		wyCpuShadowInvalidate(dstOffset, (uint32)size);
	wyRingMarkFresh(dstOffset, size); // OE349o66: streamout result lives in the mirror only
	wyRingMirrorSupersedesRange(dstOffset, size); // OE349o67: slot bytes are outdated now
}

void VulkanRenderer::AppendOverlayDebugInfo()
{
	ImGui::Text("--- Vulkan debug info ---");
	ImGui::Text("GfxPipelines   %u", performanceMonitor.vk.numGraphicPipelines.get());
	ImGui::Text("DescriptorSets %u", performanceMonitor.vk.numDescriptorSets.get());
	ImGui::Text("DS ImgSamplers %u", performanceMonitor.vk.numDescriptorSamplerTextures.get());
	ImGui::Text("DS DynUniform  %u", performanceMonitor.vk.numDescriptorDynUniformBuffers.get());
	ImGui::Text("DS StorageBuf  %u", performanceMonitor.vk.numDescriptorStorageBuffers.get());
	ImGui::Text("Images         %u", performanceMonitor.vk.numImages.get());
	ImGui::Text("ImageView      %u", performanceMonitor.vk.numImageViews.get());
	ImGui::Text("ImageSampler   %u", performanceMonitor.vk.numSamplers.get());
	ImGui::Text("RenderPass     %u", performanceMonitor.vk.numRenderPass.get());
	ImGui::Text("Framebuffer    %u", performanceMonitor.vk.numFramebuffer.get());
	m_spinlockDestructionQueue.lock();
	ImGui::Text("DestructionQ   %u", (unsigned int)m_destructionQueue.size());
	m_spinlockDestructionQueue.unlock();


	ImGui::Text("BeginRP/f      %u", performanceMonitor.vk.numBeginRenderpassPerFrame.get());
	ImGui::Text("Barriers/f     %u", performanceMonitor.vk.numDrawBarriersPerFrame.get());
	ImGui::Text("--- Cache debug info ---");

	uint32 bufferCacheHeapSize = 0;
	uint32 bufferCacheAllocationSize = 0;
	uint32 bufferCacheNumAllocations = 0;

	LatteBufferCache_getStats(bufferCacheHeapSize, bufferCacheAllocationSize, bufferCacheNumAllocations);

	ImGui::Text("Buffer");
	ImGui::SameLine(60.0f);
	ImGui::Text("%06uKB / %06uKB Allocs: %u", (uint32)(bufferCacheAllocationSize + 1023) / 1024, ((uint32)bufferCacheHeapSize + 1023) / 1024, (uint32)bufferCacheNumAllocations);

	uint32 numBuffers;
	size_t totalSize, freeSize;

	memoryManager->getStagingAllocator().GetStats(numBuffers, totalSize, freeSize);
	ImGui::Text("Staging");
	ImGui::SameLine(60.0f);
	ImGui::Text("%06uKB / %06uKB Buffers: %u", ((uint32)(totalSize - freeSize) + 1023) / 1024, ((uint32)totalSize + 1023) / 1024, (uint32)numBuffers);

	memoryManager->GetIndexAllocator().GetStats(numBuffers, totalSize, freeSize);
	ImGui::Text("Index");
	ImGui::SameLine(60.0f);
	ImGui::Text("%06uKB / %06uKB Buffers: %u", ((uint32)(totalSize - freeSize) + 1023) / 1024, ((uint32)totalSize + 1023) / 1024, (uint32)numBuffers);

	ImGui::Text("--- Tex heaps ---");
	memoryManager->appendOverlayHeapDebugInfo();
}

void VKRDestructibleObject::flagForCurrentCommandBuffer()
{
	m_lastCmdBufferId = VulkanRenderer::GetInstance()->GetCurrentCommandBufferId();
}

bool VKRDestructibleObject::canDestroy()
{
	if (m_refCount > 0)
		return false;
	return VulkanRenderer::GetInstance()->HasCommandBufferFinished(m_lastCmdBufferId);
}

VKRObjectTexture::VKRObjectTexture()
{
	performanceMonitor.vk.numImages.increment();
}

VKRObjectTexture::~VKRObjectTexture()
{
	auto vkr = VulkanRenderer::GetInstance();
	if (m_wyPpMirrorBudgetBytes != 0)
	{
		WyPpMirrorBudgetRelease(m_wyPpMirrorBudgetBytes);
		m_wyPpMirrorBudgetBytes = 0;
	}
	if (m_image)
	{
		vkDestroyImage(vkr->GetLogicalDevice(), m_image, nullptr);
		m_image = VK_NULL_HANDLE;
	}
	if (m_allocation)
	{
		vkr->GetMemoryManager()->imageMemoryFree(m_allocation);
		m_allocation = nullptr;
	}
	if (m_wyDedicatedMem != VK_NULL_HANDLE)
	{
		vkr->GetMemoryManager()->imageMemoryFreeDedicatedRaw(m_wyDedicatedMem, m_wyDedicatedAllocSize);
		m_wyDedicatedAllocSize = 0;
	}
	performanceMonitor.vk.numImages.decrement();
}

VKRObjectTextureView::VKRObjectTextureView(VKRObjectTexture* tex, VkImageView view)
{
	m_textureImageView = view;
	this->addRef(tex);
	performanceMonitor.vk.numImageViews.increment();
}

VKRObjectTextureView::~VKRObjectTextureView()
{
	auto logicalDevice = VulkanRenderer::GetInstance()->GetLogicalDevice();
	G2B::ViewDestroy((uint64_t)(uintptr_t)m_textureImageView);
	if (m_textureDefaultSampler[0] != VK_NULL_HANDLE)
		vkDestroySampler(logicalDevice, m_textureDefaultSampler[0], nullptr);
	if (m_textureDefaultSampler[1] != VK_NULL_HANDLE)
		vkDestroySampler(logicalDevice, m_textureDefaultSampler[1], nullptr);
	vkDestroyImageView(logicalDevice, m_textureImageView, nullptr);
	performanceMonitor.vk.numImageViews.decrement();
}

static uint64 CalcHashSamplerCreateInfo(const VkSamplerCreateInfo& info)
{
	uint64 h = 0xcbf29ce484222325ULL;
	auto fnvHashCombine = [](uint64_t &h, auto val) {
		using T = decltype(val);
		static_assert(sizeof(T) <= 8);
		uint64_t val64 = 0;
		std::memcpy(&val64, &val, sizeof(val));
		h ^= val64;
		h *= 0x100000001b3ULL;
	};
	cemu_assert_debug(info.sType == VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
	fnvHashCombine(h, info.flags);
	fnvHashCombine(h, info.magFilter);
	fnvHashCombine(h, info.minFilter);
	fnvHashCombine(h, info.mipmapMode);
	fnvHashCombine(h, info.addressModeU);
	fnvHashCombine(h, info.addressModeV);
	fnvHashCombine(h, info.addressModeW);
	fnvHashCombine(h, info.mipLodBias);
	fnvHashCombine(h, info.anisotropyEnable);
	if(info.anisotropyEnable == VK_TRUE)
		fnvHashCombine(h, info.maxAnisotropy);
	fnvHashCombine(h, info.compareEnable);
	if(info.compareEnable == VK_TRUE)
		fnvHashCombine(h, info.compareOp);
	fnvHashCombine(h, info.minLod);
	fnvHashCombine(h, info.maxLod);
	fnvHashCombine(h, info.borderColor);
	fnvHashCombine(h, info.unnormalizedCoordinates);
	// handle custom border color
	VkBaseOutStructure* ext = (VkBaseOutStructure*)info.pNext;
	while(ext)
	{
		if(ext->sType == VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT)
		{
			auto* extInfo = (VkSamplerCustomBorderColorCreateInfoEXT*)ext;
			fnvHashCombine(h, extInfo->customBorderColor.uint32[0]);
			fnvHashCombine(h, extInfo->customBorderColor.uint32[1]);
			fnvHashCombine(h, extInfo->customBorderColor.uint32[2]);
			fnvHashCombine(h, extInfo->customBorderColor.uint32[3]);
		}
		else
		{
			cemu_assert_unimplemented();
		}
		ext = ext->pNext;
	}
	return h;
}

std::unordered_map<uint64, VKRObjectSampler*> VKRObjectSampler::s_samplerCache;

VKRObjectSampler::VKRObjectSampler(VkSamplerCreateInfo* samplerInfo)
{
	auto* vulkanRenderer = VulkanRenderer::GetInstance();
	if (vkCreateSampler(vulkanRenderer->GetLogicalDevice(), samplerInfo, nullptr, &m_sampler) != VK_SUCCESS)
		vulkanRenderer->UnrecoverableError("Failed to create texture sampler");
	performanceMonitor.vk.numSamplers.increment();
	m_hash = CalcHashSamplerCreateInfo(*samplerInfo);
}

VKRObjectSampler::~VKRObjectSampler()
{
	vkDestroySampler(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_sampler, nullptr);
	performanceMonitor.vk.numSamplers.decrement();
	// remove from cache
	auto it = s_samplerCache.find(m_hash);
	if(it != s_samplerCache.end())
		s_samplerCache.erase(it);
}

void VKRObjectSampler::RefCountReachedZero()
{
	VulkanRenderer::GetInstance()->ReleaseDestructibleObject(this);
}

VKRObjectSampler* VKRObjectSampler::GetOrCreateSampler(VkSamplerCreateInfo* samplerInfo)
{
	auto* vulkanRenderer = VulkanRenderer::GetInstance();
	uint64 hash = CalcHashSamplerCreateInfo(*samplerInfo);
	auto it = s_samplerCache.find(hash);
	if (it != s_samplerCache.end())
	{
		auto* sampler = it->second;
		return sampler;
	}
	auto* sampler = new VKRObjectSampler(samplerInfo);
	s_samplerCache[hash] = sampler;
	return sampler;
}

void VKRObjectSampler::DestroyCache()
{
	// assuming all other objects which depend on vkSampler are destroyed, this cache should also have been emptied already
	// but just to be sure lets still clear the cache
	cemu_assert_debug(s_samplerCache.empty());
	for(auto& sampler : s_samplerCache)
	{
		cemu_assert_debug(sampler.second->m_refCount == 0);
		delete sampler.second;
	}
	s_samplerCache.clear();
}

VKRObjectRenderPass::VKRObjectRenderPass(AttachmentInfo_t& attachmentInfo, sint32 colorAttachmentCount, uint32 wyClearMask)
{
	VulkanRenderer* vkRenderer = VulkanRenderer::GetInstance();
	bool useAttachmentFeedbackLoop = vkRenderer->UseAttachmentFeedbackLoop();
	VkImageLayout attachmentLayout = useAttachmentFeedbackLoop ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_GENERAL;
	// G-2B optimal layout (debug.andwellu.g2b_optlayout=1, default off): images rest in
	// SHADER_READ_ONLY_OPTIMAL (color) / DEPTH_STENCIL_READ_ONLY_OPTIMAL (depth), and the render
	// pass transitions them to COLOR_ATTACHMENT_OPTIMAL / DEPTH_STENCIL_ATTACHMENT_OPTIMAL inside
	// subpass 0 and back on finalLayout, keeping UBWC/AFBC/FBC and LRZ intact with zero extra CPU barriers.
	const bool l_wyFullOptLayout = vkRenderer->UseG2BOptLayout();
	// G-2B subpass-only experiment (debug.andwellu.g2b_attlayout=1, default off): keeps initial/final GENERAL.
	static const bool s_wyG2BAttLayout = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.g2b_attlayout", p) > 0 && p[0] == '1';
	}();
	const bool l_wyOptRef = (l_wyFullOptLayout || s_wyG2BAttLayout) && !useAttachmentFeedbackLoop;
	const VkImageLayout l_wyColorRestLayout = l_wyFullOptLayout ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : attachmentLayout;
	const VkImageLayout l_wyDepthRestLayout = l_wyFullOptLayout ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : attachmentLayout;

	// generate helper hash for pipeline state
	uint64 stateHash = 0;
	for (int i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
	{
		if (attachmentInfo.colorAttachment[i].isPresent || attachmentInfo.colorAttachment[i].viewObj)
		{
			stateHash += attachmentInfo.colorAttachment[i].format + i * 31;
			stateHash = std::rotl<uint64>(stateHash, 7);
		}
	}
	if (attachmentInfo.depthAttachment.isPresent || attachmentInfo.depthAttachment.viewObj)
	{
		stateHash += attachmentInfo.depthAttachment.format;
		stateHash = std::rotl<uint64>(stateHash, 7);
	}
	m_hashForPipeline = stateHash;

	// setup Vulkan renderpass
	std::vector<VkAttachmentDescription> attachments_descriptions;
	std::array<VkAttachmentReference, Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS> color_attachments_references{};
	cemu_assert(colorAttachmentCount <= color_attachments_references.size());
	sint32 numColorAttachments = 0;
	for (int i = 0; i < 8; ++i)
	{
		if (attachmentInfo.colorAttachment[i].viewObj == nullptr && attachmentInfo.colorAttachment[i].isPresent == false)
		{
			color_attachments_references[i].attachment = VK_ATTACHMENT_UNUSED;
			m_colorAttachmentFormat[i] = VK_FORMAT_UNDEFINED;
			continue;
		}
		m_colorAttachmentFormat[i] = attachmentInfo.colorAttachment[i].format;

		color_attachments_references[i].attachment = (uint32)attachments_descriptions.size();
		const VkImageLayout l_colorLayout = l_wyColorRestLayout;
		color_attachments_references[i].layout = l_wyOptRef ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : l_colorLayout;

		VkAttachmentDescription entry{};
		entry.format = attachmentInfo.colorAttachment[i].format;
		entry.samples = VK_SAMPLE_COUNT_1_BIT;
		const bool l_clearColor = (wyClearMask & (1u << i)) != 0;
		const bool l_dontCareColor = !l_clearColor && ((wyClearMask & (1u << (16 + i))) != 0);
		entry.loadOp = l_clearColor ? VK_ATTACHMENT_LOAD_OP_CLEAR : (l_dontCareColor ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD); // OE400: clear-on-load / r117 dont-care variant
		entry.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		entry.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		entry.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		const bool l_keepInit = (wyClearMask & CachedFBOVk::kWyRpMaskKeepInitLayout) != 0;
		entry.initialLayout = (l_clearColor || (l_dontCareColor && !l_keepInit)) ? VK_IMAGE_LAYOUT_UNDEFINED : l_colorLayout;
		entry.finalLayout = l_colorLayout;
		attachments_descriptions.emplace_back(entry);

		numColorAttachments = i + 1;
	}

	VkAttachmentReference depth_stencil_attachments_references{};
	bool hasDepthStencilAttachment = false;
	const bool l_wyDepthReadOnly = ((wyClearMask & CachedFBOVk::kWyRpMaskDepthReadOnly) != 0) && l_wyOptRef;
	if (attachmentInfo.depthAttachment.viewObj == nullptr && attachmentInfo.depthAttachment.isPresent == false)
	{
		depth_stencil_attachments_references.attachment = VK_ATTACHMENT_UNUSED;
		m_depthAttachmentFormat = VK_FORMAT_UNDEFINED;
	}
	else
	{
		hasDepthStencilAttachment = true;
		depth_stencil_attachments_references.attachment = (uint32)attachments_descriptions.size();
		const VkImageLayout l_depthLayout = l_wyDepthRestLayout;
		const bool l_clearDepth = (wyClearMask & (1u << 8)) != 0;
		const bool l_dontCareDepth = !l_clearDepth && ((wyClearMask & CachedFBOVk::kWyRpMaskDepthDontCare) != 0);
		const bool l_clearStencil = attachmentInfo.depthAttachment.hasStencil && ((wyClearMask & (1u << 9)) != 0);
		const bool l_depthRO = l_wyDepthReadOnly && !l_clearDepth && !l_clearStencil && !l_dontCareDepth;
		depth_stencil_attachments_references.layout = l_depthRO
			? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
			: (l_wyOptRef ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : l_depthLayout);
		m_depthAttachmentFormat = attachmentInfo.depthAttachment.format;

		VkAttachmentDescription entry{};
		entry.format = attachmentInfo.depthAttachment.format;
		entry.samples = VK_SAMPLE_COUNT_1_BIT;
		entry.loadOp = l_clearDepth ? VK_ATTACHMENT_LOAD_OP_CLEAR : (l_dontCareDepth ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD); // OE400: clear-on-load / depth dont-care variant
		const VkAttachmentStoreOp l_roStoreOp = vkRenderer->SupportsLoadStoreOpNone() ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE;
		entry.storeOp = l_depthRO ? l_roStoreOp : VK_ATTACHMENT_STORE_OP_STORE;
		if (attachmentInfo.depthAttachment.hasStencil)
		{
			entry.stencilLoadOp = l_clearStencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
			entry.stencilStoreOp = l_depthRO ? l_roStoreOp : VK_ATTACHMENT_STORE_OP_STORE;
		}
		else
		{
			entry.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			entry.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		}
		const bool l_clearAllDepthAspects = (l_clearDepth || l_dontCareDepth) && (!attachmentInfo.depthAttachment.hasStencil || l_clearStencil);
		entry.initialLayout = l_clearAllDepthAspects ? VK_IMAGE_LAYOUT_UNDEFINED : l_depthLayout;
		entry.finalLayout = l_depthLayout;
		attachments_descriptions.emplace_back(entry);
	}

	// todo - use numColorAttachments instead of .size() or colorAttachmentCount (needs adjusting in many places)

	VkSubpassDescription subpass{};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = colorAttachmentCount;
	subpass.pColorAttachments = color_attachments_references.data();
	subpass.inputAttachmentCount = 0;
	subpass.pInputAttachments = nullptr;
	subpass.pDepthStencilAttachment = &depth_stencil_attachments_references;

	VkRenderPassCreateInfo renderPassInfo{};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	renderPassInfo.attachmentCount = (uint32)attachments_descriptions.size();
	renderPassInfo.pAttachments = attachments_descriptions.data();
	renderPassInfo.subpassCount = 1;
	renderPassInfo.pSubpasses = &subpass;

	VkSubpassDependency feedbackLoopDependency{};
	VkSubpassDependency narrowDeps[2]{};
	if (useAttachmentFeedbackLoop)
	{
		feedbackLoopDependency.srcSubpass = 0;
		feedbackLoopDependency.dstSubpass = 0;
		feedbackLoopDependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackLoopDependency.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		feedbackLoopDependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackLoopDependency.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		feedbackLoopDependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT | VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT;
		renderPassInfo.pDependencies = &feedbackLoopDependency;
		renderPassInfo.dependencyCount = 1;
	}
	else if (l_wyOptRef && vkRenderer->UseG2BNarrowBarrier())
	{
		// G-2B Round 12: explicit narrow external subpass dependencies replace Vulkan's implicit
		// ALL_COMMANDS dependencies when initialLayout/finalLayout differ from the subpass layout,
		// allowing Adreno/Mali/PowerVR TBDR binning & vertex shading to overlap across render passes.
		VkPipelineStageFlags l_attStages = 0;
		VkAccessFlags l_attReadWrite = 0;
		VkAccessFlags l_attWrite = 0;
		if (numColorAttachments > 0)
		{
			l_attStages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			l_attReadWrite |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			l_attWrite |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		}
		if (hasDepthStencilAttachment)
		{
			l_attStages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			l_attReadWrite |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			l_attWrite |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		}
		if (l_attStages != 0)
		{
			narrowDeps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
			narrowDeps[0].dstSubpass = 0;
			narrowDeps[0].srcStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT |
				VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | l_attStages;
			narrowDeps[0].dstStageMask = l_attStages | (l_wyDepthReadOnly ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : 0u);
			narrowDeps[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | l_attWrite;
			narrowDeps[0].dstAccessMask = l_attReadWrite | (l_wyDepthReadOnly ? VK_ACCESS_SHADER_READ_BIT : 0u);
			narrowDeps[0].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

			narrowDeps[1].srcSubpass = 0;
			narrowDeps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
			narrowDeps[1].srcStageMask = l_attStages | (l_wyDepthReadOnly ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : 0u);
			narrowDeps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | l_attStages;
			narrowDeps[1].srcAccessMask = l_attWrite;
			narrowDeps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | l_attReadWrite;
			narrowDeps[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

			renderPassInfo.pDependencies = narrowDeps;
			renderPassInfo.dependencyCount = 2;
		}
	}
	else
	{
		renderPassInfo.pDependencies = nullptr;
		renderPassInfo.dependencyCount = 0;
	}
	// before Cemu 1.25.5 we used zero here, which means implicit synchronization. For 1.25.5 it was changed to 2 (using the subpass dependencies above)
	// Reverted this again to zero for Cemu 1.25.5b as the performance cost is just too high. Manual synchronization is preferred
	// as of Cemu 2.7 we are now using VK_EXT_attachment_feedback_loop_layout with a matching renderpass dependency if supported. Otherwise we are falling back to the above

	if (vkCreateRenderPass(vkRenderer->GetLogicalDevice(), &renderPassInfo, nullptr, &m_renderPass) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Vulkan-Error: Failed to create render pass");
		throw std::runtime_error("failed to create render pass!");
	}
	{
		uint64_t l_g2bColorViews[8]{};
		uint32_t l_g2bColorFmts[8]{};
		for (int i = 0; i < 8; ++i)
		{
			if (attachmentInfo.colorAttachment[i].viewObj)
				l_g2bColorViews[i] = (uint64_t)(uintptr_t)attachmentInfo.colorAttachment[i].viewObj->m_textureImageView;
			l_g2bColorFmts[i] = (uint32_t)attachmentInfo.colorAttachment[i].format;
		}
		const uint64_t l_g2bDepthView = attachmentInfo.depthAttachment.viewObj ? (uint64_t)(uintptr_t)attachmentInfo.depthAttachment.viewObj->m_textureImageView : 0;
		G2B::RpCreate((uint64_t)(uintptr_t)m_renderPass, wyClearMask, (uint32_t)numColorAttachments,
			hasDepthStencilAttachment ? 1u : 0u, (attachmentInfo.depthAttachment.hasStencil && hasDepthStencilAttachment) ? 1u : 0u,
			l_g2bColorViews, l_g2bColorFmts, l_g2bDepthView, (uint32_t)attachmentInfo.depthAttachment.format);
	}

	// track references
	for (int i = 0; i < 8; ++i)
	{
		if (attachmentInfo.colorAttachment[i].viewObj)
			addRef(attachmentInfo.colorAttachment[i].viewObj);
	}
	if (attachmentInfo.depthAttachment.viewObj)
		addRef(attachmentInfo.depthAttachment.viewObj);
	performanceMonitor.vk.numRenderPass.increment();
}

VKRObjectRenderPass::VKRObjectRenderPass(WySubpassPpTag, VkFormat colorFmt)
{
	VulkanRenderer* vkRenderer = VulkanRenderer::GetInstance();
	for (int i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
		m_colorAttachmentFormat[i] = (i == 0) ? colorFmt : VK_FORMAT_UNDEFINED;
	m_depthAttachmentFormat = VK_FORMAT_UNDEFINED;
	m_hashForPipeline = std::rotl<uint64>((uint64)colorFmt, 7);

	// 2-subpass TBDR GMEM ping-pong render pass:
	// - att 0 (srcImg): LOAD -> subpass 0 color write -> subpass 1 inputAttachment read -> DONT_CARE
	// - att 1 (dstImg): DONT_CARE -> subpass 1 color write -> STORE
	VkAttachmentDescription atts[2]{};
	atts[0].format = colorFmt;
	atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
	atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	atts[0].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	atts[0].initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	atts[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	atts[1].format = colorFmt;
	atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
	atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	atts[1].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	VkAttachmentReference sp0ColorRef{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkAttachmentReference sp1InputRef{ 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkAttachmentReference sp1ColorRef{ 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };

	VkSubpassDescription subpasses[2]{};
	subpasses[0].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpasses[0].colorAttachmentCount = 1;
	subpasses[0].pColorAttachments = &sp0ColorRef;

	subpasses[1].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpasses[1].inputAttachmentCount = 1;
	subpasses[1].pInputAttachments = &sp1InputRef;
	subpasses[1].colorAttachmentCount = 1;
	subpasses[1].pColorAttachments = &sp1ColorRef;

	VkSubpassDependency deps[4]{};
	// att0: LOAD old content -> subpass 0 color write -> subpass 1 input read -> discard (final layout transition still happens).
	// att1: discard old content -> subpass 1 color write -> store as shader-readable.
	// External dependencies may involve vertex-shader sampling / transfer, so they must not use BY_REGION.
	// Wait for every prior producer or reader of att0 before subpass 0 loads and overwrites it.
	deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
	deps[0].dstSubpass = 0;
	deps[0].srcStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
		VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	deps[0].dependencyFlags = 0;
	// Subpass 0 color write -> Subpass 1 inputAttachment read (kept on-chip in GMEM).
	deps[1].srcSubpass = 0;
	deps[1].dstSubpass = 1;
	deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	deps[1].dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
	deps[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
	// Wait for every prior producer/reader of att1 before subpass 1 discards and overwrites it.
	deps[2].srcSubpass = VK_SUBPASS_EXTERNAL;
	deps[2].dstSubpass = 1;
	deps[2].srcStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
		VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	deps[2].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	deps[2].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	deps[2].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	deps[2].dependencyFlags = 0;
	// Make att1 visible to subsequent readers/transfers/color passes and retire att0's read/discard first.
	deps[3].srcSubpass = 1;
	deps[3].dstSubpass = VK_SUBPASS_EXTERNAL;
	deps[3].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
	deps[3].dstStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
		VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	deps[3].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
	deps[3].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	deps[3].dependencyFlags = 0;

	VkRenderPassCreateInfo rpCi{};
	rpCi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpCi.attachmentCount = 2;
	rpCi.pAttachments = atts;
	rpCi.subpassCount = 2;
	rpCi.pSubpasses = subpasses;
	rpCi.dependencyCount = 4;
	rpCi.pDependencies = deps;

	if (vkCreateRenderPass(vkRenderer->GetLogicalDevice(), &rpCi, nullptr, &m_renderPass) != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "WYSUBPASSPP: vkCreateRenderPass failed fmt={}", (uint32)colorFmt);
		m_renderPass = VK_NULL_HANDLE;
		return;
	}
	performanceMonitor.vk.numRenderPass.increment();
}

VKRObjectRenderPass::~VKRObjectRenderPass()
{
	if (m_renderPass != VK_NULL_HANDLE)
	{
		G2B::RpDestroy((uint64_t)(uintptr_t)m_renderPass);
		vkDestroyRenderPass(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_renderPass, nullptr);
	}
	performanceMonitor.vk.numRenderPass.decrement();
}

VKRObjectFramebuffer::VKRObjectFramebuffer(VKRObjectRenderPass* renderPass, std::span<VKRObjectTextureView*> attachments, Vector2i size)
{
	// convert VKRObjectTextureView* array to vkImageView array
	std::array<VkImageView, 16> attachmentViews;
	cemu_assert(attachments.size() < attachmentViews.size());
	for (size_t i = 0; i < attachments.size(); i++)
		attachmentViews[i] = attachments[i]->m_textureImageView;

	VkFramebufferCreateInfo createInfo{};
	createInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	createInfo.pAttachments = attachmentViews.data();
	createInfo.attachmentCount = attachments.size();
	createInfo.renderPass = renderPass->m_renderPass;
	createInfo.layers = 1;
	createInfo.width = size.x;
	createInfo.height = size.y;
	if (vkCreateFramebuffer(VulkanRenderer::GetInstance()->GetLogicalDevice(), &createInfo, nullptr, &m_frameBuffer) != VK_SUCCESS)
		throw std::runtime_error("failed to create framebuffer!");
	{
		uint64_t l_g2bViews[16]{};
		for (size_t i = 0; i < attachments.size() && i < 16; ++i)
			l_g2bViews[i] = (uint64_t)(uintptr_t)attachmentViews[i];
		G2B::FbCreate((uint64_t)(uintptr_t)m_frameBuffer, (uint64_t)(uintptr_t)renderPass->m_renderPass,
			(uint32_t)size.x, (uint32_t)size.y, (uint32_t)attachments.size(), l_g2bViews);
	}

	// track refs
	this->addRef(renderPass);
	for (auto& itr : attachments)
		this->addRef(itr);

	performanceMonitor.vk.numFramebuffer.increment();
}

VKRObjectFramebuffer::~VKRObjectFramebuffer()
{
	if (m_frameBuffer != VK_NULL_HANDLE)
	{
		G2B::FbDestroy((uint64_t)(uintptr_t)m_frameBuffer);
		vkDestroyFramebuffer(VulkanRenderer::GetInstance()->GetLogicalDevice(), m_frameBuffer, nullptr);
	}
	performanceMonitor.vk.numFramebuffer.decrement();
}

VKRObjectPipeline::VKRObjectPipeline()
{
	for (uint32 i = 0; i < kWySubpassPipeCacheCap; ++i)
	{
		m_wySubpass0Fmts[i] = VK_FORMAT_UNDEFINED;
		m_wySubpass1Fmts[i] = VK_FORMAT_UNDEFINED;
	}
}

void VKRObjectPipeline::SetPipeline(VkPipeline newPipeline)
{
	if (m_pipeline == newPipeline)
		return;
	cemu_assert_debug(m_pipeline == VK_NULL_HANDLE); // replacing an already assigned pipeline is not intended
	if(m_pipeline == VK_NULL_HANDLE && newPipeline != VK_NULL_HANDLE)
		performanceMonitor.vk.numGraphicPipelines.increment();
	else if(m_pipeline != VK_NULL_HANDLE && newPipeline == VK_NULL_HANDLE)
		performanceMonitor.vk.numGraphicPipelines.decrement();
	m_pipeline = newPipeline;
}

VKRObjectPipeline::~VKRObjectPipeline()
{
	auto vkr = VulkanRenderer::GetInstance();
	if (m_pipeline != VK_NULL_HANDLE)
	{
		vkDestroyPipeline(vkr->GetLogicalDevice(), m_pipeline, nullptr);
		performanceMonitor.vk.numGraphicPipelines.decrement();
	}
	if (m_vertexDSL != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(vkr->GetLogicalDevice(), m_vertexDSL, nullptr);
	if (m_pixelDSL != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(vkr->GetLogicalDevice(), m_pixelDSL, nullptr);
	if (m_geometryDSL != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(vkr->GetLogicalDevice(), m_geometryDSL, nullptr);
	for (uint32 i = 0; i < m_wySubpass0PipeCount && i < kWySubpassPipeCacheCap; ++i)
		if (m_wySubpass0Pipes[i] != VK_NULL_HANDLE)
			vkDestroyPipeline(vkr->GetLogicalDevice(), m_wySubpass0Pipes[i], nullptr);
	for (uint32 i = 0; i < m_wySubpass1PipeCount && i < kWySubpassPipeCacheCap; ++i)
		if (m_wySubpass1Pipes[i] != VK_NULL_HANDLE)
			vkDestroyPipeline(vkr->GetLogicalDevice(), m_wySubpass1Pipes[i], nullptr);
	m_wySubpass0PipeCount = 0;
	m_wySubpass1PipeCount = 0;
	if (m_pipelineLayout != VK_NULL_HANDLE)
		vkDestroyPipelineLayout(vkr->GetLogicalDevice(), m_pipelineLayout, nullptr);
}

VKRObjectDescriptorSet::VKRObjectDescriptorSet()
{
	performanceMonitor.vk.numDescriptorSets.increment();
}

VKRObjectDescriptorSet::~VKRObjectDescriptorSet()
{
	auto vkr = VulkanRenderer::GetInstance();
	G2B::DsFree((uint64_t)(uintptr_t)descriptorSet, 1);
	vkFreeDescriptorSets(vkr->GetLogicalDevice(), vkr->GetDescriptorPool(), 1, &descriptorSet);
	performanceMonitor.vk.numDescriptorSets.decrement();
}
