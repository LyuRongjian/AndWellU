#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"

#include "CafeSystem.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"

#include "Cafe/GraphicPack/GraphicPack2.h"

#include <mutex>
#include <unordered_map>
#include <cstring>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#include "Cafe/HW/Latte/Core/WyRenderScaleDiag.h"
#endif


#ifdef __ANDROID__
// Render-scale A0 diagnostic (opt-in debug.andwellu.rsstat=1, default OFF).
// Records every unique scaled/filtered texture bucket at creation.
// debug.andwellu.rsfilter: 0=all (default), 1=only 1280x720, 2=exclude R8G8B8A8 formats,
// 3=only 1280x720 R11G11B10F/D32F, 4=negative control exclude all depth,
// 5=B1 diagnostic: exclude depth targets smaller than 1280x720 (shadow cascades), keep full-screen depth.
// 6=T2 diagnostic: leave 64x64 cubemap/probe targets unscaled so paired MEM2 color (unscaled) + MEM1 depth stay consistent.
static int WyRs_FilterMode()
{
	static const int s_mode = []() -> int {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.rsfilter", p) <= 0 || p[0] == '\0')
			return 0;
		const int v = atoi(p);
		return (v >= 0 && v <= 6) ? v : 0;
	}();
	return s_mode;
}

// debug.andwellu.rsmem2full=1 diagnostic: also permit scaling full-screen (>=1280x720) 2D textures outside MEM1.
static bool WyRs_Mem2Full()
{
	static const bool s_en = []() -> bool {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.rsmem2full", p) > 0 && p[0] == '1';
	}();
	return s_en;
}

// debug.andwellu.rsmem2rt: default ON (opt-out via =0). Permits scaling full-screen (>=1280x720)
// MEM2 textures ONLY when created as an FBO color attachment (excludes CPU-uploaded sampled textures).
static bool WyRs_Mem2Rt()
{
	static const bool s_en = []() -> bool {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.rsmem2rt", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	return s_en;
}

static void WyRs_StatLog(const char* outcome, uint32_t physAddress, uint32_t format, bool isDepth,
	uint32_t width, uint32_t height, uint32_t newW, uint32_t newH, uint32_t tileMode, uint32_t mipLevels)
{
	if (!WyRsDiag::StatEnabled())
		return;
	uint32_t outCode = 0;
	if (strcmp(outcome, "filtered") == 0) outCode = 1;
	else if (strcmp(outcome, "skip_mip") == 0) outCode = 2;
	const uint64_t key = ((uint64_t)(uint16_t)format << 48) | ((uint64_t)(isDepth ? 1 : 0) << 47) |
		((uint64_t)(uint16_t)width << 31) | ((uint64_t)(uint16_t)height << 15) |
		((uint64_t)(outCode & 0xF) << 11) | ((uint64_t)(tileMode & 0xF) << 7) | ((uint64_t)(mipLevels & 0x1F));
	static std::mutex s_mutex;
	static std::unordered_map<uint64_t, uint32_t> s_counts;
	std::lock_guard<std::mutex> lock(s_mutex);
	auto it = s_counts.find(key);
	if (it == s_counts.end())
	{
		if (s_counts.size() >= 400)
			return;
		s_counts.emplace(key, 1);
		cemuLog_log(LogType::Force, "[RSSTAT] outcome={} phys={:08x} fmt={:04x} dep={} {}x{} -> {}x{} tm={} m={}",
			outcome, physAddress, format, isDepth ? 1 : 0, width, height, newW, newH, tileMode, mipLevels);
	}
	else
	{
		it->second++;
	}
}
#endif

struct TexMemOccupancyEntry
{
	uint32 addrStart;
	uint32 addrEnd;
	LatteTextureSliceMipInfo* sliceMipInfo;
};

#define TEX_OCCUPANCY_BUCKET_COUNT		(0x800) // each bucket covers a range of 2MB
#define TEX_OCCUPANCY_BUCKET_SIZE		(0x100000000/TEX_OCCUPANCY_BUCKET_COUNT)

#define loopItrMemOccupancyBuckets(__startAddr, __endAddr)		for(sint32 startBucketIndex = ((__startAddr)/TEX_OCCUPANCY_BUCKET_SIZE), bucketIndex=startBucketIndex; bucketIndex<=((__endAddr-1)/TEX_OCCUPANCY_BUCKET_SIZE); bucketIndex++)

std::vector<TexMemOccupancyEntry> list_texMemOccupancyBucket[TEX_OCCUPANCY_BUCKET_COUNT];

std::atomic_bool s_refreshTextureQueryList;
std::vector<LatteTextureInformation> s_cacheInfoList;

// AndWellU fix15h: provenance flag/counters for content not backed by the texture's own guest RAM.
// The flag is monotonic during the first validation round (see .diag/fix15h_cross_*.md).
static std::atomic<uint64> s_wyForeignMarkCounts[WY_FOREIGN_SRC_COUNT];

void LatteTexture_WyMarkContentNotFromOwnRam(LatteTexture* texture, uint32 source)
{
	if (source < WY_FOREIGN_SRC_COUNT)
		s_wyForeignMarkCounts[source].fetch_add(1, std::memory_order_relaxed);
	if (texture)
		texture->wyContentNotFromOwnRam = true;
}

uint64 LatteTexture_WyGetForeignMarkCount(uint32 source)
{
	if (source >= WY_FOREIGN_SRC_COUNT)
		return 0;
	return s_wyForeignMarkCounts[source].load(std::memory_order_relaxed);
}

std::vector<LatteTextureInformation> LatteTexture_QueryCacheInfo()
{
	// raise request flag to refresh cache
	s_refreshTextureQueryList.store(true);
	// wait until cleared or until timeout occurred
	auto begin = std::chrono::high_resolution_clock::now();
	while (true)
	{
		if (!s_refreshTextureQueryList)
			break;
		auto dur = std::chrono::high_resolution_clock::now() - begin;
		auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(dur).count();
		if (ms >= 1000) // dont stall more than one second
			return std::vector<LatteTextureInformation>();
	}
	return s_cacheInfoList;
}

void LatteTexture_RefreshInfoCache()
{
	if (!s_refreshTextureQueryList)
		return;
	std::vector<LatteTextureInformation> infoCache;
	std::set<LatteTexture*> visitedTextures;

	std::unordered_set<LatteTextureView*> allViews = LatteTextureViewLookupCache::GetAllViews();
	for (auto& it : allViews)
	{
		LatteTexture* baseTexture = it->baseTexture;
		if(visitedTextures.find(baseTexture) != visitedTextures.end())
			continue;
		visitedTextures.emplace(baseTexture);
		// add cache info
		auto& entry = infoCache.emplace_back();
		entry.physAddress = baseTexture->physAddress;
		entry.physMipAddress = baseTexture->physMipAddress;
		entry.width = baseTexture->width;
		entry.height = baseTexture->height;
		entry.depth = baseTexture->depth;
		entry.pitch = baseTexture->pitch;
		entry.mipLevels = baseTexture->mipLevels;
		entry.format = baseTexture->format;
		entry.isDepth = baseTexture->isDepth;
		entry.dim = baseTexture->dim;
		entry.tileMode = baseTexture->tileMode;
		entry.lastAccessTick = baseTexture->lastAccessTick;
		entry.lastAccessFrameCount = baseTexture->lastAccessFrameCount;
		entry.isUpdatedOnGPU = baseTexture->isUpdatedOnGPU;
		// overwrite info
		entry.overwriteInfo.hasResolutionOverwrite = baseTexture->overwriteInfo.hasResolutionOverwrite;
		entry.overwriteInfo.width = baseTexture->overwriteInfo.width;
		entry.overwriteInfo.height = baseTexture->overwriteInfo.height;
		entry.overwriteInfo.depth = baseTexture->overwriteInfo.depth;
		// count number of alternative views
		entry.alternativeViewCount = 0;
		// views
		for (auto& viewItr : baseTexture->views)
		{
			if(viewItr == baseTexture->baseView)
				continue;
			auto& viewEntry = entry.views.emplace_back();
			viewEntry.physAddress = viewItr->baseTexture->physAddress;
			viewEntry.physMipAddress = viewItr->baseTexture->physMipAddress;
			viewEntry.width = viewItr->baseTexture->width;
			viewEntry.height = viewItr->baseTexture->height;
			viewEntry.pitch = viewItr->baseTexture->pitch;
			viewEntry.firstMip = viewItr->firstMip;
			viewEntry.numMip = viewItr->numMip;
			viewEntry.firstSlice = viewItr->firstSlice;
			viewEntry.numSlice = viewItr->numSlice;
			viewEntry.format = viewItr->format;
			viewEntry.dim = viewItr->dim;
		}
	}
	std::swap(s_cacheInfoList, infoCache);
	s_refreshTextureQueryList.store(false);
}

void LatteTexture_AddTexMemOccupancyInterval(LatteTextureSliceMipInfo* sliceMipInfo)
{
	TexMemOccupancyEntry entry;
	entry.addrStart = sliceMipInfo->addrStart;
	entry.addrEnd = sliceMipInfo->addrEnd;
	entry.sliceMipInfo = sliceMipInfo;
	loopItrMemOccupancyBuckets(entry.addrStart, entry.addrEnd)
		list_texMemOccupancyBucket[bucketIndex].push_back(entry);
}

void LatteTexture_RegisterTextureMemoryOccupancy(LatteTexture* texture)
{
	sint32 mipLevels = texture->mipLevels;
	sint32 sliceCount = texture->depth;
	for (sint32 mipIndex = 0; mipIndex < mipLevels; mipIndex++)
	{
		sint32 mipSliceCount;
		if (texture->Is3DTexture())
			mipSliceCount = std::max(1, sliceCount >> mipIndex);
		else
			mipSliceCount = sliceCount;
		for (sint32 sliceIndex = 0; sliceIndex < mipSliceCount; sliceIndex++)
		{
			LatteTextureSliceMipInfo* sliceMipInfo = texture->sliceMipInfo + texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			LatteTexture_AddTexMemOccupancyInterval(sliceMipInfo);
		}
	}
}

void LatteTexture_RemoveTexMemOccupancyInterval(LatteTexture* texture, LatteTextureSliceMipInfo* sliceMipInfo)
{
	loopItrMemOccupancyBuckets(sliceMipInfo->addrStart, sliceMipInfo->addrEnd)
	{
		for (sint32 i = 0; i < list_texMemOccupancyBucket[bucketIndex].size(); i++)
		{
			if (list_texMemOccupancyBucket[bucketIndex][i].sliceMipInfo->texture == texture)
			{
				list_texMemOccupancyBucket[bucketIndex].erase(list_texMemOccupancyBucket[bucketIndex].begin() + i);
				i--;
				continue;
			}
		}
	}
}

void LatteTexture_UnregisterTextureMemoryOccupancy(LatteTexture* texture)
{
	sint32 mipLevels = texture->mipLevels;
	sint32 sliceCount = texture->depth;
	for (sint32 mipIndex = 0; mipIndex < mipLevels; mipIndex++)
	{
		sint32 mipSliceCount;
		if (texture->Is3DTexture())
			mipSliceCount = std::max(1, sliceCount >> mipIndex);
		else
			mipSliceCount = sliceCount;
		for (sint32 sliceIndex = 0; sliceIndex < mipSliceCount; sliceIndex++)
		{
			LatteTextureSliceMipInfo* sliceMipInfo = texture->sliceMipInfo + texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			LatteTexture_RemoveTexMemOccupancyInterval(texture, sliceMipInfo);
		}
	}
}

void LatteTexture_Invalidate(uint32 physAddr, uint32 size)
{
	if (size == 0xFFFFFFFF)
		return; // full cache invalidation for all textures is too expensive, so for now lets ignore it. Most likely games don't use this anyway when they are modifying a single texture
	// G-2B Round 6: walk occupancy bucket directly without per-call heap vector allocation (~600 calls/frame).
	const uint32 invalidationVal = LatteGPUState.frameCounter - 1;
	loopItrMemOccupancyBuckets(physAddr, physAddr + 1)
	{
		const auto& bucket = list_texMemOccupancyBucket[bucketIndex];
		for (size_t i = 0; i < bucket.size(); i++)
		{
			if (bucket[i].addrStart == physAddr)
			{
				LatteTexture* tex = bucket[i].sliceMipInfo->texture;
				if (tex->physAddress == physAddr)
					tex->lastDataUpdateFrameCounter = invalidationVal;
			}
		}
	}
}

// calculate the actually accessed data range
// the resulting range is an estimate and may be smaller than the actual slice size (but not larger)
void LatteTexture_EstimateMipSliceAccessedDataRange(LatteTexture* texture, sint32 sliceIndex, sint32 mipIndex, LatteTextureSliceMipInfo* sliceMipInfo)
{
	uint32 estAddrStart;
	uint32 estAddrEnd;
	LatteTextureLoader_estimateAccessedDataRange(texture, sliceIndex, mipIndex, estAddrStart, estAddrEnd);

	cemu_assert_debug(estAddrStart >= sliceMipInfo->addrStart);
	cemu_assert_debug(estAddrEnd <= sliceMipInfo->addrEnd);
	cemu_assert_debug(estAddrStart <= estAddrEnd);

	sliceMipInfo->estDataAddrStart = estAddrStart;
	sliceMipInfo->estDataAddrEnd = estAddrEnd;
}

void LatteTexture_InitSliceAndMipInfo(LatteTexture* texture)
{
	cemu_assert_debug(texture->mipLevels > 0);
	cemu_assert_debug(texture->depth > 0);
	sint32 mipSliceCount = texture->GetSliceMipArraySize();
	texture->sliceMipInfo = new LatteTextureSliceMipInfo[mipSliceCount]();
	// todo - mipLevels can be greater than maximum possible mip count. How to handle this? Probably should differentiate between mipLevels and effective mip levels
	sint32 mipLevels = texture->mipLevels;
	sint32 sliceCount = texture->depth;

	for (sint32 mipIndex = 0; mipIndex < mipLevels; mipIndex++)
	{
		sint32 mipSliceCount;
		if (texture->Is3DTexture())
		{
			mipSliceCount = std::max(1, sliceCount >> mipIndex);
		}
		else
			mipSliceCount = sliceCount;
		for (sint32 sliceIndex = 0; sliceIndex < mipSliceCount; sliceIndex++)
		{
			uint32 calcSliceAddr;
			uint32 calcSliceSize;
			sint32 calcSubSliceIndex;
			LatteAddrLib::CalculateMipAndSliceAddr(texture->physAddress, texture->physMipAddress, texture->format, texture->width, texture->height, texture->depth, texture->dim, texture->tileMode, texture->swizzle, 0, mipIndex, sliceIndex, &calcSliceAddr, &calcSliceSize, &calcSubSliceIndex);
			LatteTextureSliceMipInfo* sliceMipInfo = texture->sliceMipInfo + texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			sliceMipInfo->addrStart = calcSliceAddr;
			sliceMipInfo->addrEnd = calcSliceAddr + calcSliceSize;
			sliceMipInfo->subIndex = calcSubSliceIndex;
			sliceMipInfo->dataChecksum = 0;
			sliceMipInfo->sliceIndex = sliceIndex;
			sliceMipInfo->mipIndex = mipIndex;
			sliceMipInfo->texture = texture;
			// get additional slice/mip info
			LatteAddrLib::AddrSurfaceInfo_OUT surfaceInfo;
			LatteAddrLib::GX2CalculateSurfaceInfo(texture->format, texture->width, texture->height, texture->depth, texture->dim, Latte::MakeGX2TileMode(texture->tileMode), 0, mipIndex, &surfaceInfo);
			sliceMipInfo->tileMode = surfaceInfo.hwTileMode;

			if (mipIndex == 0)
				sliceMipInfo->pitch = texture->pitch; // for the base level, use the pitch value configured in hardware
			else
				sliceMipInfo->pitch = surfaceInfo.pitch;
			LatteTexture_EstimateMipSliceAccessedDataRange(texture, sliceIndex, mipIndex, sliceMipInfo);
		}
	}
}

// if this function returns false, textures will not be synchronized even if their data overlaps
bool LatteTexture_IsFormatViewCompatible(Latte::E_GX2SURFFMT formatA, Latte::E_GX2SURFFMT formatB)
{
	if(formatA == formatB)
		return true; // if the format is identical then compatibility must be guaranteed (otherwise we can't create the necessary default view of a texture)

	// todo - find a better way to handle this
	for (sint32 swap = 0; swap < 2; swap++)
	{
		// other formats
		// seems like format 0x19 (RGB10_A2) has issues on OpenGL Intel and AMD when copying texture data
		Latte::E_HWFMT hwFormatA = Latte::GetHWFormat(formatA);
		Latte::E_HWFMT hwFormatB = Latte::GetHWFormat(formatB);
		if (hwFormatA == Latte::E_HWFMT::HWFMT_2_10_10_10 && formatB == Latte::E_GX2SURFFMT::R11_G11_B10_FLOAT)
			return false;
		if (formatA == Latte::E_GX2SURFFMT::R11_G11_B10_FLOAT && hwFormatB == Latte::E_HWFMT::HWFMT_2_10_10_10)
			return false;

		if (hwFormatA == Latte::E_HWFMT::HWFMT_2_10_10_10 && formatB == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM)
			return false;
		if (formatA == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM && hwFormatB == Latte::E_HWFMT::HWFMT_2_10_10_10)
			return false;

		// format A1B5G5R5 views are not compatible with other 16-bit formats in OpenGL
		if (formatA == Latte::E_GX2SURFFMT::A1_B5_G5_R5_UNORM || formatB == Latte::E_GX2SURFFMT::A1_B5_G5_R5_UNORM)
			return false;
		// used in N64 VC (E.g. Super Mario 64)

		// used in Smash
		if (formatA == Latte::E_GX2SURFFMT::D24_S8_UNORM && formatB == Latte::E_GX2SURFFMT::R10_G10_B10_A2_SNORM)
			return false;
		if (formatA == Latte::E_GX2SURFFMT::R32_FLOAT && formatB == Latte::E_GX2SURFFMT::R10_G10_B10_A2_SNORM)
			return false;

		// loop again with swapped vars
		Latte::E_GX2SURFFMT temp = formatA;
		formatA = formatB;
		formatB = temp;
	}
	return true;
}

bool LatteTexture_IsTexelSizeCompatibleFormat(Latte::E_GX2SURFFMT formatA, Latte::E_GX2SURFFMT formatB)
{
	// handle some special cases where formats are incompatible regardless of equal bpp
	if (formatA == Latte::E_GX2SURFFMT::D24_S8_UNORM && formatB == Latte::E_GX2SURFFMT::D32_FLOAT)
		return false;
	if (Latte::IsCompressedFormat(formatA) && Latte::IsCompressedFormat(formatB))
	{
		if (Latte::GetHWFormat(formatA) != Latte::GetHWFormat(formatB))
			return false; // compressed formats with different encodings are considered incompatible
	}
	return Latte::GetFormatBits((Latte::E_GX2SURFFMT)formatA) == Latte::GetFormatBits((Latte::E_GX2SURFFMT)formatB);
}

void LatteTexture_copyData(LatteTexture* srcTexture, LatteTexture* dstTexture, sint32 mipCount, sint32 sliceCount)
{
	cemu_assert_debug(mipCount != 0);
	cemu_assert_debug(sliceCount != 0);
	sint32 effectiveCopyWidth = srcTexture->width;
	sint32 effectiveCopyHeight = srcTexture->height;
	if (LatteTexture_doesEffectiveRescaleRatioMatch(dstTexture, 0, srcTexture, 0))
	{
		// adjust copy size
		LatteTexture_scaleToEffectiveSize(dstTexture, &effectiveCopyWidth, &effectiveCopyHeight, 0);
	}
	else
	{
		sint32 effectiveWidth_dst, effectiveHeight_dst;
		srcTexture->GetEffectiveSize(effectiveWidth_dst, effectiveHeight_dst, 0);
		sint32 effectiveWidth_src, effectiveHeight_src;
		dstTexture->GetEffectiveSize(effectiveWidth_src, effectiveHeight_src, 0);

		debug_printf("texture_copyData(): Effective size mismatch\n");
		cemuLog_logDebug(LogType::Force, "texture_copyData(): Effective size mismatch (due to texture rule)");
		cemuLog_logDebug(LogType::Force, "Destination: origResolution {:04}x{:04} effectiveResolution {:04}x{:04} fmt {:04x} mipIndex {}", srcTexture->width, srcTexture->height, effectiveWidth_dst, effectiveHeight_dst, (uint32)dstTexture->format, 0);
		cemuLog_logDebug(LogType::Force, "Source:      origResolution {:04}x{:04} effectiveResolution {:04}x{:04} fmt {:04x} mipIndex {}", srcTexture->width, srcTexture->height, effectiveWidth_src, effectiveHeight_src, (uint32)srcTexture->format, 0);
		return;
	}
	for (sint32 mipIndex = 0; mipIndex < mipCount; mipIndex++)
	{
		sint32 sliceCopyWidth = std::max(effectiveCopyWidth >> mipIndex, 1);
		sint32 sliceCopyHeight = std::max(effectiveCopyHeight >> mipIndex, 1);
		g_renderer->texture_copyImageSubData(srcTexture, mipIndex, 0, 0, 0, dstTexture, mipIndex, 0, 0, 0, sliceCopyWidth, sliceCopyHeight, sliceCount);
		sint32 mipSliceCount = sliceCount;
		if (dstTexture->Is3DTexture())
			mipSliceCount >>= mipIndex;
		for (sint32 sliceIndex = 0; sliceIndex < mipSliceCount; sliceIndex++)
		{
			LatteTextureSliceMipInfo* srcTexSliceInfo = srcTexture->sliceMipInfo + srcTexture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			LatteTextureSliceMipInfo* dstTexSliceInfo = dstTexture->sliceMipInfo + dstTexture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			dstTexSliceInfo->lastDynamicUpdate = srcTexSliceInfo->lastDynamicUpdate;
		}
	}
}

template<bool bothMustMatch>
bool LatteTexture_DoesWidthHeightMatch(Latte::E_GX2SURFFMT format1, uint32 width1, uint32 height1, Latte::E_GX2SURFFMT format2, uint32 width2, uint32 height2)
{
	if (Latte::IsCompressedFormat(format1))
	{
		width1 <<= 2;
		height1 <<= 2;
	}
	if (Latte::IsCompressedFormat(format2))
	{
		width2 <<= 2;
		height2 <<= 2;
	}
	if constexpr(bothMustMatch)
		return width1 == width2 && height1 == height2;
	else
		return width1 == width2 || height1 == height2;
}

void LatteTexture_CopySlice(LatteTexture* srcTexture, sint32 srcSlice, sint32 srcMip, LatteTexture* dstTexture, sint32 dstSlice, sint32 dstMip, sint32 srcX, sint32 srcY, sint32 dstX, sint32 dstY, sint32 width, sint32 height)
{
	// OE370/OE372: D16->R16 同址高频拷贝诊断（debug.andwellu.copylog=1，需重启；默认零开销）
#ifdef __ANDROID__
	static const bool s_wyCopyDiag = []() {
		char l_cp[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.copylog", l_cp) > 0 && l_cp[0] == '1';
	}();
	if (s_wyCopyDiag && srcTexture->isDepth && !dstTexture->isDepth && srcTexture->format == dstTexture->format && width >= 640 && height >= 360)
	{
		{
			static std::atomic<uint32> s_wyDupLog{0};
			if (s_wyDupLog.fetch_add(1) < 160)
			{
				const LatteTextureSliceMipInfo* l_srcI = srcTexture->GetSliceMipArrayEntry(srcSlice, srcMip);
				const LatteTextureSliceMipInfo* l_dstI = dstTexture->GetSliceMipArrayEntry(dstSlice, dstMip);
				cemuLog_log(LogType::Force, "OE370Dup#{} f={} srcObj={:p} dstObj={:p} src={:08x}({}x{} sl={} ml={} tm={}) dst={:08x}({}x{} sl={} ml={} tm={}) sldu={} dldu={} sUpd={} dUpd={} sGPU={} dGPU={} dReload={} dRTSw={} sAcc={} dAcc={} rel={}",
					(uint32)s_wyDupLog.load(), LatteGPUState.frameCounter,
					(void*)srcTexture, (void*)dstTexture,
					srcTexture->physAddress, srcTexture->width, srcTexture->height, srcTexture->depth, srcTexture->mipLevels, (int)srcTexture->tileMode,
					dstTexture->physAddress, dstTexture->width, dstTexture->height, dstTexture->depth, dstTexture->mipLevels, (int)dstTexture->tileMode,
					(unsigned long long)l_srcI->lastDynamicUpdate, (unsigned long long)l_dstI->lastDynamicUpdate,
					(unsigned long long)srcTexture->lastUpdateEventCounter, (unsigned long long)dstTexture->lastUpdateEventCounter,
					(int)srcTexture->isUpdatedOnGPU, (int)dstTexture->isUpdatedOnGPU, (int)dstTexture->reloadFromDynamicTextures,
					dstTexture->lastRenderTargetSwizzle, srcTexture->lastAccessFrameCount, dstTexture->lastAccessFrameCount,
					(uint32)srcTexture->list_compatibleRelations.size());
			}
		}
	}
#endif
	if (srcTexture->isDepth != dstTexture->isDepth)
	{
#ifdef __ANDROID__
		static const bool s_wyCopyDiag2 = []() {
			char l_cp[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.copylog", l_cp) > 0 && l_cp[0] == '1';
		}();
		if (s_wyCopyDiag2)
		{
			static std::atomic<uint32> s_wyTcsLog{0};
			const uint32 l_n2 = s_wyTcsLog.fetch_add(1);
			if (l_n2 < 24)
				cemuLog_log(LogType::Force, "OE376c origin=TexCopySlice n={} f={} src={:p} dep={} dst={:p} dep={} sp={:08x} dp={:08x} wh={}x{}",
					l_n2, LatteGPUState.frameCounter, (void*)srcTexture, (int)srcTexture->isDepth, (void*)dstTexture, (int)dstTexture->isDepth,
					srcTexture->physAddress, dstTexture->physAddress, width, height);
		}
#endif
		WyPerf_AccountSurfaceCopy(srcTexture->isDepth ? 1 : 2, (uint32)std::max(width, 0), (uint32)std::max(height, 0)); // OE365
		g_renderer->surfaceCopy_copySurfaceWithFormatConversion(srcTexture, srcMip, srcSlice, dstTexture, dstMip, dstSlice, width, height);
		return;
	}
	// rescale copy size (using source/dest mip levels so odd mip rounding stays in bounds)
	sint32 effectiveCopyWidth = width;
	sint32 effectiveCopyHeight = height;
	LatteTexture_scaleToEffectiveSize(srcTexture, &effectiveCopyWidth, &effectiveCopyHeight, srcMip);

	sint32 effectiveSrcX = srcX;
	sint32 effectiveSrcY = srcY;
	LatteTexture_scaleToEffectiveSize(srcTexture, &effectiveSrcX, &effectiveSrcY, srcMip);

	sint32 effectiveDstX = dstX;
	sint32 effectiveDstY = dstY;
	LatteTexture_scaleToEffectiveSize(dstTexture, &effectiveDstX, &effectiveDstY, dstMip);

	// check if rescale is compatible
	if (LatteTexture_doesEffectiveRescaleRatioMatch(dstTexture, dstMip, srcTexture, srcMip) == false)
	{
		sint32 effectiveWidth_src = srcTexture->overwriteInfo.hasResolutionOverwrite ? srcTexture->overwriteInfo.width : srcTexture->width;
		sint32 effectiveHeight_src = srcTexture->overwriteInfo.hasResolutionOverwrite ? srcTexture->overwriteInfo.height : srcTexture->height;
		sint32 effectiveWidth_dst = dstTexture->overwriteInfo.hasResolutionOverwrite ? dstTexture->overwriteInfo.width : dstTexture->width;
		sint32 effectiveHeight_dst = dstTexture->overwriteInfo.hasResolutionOverwrite ? dstTexture->overwriteInfo.height : dstTexture->height;
		if (cemuLog_isLoggingEnabled(LogType::TextureCache))
		{
			cemuLog_log(LogType::Force, "_copySlice(): Unable to sync textures with mismatching scale ratio (due to texture rule)");
			float ratioWidth_src = (float)effectiveWidth_src / (float)srcTexture->width;
			float ratioHeight_src = (float)effectiveHeight_src / (float)srcTexture->height;
			float ratioWidth_dst = (float)effectiveWidth_dst / (float)dstTexture->width;
			float ratioHeight_dst = (float)effectiveHeight_dst / (float)dstTexture->height;
			cemuLog_log(LogType::Force, "Destination: {:08x} origResolution {:4}/{:4} effectiveResolution {:4}/{:4} fmt {:04x} mipIndex {} ratioW/H: {:.4}/{:.4}", dstTexture->physAddress, dstTexture->width, dstTexture->height, effectiveWidth_dst, effectiveHeight_dst, (uint32)dstTexture->format, dstMip, ratioWidth_dst, ratioHeight_dst);
			cemuLog_log(LogType::Force, "Source:      {:08x} origResolution {:4}/{:4} effectiveResolution {:4}/{:4} fmt {:04x} mipIndex {} ratioW/H: {:.4}/{:.4}", srcTexture->physAddress, srcTexture->width, srcTexture->height, effectiveWidth_src, effectiveHeight_src, (uint32)srcTexture->format, srcMip, ratioWidth_src, ratioHeight_src);
		}
		//cemuLog_logDebug(LogType::Force, "If these textures are not meant to share data you can ignore this");
		return;
	}
	if (srcTexture->overwriteInfo.hasResolutionOverwrite || dstTexture->overwriteInfo.hasResolutionOverwrite)
	{
		sint32 srcEffW = 0, srcEffH = 0, dstEffW = 0, dstEffH = 0;
		srcTexture->GetEffectiveSize(srcEffW, srcEffH, srcMip);
		dstTexture->GetEffectiveSize(dstEffW, dstEffH, dstMip);
		effectiveSrcX = std::clamp(effectiveSrcX, 0, std::max(0, srcEffW - 1));
		effectiveSrcY = std::clamp(effectiveSrcY, 0, std::max(0, srcEffH - 1));
		effectiveDstX = std::clamp(effectiveDstX, 0, std::max(0, dstEffW - 1));
		effectiveDstY = std::clamp(effectiveDstY, 0, std::max(0, dstEffH - 1));
		const sint32 maxW = std::min(srcEffW - effectiveSrcX, dstEffW - effectiveDstX);
		const sint32 maxH = std::min(srcEffH - effectiveSrcY, dstEffH - effectiveDstY);
		if (maxW <= 0 || maxH <= 0)
			return;
		effectiveCopyWidth = std::min(effectiveCopyWidth, maxW);
		effectiveCopyHeight = std::min(effectiveCopyHeight, maxH);
		if (effectiveCopyWidth <= 0 || effectiveCopyHeight <= 0)
			return;
	}
	// todo - store 'lastUpdated' value per slice/mip and copy it's value when copying the slice data
	WyPerf_AccountSurfaceCopy(0, (uint32)std::max(effectiveCopyWidth, 0), (uint32)std::max(effectiveCopyHeight, 0)); // OE365
	g_renderer->texture_copyImageSubData(srcTexture, srcMip, effectiveSrcX, effectiveSrcY, srcSlice, dstTexture, dstMip, effectiveDstX, effectiveDstY, dstSlice, effectiveCopyWidth, effectiveCopyHeight, 1);
}

bool LatteTexture_GetSubtextureSliceAndMip(LatteTexture* baseTexture, LatteTexture* mipTexture, sint32* baseSliceIndex, sint32* baseMipIndex)
{
	LatteTextureSliceMipInfo* mipTextureSliceInfo = mipTexture->sliceMipInfo + mipTexture->GetSliceMipArrayIndex(0, 0);
	// todo - this can be optimized by first determining the mip level from pitch
	for (sint32 mipIndex = 0; mipIndex < baseTexture->mipLevels; mipIndex++)
	{
		sint32 sliceCount;
		if (baseTexture->Is3DTexture())
			sliceCount = std::max(baseTexture->depth >> mipIndex, 1);
		else
			sliceCount = baseTexture->depth;
		for (sint32 sliceIndex = 0; sliceIndex < sliceCount; sliceIndex++)
		{
			LatteTextureSliceMipInfo* sliceMipInfo = baseTexture->sliceMipInfo + baseTexture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			if (sliceMipInfo->addrStart == mipTextureSliceInfo->addrStart && sliceMipInfo->subIndex == mipTextureSliceInfo->subIndex)
			{
				*baseSliceIndex = sliceIndex;
				*baseMipIndex = mipIndex;
				return true;
			}
			// todo - support overlapping textures with a non-zero y-offset
		}
	}
	return false;
}

// if a texture shares memory with another texture then flag those textures as invalidated (on next use, synchronize data)
void LatteTexture_MarkDynamicTextureAsChanged(LatteTextureView* textureView, sint32 sliceIndex, sint32 mipIndex, uint64 eventCounter, uint8 wyKind)
{
	LatteTexture* baseTexture = textureView->baseTexture;
	LatteTexture_WyMarkContentNotFromOwnRam(baseTexture, WY_FOREIGN_SRC_DYN);
	baseTexture->lastWriteEventCounter = eventCounter;
	if (!baseTexture->isDepth || wyKind != 0)
		baseTexture->lastContentWriteEventCounter = eventCounter;
	// AndWellU: trace GPU writes to atlas surfaces
	if (baseTexture->physAddress == 0x144c2b00 || baseTexture->physAddress == 0x146c2c00 || baseTexture->physAddress == 0x1a24dc00)
	{
		static uint64 wyGwN = 0;
		if (wyGwN < 120)
		{
			wyGwN++;
			cemuLog_log(LogType::Force, "AndWellUGPUWrite: phys={:08x} obj={:p} {}x{} event={} f={}",
				baseTexture->physAddress, (void*)baseTexture, baseTexture->width, baseTexture->height, eventCounter, LatteGPUState.frameCounter);
		}
	}

	sint32 aSliceIndex = textureView->firstSlice + sliceIndex;
	sint32 aMipIndex = textureView->firstMip + mipIndex;
	LatteTextureSliceMipInfo* baseSliceMipInfo = baseTexture->sliceMipInfo + baseTexture->GetSliceMipArrayIndex(aSliceIndex, aMipIndex);
	baseSliceMipInfo->lastDynamicUpdate = eventCounter;
	// OE381m: attribute source-side updates between depth->color alias syncs (diagnostic only, no behavior change)
	if (baseTexture->isDepth && aSliceIndex == 0 && aMipIndex == 0 &&
		baseTexture->width == 640 && baseTexture->height == 368 &&
		Latte::GetHWFormat(baseTexture->format) == Latte::E_HWFMT::HWFMT_16)
	{
		if (wyKind > 3)
			wyKind = 3;
		baseTexture->wyAliasUpdEv[wyKind]++;
		baseTexture->wyAliasLastKind = wyKind;
	}

	LatteTexture_MarkConnectedTexturesForReloadFromDynamicTextures(textureView->baseTexture);
}

void LatteTexture_SyncSlice(LatteTexture* srcTexture, sint32 srcSliceIndex, sint32 srcMipIndex, LatteTexture* dstTexture, sint32 dstSliceIndex, sint32 dstMipIndex)
{
	LatteTexture_WyMarkContentNotFromOwnRam(dstTexture, WY_FOREIGN_SRC_RELATION);
	// AndWellU: trace atlas slice sync
	if (srcTexture->physAddress == 0x144c2b00 || srcTexture->physAddress == 0x146c2c00 || srcTexture->physAddress == 0x1a24dc00 ||
		dstTexture->physAddress == 0x144c2b00 || dstTexture->physAddress == 0x146c2c00 || dstTexture->physAddress == 0x1a24dc00)
	{
		static uint64 wySsN = 0;
		if (wySsN < 200)
		{
			wySsN++;
			cemuLog_log(LogType::Force, "AndWellUSyncSlice: {:08x}({:p} {}x{}) -> {:08x}({:p} {}x{})",
				srcTexture->physAddress, (void*)srcTexture, srcTexture->width, srcTexture->height,
				dstTexture->physAddress, (void*)dstTexture, dstTexture->width, dstTexture->height);
		}
	}
	sint32 srcWidth = srcTexture->width;
	sint32 srcHeight = srcTexture->height;
	sint32 dstWidth = dstTexture->width;
	sint32 dstHeight = dstTexture->height;

	if(srcTexture->overwriteInfo.hasFormatOverwrite != dstTexture->overwriteInfo.hasFormatOverwrite)
		return; // dont sync: format overwrite state needs to match. Not strictly necessary but it simplifies logic down the road
	else if(srcTexture->overwriteInfo.hasFormatOverwrite && srcTexture->overwriteInfo.format != dstTexture->overwriteInfo.format)
		return; // both are overwritten but with different formats

	if (srcMipIndex == 0 && dstMipIndex == 0 && (srcTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED || srcTexture->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1) && srcTexture->height > dstTexture->height && (srcTexture->height % dstTexture->height) == 0)
	{
		bool isMatch = srcTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED;
		if (srcTexture->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 && srcTexture->width == 32)
		{
			// special case for CoD BO2, where 1024x32 and 32x32x32 textures share memory
			isMatch = true;
		}

		if (isMatch && srcTexture->IsCompressedFormat() == false && dstTexture->IsCompressedFormat() == false)
		{
			sint32 virtualSlices = srcTexture->height / dstTexture->height;
			if (dstTexture->depth == virtualSlices)
			{
				// special case for Ninja Gaiden
				// it initializes a 24x24x24 texture array as a 24x576x1 2D texture (using tilemode 1)
				sint32 copyWidth = std::min(srcWidth, dstWidth);
				sint32 copyHeight = std::min(srcHeight, dstHeight);
				for (sint32 slice = 0; slice < virtualSlices; slice++)
					LatteTexture_CopySlice(srcTexture, srcSliceIndex, srcMipIndex, dstTexture, dstSliceIndex + slice, dstMipIndex, 0, slice * dstTexture->height, 0, 0, copyWidth, copyHeight);
			}
			return;
		}
	}

	bool srcIsCompressed = srcTexture->IsCompressedFormat();
	bool dstIsCompressed = dstTexture->IsCompressedFormat();

	if (srcIsCompressed != dstIsCompressed)
	{
		// convert into unit of source texture
		if (srcIsCompressed == false)
		{
			// destination compressed, source uncompressed (integer format)
			dstWidth >>= 2;
			dstHeight >>= 2;
		}
		else
		{
			// destination uncompressed (integer format), source compressed
			dstWidth <<= 2;
			dstHeight <<= 2;
		}
	}

	srcWidth = std::max(srcWidth >> srcMipIndex, 1);
	srcHeight = std::max(srcHeight >> srcMipIndex, 1);
	dstWidth = std::max(dstWidth >> dstMipIndex, 1);
	dstHeight = std::max(dstHeight >> dstMipIndex, 1);

	sint32 copyWidth = std::min(srcWidth, dstWidth);
	sint32 copyHeight = std::min(srcHeight, dstHeight);

	// OE381m: account source-side updates since the previous sync for the D16 640x368 -> R16 640x360 alias pair
	if (srcTexture->isDepth && !dstTexture->isDepth &&
		srcTexture->width == 640 && srcTexture->height == 368 &&
		dstTexture->width == 640 && dstTexture->height == 360 &&
		srcTexture->physAddress == dstTexture->physAddress &&
		srcSliceIndex == 0 && srcMipIndex == 0 && dstSliceIndex == 0 && dstMipIndex == 0)
	{
		const uint32 evRO = srcTexture->wyAliasUpdEv[0];
		const uint32 evWR = srcTexture->wyAliasUpdEv[1];
		const uint32 evOT = srcTexture->wyAliasUpdEv[2];
		const uint32 evUN = srcTexture->wyAliasUpdEv[3];
		const uint32 evTotal = evRO + evWR + evOT + evUN;
		performanceMonitor.wyAliasSyncN++;
		performanceMonitor.wyAliasEvReadOnly += evRO;
		performanceMonitor.wyAliasEvWrite += evWR;
		performanceMonitor.wyAliasEvOther += evOT;
		performanceMonitor.wyAliasEvUnknown += evUN;
		if (evTotal == 0)
			performanceMonitor.wyAliasBktNone++;
		else if (evOT != 0 || evUN != 0)
			performanceMonitor.wyAliasBktOther++;
		else if (evWR != 0)
			performanceMonitor.wyAliasBktWrite++;
		else
			performanceMonitor.wyAliasBktAllReadOnly++;
		switch (srcTexture->wyAliasLastKind)
		{
		case 0: performanceMonitor.wyAliasLastReadOnly++; break;
		case 1: performanceMonitor.wyAliasLastWrite++; break;
		case 2: performanceMonitor.wyAliasLastOther++; break;
		case 3: performanceMonitor.wyAliasLastUnknown++; break;
		default: performanceMonitor.wyAliasLastNone++; break;
		}
		srcTexture->wyAliasUpdEv[0] = 0;
		srcTexture->wyAliasUpdEv[1] = 0;
		srcTexture->wyAliasUpdEv[2] = 0;
		srcTexture->wyAliasUpdEv[3] = 0;
		srcTexture->wyAliasLastKind = 4;
	}

	LatteTexture_CopySlice(srcTexture, srcSliceIndex, srcMipIndex, dstTexture, dstSliceIndex, dstMipIndex, 0, 0, 0, 0, copyWidth, copyHeight);

}

static std::vector<LatteTexture*> s_wyDeferredRtSyncs;
static std::atomic<bool> s_wyHasDeferredRtSync{ false };
static std::recursive_mutex s_wyDeferredRtSyncMutex;
static thread_local bool s_wyInDeferredSyncFlush = false;

static bool WySyncDedupEnabled()
{
#ifdef __ANDROID__
	// Experimental sync dedup is opt-in only: skipping synchronization must be explicitly requested.
	static const bool s_wySyncDedup = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.syncdedup", p) > 0 && p[0] == '1';
	}();
	return s_wySyncDedup;
#else
	return false;
#endif
}

static bool WySyncClipEnabled()
{
#ifdef __ANDROID__
	static const bool s_wySyncClip = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.syncclip", p) > 0 && p[0] == '0');
	}();
	return s_wySyncClip;
#else
	return false;
#endif
}

bool LatteTexture_IsGuardEnabled()
{
#ifdef __ANDROID__
	static const bool s_wyGuard = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return !(__system_property_get("debug.andwellu.guard", p) > 0 && p[0] == '0');
	}();
	return s_wyGuard;
#else
	return true;
#endif
}

bool LatteTexture_GuardBlocksRamReload(const char* site, const LatteTexture* texture)
{
	if (!texture->wyDynSynced || texture->enableReadback)
		return false;
	if (!LatteTexture_IsGuardEnabled())
		return false;
	static std::atomic<uint64> s_wyGuardBlocked{0};
	uint64 n = s_wyGuardBlocked.fetch_add(1, std::memory_order_relaxed) + 1;
	if (n <= 20 || (n % 2000) == 0)
	{
		cemuLog_log(LogType::Force, "AndWellUGuardSkip[{}]: #{} frame={} addr={:08x} {}x{} fmt={}",
			site, n, LatteGPUState.frameCounter, texture->physAddress, texture->width, texture->height, (uint32)texture->format);
	}
	return true;
}

static void WyUnregisterDeferredRtSync(LatteTexture* tex)
{
	std::lock_guard<std::recursive_mutex> lk(s_wyDeferredRtSyncMutex);
	if (!tex || !tex->wySyncDeferred.load(std::memory_order_relaxed))
		return;
	tex->wySyncDeferred.store(false, std::memory_order_relaxed);
	auto it = std::find(s_wyDeferredRtSyncs.begin(), s_wyDeferredRtSyncs.end(), tex);
	if (it != s_wyDeferredRtSyncs.end())
		s_wyDeferredRtSyncs.erase(it);
	s_wyHasDeferredRtSync.store(!s_wyDeferredRtSyncs.empty(), std::memory_order_relaxed);
}

bool LatteTexture_HasAnyDeferredRtSync()
{
	return s_wyHasDeferredRtSync.load(std::memory_order_relaxed);
}

bool LatteTexture_IsDrcTrackable(const LatteTexture* texture)
{
	if (!texture || texture->physAddress == 0)
		return false;
	return texture->dim == Latte::E_DIM::DIM_2D && texture->mipLevels == 1 && texture->depth == 1;
}

void LatteTexture_GetPhysicalRange(const LatteTexture* texture, uint32& outStart, uint32& outSize)
{
	outStart = 0;
	outSize = 0;
	if (!texture || texture->physAddress == 0)
		return;
	uint64 minAddr = texture->physAddress;
	uint64 maxAddr = minAddr;
	if (texture->sliceMipInfo)
	{
		const sint32 count = std::max<sint32>(texture->depth, 1) * std::max<sint32>(texture->mipLevels, 1);
		for (sint32 i = 0; i < count; ++i)
		{
			const auto& e = texture->sliceMipInfo[i];
			if (e.addrEnd > e.addrStart)
			{
				minAddr = std::min<uint64>(minAddr, e.addrStart);
				maxAddr = std::max<uint64>(maxAddr, e.addrEnd);
			}
		}
	}
	if (maxAddr <= minAddr)
	{
		const uint32 bits = std::max<uint32>(Latte::GetFormatBits(texture->format), 8u);
		const uint64 rowBytes = ((uint64)std::max<uint32>(texture->pitch, texture->width) * bits + 7u) / 8u;
		uint64 total = rowBytes * std::max<sint32>(texture->height, 1) *
			std::max<sint32>(texture->depth, 1) * std::max<sint32>(texture->mipLevels, 1);
		if (total == 0)
			total = 1;
		maxAddr = minAddr + total;
	}
	if (minAddr > 0xFFFFFFFFULL)
		return;
	if (maxAddr > 0xFFFFFFFFULL)
		maxAddr = 0xFFFFFFFFULL;
	outStart = (uint32)minAddr;
	outSize = (uint32)(maxAddr > minAddr ? (maxAddr - minAddr) : 1);
}

static bool WyCanDeferRtSync(LatteTexture* texture)
{
	if (!WySyncClipEnabled() || !texture || !texture->reloadFromDynamicTextures)
		return false;
	if (texture->isDepth || texture->enableReadback || texture->IsCompressedFormat() ||
		texture->dim != Latte::E_DIM::DIM_2D || texture->mipLevels != 1 || texture->depth != 1)
		return false;
	if (texture->list_compatibleRelations.empty())
		return false;
	bool anyPending = false;
	sint32 dstEffW = 0, dstEffH = 0;
	texture->GetEffectiveSize(dstEffW, dstEffH, 0);
	if (dstEffW <= 0 || dstEffH <= 0)
		return false;
	for (auto& texRel : texture->list_compatibleRelations)
	{
		LatteTexture* baseTexture = texRel->baseTexture;
		LatteTexture* subTexture = texRel->subTexture;
		for (sint32 cMipIndex = 0; cMipIndex < texRel->mipCount; cMipIndex++)
		{
			sint32 mipSliceCount = texRel->sliceCount;
			if (baseTexture->Is3DTexture())
				mipSliceCount >>= cMipIndex;
			for (sint32 cSliceIndex = 0; cSliceIndex < mipSliceCount; cSliceIndex++)
			{
				const sint32 bSlice = texRel->baseSliceIndex + cSliceIndex;
				const sint32 bMip = texRel->baseMipIndex + cMipIndex;
				LatteTextureSliceMipInfo* baseInfo = baseTexture->sliceMipInfo + baseTexture->GetSliceMipArrayIndex(bSlice, bMip);
				LatteTextureSliceMipInfo* subInfo = subTexture->sliceMipInfo + subTexture->GetSliceMipArrayIndex(cSliceIndex, cMipIndex);
				LatteTexture* srcTex = (texture == baseTexture) ? subTexture : baseTexture;
				const sint32 srcSlice = (texture == baseTexture) ? cSliceIndex : bSlice;
				const sint32 srcMip = (texture == baseTexture) ? cMipIndex : bMip;
				const sint32 dstSlice = (texture == baseTexture) ? bSlice : cSliceIndex;
				const sint32 dstMip = (texture == baseTexture) ? bMip : cMipIndex;
				const uint64 srcLdu = (texture == baseTexture) ? subInfo->lastDynamicUpdate : baseInfo->lastDynamicUpdate;
				const uint64 dstLdu = (texture == baseTexture) ? baseInfo->lastDynamicUpdate : subInfo->lastDynamicUpdate;
				if (dstLdu >= srcLdu)
					continue;
				if (srcTex->isDepth || srcTex->IsCompressedFormat() ||
					srcTex->physAddress != texture->physAddress ||
					srcSlice != 0 || dstSlice != 0 || srcMip != 0 || dstMip != 0 ||
					srcTex->overwriteInfo.hasFormatOverwrite != texture->overwriteInfo.hasFormatOverwrite ||
					(srcTex->overwriteInfo.hasFormatOverwrite && srcTex->overwriteInfo.format != texture->overwriteInfo.format) ||
					!LatteTexture_doesEffectiveRescaleRatioMatch(texture, 0, srcTex, 0))
					return false;
				sint32 srcEffW = 0, srcEffH = 0;
				srcTex->GetEffectiveSize(srcEffW, srcEffH, 0);
				if (srcEffW != dstEffW || srcEffH != dstEffH)
					return false;
				anyPending = true;
			}
		}
	}
	return anyPending;
}

static void WyUpdateTextureFromDynamicChangesImpl(LatteTexture* texture, bool hasClip, sint32 covX0, sint32 covY0, sint32 covX1, sint32 covY1)
{
	if ((WySyncDedupEnabled() && texture->list_compatibleRelations.size() >= 2) || hasClip)
	{
		struct PendingSyncEntry
		{
			LatteTexture* srcTex;
			sint32 srcSlice;
			sint32 srcMip;
			sint32 dstSlice;
			sint32 dstMip;
			uint64 srcLdu;
			bool fullDstCover;
			bool virtualSlice;
		};
		std::vector<PendingSyncEntry> pending;
		pending.reserve(8);
		for (auto& texRel : texture->list_compatibleRelations)
		{
			LatteTexture* baseTexture = texRel->baseTexture;
			LatteTexture* subTexture = texRel->subTexture;
			for (sint32 cMipIndex = 0; cMipIndex < texRel->mipCount; cMipIndex++)
			{
				sint32 mipSliceCount = texRel->sliceCount;
				if (baseTexture->Is3DTexture())
					mipSliceCount >>= cMipIndex;
				for (sint32 cSliceIndex = 0; cSliceIndex < mipSliceCount; cSliceIndex++)
				{
					const sint32 bSlice = texRel->baseSliceIndex + cSliceIndex;
					const sint32 bMip = texRel->baseMipIndex + cMipIndex;
					LatteTextureSliceMipInfo* baseInfo = baseTexture->sliceMipInfo + baseTexture->GetSliceMipArrayIndex(bSlice, bMip);
					LatteTextureSliceMipInfo* subInfo = subTexture->sliceMipInfo + subTexture->GetSliceMipArrayIndex(cSliceIndex, cMipIndex);
					LatteTexture* srcTex = (texture == baseTexture) ? subTexture : baseTexture;
					const sint32 srcSlice = (texture == baseTexture) ? cSliceIndex : bSlice;
					const sint32 srcMip = (texture == baseTexture) ? cMipIndex : bMip;
					const sint32 dstSlice = (texture == baseTexture) ? bSlice : cSliceIndex;
					const sint32 dstMip = (texture == baseTexture) ? bMip : cMipIndex;
					const uint64 srcLdu = (texture == baseTexture) ? subInfo->lastDynamicUpdate : baseInfo->lastDynamicUpdate;
					const uint64 dstLdu = (texture == baseTexture) ? baseInfo->lastDynamicUpdate : subInfo->lastDynamicUpdate;
					if (dstLdu >= srcLdu)
						continue;
					bool fullCover = false;
					bool virtualSlice = false;
					if (srcTex->isDepth == texture->isDepth &&
						srcTex->overwriteInfo.hasFormatOverwrite == texture->overwriteInfo.hasFormatOverwrite &&
						(!srcTex->overwriteInfo.hasFormatOverwrite || srcTex->overwriteInfo.format == texture->overwriteInfo.format) &&
						srcTex->IsCompressedFormat() == texture->IsCompressedFormat() &&
						LatteTexture_doesEffectiveRescaleRatioMatch(texture, dstMip, srcTex, srcMip))
					{
						const sint32 sw = std::max(srcTex->width >> srcMip, 1);
						const sint32 sh = std::max(srcTex->height >> srcMip, 1);
						const sint32 dw = std::max(texture->width >> dstMip, 1);
						const sint32 dh = std::max(texture->height >> dstMip, 1);
						virtualSlice = (srcMip == 0 && dstMip == 0 &&
							(srcTex->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED || (srcTex->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 && srcTex->width == 32)) &&
							srcTex->height > texture->height && (srcTex->height % texture->height) == 0 &&
							!srcTex->IsCompressedFormat() && !texture->IsCompressedFormat());
						fullCover = (!virtualSlice && sw >= dw && sh >= dh);
					}
					pending.push_back({ srcTex, srcSlice, srcMip, dstSlice, dstMip, srcLdu, fullCover, virtualSlice });
				}
			}
		}
		static std::atomic<uint64> s_dedupDropped{ 0 };
		static std::atomic<uint64> s_clipCount{ 0 };
		for (size_t i = 0; i < pending.size(); ++i)
		{
			const auto& e = pending[i];
			bool shadowedByNewer = false;
			if (WySyncDedupEnabled())
			{
				for (size_t j = 0; j < pending.size(); ++j)
				{
					if (i == j) continue;
					const auto& n = pending[j];
					if (n.dstSlice == e.dstSlice && n.dstMip == e.dstMip && n.fullDstCover &&
						(n.srcLdu > e.srcLdu || (n.srcLdu == e.srcLdu && !e.fullDstCover)))
					{
						shadowedByNewer = true;
						break;
					}
				}
			}
			LatteTextureSliceMipInfo* dstInfo = texture->sliceMipInfo + texture->GetSliceMipArrayIndex(e.dstSlice, e.dstMip);
			if (shadowedByNewer)
			{
				const uint64 d = s_dedupDropped.fetch_add(1, std::memory_order_relaxed) + 1;
				if (d <= 8 || (d % 1000) == 0)
					cemuLog_log(LogType::Force, "WYSYNCDEDUP drop #{}: f={} dst={:08x}({}x{} fmt={}) skipped stale src={:08x}({}x{} fmt={})",
						d, LatteGPUState.frameCounter, texture->physAddress, texture->width, texture->height, (uint32)texture->format,
						e.srcTex->physAddress, e.srcTex->width, e.srcTex->height, (uint32)e.srcTex->format);
				continue;
			}
			// Preserve sequential loop semantics: an earlier entry for this exact (dstSlice, dstMip)
			// with equal or greater srcLdu already satisfied this entry.
			if (dstInfo->lastDynamicUpdate >= e.srcLdu)
				continue;

			bool didClip = false;
			if (hasClip && e.fullDstCover && !e.virtualSlice && !texture->isDepth && !e.srcTex->isDepth &&
				e.srcTex->physAddress == texture->physAddress &&
				e.srcSlice == 0 && e.dstSlice == 0 && e.srcMip == 0 && e.dstMip == 0)
			{
				sint32 dstEffW = 0, dstEffH = 0, srcEffW = 0, srcEffH = 0;
				texture->GetEffectiveSize(dstEffW, dstEffH, 0);
				e.srcTex->GetEffectiveSize(srcEffW, srcEffH, 0);
				if (dstEffW > 0 && dstEffH > 0 && srcEffW == dstEffW && srcEffH == dstEffH &&
					covX0 == 0 && covY0 == 0 && covX1 == dstEffW && covY1 > 0 && covY1 <= dstEffH)
				{
					didClip = true;
					const sint32 remH = dstEffH - covY1;
					if (remH > 0)
					{
						WyPerf_AccountSurfaceCopy(0, (uint32)dstEffW, (uint32)remH);
						g_renderer->texture_copyImageSubData(e.srcTex, 0, 0, covY1, 0, texture, 0, 0, covY1, 0, dstEffW, remH, 1);
					}
					const uint64 cc = s_clipCount.fetch_add(1, std::memory_order_relaxed) + 1;
					if (cc <= 12 || (cc % 2000) == 0)
						cemuLog_log(LogType::Force, "WYSYNCCLIP clip #{}: f={} phys={:08x} {}x{} -> {}x{} (srcF={} dstF={})",
							cc, LatteGPUState.frameCounter, texture->physAddress, dstEffW, dstEffH, dstEffW, remH,
							(uint32)e.srcTex->format, (uint32)texture->format);
				}
			}
			if (!didClip)
				LatteTexture_SyncSlice(e.srcTex, e.srcSlice, e.srcMip, texture, e.dstSlice, e.dstMip);
			if (dstInfo->lastDynamicUpdate < e.srcLdu)
				dstInfo->lastDynamicUpdate = e.srcLdu;
			if (e.srcTex->isUpdatedOnGPU)
				LatteTC_FlagSliceAsGPUUpdated(texture, dstInfo->sliceIndex, dstInfo->mipIndex);
			if (texture != e.srcTex && e.dstMip == 0 && e.dstSlice == 0 && e.srcTex->physAddress == texture->physAddress && e.srcLdu > 0 && !texture->wyDynSynced)
				texture->wyDynSynced = true;
		}
		return;
	}
	// note: Currently this function assumes that only one other texture is updated per slice/mip (if multiple overlap, we should merge the one with the latest timestamp the latest of each individually)
	for (auto& texRel : texture->list_compatibleRelations)
	{
		LatteTexture* baseTexture = texRel->baseTexture;
		LatteTexture* subTexture = texRel->subTexture;
		// AndWellU: trace atlas relation sync
		const bool wyAtlasRel = (texture->physAddress == 0x144c2b00 || texture->physAddress == 0x146c2c00 || texture->physAddress == 0x1a24dc00 ||
			baseTexture->physAddress == 0x144c2b00 || baseTexture->physAddress == 0x146c2c00 || baseTexture->physAddress == 0x1a24dc00);
		if (wyAtlasRel && (LatteGPUState.frameCounter % 30) == 0)
			cemuLog_log(LogType::Force, "AndWellUSync: this={:08x}({:p}) base={:08x}({:p}) sub={:08x}({:p}) lduB={} lduS={}",
				texture->physAddress, (void*)texture, baseTexture->physAddress, (void*)baseTexture, subTexture->physAddress, (void*)subTexture,
				baseTexture->sliceMipInfo[0].lastDynamicUpdate, subTexture->sliceMipInfo[0].lastDynamicUpdate);
		for (sint32 cMipIndex = 0; cMipIndex < texRel->mipCount; cMipIndex++)
		{
			sint32 mipSliceCount = texRel->sliceCount;
			if (texRel->baseTexture->Is3DTexture())
			{
				cemu_assert_debug(cMipIndex == 0); // values above 0 need testing
				mipSliceCount >>= cMipIndex;
			}

			for (sint32 cSliceIndex = 0; cSliceIndex < mipSliceCount; cSliceIndex++)
			{
				LatteTextureSliceMipInfo* baseSliceMipInfo = baseTexture->sliceMipInfo + baseTexture->GetSliceMipArrayIndex(texRel->baseSliceIndex + cSliceIndex, texRel->baseMipIndex + cMipIndex);
				LatteTextureSliceMipInfo* subSliceMipInfo = subTexture->sliceMipInfo + subTexture->GetSliceMipArrayIndex(cSliceIndex, cMipIndex);
				if (texture == baseTexture)
				{
					// baseTexture is target texture
					if (baseSliceMipInfo->lastDynamicUpdate < subSliceMipInfo->lastDynamicUpdate)
					{
						LatteTexture_SyncSlice(subTexture, cSliceIndex, cMipIndex, baseTexture, texRel->baseSliceIndex + cSliceIndex, texRel->baseMipIndex + cMipIndex);
						baseSliceMipInfo->lastDynamicUpdate = subSliceMipInfo->lastDynamicUpdate;
						if(subTexture->isUpdatedOnGPU)
							LatteTC_FlagSliceAsGPUUpdated(texture, baseSliceMipInfo->sliceIndex, baseSliceMipInfo->mipIndex);
					}
				}
				else
				{
					// subTexture is target texture
					if (subSliceMipInfo->lastDynamicUpdate < baseSliceMipInfo->lastDynamicUpdate)
					{
						LatteTexture_SyncSlice(baseTexture, texRel->baseSliceIndex + cSliceIndex, texRel->baseMipIndex + cMipIndex, subTexture, cSliceIndex, cMipIndex);
						subSliceMipInfo->lastDynamicUpdate = baseSliceMipInfo->lastDynamicUpdate;
						if (baseTexture->isUpdatedOnGPU)
							LatteTC_FlagSliceAsGPUUpdated(texture, subSliceMipInfo->sliceIndex, subSliceMipInfo->mipIndex);
						// AndWellU: content came from a GPU-written same-phys counterpart; RAM copy is stale, block future RAM reload wipes
						if (texRel->baseMipIndex == 0 && texRel->baseSliceIndex == 0 && baseTexture->physAddress == texture->physAddress && baseSliceMipInfo->lastDynamicUpdate > 0 && !texture->wyDynSynced)
						{
							texture->wyDynSynced = true;
							static uint64 wyGuardN = 0;
							if (wyGuardN < 20)
							{
								wyGuardN++;
								cemuLog_log(LogType::Force, "AndWellUGuard: arm RAM-reload suppression for {:08x} obj={:p} {}x{} (from {:p})", texture->physAddress, (void*)texture, texture->width, texture->height, (void*)baseTexture);
							}
						}
					}
				}
			}
		}
	}
}

bool _LatteTexture_IsTileModeCompatible(LatteTexture* texture1, sint32 mipIndex1, LatteTexture* texture2, sint32 mipIndex2)
{
	if (mipIndex1 == 0 && mipIndex2 == 0)
		return texture1->tileMode == texture2->tileMode;

	LatteTextureSliceMipInfo* texture1SliceInfo = texture1->sliceMipInfo + texture1->GetSliceMipArrayIndex(0, mipIndex1);
	LatteTextureSliceMipInfo* texture2SliceInfo = texture2->sliceMipInfo + texture2->GetSliceMipArrayIndex(0, mipIndex2);
	if (texture1SliceInfo->tileMode == texture2SliceInfo->tileMode)
		return true;
	return false;
}

bool __LatteTexture_IsBlockedFormatRelation(LatteTexture* texture1, LatteTexture* texture2)
{
	if (texture1->isDepth && texture2->isDepth == false)
	{
		// necessary for Smash? (currently our depth to color copy always converts and the depth ends up in R only)
		if (texture1->format == Latte::E_GX2SURFFMT::D32_FLOAT && Latte::GetHWFormat(texture2->format) == Latte::E_HWFMT::HWFMT_8_8_8_8)
			return true;
	}

#ifdef ENABLE_VULKAN
	// Vulkan has stricter rules
	if (g_renderer->GetType() == RendererAPI::Vulkan)
	{
		// found in Smash (Wii Fit Stage)
		if (texture1->format == Latte::E_GX2SURFFMT::D32_FLOAT && Latte::GetHWFormat(texture2->format) == Latte::E_HWFMT::HWFMT_8_24)
			return true;
	}
#endif

	return false;
}

bool LatteTexture_IsBlockedFormatRelation(LatteTexture* texture1, LatteTexture* texture2)
{
	if (__LatteTexture_IsBlockedFormatRelation(texture1, texture2))
		return true;
	return __LatteTexture_IsBlockedFormatRelation(texture2, texture1);
}

// called if two textures are known to overlap in memory
// this function then tries to figure out the details and registers the relation in texture*->list_compatibleRelations
void LatteTexture_TrackTextureRelation(LatteTexture* texture1, LatteTexture* texture2)
{
	// make sure texture 2 is always at texture 1 mip level 0 or beyond
	if (texture1->physAddress > texture2->physAddress)
		return LatteTexture_TrackTextureRelation(texture2, texture1);
	// check if this texture relation is already tracked
	cemu_assert_debug(texture1->physAddress != 0);
	cemu_assert_debug(texture2->physAddress != 0);
	for (auto& it : texture1->list_compatibleRelations)
	{
		if (it->baseTexture == texture1 && it->subTexture == texture2)
			return; // association already known
	}
	// check for blocked format combination
	if (LatteTexture_IsBlockedFormatRelation(texture1, texture2))
		return;

	if (texture1->physAddress == texture2->physAddress && false)
	{
		// both textures overlap at mip level 0
		cemu_assert_debug(texture1->swizzle == texture2->swizzle);
		cemu_assert_debug(texture1->tileMode == texture2->tileMode);
		if (LatteTexture_DoesWidthHeightMatch<false>(texture1->format, texture1->width, texture1->height, texture2->format, texture2->width, texture2->height))
		{
			cemu_assert_unimplemented();
		}
	}
	else
	{
		sint32 baseSliceIndex;
		sint32 baseMipIndex;
		if (texture1->physAddress == texture2->physAddress)
		{
			baseSliceIndex = 0;
			baseMipIndex = 0;
		}
		else
		{
			if (LatteTexture_GetSubtextureSliceAndMip(texture1, texture2, &baseSliceIndex, &baseMipIndex) == false)
			{
				return;
			}
		}
		sint32 sharedMipLevels = 1;
		// todo - support for multiple shared mip levels
		// check if pitch is compatible
		LatteTextureSliceMipInfo* texture1SliceInfo = texture1->sliceMipInfo + texture1->GetSliceMipArrayIndex(baseSliceIndex, baseMipIndex);
		LatteTextureSliceMipInfo* texture2SliceInfo = texture2->sliceMipInfo + texture2->GetSliceMipArrayIndex(0, 0);
		if (_LatteTexture_IsTileModeCompatible(texture1, baseMipIndex, texture2, 0) == false)
			return; // not compatible
		if (texture1SliceInfo->pitch != texture2SliceInfo->pitch)
			return; // not compatible
		// calculate compatible depth range
		sint32 baseRemainingDepth = texture1->GetMipDepth(baseMipIndex) - baseSliceIndex;
		cemu_assert_debug(baseRemainingDepth >= 0);
		sint32 compatibleDepthRange = std::min(baseRemainingDepth, texture2->depth);
		cemu_assert_debug(compatibleDepthRange > 0);

		// create association
		LatteTextureRelation* rel = (LatteTextureRelation*)malloc(sizeof(LatteTextureRelation));
		memset(rel, 0, sizeof(LatteTextureRelation));
		rel->baseTexture = texture1;
		rel->subTexture = texture2;
		rel->baseMipIndex = baseMipIndex;
		rel->baseSliceIndex = baseSliceIndex;
		rel->mipCount = sharedMipLevels;
		rel->sliceCount = compatibleDepthRange;
		rel->yOffset = 0; // todo
		texture1->list_compatibleRelations.push_back(rel);
		texture2->list_compatibleRelations.push_back(rel);
		// AndWellU: trace atlas relation formation
		if (texture1->physAddress == 0x144c2b00 || texture1->physAddress == 0x146c2c00 || texture1->physAddress == 0x1a24dc00 ||
			texture2->physAddress == 0x144c2b00 || texture2->physAddress == 0x146c2c00 || texture2->physAddress == 0x1a24dc00)
			cemuLog_log(LogType::Force, "AndWellURel: base={:08x}({:p} {}x{}) sub={:08x}({:p} {}x{}) f={}",
				texture1->physAddress, (void*)texture1, texture1->width, texture1->height,
				texture2->physAddress, (void*)texture2, texture2->width, texture2->height, LatteGPUState.frameCounter);
	}
}

void LatteTexture_TrackDataOverlap(LatteTexture* texture, LatteTextureSliceMipInfo* sliceMipInfo, TexMemOccupancyEntry& occupancy)
{
	// todo - handle tile thickness and z offset

	// todo - check address range overlap
	auto& occMipSliceInfo = occupancy.sliceMipInfo;

	if ((sliceMipInfo->addrEnd > occMipSliceInfo->addrStart && sliceMipInfo->addrStart < occMipSliceInfo->addrEnd) == false)
		return;

	// check if this overlap is already tracked
	for (auto& it : sliceMipInfo->list_dataOverlap)
	{
		if (it.destMipSliceInfo == occupancy.sliceMipInfo)
			return;
	}
	// register texture->dest
	LatteTextureSliceMipDataOverlap_t overlapEntry;
	overlapEntry.destMipSliceInfo = occupancy.sliceMipInfo;
	overlapEntry.destTexture = occupancy.sliceMipInfo->texture;
	sliceMipInfo->list_dataOverlap.push_back(overlapEntry);
	// register dest->texture
	LatteTextureSliceMipDataOverlap_t overlapEntry2;
	overlapEntry2.destMipSliceInfo = sliceMipInfo;
	overlapEntry2.destTexture = sliceMipInfo->texture;
	occupancy.sliceMipInfo->list_dataOverlap.push_back(overlapEntry2);
}

void _LatteTexture_RemoveDataOverlapTracking(LatteTexture* texture, LatteTextureSliceMipInfo* sliceMipInfo, LatteTextureSliceMipDataOverlap_t& dataOverlap)
{
	LatteTexture* destTexture = dataOverlap.destTexture;
	LatteTextureSliceMipInfo* destSliceMipInfo = dataOverlap.destMipSliceInfo;
	// delete from dest
	for (auto it = destSliceMipInfo->list_dataOverlap.begin(); it != destSliceMipInfo->list_dataOverlap.end();)
	{
		if (it->destTexture == texture)
			it = destSliceMipInfo->list_dataOverlap.erase(it);
		else if (it->destTexture == destTexture)
			cemu_assert_unimplemented();
		else
			it++;
	}
}

void LatteTexture_DeleteDataOverlapTracking(LatteTexture* texture, LatteTextureSliceMipInfo* sliceMipInfo)
{
	for(auto& it : sliceMipInfo->list_dataOverlap)
		_LatteTexture_RemoveDataOverlapTracking(texture, sliceMipInfo, it);
	sliceMipInfo->list_dataOverlap.resize(0);
}

void LatteTexture_DeleteDataOverlapTracking(LatteTexture* texture)
{
	sint32 mipLevels = texture->mipLevels;
	sint32 sliceCount = texture->depth;
	for (sint32 mipIndex = 0; mipIndex < mipLevels; mipIndex++)
	{
		sint32 mipSliceCount;
		if (texture->Is3DTexture())
			mipSliceCount = std::max(1, sliceCount >> mipIndex);
		else
			mipSliceCount = sliceCount;
		for (sint32 sliceIndex = 0; sliceIndex < mipSliceCount; sliceIndex++)
		{
			LatteTextureSliceMipInfo* sliceMipInfo = texture->sliceMipInfo + texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			LatteTexture_DeleteDataOverlapTracking(texture, sliceMipInfo);
		}
	}
}

void LatteTexture_GatherTextureRelations(LatteTexture* texture)
{
	for (sint32 mipIndex = 0; mipIndex < texture->mipLevels; mipIndex++)
	{
		sint32 mipSliceCount;
		if (texture->Is3DTexture())
			mipSliceCount = std::max(1, texture->depth >> mipIndex);
		else
			mipSliceCount = texture->depth;
		for (sint32 sliceIndex = 0; sliceIndex < mipSliceCount; sliceIndex++)
		{
			LatteTextureSliceMipInfo* sliceMipInfo = texture->sliceMipInfo + texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			loopItrMemOccupancyBuckets(sliceMipInfo->addrStart, sliceMipInfo->addrEnd)
			{
				for (auto& occupancy : list_texMemOccupancyBucket[bucketIndex])
				{
					LatteTexture* itrTexture = occupancy.sliceMipInfo->texture;
					if (itrTexture == texture)
						continue; // ignore self
					if (sliceMipInfo->addrEnd >= occupancy.addrStart && sliceMipInfo->addrStart < occupancy.addrEnd)
					{
						if (sliceMipInfo->addrStart == occupancy.addrStart && sliceMipInfo->subIndex == occupancy.sliceMipInfo->subIndex)
						{
							// overlapping with zero x/y offset
							if (sliceMipInfo->pitch == occupancy.sliceMipInfo->pitch && LatteTexture_IsTexelSizeCompatibleFormat(texture->format, itrTexture->format)
								&& sliceMipInfo->tileMode == occupancy.sliceMipInfo->tileMode &&
								LatteTexture_IsFormatViewCompatible(texture->format, itrTexture->format))
							{
								LatteTexture_TrackTextureRelation(texture, itrTexture);
							}
							else
							{
								// pitch not compatible or format not compatible
								if (texture->physAddress == 0x144c2b00 || texture->physAddress == 0x146c2c00 || texture->physAddress == 0x1a24dc00)
									cemuLog_log(LogType::Force, "AndWellURelReject: tex={:08x}({}x{} p{} t{:02x} f{:04x}) vs {:08x}({}x{} p{} t{:02x} f{:04x})",
										texture->physAddress, texture->width, texture->height, sliceMipInfo->pitch, (uint32)sliceMipInfo->tileMode, (uint32)texture->format,
										itrTexture->physAddress, itrTexture->width, itrTexture->height, occupancy.sliceMipInfo->pitch, (uint32)occupancy.sliceMipInfo->tileMode, (uint32)itrTexture->format);
							}
						}
						else
						{
							LatteTexture_TrackDataOverlap(texture, sliceMipInfo, occupancy);
						}
					}
				}
			}
		}
	}
}

void LatteTexture_DeleteTextureRelations(LatteTexture* texture)
{
	while (texture->list_compatibleRelations.empty() == false)
	{
		LatteTextureRelation* rel = texture->list_compatibleRelations[0];
		rel->baseTexture->list_compatibleRelations.erase(std::find(rel->baseTexture->list_compatibleRelations.begin(), rel->baseTexture->list_compatibleRelations.end(), rel));
		rel->subTexture->list_compatibleRelations.erase(std::find(rel->subTexture->list_compatibleRelations.begin(), rel->subTexture->list_compatibleRelations.end(), rel));
		free(rel);
	}
	texture->list_compatibleRelations.clear();
}

enum VIEWCOMPATIBILITY
{
	VIEW_COMPATIBLE, // subtexture can be represented as view into base texture
	VIEW_BASE_TOO_SMALL, // base texture must be extended (depth or mip levels) to fit sub texture
	VIEW_NOT_COMPATIBLE,
};

bool IsDimensionCompatibleForGX2View(Latte::E_DIM baseDim, Latte::E_DIM viewDim)
{
	// Note that some combinations depend on the exact view/slice index and count which we currently ignore (like a 3D view of a 3D texture)
	bool isCompatible =
		(baseDim == viewDim) ||
		(baseDim == Latte::E_DIM::DIM_CUBEMAP && viewDim == Latte::E_DIM::DIM_2D) ||
		(baseDim == Latte::E_DIM::DIM_2D && viewDim == Latte::E_DIM::DIM_2D_ARRAY) ||
		(baseDim == Latte::E_DIM::DIM_2D_ARRAY && viewDim == Latte::E_DIM::DIM_2D) ||
		(baseDim == Latte::E_DIM::DIM_CUBEMAP && viewDim == Latte::E_DIM::DIM_2D_ARRAY) ||
		(baseDim == Latte::E_DIM::DIM_2D_ARRAY && viewDim == Latte::E_DIM::DIM_CUBEMAP) ||
		(baseDim == Latte::E_DIM::DIM_3D && viewDim == Latte::E_DIM::DIM_2D_ARRAY);
	if(isCompatible)
		return true;
	// these combinations have been seen in use by games and are considered incompatible:
	// (baseDim == Latte::E_DIM::DIM_2D_ARRAY && viewDim == Latte::E_DIM::DIM_3D) -> Not allowed on OpenGL
	// (baseDim == Latte::E_DIM::DIM_2D && viewDim == Latte::E_DIM::DIM_2D_MSAA)
	// (baseDim == Latte::E_DIM::DIM_2D && viewDim == Latte::E_DIM::DIM_1D)
	// (baseDim == Latte::E_DIM::DIM_2D && viewDim == Latte::E_DIM::DIM_3D)
	// (baseDim == Latte::E_DIM::DIM_3D && viewDim == Latte::E_DIM::DIM_2D)
	// (baseDim == Latte::E_DIM::DIM_3D && viewDim == Latte::E_DIM::DIM_3D) -> Only compatible if the same depth and shared at mip/slice 0
	// (baseDim == Latte::E_DIM::DIM_2D && viewDim == Latte::E_DIM::DIM_CUBEMAP)
	// (baseDim == Latte::E_DIM::DIM_2D_MSAA && viewDim == Latte::E_DIM::DIM_2D)
	// (baseDim == Latte::E_DIM::DIM_1D && viewDim == Latte::E_DIM::DIM_2D)
	return false;
}

VIEWCOMPATIBILITY LatteTexture_CanTextureBeRepresentedAsView(LatteTexture* baseTexture, uint32 physAddr, sint32 width, sint32 height, sint32 pitch, Latte::E_DIM dimView, Latte::E_GX2SURFFMT format, bool isDepth, sint32 firstMip, sint32 numMip, sint32 firstSlice, sint32 numSlice, sint32& relativeMipIndex, sint32& relativeSliceIndex)
{
	relativeMipIndex = 0;
	relativeSliceIndex = 0;
	if (baseTexture->overwriteInfo.hasFormatOverwrite)
	{
		// if the base format is overwritten, then we only allow aliasing if the view format matches the base format
		if (baseTexture->format != format)
			return VIEW_NOT_COMPATIBLE;
	}
	if (LatteTexture_IsFormatViewCompatible(baseTexture->format, format) == false)
		return VIEW_NOT_COMPATIBLE;
	if (baseTexture->physAddress == physAddr && baseTexture->pitch == pitch)
	{
		if (baseTexture->isDepth != isDepth)
			return VIEW_NOT_COMPATIBLE; // depth and non-depth formats are never compatible (on OpenGL)
		if (!LatteTexture_IsTexelSizeCompatibleFormat(baseTexture->format, format) || baseTexture->width != width || baseTexture->height != height)
			return VIEW_NOT_COMPATIBLE;
		// 3D views are only compatible on Vulkan if they match the base texture in regards to mip and slice count
		bool isCompatible3DView = dimView == Latte::E_DIM::DIM_3D && baseTexture->dim == dimView && firstSlice == 0 && firstMip == 0 && baseTexture->mipLevels == numMip && baseTexture->depth == numSlice;
		if (!isCompatible3DView && !IsDimensionCompatibleForGX2View(baseTexture->dim, dimView))
			return VIEW_NOT_COMPATIBLE;
		if (baseTexture->isDepth && baseTexture->format != format)
		{
			// depth view with different format
			cemuLog_logDebug(LogType::Force, "_createMapping(): Incompatible depth view format");
			return VIEW_NOT_COMPATIBLE;
		}

		// AMD has a bug on OpenGL where it ignores the internal format of texture views when they are bound as render targets,
		// as a result we cant use texture views when they have a different format
		if (baseTexture->format != format)
			return VIEW_NOT_COMPATIBLE;

		if ((firstMip + numMip) > baseTexture->mipLevels || (firstSlice + numSlice) > baseTexture->depth)
		{
			// view has more slices or mips than existing texture
			return VIEW_BASE_TOO_SMALL;

		}
		return VIEW_COMPATIBLE;
	}
	else
	{
		if (numMip > 1)
			return VIEW_NOT_COMPATIBLE;
		if (baseTexture->Is3DTexture())
			return VIEW_NOT_COMPATIBLE; // todo - add support for mapping views into 3D textures

		// if phys address or pitch differs then it might be pointing to a mip
		for (sint32 m = 0; m < baseTexture->mipLevels; m++)
		{
			auto sliceMipInfo = baseTexture->sliceMipInfo + baseTexture->GetSliceMipArrayIndex(0, m);
			// check pitch
			if(sliceMipInfo->pitch != pitch)
				continue;
			// check all slices
			if(LatteAddrLib::TM_IsThickAndMacroTiled(baseTexture->tileMode))
				continue; // todo - check only every 4th slice?
			for (sint32 s=0; s<baseTexture->GetMipDepth(m); s++)
			{
				sliceMipInfo = baseTexture->sliceMipInfo + baseTexture->GetSliceMipArrayIndex(s, m);
				if (sliceMipInfo->addrStart != physAddr || sliceMipInfo->pitch != pitch)
					continue;

				if (baseTexture->isDepth != isDepth)
					return VIEW_NOT_COMPATIBLE;
				if (baseTexture->GetMipWidth(m) != width || baseTexture->GetMipHeight(m) != height)
					return VIEW_NOT_COMPATIBLE;
				if (!LatteTexture_IsTexelSizeCompatibleFormat(baseTexture->format, format) )
					return VIEW_NOT_COMPATIBLE;

				if (!IsDimensionCompatibleForGX2View(baseTexture->dim, dimView))
					return VIEW_NOT_COMPATIBLE;
				if (baseTexture->isDepth && baseTexture->format != format)
				{
					// depth view with different format
					cemuLog_logDebug(LogType::Force, "_createMapping(): Incompatible depth view format");
					return VIEW_NOT_COMPATIBLE;
				}

				// AMD has a bug on OpenGL where it ignores the internal format of texture views when they are bound as render targets,
				// as a result we cant use texture views when they have a different format
				if (baseTexture->format != format)
					return VIEW_NOT_COMPATIBLE;

				if ((m + firstMip + numMip) > baseTexture->mipLevels || (s + firstSlice + numSlice) > baseTexture->depth)
				{
					relativeMipIndex = m;
					relativeSliceIndex = s;
					return VIEW_BASE_TOO_SMALL;
				}
				relativeMipIndex = m;
				relativeSliceIndex = s;
				return VIEW_COMPATIBLE;
			}
		}
	}
	return VIEW_NOT_COMPATIBLE;
}

// deletes any related textures that have become redundant (aka textures that can also be represented entirely as a view into the new texture)
void LatteTexture_DeleteAbsorbedSubtextures(LatteTexture* texture)
{
	for(size_t i=0; i<texture->list_compatibleRelations.size(); i++)
	{
		LatteTextureRelation* textureRelation = texture->list_compatibleRelations[i];
		LatteTexture* relatedTexture = (textureRelation->baseTexture!=texture)? textureRelation->baseTexture:textureRelation->subTexture;

		sint32 relativeMipIndex;
		sint32 relativeSliceIndex;
		if (LatteTexture_CanTextureBeRepresentedAsView(texture, relatedTexture->physAddress, relatedTexture->width, relatedTexture->height, relatedTexture->pitch, relatedTexture->dim, relatedTexture->format, relatedTexture->isDepth, 0, relatedTexture->mipLevels, 0, relatedTexture->depth, relativeMipIndex, relativeSliceIndex) == VIEW_COMPATIBLE)
		{
			LatteTexture_Delete(relatedTexture);
			LatteGPUState.repeatTextureInitialization = true;
		}
	}
}

void LatteTexture_RecreateTextureWithDifferentMipSliceCount(LatteTexture* texture, MPTR physMipAddr, sint32 newMipCount, sint32 newDepth)
{
	Latte::E_DIM newDim = texture->dim;
	if (newDim == Latte::E_DIM::DIM_2D && newDepth > 1)
		newDim = Latte::E_DIM::DIM_2D_ARRAY;
	else if (newDim == Latte::E_DIM::DIM_1D && newDepth > 1)
		newDim = Latte::E_DIM::DIM_1D_ARRAY;
	LatteTextureView* view = LatteTexture_CreateTexture(newDim, texture->physAddress, physMipAddr, texture->format, texture->width, texture->height, newDepth, texture->pitch, newMipCount, texture->swizzle, texture->tileMode, texture->isDepth);
	cemu_assert(!(view->baseTexture->mipLevels <= 1 && physMipAddr == MPTR_NULL && newMipCount > 1));
	// copy data from old texture if its dynamically updated
	if (texture->isUpdatedOnGPU)
	{
		LatteTexture_copyData(texture, view->baseTexture, texture->mipLevels, texture->depth);
		LatteTC_FlagSliceAsGPUUpdated(view->baseTexture, view->firstSlice, view->firstMip);
	}
	// remove old texture
	LatteTexture_Delete(texture);
	// gather texture relations for new texture
	LatteTexture_GatherTextureRelations(view->baseTexture);
	LatteTexture_UpdateTextureFromDynamicChanges(view->baseTexture);
	// todo - inherit 'isUpdatedOnGPU' flag for each mip/slice

	// delete any individual smaller slices/mips that have become redundant
	LatteTexture_DeleteAbsorbedSubtextures(view->baseTexture);
}

// create new texture representation
// if allowCreateNewDataTexture is true, a new texture will be created if necessary. If it is false, only existing textures may be used, except if a data-compatible version of the requested texture already exists and it's not view compatible (todo - we should differentiate between Latte compatible views and renderer compatible)
// the returned view will map to the provided mip and slice range within the created texture, this is to match the behavior of lookupSliceEx
LatteTextureView* LatteTexture_CreateMapping(MPTR physAddr, MPTR physMipAddr, sint32 width, sint32 height, sint32 depth, sint32 pitch, Latte::E_HWTILEMODE tileMode, uint32 swizzle, sint32 firstMip, sint32 numMip, sint32 firstSlice, sint32 numSlice, Latte::E_GX2SURFFMT format, Latte::E_DIM dimBase, Latte::E_DIM dimView, bool isDepth, bool allowCreateNewDataTexture)
{
	if (format == Latte::E_GX2SURFFMT::INVALID_FORMAT)
	{
		cemuLog_logDebug(LogType::Force, "LatteTexture_CreateMapping(): Invalid format");
		return nullptr;
	}
	// note: When creating an existing texture, we only allow mip and slice expansion at the end
	cemu_assert_debug(depth);

	cemu_assert_debug(!(depth > 1 && dimBase == Latte::E_DIM::DIM_2D));
	cemu_assert_debug(!(numSlice > 1 && dimView == Latte::E_DIM::DIM_2D));
	// todo, depth and numSlice are redundant

	sint32 sliceCount = firstSlice + numSlice;
	container::small_vector<LatteTexture*, 16> list_overlappingTextures;
	for (sint32 sliceIndex = 0; sliceIndex < sliceCount; sliceIndex++)
	{
		sint32 mipIndex = 0;
		uint32 calcSliceAddrStart;
		uint32 calcSliceSize;
		sint32 calcSubSliceIndex;
		LatteAddrLib::CalculateMipAndSliceAddr(physAddr, physMipAddr, format, width, height, depth, dimBase, tileMode, swizzle, 0, mipIndex, sliceIndex, &calcSliceAddrStart, &calcSliceSize, &calcSubSliceIndex);
		uint32 calcSliceAddrEnd = calcSliceAddrStart + calcSliceSize;
		// attempt to create view in already existing texture first (we may have to recreate the texture with new specifications)
		loopItrMemOccupancyBuckets(calcSliceAddrStart, calcSliceAddrEnd)
		{
			for (auto& occupancy : list_texMemOccupancyBucket[bucketIndex])
			{
				if (calcSliceAddrEnd >= occupancy.addrStart && calcSliceAddrStart < occupancy.addrEnd)
				{
					if (calcSliceAddrStart == occupancy.addrStart)
					{
						// overlapping with zero x/y offset
						if (std::find(list_overlappingTextures.begin(), list_overlappingTextures.end(), occupancy.sliceMipInfo->texture) == list_overlappingTextures.end())
						{
							list_overlappingTextures.push_back(occupancy.sliceMipInfo->texture);
						}
					}
					else
					{
						// overlapping but not matching directly
						// todo - check if they match with a y offset
					}
				}
			}
		}
	}
	// try to merge textures if possible
	for (auto& tex : list_overlappingTextures)
	{
		sint32 relativeMipIndex;
		sint32 relativeSliceIndex;
		VIEWCOMPATIBILITY viewCompatibility = LatteTexture_CanTextureBeRepresentedAsView(tex, physAddr, width, height, pitch, dimView, format, isDepth, firstMip, numMip, firstSlice, numSlice, relativeMipIndex, relativeSliceIndex);
		if (viewCompatibility == VIEW_NOT_COMPATIBLE)
		{
			allowCreateNewDataTexture = true;
			continue;
		}
		if (viewCompatibility == VIEW_BASE_TOO_SMALL)
		{
			if (relativeMipIndex != 0 || relativeSliceIndex != 0)
			{
				// not yet supported
				allowCreateNewDataTexture = true;
				continue;
			}
			// new mapping has more slices/mips than known texture -> expand texture
			sint32 newDepth = std::max(relativeSliceIndex + firstSlice + numSlice, std::max(depth, tex->depth));
			sint32 newMipCount = std::max(relativeMipIndex + firstMip + numMip, tex->mipLevels);
			uint32 newPhysMipAddr;
			if ((relativeMipIndex + firstMip + numMip) > 1)
			{
				newPhysMipAddr = physMipAddr;
			}
			else
			{
				newPhysMipAddr = tex->physMipAddress;
			}
			LatteTexture_RecreateTextureWithDifferentMipSliceCount(tex, newPhysMipAddr, newMipCount, newDepth);
			return LatteTexture_CreateMapping(physAddr, physMipAddr, width, height, depth, pitch, tileMode, swizzle, firstMip, numMip, firstSlice, numSlice, format, dimBase, dimView, isDepth);
		}
		else if(viewCompatibility == VIEW_COMPATIBLE)
		{
			LatteTextureView* view = tex->GetOrCreateView(dimView, format, relativeMipIndex + firstMip, numMip, relativeSliceIndex + firstSlice, numSlice);
			if (relativeMipIndex != 0 || relativeSliceIndex != 0)
			{
				// for accesses to mips/slices using a physAddress offset we manually need to create a new view lookup
				// by default views only create a lookup for the base texture physAddress
				view->CreateLookupForSubTexture(relativeMipIndex, relativeSliceIndex);
#ifdef CEMU_DEBUG_ASSERT
				LatteTextureView* testView = LatteTextureViewLookupCache::lookup(physAddr, width, height, depth, pitch, firstMip, numMip, firstSlice, numSlice, format, dimView);
				cemu_assert(testView);
#endif
			}
			return view;
		}
		else
		{
			cemu_assert_debug(false);
		}
	}
	// create new texture
	if (allowCreateNewDataTexture == false)
		return nullptr;
	// AndWellU: log creation of new objects at the Isaac atlas phys addresses (shadowing of RT-composed content)
	{
		const uint32 phys = physAddr & ~0x700;
		if (phys == 0x144c2b00 || phys == 0x1a24dc00 || phys == 0x13de4600 || phys == 0x19f4db00 || phys == 0x146c2c00)
			cemuLog_log(LogType::Force, "AndWellUTexCreate: phys={:08x} {}x{} pitch={} fmt={:04x} tile={} frame={}", phys, width, height, pitch, (uint32)format, (uint32)tileMode, LatteGPUState.frameCounter);
	}
	LatteTextureView* view = LatteTexture_CreateTexture(dimBase, physAddr, physMipAddr, format, width, height, depth, pitch, firstMip + numMip, swizzle, tileMode, isDepth);
	LatteTexture* newTexture = view->baseTexture;
	LatteTexture_GatherTextureRelations(view->baseTexture);
	LatteTexture_UpdateTextureFromDynamicChanges(view->baseTexture);
	// delete any individual smaller slices/mips that have become redundant
	LatteTexture_DeleteAbsorbedSubtextures(view->baseTexture);
	// create view
	sint32 relativeMipIndex;
	sint32 relativeSliceIndex;
	VIEWCOMPATIBILITY viewCompatibility = LatteTexture_CanTextureBeRepresentedAsView(newTexture, physAddr, width, height, pitch, dimView, format, isDepth, firstMip, numMip, firstSlice, numSlice, relativeMipIndex, relativeSliceIndex);
	cemu_assert(viewCompatibility == VIEW_COMPATIBLE);
	return view->baseTexture->GetOrCreateView(dimView, format, relativeMipIndex + firstMip, numMip, relativeSliceIndex + firstSlice, numSlice);
}

LatteTextureView* LatteTC_LookupTextureByData(MPTR physAddr, sint32 width, sint32 height, sint32 pitch, sint32 firstMip, sint32 numMip, sint32 firstSlice, sint32 numSlice, sint32* searchIndex)
{
	cemu_assert_debug(firstMip == 0);
	sint32 cSearchIndex = 0;
	loopItrMemOccupancyBuckets(physAddr, physAddr+1)
	{
		auto& bucket = list_texMemOccupancyBucket[bucketIndex];
		for (sint32 i = 0; i < bucket.size(); i++)
		{
			if (bucket[i].addrStart == physAddr)
			{
				LatteTexture* tex = bucket[i].sliceMipInfo->texture;
				if (tex->physAddress == physAddr && tex->pitch == pitch)
				{
					if (firstSlice >= 0 && firstSlice < (tex->depth))
					{
						if (cSearchIndex >= *searchIndex)
						{
							(*searchIndex)++;
							return tex->baseView;
						}
						cSearchIndex++;
					}
				}
			}
		}
	}

	return nullptr;
}

void LatteTC_LookupTexturesByPhysAddr(MPTR physAddr, std::vector<LatteTexture*>& list_textures)
{
	sint32 cSearchIndex = 0;
	loopItrMemOccupancyBuckets(physAddr, physAddr + 1)
	{
		for (sint32 i = 0; i < list_texMemOccupancyBucket[bucketIndex].size(); i++)
		{
			if (list_texMemOccupancyBucket[bucketIndex][i].addrStart == physAddr)
			{
				LatteTexture* tex = list_texMemOccupancyBucket[bucketIndex][i].sliceMipInfo->texture;
				if (tex->physAddress == physAddr)
				{
					vectorAppendUnique(list_textures, tex);
				}
			}
		}
	}
}

// return or create a view, requires existing base texture. Returns nullptr if it doesn't exist yet
LatteTextureView* LatteTC_GetTextureSliceViewOrTryCreate(MPTR srcImagePtr, MPTR srcMipPtr, Latte::E_GX2SURFFMT srcFormat, Latte::E_HWTILEMODE srcTileMode, uint32 srcWidth, uint32 srcHeight, uint32 srcDepth, uint32 srcPitch, uint32 srcSwizzle, uint32 srcSlice, uint32 srcMip, const bool requireExactResolution)
{
	LatteTextureView* sourceView;
	if(requireExactResolution == false)
		sourceView = LatteTextureViewLookupCache::lookupSliceMinSize(srcImagePtr, srcWidth, srcHeight, srcPitch, srcMip, srcSlice, srcFormat);
	else
		sourceView = LatteTextureViewLookupCache::lookupSlice(srcImagePtr, srcWidth, srcHeight, srcPitch, srcMip, srcSlice, srcFormat);
	if (sourceView)
		return sourceView;
	return LatteTexture_CreateMapping(srcImagePtr, srcMipPtr, srcWidth, srcHeight, srcDepth, srcPitch, srcTileMode, srcSwizzle, srcMip, 1, srcSlice, 1, srcFormat, srcDepth > 1 ? Latte::E_DIM::DIM_2D_ARRAY : Latte::E_DIM::DIM_2D, Latte::E_DIM::DIM_2D, false, false);
}

void LatteTexture_UpdateTextureFromDynamicChanges(LatteTexture* texture)
{
	if (!s_wyInDeferredSyncFlush && s_wyHasDeferredRtSync.load(std::memory_order_relaxed))
		LatteTexture_FlushAllDeferredRtSyncs(texture);
	WyUnregisterDeferredRtSync(texture);
	WyUpdateTextureFromDynamicChangesImpl(texture, false, 0, 0, 0, 0);
}

void LatteTexture_FlushDeferredRtSync(LatteTexture* tex)
{
	// Hold the recursive mutex for the whole flush so texture destruction (which unregisters under
	// the same mutex) cannot free the texture between unlocking and processing it.
	std::lock_guard<std::recursive_mutex> lk(s_wyDeferredRtSyncMutex);
	if (!tex || !tex->wySyncDeferred.load(std::memory_order_relaxed) || s_wyInDeferredSyncFlush)
		return;
	tex->wySyncDeferred.store(false, std::memory_order_relaxed);
	auto it = std::find(s_wyDeferredRtSyncs.begin(), s_wyDeferredRtSyncs.end(), tex);
	if (it != s_wyDeferredRtSyncs.end())
		s_wyDeferredRtSyncs.erase(it);
	s_wyHasDeferredRtSync.store(!s_wyDeferredRtSyncs.empty(), std::memory_order_relaxed);
	if (!tex->reloadFromDynamicTextures)
		return;
	s_wyInDeferredSyncFlush = true;
	WyUpdateTextureFromDynamicChangesImpl(tex, false, 0, 0, 0, 0);
	tex->reloadFromDynamicTextures = false;
	s_wyInDeferredSyncFlush = false;
}

void LatteTexture_FlushAllDeferredRtSyncs(LatteTexture* exceptTex)
{
	if (s_wyInDeferredSyncFlush)
		return;
	// Keep the mutex held while syncing so destructors wait instead of freeing a pending texture.
	std::lock_guard<std::recursive_mutex> lk(s_wyDeferredRtSyncMutex);
	if (!s_wyHasDeferredRtSync.load(std::memory_order_relaxed))
		return;
	std::vector<LatteTexture*> toSync;
	size_t idx = 0;
	while (idx < s_wyDeferredRtSyncs.size())
	{
		LatteTexture* t = s_wyDeferredRtSyncs[idx];
		if (!t || !t->wySyncDeferred.load(std::memory_order_relaxed))
		{
			s_wyDeferredRtSyncs.erase(s_wyDeferredRtSyncs.begin() + (ptrdiff_t)idx);
			continue;
		}
		if (t == exceptTex)
		{
			++idx;
			continue;
		}
		s_wyDeferredRtSyncs.erase(s_wyDeferredRtSyncs.begin() + (ptrdiff_t)idx);
		t->wySyncDeferred.store(false, std::memory_order_relaxed);
		toSync.push_back(t);
	}
	s_wyHasDeferredRtSync.store(!s_wyDeferredRtSyncs.empty(), std::memory_order_relaxed);
	s_wyInDeferredSyncFlush = true;
	for (LatteTexture* t : toSync)
	{
		if (t->reloadFromDynamicTextures)
		{
			WyUpdateTextureFromDynamicChangesImpl(t, false, 0, 0, 0, 0);
			t->reloadFromDynamicTextures = false;
		}
	}
	s_wyInDeferredSyncFlush = false;
}

void LatteTexture_ConsumeDeferredRtSyncClipped(LatteTexture* tex, sint32 covX0, sint32 covY0, sint32 covX1, sint32 covY1)
{
	std::lock_guard<std::recursive_mutex> lk(s_wyDeferredRtSyncMutex);
	if (!tex || !tex->wySyncDeferred.load(std::memory_order_relaxed) || s_wyInDeferredSyncFlush)
		return;
	tex->wySyncDeferred.store(false, std::memory_order_relaxed);
	auto it = std::find(s_wyDeferredRtSyncs.begin(), s_wyDeferredRtSyncs.end(), tex);
	if (it != s_wyDeferredRtSyncs.end())
		s_wyDeferredRtSyncs.erase(it);
	s_wyHasDeferredRtSync.store(!s_wyDeferredRtSyncs.empty(), std::memory_order_relaxed);
	if (!tex->reloadFromDynamicTextures)
		return;
	s_wyInDeferredSyncFlush = true;
	WyUpdateTextureFromDynamicChangesImpl(tex, true, covX0, covY0, covX1, covY1);
	tex->reloadFromDynamicTextures = false;
	s_wyInDeferredSyncFlush = false;
}

void LatteTexture_UpdateDataToLatest(LatteTexture* texture)
{
	if (s_wyHasDeferredRtSync.load(std::memory_order_relaxed))
		LatteTexture_FlushAllDeferredRtSyncs(nullptr);
	// AndWellU: skip RAM reload when content was populated via relation-sync from a GPU-written same-phys counterpart (RAM is stale by design)
	// Isaac compose surfaces (1024-wide RGBA8, the room background chain) are CPU-composited
	// every frame from readback content; their light hash (32 samples) never detects the writes
	// (composited pixels ~= GPU output), and the FBO-cache bypasses the attachment reload path.
	// Force the RAM->GPU reload for exactly this surface shape, regardless of hash or sync flags.
	// The same memory is aliased under several tile modes: the RT view (TM_1D_TILED_THIN1), the
	// GX2CopySurface pair (thin1 variants) and the sampling view (TM_LINEAR_ALIGNED) - accept all.
	// OE316: the forced reload turned out to be destructive. The compose surfaces are written by
	// GX2 draws every frame (FBO 144c2b00 -> 035d quad) and then mirrored into the sampling alias by
	// relation-sync. Their RAM image is not a valid image of that content (a raw dump of it is a flat
	// grey), so re-uploading it erased the freshly composed room background and left a uniform grey
	// wall/floor with only the shadow overlay on top. Disabled, kept behind a switch for A/B tests.
	static constexpr bool kAndWellUForceComposeReload = false;
	bool wyIsaacCompose = kAndWellUForceComposeReload &&
		texture->format == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM &&
		texture->width == 1024 && texture->height >= 256 && texture->height <= 512 &&
		texture->depth == 1 && texture->mipLevels == 1 &&
		(texture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED ||
		 texture->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 ||
		 texture->tileMode == Latte::E_HWTILEMODE::TM_2D_TILED_THIN1);
	static std::atomic<uint32> s_wyRtSyncLog{0};
	if (wyIsaacCompose && s_wyRtSyncLog.fetch_add(1) < 3)
		cemuLog_log(LogType::Force, "AndWellURTSync: frame {} addr {:08x} {}x{} forced RAM->GPU reload", LatteGPUState.frameCounter, texture->physAddress, texture->width, texture->height);
	if (wyIsaacCompose)
	{
		LatteTexture_ReloadData(texture);
	}
	else if (LatteTC_HasTextureChanged(texture))
	{
		const bool wyGuardBlocksReload = LatteTexture_GuardBlocksRamReload("latest", texture);
		if (!wyGuardBlocksReload && (texture->enableReadback || !texture->wyDynSynced || !LatteTexture_IsGuardEnabled()))
			LatteTexture_ReloadData(texture);
	}

	if (texture->reloadFromDynamicTextures)
	{
		LatteTexture_UpdateCacheFromDynamicTextures(texture);
		texture->reloadFromDynamicTextures = false;
	}
}

void LatteTexture_UpdateDataToLatestDeferRt(LatteTexture* texture)
{
	if (s_wyHasDeferredRtSync.load(std::memory_order_relaxed))
		LatteTexture_FlushAllDeferredRtSyncs(texture);
	if (LatteTC_HasTextureChanged(texture))
	{
		const bool wyGuardBlocksReload = LatteTexture_GuardBlocksRamReload("defer", texture);
		if (wyGuardBlocksReload)
		{
			// suppressed: GPU-resident content must not be overwritten by stale RAM
		}
		else if (texture->enableReadback || !texture->wyDynSynced || !LatteTexture_IsGuardEnabled())
		{
			WyUnregisterDeferredRtSync(texture);
			LatteTexture_ReloadData(texture);
		}
	}
	if (texture->reloadFromDynamicTextures)
	{
		if (WyCanDeferRtSync(texture))
		{
			if (!texture->wySyncDeferred.load(std::memory_order_relaxed))
			{
				std::lock_guard<std::recursive_mutex> lk(s_wyDeferredRtSyncMutex);
				if (!texture->wySyncDeferred.load(std::memory_order_relaxed))
				{
					texture->wySyncDeferred.store(true, std::memory_order_relaxed);
					if (std::find(s_wyDeferredRtSyncs.begin(), s_wyDeferredRtSyncs.end(), texture) == s_wyDeferredRtSyncs.end())
						s_wyDeferredRtSyncs.push_back(texture);
					s_wyHasDeferredRtSync.store(true, std::memory_order_relaxed);
				}
			}
		}
		else
		{
			WyUnregisterDeferredRtSync(texture);
			LatteTexture_UpdateCacheFromDynamicTextures(texture);
			texture->reloadFromDynamicTextures = false;
		}
	}
}

LatteTextureSliceMipInfo* LatteTexture::GetSliceMipArrayEntry(sint32 sliceIndex, sint32 mipIndex)
{
	return sliceMipInfo + GetSliceMipArrayIndex(sliceIndex, mipIndex);
}

std::vector<LatteTexture*> sAllTextures; // entries can be nullptr
std::vector<size_t> sAllTextureFreeIndices;

void _AddTextureToGlobalList(LatteTexture* tex)
{
	if (sAllTextureFreeIndices.empty())
	{
		tex->globalListIndex = sAllTextures.size();
		sAllTextures.emplace_back(tex);
		return;
	}
	size_t index = sAllTextureFreeIndices.back();
	sAllTextureFreeIndices.pop_back();
	sAllTextures[index] = tex;
	tex->globalListIndex = index;
}

void _RemoveTextureFromGlobalList(LatteTexture* tex)
{
	cemu_assert_debug(tex->globalListIndex >= 0 && tex->globalListIndex < sAllTextures.size());
	cemu_assert_debug(sAllTextures[tex->globalListIndex] == tex);
	if (tex->globalListIndex + 1 == sAllTextures.size())
	{
		// if the index is at the end, make the list smaller instead of freeing the index
		sAllTextures.pop_back();
		return;
	}
	sAllTextures[tex->globalListIndex] = nullptr;
	sAllTextureFreeIndices.emplace_back(tex->globalListIndex);
}

std::vector<LatteTexture*>& LatteTexture::GetAllTextures()
{
	return sAllTextures;
}

bool LatteTexture_GX2FormatHasStencil(bool isDepth, Latte::E_GX2SURFFMT format)
{
	if (!isDepth)
		return false;
	return format == Latte::E_GX2SURFFMT::D24_S8_UNORM ||
		   format == Latte::E_GX2SURFFMT::D24_S8_FLOAT ||
		   format == Latte::E_GX2SURFFMT::D32_S8_FLOAT;
}

bool LatteTexture_ShouldEnableReadback(MPTR physAddress, Latte::E_GX2SURFFMT format, Latte::E_HWTILEMODE tileMode, uint32 width, uint32 height, uint32 depth, uint32 mipLevels, bool isDepth)
{
	bool isMEM1 = physAddress >= MEMORY_MEM1_AREA_ADDR && physAddress < (MEMORY_MEM1_AREA_ADDR + MEMORY_MEM1_AREA_SIZE);
	if (tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED)
		return true;
	// small tiled render targets holding values read by the CPU
	if (tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 && !isDepth && depth == 1 && mipLevels == 1)
	{
		// Cars 3 exposure
		if (format == Latte::E_GX2SURFFMT::R32_FLOAT && width == 1 && height <= 8)
			return true;
		// Xenoblade Chronicles X luminance, 1x1 but allocated as 16x8
		if (format == Latte::E_GX2SURFFMT::R16_FLOAT && width == 16 && height == 8 && !isMEM1)
			return true;
	}
	else if (tileMode == Latte::E_HWTILEMODE::TM_2D_TILED_THIN1  && !isDepth && depth == 1 && mipLevels == 1)
	{
		// Tekken Tag 2 luminance texture, too generic to always enable it
		if (width == 64 && height == 64 && format == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM && CafeSystem::GetForegroundTitleCompatibility() == CafeSystem::TitleCompatibility::TekkenTagTournament2)
			return true;
	}
	// AndWellU: The Binding of Isaac composites its room background (walls+floor) on the CPU from the
	// GPU output of the previous frame. The 1024-wide RGBA8 1D-tiled compose surfaces act as render
	// targets whose RAM content is read back every frame, so the GPU result must be mirrored to RAM.
	if (tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 && !isDepth && depth == 1 && mipLevels == 1 &&
		format == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM && width == 1024 && height >= 256 && height <= 512)
		return true;
	return false;
}

LatteTexture::LatteTexture(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle,
	Latte::E_HWTILEMODE tileMode, bool isDepth)
{
	_AddTextureToGlobalList(this);
	if (depth < 1)
		depth = 1;
	// setup texture object
	this->physAddress = physAddress;
	this->dim = dim;
	this->format = format;
	this->width = width;
	this->height = height;
	this->depth = depth;
	this->swizzle = swizzle;
	this->pitch = pitch;
	this->mipLevels = mipLevels;
	this->tileMode = tileMode;
	this->isDepth = isDepth;
	this->hasStencil = LatteTexture_GX2FormatHasStencil(isDepth, format);
	this->physMipAddress = physMipAddress;
	this->lastUpdateEventCounter = LatteTexture_getNextUpdateEventCounter();
	this->lastWriteEventCounter = LatteTexture_getNextUpdateEventCounter();

	// handle graphic pack overwrite rules
	for (const auto& gp : GraphicPack2::GetActiveGraphicPacks())
	{
		for (const auto& rule : gp->GetTextureRules())
		{
			if (!rule.filter_settings.format_whitelist.empty() && std::find(rule.filter_settings.format_whitelist.begin(), rule.filter_settings.format_whitelist.end(), (uint32)format) == rule.filter_settings.format_whitelist.end())
				continue;

			if (!rule.filter_settings.format_blacklist.empty() && std::find(rule.filter_settings.format_blacklist.begin(), rule.filter_settings.format_blacklist.end(), (uint32)format) != rule.filter_settings.format_blacklist.end())
				continue;

			if (!rule.filter_settings.tilemode_whitelist.empty() && std::find(rule.filter_settings.tilemode_whitelist.begin(), rule.filter_settings.tilemode_whitelist.end(), (int)tileMode) == rule.filter_settings.tilemode_whitelist.end())
				continue;

			if (!rule.filter_settings.tilemode_blacklist.empty() && std::find(rule.filter_settings.tilemode_blacklist.begin(), rule.filter_settings.tilemode_blacklist.end(), (int)tileMode) != rule.filter_settings.tilemode_blacklist.end())
				continue;

			if (rule.filter_settings.width != -1 && rule.filter_settings.width != width)
				continue;
			if (rule.filter_settings.height != -1 && rule.filter_settings.height != height)
				continue;
			if (rule.filter_settings.depth != -1 && rule.filter_settings.depth != depth)
				continue;
			if (rule.filter_settings.inMEM1 == GraphicPack2::TextureRule::FILTER_SETTINGS::MEM1_FILTER::OUTSIDE && mmuRange_MEM1.containsAddress(this->physAddress))
				continue;
			if (rule.filter_settings.inMEM1 == GraphicPack2::TextureRule::FILTER_SETTINGS::MEM1_FILTER::INSIDE && !mmuRange_MEM1.containsAddress(this->physAddress))
				continue;

			this->overwriteInfo.width = width;
			this->overwriteInfo.height = height;
			this->overwriteInfo.depth = depth;

			if (rule.overwrite_settings.width != -1)
			{
				this->overwriteInfo.hasResolutionOverwrite = true;
				this->overwriteInfo.width = rule.overwrite_settings.width;
			}
			if (rule.overwrite_settings.height != -1)
			{
				this->overwriteInfo.hasResolutionOverwrite = true;
				this->overwriteInfo.height = rule.overwrite_settings.height;
			}
			if (rule.overwrite_settings.depth != -1)
			{
				this->overwriteInfo.hasResolutionOverwrite = true;
				this->overwriteInfo.depth = rule.overwrite_settings.depth;
			}
			if (rule.overwrite_settings.format != -1)
			{
				this->overwriteInfo.hasFormatOverwrite = true;
				this->overwriteInfo.format = rule.overwrite_settings.format;
			}
			if (rule.overwrite_settings.lod_bias != -1)
			{
				this->overwriteInfo.hasLodBias = true;
				this->overwriteInfo.lodBias = rule.overwrite_settings.lod_bias;
			}
			if (rule.overwrite_settings.relative_lod_bias != -1)
			{
				this->overwriteInfo.hasRelativeLodBias = true;
				this->overwriteInfo.relativeLodBias = rule.overwrite_settings.relative_lod_bias;
			}
			if (rule.overwrite_settings.anistropic_value != -1)
			{
				this->overwriteInfo.anisotropicLevel = rule.overwrite_settings.anistropic_value;
			}
		}
	}
	this->enableReadback = LatteTexture_ShouldEnableReadback(physAddress, format, tileMode, width, height, depth, mipLevels, isDepth);
#ifdef __ANDROID__
	// Generic internal render-target resolution scale (debug.andwellu.renderscale, e.g. 1.5 for 720p->1080p).
	// Applies uniformly to uncompressed non-readback 2D/2D_ARRAY textures in MEM1 (Wii U eDRAM RT pool)
	// unless already overridden by a graphic pack rule. Preserves integer floor ratio for mip halving.
	if (!this->overwriteInfo.hasResolutionOverwrite && !this->enableReadback &&
		(!isDepth || (WyRsDiag::DepthScaleAllowed() && !WyRsDiag::IsDepthScaleDenied(this->physAddress, width, height))) &&
		(mmuRange_MEM1.containsAddress(this->physAddress) ||
			(WyRs_Mem2Full() && width >= 1280 && height >= 720 && mmuRange_MEM2.containsAddress(this->physAddress)) ||
			(WyRs_Mem2Rt() && WyRsDiag::InFboColorCreate() && width >= 1280 && height >= 720 && mmuRange_MEM2.containsAddress(this->physAddress))) &&
		!Latte::IsCompressedFormat(format) &&
		(dim == Latte::E_DIM::DIM_2D || dim == Latte::E_DIM::DIM_2D_ARRAY) &&
		tileMode != Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED &&
		width >= 16 && height >= 16)
	{
		static const float s_wyRenderScale = []() -> float {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.renderscale", p) <= 0 || p[0] == '\0')
				return 1.0f;
			char* end = nullptr;
			const float v = std::strtof(p, &end);
			if (end == p || v < 0.5f || v > 4.0f || std::abs(v - 1.0f) < 1e-3f)
				return 1.0f;
			cemuLog_log(LogType::Force, "WyRenderScale: enabled scale={:.3f} rsfilter={}", v, WyRs_FilterMode());
			return v;
		}();
		if (s_wyRenderScale != 1.0f)
		{
			const sint32 newW = std::max(1, (sint32)std::floor((double)width * (double)s_wyRenderScale + 1e-4));
			const sint32 newH = std::max(1, (sint32)std::floor((double)height * (double)s_wyRenderScale + 1e-4));
			const int filterMode = WyRs_FilterMode();
			bool passFilter = true;
			if (filterMode == 1)
				passFilter = (width == 1280 && height == 720);
			else if (filterMode == 2)
				passFilter = (((uint32)format & 0xFF) != 0x1A);
			else if (filterMode == 3)
				passFilter = (width == 1280 && height == 720 &&
					((uint32)format == (uint32)Latte::E_GX2SURFFMT::R11_G11_B10_FLOAT || (uint32)format == (uint32)Latte::E_GX2SURFFMT::D32_FLOAT));
			else if (filterMode == 4)
				passFilter = !isDepth;
			else if (filterMode == 5)
				// B1 diagnostic: keep full-screen main depth scaled, leave smaller depth targets
				// (shadow cascades such as 640x360/320x180/160x90/96x45) at guest resolution.
				passFilter = !isDepth || (width >= 1280 && height >= 720);
			else if (filterMode == 6)
				// T2 diagnostic: keep 64x64 cubemap/probe faces at guest resolution on both sides
				// (their color counterpart lives in MEM2 and is unscaled by the MEM1 rule).
				passFilter = !(width == 64 && height == 64);
			if (!passFilter)
			{
				WyRs_StatLog("filtered", physAddress, (uint32)format, isDepth, width, height, width, height, (uint32)tileMode, mipLevels);
			}
			else
			{
				// A scaled-down image must still be able to hold the original mip chain
				// (e.g. 16x16 with 5 mips cannot shrink to 8x8: that image only supports 4 mips).
				int maxMipLevels = 1;
				sint32 minDim = std::min(newW, newH);
				while (minDim > 1)
				{
					minDim >>= 1;
					maxMipLevels++;
				}
				if ((uint32)maxMipLevels >= mipLevels)
				{
					this->overwriteInfo.hasResolutionOverwrite = true;
					this->overwriteInfo.width = newW;
					this->overwriteInfo.height = newH;
					this->overwriteInfo.depth = depth;
					WyRs_StatLog("scaled", physAddress, (uint32)format, isDepth, width, height, newW, newH, (uint32)tileMode, mipLevels);
					if (!mmuRange_MEM1.containsAddress(this->physAddress))
					{
						static std::atomic<uint32> s_wyMem2LogN{ 0 };
						if (s_wyMem2LogN.fetch_add(1, std::memory_order_relaxed) < 48)
							cemuLog_log(LogType::Force, "[RSMEM2] phys={:08x} {}x{} -> {}x{} fmt={:04x} dep={} tm={} dim={} m={}",
								physAddress, width, height, newW, newH, (uint32)format, isDepth ? 1 : 0, (int)tileMode, (int)dim, mipLevels);
					}
					static std::atomic<uint32> s_rsLogN{ 0 };
					const uint32 li = s_rsLogN.fetch_add(1, std::memory_order_relaxed);
					if (li < 48)
						cemuLog_log(LogType::Force, "WyRenderScale #{}: phys={:08x} {}x{} -> {}x{} fmt={:04x} dep={} tm={} dim={} d={} m={}",
							li, physAddress, width, height, newW, newH, (uint32)format, isDepth ? 1 : 0, (int)tileMode, (int)dim, depth, mipLevels);
				}
				else
				{
					WyRs_StatLog("skip_mip", physAddress, (uint32)format, isDepth, width, height, width, height, (uint32)tileMode, mipLevels);
					static std::atomic<uint32> s_rsSkipLogN{ 0 };
					const uint32 li = s_rsSkipLogN.fetch_add(1, std::memory_order_relaxed);
					if (li < 16)
						cemuLog_log(LogType::Force, "WyRenderScale skip mip-chain: phys={:08x} {}x{} scale={:.3f} m={} maxMips={}",
							physAddress, width, height, s_wyRenderScale, mipLevels, (uint32)maxMipLevels);
				}
			}
		}
	}
	// OE-A2 diagnostic only: opt-in 720->540 internal main-screen RT area A/B (GamePad textures are not 1280x720)
	if (dim == Latte::E_DIM::DIM_2D && width == 1280 && height == 720 && !this->overwriteInfo.hasResolutionOverwrite &&
		(format == Latte::E_GX2SURFFMT::R11_G11_B10_FLOAT || format == Latte::E_GX2SURFFMT::D32_FLOAT))
	{
		static const bool s_wyRt540Diag = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.rt540diag", p) > 0 && p[0] == '1';
		}();
		if (s_wyRt540Diag)
		{
			this->overwriteInfo.hasResolutionOverwrite = true;
			this->overwriteInfo.width = 960;
			this->overwriteInfo.height = 540;
			this->overwriteInfo.depth = depth;
		}
	}
#endif

	// calculate number of potential mip levels (from effective size)
	sint32 effectiveWidth = width;
	sint32 effectiveHeight = height;
	sint32 effectiveDepth = depth;
	if (this->overwriteInfo.hasResolutionOverwrite)
	{
		effectiveWidth = this->overwriteInfo.width;
		effectiveHeight = this->overwriteInfo.height;
		effectiveDepth = this->overwriteInfo.depth;
	}
	this->maxPossibleMipLevels = 1;
	if (dim != Latte::E_DIM::DIM_3D)
	{
		for (sint32 i = 0; i < 20; i++)
		{
			if ((effectiveWidth >> i) <= 1 && (effectiveHeight >> i) <= 1)
			{
				this->maxPossibleMipLevels = i + 1;
				break;
			}
		}
	}
	else
	{
		for (sint32 i = 0; i < 20; i++)
		{
			if ((effectiveWidth >> i) <= 1 && (effectiveHeight >> i) <= 1 && (effectiveDepth >> i) <= 1)
			{
				this->maxPossibleMipLevels = i + 1;
				break;
			}
		}
	}
}

LatteTexture::~LatteTexture()
{
	WyUnregisterDeferredRtSync(this);
	_RemoveTextureFromGlobalList(this);
	cemu_assert_debug(baseView == nullptr);
	cemu_assert_debug(views.empty());
};

// sync texture data between overlapping textures
void LatteTexture_UpdateCacheFromDynamicTextures(LatteTexture* textureDest)
{
	LatteTexture_UpdateTextureFromDynamicChanges(textureDest);
}

void LatteTexture_MarkConnectedTexturesForReloadFromDynamicTextures(LatteTexture* texture)
{
	for (auto& it : texture->list_compatibleRelations)
	{
		LatteTexture* connectedTexture = (texture == it->baseTexture) ? it->subTexture : it->baseTexture;
		connectedTexture->reloadFromDynamicTextures = true;
	}
}

void LatteTexture_TrackTextureGPUWrite(LatteTexture* texture, uint32 slice, uint32 mip, uint64 eventCounter, uint8 wyKind)
{
	LatteTexture_MarkDynamicTextureAsChanged(texture->baseView, slice, mip, eventCounter, wyKind);
	LatteTC_FlagSliceAsGPUUpdated(texture, slice, mip);
	texture->lastUnflushedRTDrawcallIndex = LatteGPUState.drawCallCounter;
}
