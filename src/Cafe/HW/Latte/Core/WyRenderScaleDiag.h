#pragma once
// Render-scale diagnostic (debug.andwellu.rsstat=1, default OFF).
// Observation only: records which scaled textures are actually used as
// color attachments, depth attachments or sampled textures.

#include <cstdint>
#include <mutex>
#include <unordered_set>

#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cemu/Logging/CemuLogging.h"

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace WyRsDiag
{
	// Per-thread FBO policy hint consulted only by LatteTexture's constructor when creating
	// a depth texture from LatteRenderTarget_updateFBO. Default true preserves historical
	// behavior for any depth texture created outside the FBO attachment path.
	inline bool& DepthScaleAllowedFlag()
	{
		static thread_local bool s_allowed = true;
		return s_allowed;
	}

	inline bool& InFboColorCreateFlag()
	{
		static thread_local bool s_inColor = false;
		return s_inColor;
	}

	struct ScopedFboColorCreate
	{
		bool prev;
		explicit ScopedFboColorCreate(bool v) : prev(InFboColorCreateFlag())
		{
			InFboColorCreateFlag() = v;
		}
		~ScopedFboColorCreate()
		{
			InFboColorCreateFlag() = prev;
		}
	};

	inline bool InFboColorCreate()
	{
		return InFboColorCreateFlag();
	}

	struct ScopedDepthScalePolicy
	{
		bool prev;
		explicit ScopedDepthScalePolicy(bool allow) : prev(DepthScaleAllowedFlag())
		{
			DepthScaleAllowedFlag() = allow;
		}
		~ScopedDepthScalePolicy()
		{
			DepthScaleAllowedFlag() = prev;
		}
	};

	inline bool DepthScaleAllowed()
	{
		return DepthScaleAllowedFlag();
	}

	inline uint64_t MakeDepthKey(uint32_t phys, uint32_t w, uint32_t h)
	{
		return ((uint64_t)phys << 32) | ((uint64_t)(w & 0xFFFFu) << 16) | (uint64_t)(h & 0xFFFFu);
	}

	inline std::pair<std::mutex&, std::unordered_set<uint64_t>&> DeniedDepthKeys()
	{
		static std::mutex s_m;
		static std::unordered_set<uint64_t> s_keys;
		return { s_m, s_keys };
	}

	inline void DenyDepthScale(uint32_t phys, uint32_t w, uint32_t h)
	{
		auto dk = DeniedDepthKeys();
		std::lock_guard<std::mutex> lock(dk.first);
		dk.second.insert(MakeDepthKey(phys, w, h));
	}

	inline bool IsDepthScaleDenied(uint32_t phys, uint32_t w, uint32_t h)
	{
		auto dk = DeniedDepthKeys();
		std::lock_guard<std::mutex> lock(dk.first);
		return dk.second.find(MakeDepthKey(phys, w, h)) != dk.second.end();
	}

	inline bool StatEnabled()
	{
#if defined(__ANDROID__)
		static const bool s_en = []() -> bool {
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.rsstat", p) > 0 && p[0] == '1';
		}();
		return s_en;
#else
		return false;
#endif
	}

	enum : uint8_t
	{
		ROLE_COLOR = 0,
		ROLE_DEPTH = 1,
		ROLE_SAMPLE = 2,
	};

	inline void NoteUse(LatteTexture* t, uint8_t role)
	{
		if (!StatEnabled() || !t)
			return;
		if (!t->overwriteInfo.hasResolutionOverwrite)
		{
			// Diagnostic: expose render targets / large sampled textures which stayed at guest resolution.
			// Small sampled helper textures are skipped to keep the log bounded; attachments are always listed.
			if (role == ROLE_SAMPLE && (t->width < 64 || t->height < 64))
				return;
			static std::mutex s_mutex0;
			static std::unordered_set<uint64_t> s_seen0;
			const uint64_t key = ((uint64_t)(uintptr_t)t << 2) | (uint64_t)role;
			std::lock_guard<std::mutex> lock(s_mutex0);
			if (s_seen0.size() >= 300 || !s_seen0.insert(key).second)
				return;
			sint32 effW = 0, effH = 0;
			t->GetEffectiveSize(effW, effH, 0);
			cemuLog_log(LogType::Force, "[RSUSE0] role={} phys={:08x} fmt={:04x} dep={} guest={}x{} eff={}x{} tm={} m={}",
				role == ROLE_COLOR ? "color" : (role == ROLE_DEPTH ? "depth" : "sample"),
				t->physAddress, (uint32)t->format, t->isDepth ? 1 : 0,
				t->width, t->height, effW, effH, (int)t->tileMode, t->mipLevels);
			return;
		}
		static std::mutex s_mutex;
		static std::unordered_set<uint64_t> s_seen;
		const uint64_t key = ((uint64_t)(uintptr_t)t << 2) | (uint64_t)role;
		std::lock_guard<std::mutex> lock(s_mutex);
		if (s_seen.size() >= 600 || !s_seen.insert(key).second)
			return;
		sint32 effW = 0, effH = 0;
		t->GetEffectiveSize(effW, effH, 0);
		cemuLog_log(LogType::Force, "[RSUSE] role={} phys={:08x} fmt={:04x} dep={} guest={}x{} eff={}x{} tm={} m={}",
			role == ROLE_COLOR ? "color" : (role == ROLE_DEPTH ? "depth" : "sample"),
			t->physAddress, (uint32)t->format, t->isDepth ? 1 : 0,
			t->width, t->height, effW, effH, (int)t->tileMode, t->mipLevels);
	}
}
