#pragma once

#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace WyBcGpu
{
	inline bool IsEnabled()
	{
#if defined(__ANDROID__)
		static const bool s_enabled = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.bcgpu", p) > 0 && p[0] == '0')
				return false;
			return true; // §93: default ON (opt-out via debug.andwellu.bcgpu=0); bit-exact, cuts wEnt/post spikes by 30-52%
		}();
		return s_enabled;
#else
		return false;
#endif
	}

	inline bool IsVerifyEnabled()
	{
#if defined(__ANDROID__)
		static const bool s_verify = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.bcgpu_verify", p) > 0 && p[0] == '1';
		}();
		return s_verify;
#else
		return false;
#endif
	}

	inline bool IsBc1Format(Latte::E_GX2SURFFMT fmt)
	{
		return fmt == Latte::E_GX2SURFFMT::BC1_UNORM || fmt == Latte::E_GX2SURFFMT::BC1_SRGB;
	}

	inline bool IsBc3Format(Latte::E_GX2SURFFMT fmt)
	{
		return fmt == Latte::E_GX2SURFFMT::BC3_UNORM || fmt == Latte::E_GX2SURFFMT::BC3_SRGB;
	}

	inline bool IsSupportedFormat(Latte::E_GX2SURFFMT fmt)
	{
		return IsBc1Format(fmt) || IsBc3Format(fmt);
	}

	inline uint64_t EstimateDecodedBytes(uint32_t w, uint32_t h, uint32_t d, uint32_t mips)
	{
		const uint64_t basePx = (uint64_t)std::max(1u, w) * (uint64_t)std::max(1u, h) * (uint64_t)std::max(1u, d);
		const uint64_t mipFactor = (mips > 1u) ? 4ull : 3ull;
		return (basePx * 4ull * mipFactor) / 3ull;
	}

	inline uint64_t MinDecodedBytes()
	{
#if defined(__ANDROID__)
		static const uint64_t s_minBytes = []() -> uint64_t {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.bcgpuminkb", p) > 0)
			{
				const int kb = atoi(p);
				if (kb >= 0)
					return (uint64_t)kb * 1024ull;
			}
			return 256ull * 1024ull; // 256 KB decoded RGBA8 default (sweet spot vs 1024/64 KB)
		}();
		return s_minBytes;
#else
		return 256ull * 1024ull;
#endif
	}

	inline bool IsSupportedDim(Latte::E_DIM dim)
	{
		return dim == Latte::E_DIM::DIM_2D ||
			dim == Latte::E_DIM::DIM_2D_ARRAY ||
			dim == Latte::E_DIM::DIM_CUBEMAP;
	}

	inline bool IsEligibleTexture(Latte::E_DIM dim, Latte::E_GX2SURFFMT fmt, uint32_t w, uint32_t h, uint32_t d, uint32_t mips, bool isDepth, bool isAltFmt)
	{
		if (isDepth || !isAltFmt)
			return false;
		if (!IsSupportedDim(dim) || !IsSupportedFormat(fmt))
			return false;
		return EstimateDecodedBytes(w, h, d, mips) >= MinDecodedBytes();
	}
}
