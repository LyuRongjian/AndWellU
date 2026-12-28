#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteDraw.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/LatteSurfaceCopy.h"
#include <sys/system_properties.h>

#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h" // OE365: 拷贝归因计数

/* Surface copies are tricky to handle because we simulate unified memory on top of two separate memory systems: RAM and VRAM
 * Cemu may only have texture data in either RAM or VRAM, or both. And doing transfers to or from CPU can quickly become prohibitively expensive
 * So we need to make best guesses on where the data needs to come from and where it needs to go
 * A complicating factor is that texture copies are more like memcpy, in the sense that they don't care about the actual underlying pixel format
 * For example a R32F texture can be copied as RGBA8. Similiarly, different tile modes can sometimes be identical under specific circumstances
 */

void gx2SurfaceCopySoftware(
	uint8* inputData, sint32 surfSrcHeight, sint32 srcPitch, sint32 srcDepth, uint32 srcSlice, uint32 srcSwizzle, uint32 srcHwTileMode,
	uint8* outputData, sint32 surfDstHeight, sint32 dstPitch, sint32 dstDepth, uint32 dstSlice, uint32 dstSwizzle, uint32 dstHwTileMode,
	uint32 copyWidth, uint32 copyHeight, uint32 copyBpp);

void LatteSurfaceCopy_CopyInRAM(const LatteSurfaceCopyParam& src, const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect)
{
	Latte::E_HWFMT dstHwFormat = Latte::GetHWFormat(dst.surfaceFormat);

	sint32 copyWidth = rect.width;
	sint32 copyHeight = rect.height;
	if (Latte::IsCompressedFormat(dstHwFormat))
	{
		copyWidth = (copyWidth + 3) / 4;
		copyHeight = (copyHeight + 3) / 4;
	}
	uint32 dstBpp = Latte::GetFormatBits(dstHwFormat);

	gx2SurfaceCopySoftware((uint8*)MEMPTR<void>(src.physDataAddr).GetPtr(), src.heightInTexels, src.pitch, 1, src.sliceIndex, src.swizzle, (uint32)src.tilemode,
		(uint8*)MEMPTR<void>(dst.physDataAddr).GetPtr(), dst.heightInTexels, dst.pitch, 1, dst.sliceIndex, dst.swizzle, (uint32)dst.tilemode,
		copyWidth, copyHeight, dstBpp);
}

bool LatteSurfaceCopy_copySurfaceNew(const LatteSurfaceCopyParam& src, const LatteSurfaceCopyParam& dst, const LatteSurfaceCopyRect& rect)
{
	static std::atomic<uint32> s_surfaceCopyLog{0};
	const uint32 surfaceCopyIndex = s_surfaceCopyLog.fetch_add(1);
	const bool logSurfaceCopy = surfaceCopyIndex < 60 || (surfaceCopyIndex % 100) == 0;
	if (logSurfaceCopy)
	{
		cemuLog_log(LogType::Force, "SurfaceCopy#{} src={:08x} fmt={:04x} {}x{} pitch={} slice={} dim={} tile={} -> dst={:08x} fmt={:04x} {}x{} pitch={} slice={} dim={} tile={} rect={}x{}+{},{}",
			surfaceCopyIndex, src.physDataAddr, (uint32)src.surfaceFormat, rect.width, rect.height, src.pitch, src.sliceIndex, (uint32)src.dim, (uint32)src.tilemode,
			dst.physDataAddr, (uint32)dst.surfaceFormat, rect.width, rect.height, dst.pitch, dst.sliceIndex, (uint32)dst.dim, (uint32)dst.tilemode,
			rect.width, rect.height, rect.x, rect.y);
	}

	cemu_assert_debug(rect.x == 0 && rect.y == 0); // origin offset not yet supported

	cemu_assert_debug((rect.x + rect.width) <= dst.pitch * (Latte::IsCompressedFormat(dst.surfaceFormat)?4:1));
	cemu_assert_debug((rect.x + rect.width) <= src.pitch * (Latte::IsCompressedFormat(src.surfaceFormat)?4:1));

	// Lego games use GX2CopySurface for memcpy-style transfers in the graphics queue. Transferring not only texture data, but also vertex and index data this way
	// here we try to detect raw transfers as a special case and force a RAM copy. Check every parameter to avoid catching regular texture transfers, although a small risk still exists since we can't really distinguish these from actual textures
	// this is not a great solution, but unless we have a more generic approach it will suffice (maybe use invalidation flags as a clue?)
	const bool isRawMemoryCopy =
		rect.x == 0 && rect.y == 0 && rect.width == 64 &&
		rect.height >= 32 && rect.height <= 1024 && (rect.height & (rect.height - 1)) == 0 && // height controls the transfer size
		src.surfaceFormat == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM && dst.surfaceFormat == src.surfaceFormat &&
		src.pitch == 64 && dst.pitch == 64 && src.heightInTexels == rect.height && dst.heightInTexels == rect.height &&
		src.tilemode == Latte::E_GX2TILEMODE::TM_2D_TILED_THIN1 && dst.tilemode == src.tilemode &&
		src.dim == Latte::E_DIM::DIM_2D && dst.dim == Latte::E_DIM::DIM_2D &&
		src.sliceIndex == 0 && dst.sliceIndex == 0 && src.aa == 0 && dst.aa == 0 &&
		src.swizzle == 0x000D0000 && dst.swizzle == src.swizzle &&
		(src.physDataAddr & 0x7FF) == 0 && (dst.physDataAddr & 0x7FF) == 0;
	if (isRawMemoryCopy)
	{
		LatteSurfaceCopy_CopyInRAM(src, dst, rect);
		return true;
	}

	if (src.tilemode == Latte::E_GX2TILEMODE::TM_LINEAR_SPECIAL)
	{
		// todo - it's technically possible for a matching linear texture to be in the texture cache already
		LatteSurfaceCopy_CopyInRAM(src, dst, rect);
		return true;
	}

	// look up source texture
	// todo - for non-zero slices heightInTexels matters (used to calculate the slice size). We should take this into account during lookup
	LatteTexture* sourceTexture = nullptr;
	LatteTextureView* sourceView = LatteTC_GetTextureSliceViewOrTryCreate(src.physDataAddr, MPTR_NULL, src.surfaceFormat, Latte::MakeHWTileMode(src.tilemode), rect.x + rect.width, rect.y + rect.height, 1, src.pitch, src.swizzle, src.sliceIndex, 0);
	if (sourceView == nullptr)
	{
		// source texture doesn't exist (yet) in texture cache
		// operate on RAM instead
		if (logSurfaceCopy)
			cemuLog_log(LogType::Force, "SurfaceCopy#{} -> RAM fallback (source texture not cached)", surfaceCopyIndex);
		LatteSurfaceCopy_CopyInRAM(src, dst, rect);
		return true;
	}
	LatteTexture_UpdateDataToLatest(sourceView->baseTexture);
	sourceTexture = sourceView->baseTexture;
	if (sourceTexture->reloadFromDynamicTextures)
	{
		LatteTexture_UpdateCacheFromDynamicTextures(sourceTexture);
		sourceTexture->reloadFromDynamicTextures = false;
	}
	// special case: RAM copy from cached texture to linear special format
	if (dst.tilemode == Latte::E_GX2TILEMODE::TM_LINEAR_SPECIAL)
	{
		cemu_assert_debug(rect.x == 0 && rect.y == 0);
		if (!LatteTextureReadback_ReadbackToLinearBlocking(sourceView, MEMPTR<uint8>(dst.physDataAddr).GetPtr(), rect.width, rect.height, dst.pitch))
		{
			static std::atomic<uint32> s_wyLinearReadbackFailLog{ 0 };
			const uint32 n = s_wyLinearReadbackFailLog.fetch_add(1, std::memory_order_relaxed);
			if (logSurfaceCopy || n < 8 || (n % 500) == 0)
				cemuLog_log(LogType::Force, "SurfaceCopy#{} -> linear readback unsupported/failed (src={:08x} fmt={:04x} {}x{} scaled={})",
					surfaceCopyIndex, src.physDataAddr, (uint32)src.surfaceFormat, rect.width, rect.height,
					(int)sourceTexture->overwriteInfo.hasResolutionOverwrite);
			return false;
		}
		return true;
	}
	// look up destination texture
	LatteTexture* destinationTexture = nullptr;
	LatteTextureView* destinationView = LatteTextureViewLookupCache::lookupSliceMinSize(dst.physDataAddr, rect.x + rect.width, rect.y + rect.height, dst.pitch, 0, dst.sliceIndex, dst.surfaceFormat);
	// todo - Instead of lookupSliceMinSize lookup the base texture by data range instead and return mip/slice index
	if (destinationView)
		destinationTexture = destinationView->baseTexture;
	// create destination texture if it doesnt exist
	if (!destinationTexture)
	{
		uint32 dstSurfaceWidth = dst.pitch;
		uint32 dstSurfaceHeight = dst.heightInTexels;
		if (Latte::IsCompressedFormat(dst.surfaceFormat))
		{
			dstSurfaceWidth *= 4;
			dstSurfaceHeight *= 4;
		}
		auto dimBase = dst.dim;
		if (dst.dim == Latte::E_DIM::DIM_CUBEMAP)
			dimBase = dst.sliceIndex > 0 ? Latte::E_DIM::DIM_2D_ARRAY : Latte::E_DIM::DIM_2D; // cubemaps need to have a depth that is a multiple of 6, so instead we create the target as 2D/2D_ARRAY
		destinationView = LatteTexture_CreateMapping(dst.physDataAddr, MPTR_NULL, dstSurfaceWidth, dstSurfaceHeight, dst.sliceIndex + 1, dst.pitch, Latte::MakeHWTileMode(dst.tilemode), dst.swizzle, 0, 1, dst.sliceIndex, 1, dst.surfaceFormat, dimBase, Latte::IsMSAA(dst.dim) ? Latte::E_DIM::DIM_2D_MSAA : Latte::E_DIM::DIM_2D, false);
		destinationTexture = destinationView->baseTexture;
	}
	// copy texture
	if (sourceTexture && destinationTexture)
	{
		// mark source and destination texture as still in use
		LatteTC_MarkTextureStillInUse(destinationTexture);
		LatteTC_MarkTextureStillInUse(sourceTexture);
		sint32 realSrcSlice = src.sliceIndex;
		if (LatteTexture_doesEffectiveRescaleRatioMatch(sourceTexture, sourceView->firstMip, destinationTexture, destinationView->firstMip))
		{
			cemu_assert_debug(rect.x == 0 && rect.y == 0);
			sint32 copyWidth = rect.width;
			sint32 copyHeight = rect.height;
			sint32 effectiveCopyWidth = copyWidth;
			sint32 effectiveCopyHeight = copyHeight;
			LatteTexture_scaleToEffectiveSize(sourceTexture, &effectiveCopyWidth, &effectiveCopyHeight, 0);
			// copy slice
			if (logSurfaceCopy)
				cemuLog_log(LogType::Force, "SurfaceCopy#{} -> GPU copy srcPhys={:08x} dstPhys={:08x} formatConv={}", surfaceCopyIndex, sourceTexture->physAddress, destinationTexture->physAddress, sourceView->baseTexture->isDepth != destinationView->baseTexture->isDepth ? 1 : 0);
			if (sourceView->baseTexture->isDepth != destinationView->baseTexture->isDepth)
			{
#ifdef __ANDROID__
				static const bool s_wyCopyDiag3 = []() {
					char l_cp[PROP_VALUE_MAX] = { 0 };
					return __system_property_get("debug.andwellu.copylog", l_cp) > 0 && l_cp[0] == '1';
				}();
				if (s_wyCopyDiag3)
				{
					static std::atomic<uint32> s_wyScsLog{0};
					const uint32 l_n3 = s_wyScsLog.fetch_add(1);
					if (l_n3 < 24)
						cemuLog_log(LogType::Force, "OE376c origin=SurfCopy n={} f={} src={:p} dep={} dst={:p} dep={} sp={:08x} dp={:08x} wh={}x{}",
							l_n3, LatteGPUState.frameCounter, (void*)sourceTexture, (int)sourceTexture->isDepth, (void*)destinationTexture, (int)destinationTexture->isDepth,
							sourceTexture->physAddress, destinationTexture->physAddress, copyWidth, copyHeight);
				}
#endif
				WyPerf_AccountSurfaceCopy(sourceView->baseTexture->isDepth ? 1 : 2, (uint32)effectiveCopyWidth, (uint32)effectiveCopyHeight); // OE365
				g_renderer->surfaceCopy_copySurfaceWithFormatConversion(sourceTexture, sourceView->firstMip, sourceView->firstSlice, destinationTexture, destinationView->firstMip, destinationView->firstSlice, copyWidth, copyHeight);
			}
			else
			{
				WyPerf_AccountSurfaceCopy(0, (uint32)effectiveCopyWidth, (uint32)effectiveCopyHeight); // OE365
				g_renderer->texture_copyImageSubData(sourceTexture, sourceView->firstMip, 0, 0, realSrcSlice, destinationTexture, destinationView->firstMip, 0, 0, destinationView->firstSlice, effectiveCopyWidth, effectiveCopyHeight, 1);
			}
			const uint64 eventCounter = LatteTexture_getNextUpdateEventCounter();
			LatteTexture_MarkDynamicTextureAsChanged(destinationTexture->baseView, destinationView->firstSlice, destinationView->firstMip, eventCounter);
			LatteTC_ResetTextureChangeTracker(destinationTexture);
			// flag texture as updated
			destinationTexture->lastUpdateEventCounter = LatteTexture_getNextUpdateEventCounter();
			LatteTC_FlagSliceAsGPUUpdated(destinationTexture, destinationView->firstSlice, destinationView->firstMip);
		}
		else
			{
				debug_printf("gx2CP_itHLECopySurface(): Copy texture with non-matching effective size\n");
				// The copy was not issued; do not mark the destination as GPU-updated with valid content.
				return false;
			}
		}
		else
		{
			debug_printf("Source or destination texture does not exist\n");
			return false;
		}
	// if the texture is updated from a tiled to a linear format it's a strong indicator for CPU reads
	// in which case we should sync the texture back to CPU RAM
	// we have to be conservative here because readback is expensive
	const bool sourceIsLinear = sourceTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED || sourceTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL;
	const bool destinationIsLinear = destinationTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED || destinationTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL;
	bool shouldReadback = !sourceIsLinear && destinationIsLinear;
	// special case for Bayonetta 2 (note: Art Academy also triggers this, but likely doesn't actually need readback)
	if (destinationTexture->width == 8 && destinationTexture->height == 8 && destinationTexture->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1)
	{
		shouldReadback = true;
	}
	if (shouldReadback)
	{
		LatteTextureReadback_Initate(destinationView, 1); // OE360: origin 1 = surfaceCopy
	}
	return true;
}
