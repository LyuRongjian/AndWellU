#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteDraw.h"
#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Common/cpu_features.h"
#include <chrono>
#include <cstdlib>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#include <unistd.h>
#endif

using Clock = std::chrono::steady_clock;

extern std::atomic<uint32> g_wySubpassPpMergeTotal;

static uint64 WyTextureApproxBytes(const LatteTexture* texture);

// AndWellU fix15j/k texture diagnostics are opt-in only. When disabled, skip all
// per-draw tracking, fingerprint scans and log output (zero steady-state cost).
bool LatteTexture_WyDiagEnabled()
{
	static const bool s_enabled = []()
	{
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = {};
		if (__system_property_get("debug.andwellu.texdiag", p) > 0 && p[0] == '1')
			return true;
#endif
		const char* env = getenv("ANDWELLU_TEXDIAG");
		return env && env[0] == '1';
	}();
	return s_enabled;
}

// AndWellU fix15i-diag: observation-only lifecycle history (never used by eviction predicates)
struct WyDiagDeletedInfo
{
	uint64 id{ 0 };
	uint32 tick{ 0 };
	uint32 frame{ 0 };
	uint32 width{ 0 };
	uint32 height{ 0 };
	uint16 fmt{ 0 };
	uint32 mips{ 0 };
	// fix15j-diag: full recreate key + last successful upload-source fingerprint
	MPTR physMipAddress{ 0 };
	uint32 dim{ 0 };
	uint32 depth{ 0 };
	uint32 pitch{ 0 };
	uint32 swizzle{ 0 };
	uint32 tileMode{ 0 };
	bool isDepth{ false };
	bool hashEligible{ false };
	bool uploadHashValid{ false };
	uint64 uploadHash{ 0 };
	uint32 uploadHashBytes{ 0 };
	// fix15k-diag: payload digest + read coverage + skip evidence
	bool payloadHashValid{ false };
	uint64 payloadHash{ 0 };
	uint32 payloadHashBytes{ 0 };
	uint32 srcSkipMask{ 0 };
	uint32 payloadSkipMask{ 0 };
	uint32 readTrackedSlices{ 0 };
	uint32 readUntrackedSlices{ 0 };
	uint32 readOverrunSlices{ 0 };
	uint32 readMaxSpan{ 0 };
	uint32 readMaxOverrun{ 0 };
	uint32 readOps{ 0 };
};
static std::unordered_map<MPTR, WyDiagDeletedInfo> s_wyDiagLastDeleted;
static uint64 s_wyDiagNextId = 0;
static uint64 s_wyDiagDeleteLogCount = 0;

static bool WyDiagSameTextureKey(const WyDiagDeletedInfo& prev, const LatteTexture* texture)
{
	return prev.physMipAddress == texture->physMipAddress &&
		prev.dim == (uint32)texture->dim && prev.depth == (uint32)texture->depth &&
		prev.pitch == (uint32)texture->pitch && prev.swizzle == (uint32)texture->swizzle &&
		prev.tileMode == (uint32)texture->tileMode && prev.isDepth == texture->isDepth &&
		prev.width == (uint32)texture->width && prev.height == (uint32)texture->height &&
		prev.fmt == (uint16)texture->format && prev.mips == (uint32)texture->mipLevels;
}

void LatteTexture_WyDiagOnCreateBegin(LatteTexture* texture)
{
	if (!texture || !LatteTexture_WyDiagEnabled())
		return;
	texture->wyDiagId = ++s_wyDiagNextId;
	texture->wyDiagCreateFrame = LatteGPUState.frameCounter;
	texture->wyDiagLastDrawFrame = 0;
	texture->wyDiagLastDrawTick = 0;
	texture->wyDiagDrawUseCount = 0;
	texture->wyDiagSeenDraw = false;
	texture->wyDiagRecreateOfId = 0;
	texture->wyDiagRecreateSameKey = false;
	texture->wyDiagRecreatedTouchMask = 0;
	texture->wyDiagUploadHashEligible = false;
	texture->wyDiagUploadHashValid = false;
	texture->wyDiagPayloadHashEligible = false;
	texture->wyDiagPayloadHashValid = false;
	auto it = s_wyDiagLastDeleted.find(texture->physAddress);
	if (it != s_wyDiagLastDeleted.end())
	{
		const WyDiagDeletedInfo& prev = it->second;
		texture->wyDiagRecreateOfId = prev.id;
		texture->wyDiagRecreateSameKey = WyDiagSameTextureKey(prev, texture);
	}
}

void LatteTexture_WyDiagOnCreate(LatteTexture* texture)
{
	if (!texture || !LatteTexture_WyDiagEnabled())
		return;
	auto it = s_wyDiagLastDeleted.find(texture->physAddress);
	if (it != s_wyDiagLastDeleted.end())
	{
		const WyDiagDeletedInfo& prev = it->second;
		const uint32 l_nowTick = LatteGPUState.currentDrawCallTick;
		const uint32 l_nowFrame = LatteGPUState.frameCounter;
		const bool l_sameKey = WyDiagSameTextureKey(prev, texture);
		sint32 l_hashMatch = -1;
		if (l_sameKey && prev.hashEligible && prev.uploadHashValid && texture->wyDiagUploadHashEligible && texture->wyDiagUploadHashValid)
			l_hashMatch = (prev.uploadHash == texture->wyDiagUploadHash && prev.uploadHashBytes == texture->wyDiagUploadHashBytes) ? 1 : 0;
		sint32 l_payloadMatch = -1;
		if (l_sameKey && prev.payloadHashValid && texture->wyDiagPayloadHashEligible && texture->wyDiagPayloadHashValid)
			l_payloadMatch = (prev.payloadHash == texture->wyDiagPayloadHash && prev.payloadHashBytes == texture->wyDiagPayloadHashBytes) ? 1 : 0;
		cemuLog_log(LogType::Force, "AndWellUTexDiagRecreate: id={} prevId={} phys={:08x} fmt={:04x} {}x{} mips={} allSlices={} elapsedMs={} elapsedFrames={} prevWxH={}x{} prevFmt={:04x} prevMips={} sameAddrRecreate=1 sameKey={} hashEligible={} prevUpHash={:016x} newUpHash={:016x} prevUpBytes={} newUpBytes={} uploadHashMatch={} prevPayHash={:016x} newPayHash={:016x} prevPayBytes={} newPayBytes={} payloadHashMatch={} srcSkip={} paySkip={} readTracked={} readUntracked={} readOverrun={} readMaxSpan={} readMaxOverrun={} droppedMipLines={}",
			texture->wyDiagId, prev.id, texture->physAddress, (uint32)texture->format, texture->width, texture->height, (uint32)texture->mipLevels,
			texture->wyLastReloadAllSlices ? 1 : 0, (uint32)(l_nowTick - prev.tick), (uint32)(l_nowFrame - prev.frame), prev.width, prev.height, prev.fmt, prev.mips,
			l_sameKey ? 1 : 0, (prev.hashEligible && prev.uploadHashValid && texture->wyDiagUploadHashEligible && texture->wyDiagUploadHashValid) ? 1 : 0,
			prev.uploadHash, texture->wyDiagUploadHash, prev.uploadHashBytes, texture->wyDiagUploadHashBytes, l_hashMatch,
			prev.payloadHash, texture->wyDiagPayloadHash, prev.payloadHashBytes, texture->wyDiagPayloadHashBytes, l_payloadMatch,
			texture->wyDiagSourceSkipMask, texture->wyDiagPayloadSkipMask,
			texture->wyDiagReadSlicesTracked, texture->wyDiagReadSlicesUntracked, texture->wyDiagReadSlicesOverrun,
			texture->wyDiagReadMaxSpan, texture->wyDiagReadMaxOverrun, texture->wyDiagTraceDroppedMipLines);
		texture->wyDiagRecreateOfId = prev.id;
		texture->wyDiagRecreateSameKey = l_sameKey;
		s_wyDiagLastDeleted.erase(it);
	}
}

void LatteTexture_WyDiagOnDrawTexture(LatteTexture* texture, bool wyDiagCopyTouch)
{
	if (!texture || !LatteTexture_WyDiagEnabled())
		return;
	texture->wyDiagSeenDraw = true;
	texture->wyDiagLastDrawFrame = LatteGPUState.frameCounter;
	texture->wyDiagLastDrawTick = LatteGPUState.currentDrawCallTick;
	texture->wyDiagDrawUseCount++;
	if (texture->wyDiagRecreateOfId != 0)
	{
		const uint8 l_bit = wyDiagCopyTouch ? 2 : 1;
		if ((texture->wyDiagRecreatedTouchMask & l_bit) == 0)
		{
			texture->wyDiagRecreatedTouchMask |= l_bit;
			cemuLog_log(LogType::Force, "AndWellUTexDiagRecreatedFirstTouch: id={} prevId={} kind={} frame={} tick={}",
				texture->wyDiagId, texture->wyDiagRecreateOfId, wyDiagCopyTouch ? "copy" : "draw",
				LatteGPUState.frameCounter, LatteGPUState.currentDrawCallTick);
		}
	}
}

std::unordered_set<LatteTexture*> g_allTextures;

void LatteTC_Init()
{
	cemu_assert_debug(g_allTextures.empty());
}

void LatteTC_RegisterTexture(LatteTexture* tex)
{
	g_allTextures.emplace(tex);
}

void LatteTC_UnregisterTexture(LatteTexture* tex)
{
	g_allTextures.erase(tex);
}

// sample few uint64s uniformly over memory range
uint32 _quickStochasticHash(void* texData, uint32 memRange, bool is16ByteFormat)
{
	uint64* texDataU64 = (uint64*)texData;

	uint64 hashVal = 0;
	memRange /= sizeof(uint64);

	uint32 memStep = memRange / 37; // use prime here to avoid memStep aligning nicely with pitch of texture, leading to sampling only along the border of a texture

	if (!is16ByteFormat)
	{
		for (sint32 i = 0; i < 37; i++)
		{
			hashVal += *texDataU64;
			hashVal = (hashVal << 3) | (hashVal >> 61);
			texDataU64 += memStep;
		}
	}
	else
	{
		for (sint32 i = 0; i < 37; i++)
		{
			hashVal += *texDataU64 ^ *(texDataU64 + 1); 
			hashVal = (hashVal << 3) | (hashVal >> 61);
			texDataU64 += memStep; 
		}

	}
	return (uint32)hashVal ^ (uint32)(hashVal >> 32);
}

uint32 LatteTexture_CalculateTextureDataHash(LatteTexture* hostTexture)
{
	if( hostTexture->texDataPtrHigh == hostTexture->texDataPtrLow )
	{
		return 0;
	}
	if (hostTexture->format == Latte::E_GX2SURFFMT::R11_G11_B10_FLOAT)
	{
		// this is an exotic format that usually isn't generated or updated CPU-side
		// therefore as an optimization we can risk to only check a minimal amount of bytes at the beginning of the texture data
		// updates which change the entire texture should still be detected this way
		// this also helps with a bug in BotW which seems to fill the empty areas of the textures with other data which causes unnecessary invalidations and texture reloads

		// Wonderful 101 generates this format in a 8x8x8 3D texture using tiling aperture
		if (hostTexture->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THICK && hostTexture->depth == 8 && hostTexture->width == 8 && hostTexture->height == 8)
		{
			// special case for Wonderful 101
			uint32* texDataU32 = (uint32*)memory_getPointerFromPhysicalOffset(hostTexture->texDataPtrLow);
			return texDataU32[0] ^ texDataU32[0x100/4] ^ texDataU32[0x200/4] ^ texDataU32[0x300/4]; // check the first thick slice (each slice has 0x400 bytes, with 0x100 bytes between layers)
		}
		uint32* texDataU32 = (uint32*)memory_getPointerFromPhysicalOffset(hostTexture->texDataPtrLow);
		return texDataU32[0] ^ texDataU32[1] ^ texDataU32[2] ^ texDataU32[3];
	}

	uint32 memRange = hostTexture->texDataPtrHigh - hostTexture->texDataPtrLow;
	uint32* texDataU32 = (uint32*)memory_getPointerFromPhysicalOffset(hostTexture->texDataPtrLow);
	uint32 hashVal = 0;
	uint32 pixelCount = hostTexture->width*hostTexture->height;

	bool isCompressedFormat = hostTexture->IsCompressedFormat();
	if (isCompressedFormat || hostTexture->useLightHash)
	{
		// check only 32 samples of the texture
		if (memRange < 256)
		{
			memRange /= sizeof(uint32);
			while (memRange--)
			{
				hashVal += *texDataU32;
				hashVal = (hashVal << 3) | (hashVal >> 29);
				texDataU32++;
			}
		}
		else
		{
			bool is16ByteFormat = (hostTexture->format == Latte::E_GX2SURFFMT::BC2_UNORM || 
			                       hostTexture->format == Latte::E_GX2SURFFMT::BC2_SRGB || 
			                       hostTexture->format == Latte::E_GX2SURFFMT::BC3_UNORM || 
			                       hostTexture->format == Latte::E_GX2SURFFMT::BC3_SRGB);

			hashVal = _quickStochasticHash(texDataU32, memRange, is16ByteFormat);
		}
		return hashVal;
	}


	if( pixelCount <= (700*700) )
	{
		// small texture size
		bool isCompressedFormat = hostTexture->IsCompressedFormat();
		if( isCompressedFormat == false || memRange < 0x200 )
		{
			memRange /= (4*sizeof(uint32));
			while( memRange-- )
			{
				hashVal += *texDataU32;
				hashVal = (hashVal<<3)|(hashVal>>29);
				texDataU32 += 4;
			}
		}
		else
		{
			memRange /= (32*sizeof(uint32));
			while( memRange-- )
			{
				hashVal += *texDataU32;
				hashVal = (hashVal<<3)|(hashVal>>29);
				texDataU32 += 32;
			}
		}
	}
	else if( pixelCount <= (1200*1200) )
	{
		// medium texture size
		bool isCompressedFormat = hostTexture->IsCompressedFormat();
		if( isCompressedFormat == false )
		{
			memRange /= (12*sizeof(uint32));
			while( memRange-- )
			{
				hashVal += *texDataU32;
				hashVal = (hashVal<<3)|(hashVal>>29);
				texDataU32 += 12;
			}
		}
		else
		{
			memRange /= (96*sizeof(uint32));
			while( memRange-- )
			{
				hashVal += *texDataU32;
				hashVal = (hashVal<<3)|(hashVal>>29);
				texDataU32 += 96;
			}
		}
	}
	else
	{
		// huge texture size
		bool isCompressedFormat = hostTexture->IsCompressedFormat();
		if( isCompressedFormat == false )
		{
#if BOOST_OS_WINDOWS
			if (g_CPUFeatures.x86.avx2)
			{
				__m256i h256 = { 0 };
				__m256i* readPtr = (__m256i*)texDataU32;
				memRange /= (288);
				while (memRange--)
				{
					__m256i temp = _mm256_load_si256(readPtr);
					readPtr += (288 / 32);
					h256 = _mm256_xor_si256(h256, temp);
				}
#ifdef __clang__
				hashVal = h256[0] + h256[1] + h256[2] + h256[3] + h256[4] + h256[5] + h256[6] + h256[7];
#else
				hashVal = h256.m256i_u32[0] + h256.m256i_u32[1] + h256.m256i_u32[2] + h256.m256i_u32[3] + h256.m256i_u32[4] + h256.m256i_u32[5] + h256.m256i_u32[6] + h256.m256i_u32[7];
#endif
			}
#else
			if( false ) {}
#endif
			else
			{
				memRange /= (32 * sizeof(uint64));
				uint64 h64 = 0;
				uint64* texDataU64 = (uint64*)texDataU32;
				while (memRange--)
				{
					h64 += *texDataU64;
					h64 = (h64 << 3) | (h64 >> 61);
					texDataU64 += 32;
				}
				hashVal = (h64 & 0xFFFFFFFF) + (h64 >> 32);
			}
		}
		else
		{
			memRange /= (512*sizeof(uint32));
			while( memRange-- )
			{
				hashVal += *texDataU32;
				hashVal = (hashVal<<3)|(hashVal>>29);
				texDataU32 += 512;
			}
		}
	}

	return hashVal;
}

uint64 _botwLargeTexHax = 0;

bool LatteTC_HasTextureChanged(LatteTexture* hostTexture, bool force)
{
	if (hostTexture->forceInvalidate)
	{
		force = true;
		debug_printf("Force invalidate 0x%08x\n", hostTexture->physAddress);
		hostTexture->forceInvalidate = false;
	}
	// only check each texture for updates once a frame
	// todo: Instead of relying on frames, it would be better to recheck only after any GPU wait operation occurred.
	if( hostTexture->lastDataUpdateFrameCounter == LatteGPUState.frameCounter && force == false)
		return false;
	hostTexture->lastDataUpdateFrameCounter = LatteGPUState.frameCounter;
	// we assume that certain texture properties indicate that the texture will never be written by the CPU
	bool isCPUMirroredLinear = hostTexture->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED && hostTexture->enableReadback;
	if (hostTexture->width == 1280 && !isCPUMirroredLinear && hostTexture->format != Latte::E_GX2SURFFMT::R8_UNORM && hostTexture->format != Latte::E_GX2SURFFMT::BC3_UNORM && force == false)
	{
		// todo - remove this or find a better way to handle excluded texture invalidation checks (maybe via game profile?)
		return false;
	}
	// workaround for corrupted terrain texture in BotW after video playback
	// probably would be fixed if we added support for invalidating individual slices/mips of a texture
	uint32 texDataHash = LatteTexture_CalculateTextureDataHash(hostTexture);
	if( texDataHash != hostTexture->texDataHash2 )
	{
		hostTexture->texDataHash2 = texDataHash;
		if (hostTexture->depth == 83 && hostTexture->width == 1024 && hostTexture->height == 1024)
		{
			_botwLargeTexHax = LatteGPUState.frameCounter;
		}
		return true;
	}
	if (_botwLargeTexHax != 0 && hostTexture->depth == 83 && hostTexture->width == 1024 && hostTexture->height == 1024 && _botwLargeTexHax != LatteGPUState.frameCounter)
	{
		_botwLargeTexHax = 0;
		return true;
	}
	return false;
}

// For GPU updated textures we use a lighter hash algorithm. This also resets the current hash and loses any previous untracked modifications
void LatteTC_SwitchToLightHash(LatteTexture* hostTexture)
{
	if (hostTexture->useLightHash)
		return;
	hostTexture->useLightHash = true;
	hostTexture->texDataHash2 = LatteTexture_CalculateTextureDataHash(hostTexture);
}

void LatteTC_FlagSliceAsGPUUpdated(LatteTexture* hostTexture, uint32 sliceIndex, uint32 mipIndex)
{
	// todo - track gpu updated state per slice
	hostTexture->isUpdatedOnGPU = true;
	LatteTC_SwitchToLightHash(hostTexture);
}

void LatteTC_ResetTextureChangeTracker(LatteTexture* hostTexture, bool force)
{
	if( hostTexture->lastDataUpdateFrameCounter == LatteGPUState.frameCounter && force == false)
		return;
	hostTexture->lastDataUpdateFrameCounter = LatteGPUState.frameCounter;
	LatteTC_HasTextureChanged(hostTexture, true);
}

/*
 * This function should be called whenever the texture is still used in some form (any kind of access counts)
 * The purpose of this function is to prevent garbage collection of textures that are still actively used
 */
void LatteTC_MarkTextureStillInUse(LatteTexture* texture)
{
	texture->lastAccessTick = LatteGPUState.currentDrawCallTick;
	texture->lastAccessFrameCount = LatteGPUState.frameCounter;
	// AndWellU: overlapping/compatible textures form a relation cluster (base + sub views sharing
	// physical memory and content). Propagate through the full transitive closure with an
	// independent generation stamp so cycles cannot loop and same-frame repeats do not rely on
	// lastAccessFrameCount being a proof of completed propagation.
	if (texture->list_compatibleRelations.empty())
		return;
	static uint64 s_wyInUseEpoch = 0;
	uint64 l_epoch = ++s_wyInUseEpoch;
	if (l_epoch == 0)
		l_epoch = ++s_wyInUseEpoch;
	std::vector<LatteTexture*> queue;
	queue.reserve(16);
	texture->wyInUseBfsEpoch = l_epoch;
	queue.push_back(texture);
	for (size_t q = 0; q < queue.size(); q++)
	{
		LatteTexture* cur = queue[q];
		for (LatteTextureRelation* rel : cur->list_compatibleRelations)
		{
			LatteTexture* other = (rel->baseTexture == cur) ? rel->subTexture : rel->baseTexture;
			if (!other || other->wyInUseBfsEpoch == l_epoch)
				continue;
			other->wyInUseBfsEpoch = l_epoch;
			other->lastAccessTick = LatteGPUState.currentDrawCallTick;
			other->lastAccessFrameCount = LatteGPUState.frameCounter;
			queue.push_back(other);
		}
	}
}

// check if a texture has been overwritten by another texture using GPU-writes
bool LatteTC_IsTextureDataOverwritten(LatteTexture* texture)
{
	// check overlaps
	sint32 mipLevels = texture->mipLevels;
	sint32 sliceCount = texture->depth;
	// Check every mip level: a texture is only stale when all mips/slices are outdated.
	// Checking only the first 3 mips could evict a texture whose lower mips are still live.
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
			bool isSliceMipOutdated = false;
			for (auto& overlapData : sliceMipInfo->list_dataOverlap)
			{
				if (sliceMipInfo->lastDynamicUpdate < overlapData.destMipSliceInfo->lastDynamicUpdate)
				{
					isSliceMipOutdated = true;
					break;
				}
			}
			if (isSliceMipOutdated == false)
				return false;
		}
	}
	return true;
}

// R17 Step B diagnostic hook (defined in VulkanRendererCore.cpp)
void AndWellU_R17NoteTrim(const LatteTexture* tex, bool isGpuDirty);

void LatteTexture_Delete(LatteTexture* texture, const char* wyDiagChannel)
{
	// AndWellU fix15i-diag: record which delete channel removed the instance and how recently draws referenced it
	if (LatteTexture_WyDiagEnabled())
	{
		const uint32 l_nowTick = LatteGPUState.currentDrawCallTick;
		const uint32 l_nowFrame = LatteGPUState.frameCounter;
		const uint64 l_approxMB = WyTextureApproxBytes(texture) / (1024 * 1024);
		const uint32 l_idleMs = (uint32)(l_nowTick - texture->lastAccessTick);
		const uint32 l_drawAgeMs = texture->wyDiagSeenDraw ? (uint32)(l_nowTick - texture->wyDiagLastDrawTick) : 0xFFFFFFFFu;
		const uint32 l_framesSinceDraw = texture->wyDiagSeenDraw ? (uint32)(l_nowFrame - texture->wyDiagLastDrawFrame) : 0xFFFFFFFFu;
		WyDiagDeletedInfo l_info{};
		l_info.id = texture->wyDiagId;
		l_info.tick = l_nowTick;
		l_info.frame = l_nowFrame;
		l_info.width = texture->width;
		l_info.height = texture->height;
		l_info.fmt = (uint16)texture->format;
		l_info.mips = (uint32)texture->mipLevels;
		l_info.physMipAddress = texture->physMipAddress;
		l_info.dim = (uint32)texture->dim;
		l_info.depth = (uint32)texture->depth;
		l_info.pitch = (uint32)texture->pitch;
		l_info.swizzle = (uint32)texture->swizzle;
		l_info.tileMode = (uint32)texture->tileMode;
		l_info.isDepth = texture->isDepth;
		l_info.hashEligible = texture->wyDiagUploadHashEligible;
		l_info.uploadHashValid = texture->wyDiagUploadHashValid;
		l_info.uploadHash = texture->wyDiagUploadHash;
		l_info.uploadHashBytes = texture->wyDiagUploadHashBytes;
		l_info.payloadHashValid = texture->wyDiagPayloadHashValid;
		l_info.payloadHash = texture->wyDiagPayloadHash;
		l_info.payloadHashBytes = texture->wyDiagPayloadHashBytes;
		l_info.srcSkipMask = texture->wyDiagSourceSkipMask;
		l_info.payloadSkipMask = texture->wyDiagPayloadSkipMask;
		l_info.readTrackedSlices = texture->wyDiagReadSlicesTracked;
		l_info.readUntrackedSlices = texture->wyDiagReadSlicesUntracked;
		l_info.readOverrunSlices = texture->wyDiagReadSlicesOverrun;
		l_info.readMaxSpan = texture->wyDiagReadMaxSpan;
		l_info.readMaxOverrun = texture->wyDiagReadMaxOverrun;
		l_info.readOps = texture->wyDiagReadTotalOps;
		s_wyDiagLastDeleted[texture->physAddress] = l_info;
		// fix15j-diag: recompute the source fingerprint at delete time for small mipmapped candidates
		uint64 l_delHash = 0;
		uint32 l_delBytes = 0;
		bool l_delHashValid = false;
		if (l_info.hashEligible && l_info.uploadHashValid && WyTextureApproxBytes(texture) <= 4 * 1024 * 1024)
			l_delHashValid = LatteTexture_WyDiagHashCurrentSource(texture, l_delHash, l_delBytes);
		sint32 l_delMatchesUp = -1;
		if (l_info.uploadHashValid && l_delHashValid)
			l_delMatchesUp = (l_info.uploadHash == l_delHash && l_info.uploadHashBytes == l_delBytes) ? 1 : 0;
		s_wyDiagDeleteLogCount++;
		if (s_wyDiagDeleteLogCount <= 2500 || (s_wyDiagDeleteLogCount % 25) == 0)
		{
			cemuLog_log(LogType::Force, "AndWellUTexDiagDelete: ch={} id={} phys={:08x} fmt={:04x} {}x{} mips={} approxMB={} createFrame={} frame={} lastAccFrame={} idleMs={} seenDraw={} lastDrawFrame={} drawAgeMs={} framesSinceDraw={} drawCnt={} allSlices={} gpu={} foreign={} dyn={} rb={} hashEligible={} upHash={:016x} upBytes={} upValid={} delHash={:016x} delBytes={} delValid={} delMatchesUp={} payHash={:016x} payBytes={} payValid={} srcSkip={} paySkip={} readTracked={} readUntracked={} readOverrun={} readMaxSpan={} readMaxOverrun={} readOps={}",
				wyDiagChannel ? wyDiagChannel : "?", texture->wyDiagId, texture->physAddress, (uint32)texture->format, texture->width, texture->height, (uint32)texture->mipLevels,
				l_approxMB, texture->wyDiagCreateFrame, l_nowFrame, texture->lastAccessFrameCount, l_idleMs,
				texture->wyDiagSeenDraw ? 1 : 0, texture->wyDiagLastDrawFrame, texture->wyDiagSeenDraw ? l_drawAgeMs : 0xFFFFFFFFu, texture->wyDiagSeenDraw ? l_framesSinceDraw : 0xFFFFFFFFu,
				texture->wyDiagDrawUseCount, texture->wyLastReloadAllSlices ? 1 : 0, texture->isUpdatedOnGPU ? 1 : 0, texture->wyContentNotFromOwnRam ? 1 : 0, texture->wyDynSynced ? 1 : 0, texture->enableReadback ? 1 : 0,
				l_info.hashEligible ? 1 : 0, l_info.uploadHash, l_info.uploadHashBytes, l_info.uploadHashValid ? 1 : 0, l_delHash, l_delBytes, l_delHashValid ? 1 : 0, l_delMatchesUp,
				l_info.payloadHash, l_info.payloadHashBytes, l_info.payloadHashValid ? 1 : 0, l_info.srcSkipMask, l_info.payloadSkipMask,
				l_info.readTrackedSlices, l_info.readUntrackedSlices, l_info.readOverrunSlices, l_info.readMaxSpan, l_info.readMaxOverrun, l_info.readOps);
		}
	}
	if (WyPerf_ClrBreakProfEnabled())
		WyPerf_ClrProfTouchTextureAll(texture, WYCLR_EV_DESTROY, 0);
	// AndWellU: track lifecycle of the Isaac atlas surfaces (GPU-only RT content would be lost here)
	{
		const uint32 phys = texture->physAddress;
		if (phys == 0x144c2b00 || phys == 0x1a24dc00 || phys == 0x13de4600 || phys == 0x19f4db00 || phys == 0x146c2c00)
			cemuLog_log(LogType::Force, "AndWellUTexDelete: phys={:08x} {}x{} fmt={:04x} gpuUpdated={} frame={}",
				phys, texture->width, texture->height, (uint32)texture->format, texture->isUpdatedOnGPU ? 1 : 0, LatteGPUState.frameCounter);
	}
	LatteTC_UnregisterTexture(texture);
	LatteMRT::NotifyTextureDeletion(texture);
	LatteTextureReadback_NotifyTextureDeletion(texture);
	LatteTexture_DeleteTextureRelations(texture);
	// delete views
	while (!texture->views.empty())
		delete texture->views[0];
	cemu_assert_debug(texture->views.empty());
	cemu_assert_debug(texture->baseView == nullptr);
	// free data overlap tracking
	LatteTexture_DeleteDataOverlapTracking(texture);
	// remove from lists
	LatteTexture_UnregisterTextureMemoryOccupancy(texture);
	// free memory
	if (texture->sliceMipInfo)
	{
		delete[] texture->sliceMipInfo;
		texture->sliceMipInfo = nullptr;
	}
	delete texture;
}

static bool WyTextureCacheLowMemory(uint64* outTotalKB = nullptr, uint64* outAvailKB = nullptr)
{
#ifdef __ANDROID__
	static uint64 s_lastQueryTick = 0;
	static bool s_lowMemory = false;
	static uint64 s_totalKB = 0;
	static uint64 s_availKB = 0;
	uint64 now = GetTickCount();
	if (now - s_lastQueryTick >= 1000 || s_lastQueryTick == 0)
	{
		s_lastQueryTick = now;
		FILE* f = fopen("/proc/meminfo", "r");
		if (f)
		{
			uint64 memTotal = 0, memAvail = 0, swapTotal = 0, swapFree = 0;
			char line[256];
			while (fgets(line, sizeof(line), f))
			{
				uint64 val = 0;
				if (sscanf(line, "MemTotal: %llu", &val) == 1) memTotal = val;
				else if (sscanf(line, "MemAvailable: %llu", &val) == 1) memAvail = val;
				else if (sscanf(line, "SwapTotal: %llu", &val) == 1) swapTotal = val;
				else if (sscanf(line, "SwapFree: %llu", &val) == 1) swapFree = val;
			}
			fclose(f);
			if (memTotal != 0)
			{
				s_totalKB = memTotal;
				s_availKB = memAvail;
			}
			// Own private resident memory (resident - shared): generic pressure signal that avoids
			// counting shared memfd / driver mappings (often >3GB) as unshareable heap pressure.
			uint64 rssKb = 0;
			FILE* sf = fopen("/proc/self/statm", "r");
			if (sf)
			{
				uint64 sizePages = 0, residentPages = 0, sharedPages = 0;
				const int scanned = fscanf(sf, "%llu %llu %llu", &sizePages, &residentPages, &sharedPages);
				if (scanned >= 2)
				{
					const long l_pageSize = sysconf(_SC_PAGESIZE);
					const uint64 l_pageKb = (l_pageSize > 0) ? std::max<uint64>(1, (uint64)l_pageSize / 1024) : 4;
					const uint64 privatePages = (scanned >= 3 && residentPages > sharedPages) ? (residentPages - sharedPages) : residentPages;
					rssKb = privatePages * l_pageKb; // real OS page size returns KB
				}
				fclose(sf);
			}
			const bool availLow = memTotal > 0 && memAvail * 100 < memTotal * 15;
			const bool swapLow = swapTotal > 512 * 1024 && swapFree * 100 < swapTotal * 20;
			const bool rssHigh = memTotal > 0 && rssKb * 100 > memTotal * 40;
			const bool availOk = memTotal > 0 && memAvail * 100 > memTotal * 20;
			const bool swapOk = swapTotal <= 512 * 1024 || swapFree * 100 > swapTotal * 25;
			const bool rssOk = memTotal > 0 && rssKb * 100 < memTotal * 35;
			if (s_lowMemory)
			{
				// hysteresis: only leave low-memory mode after all signals recovered with margin
				if (availOk && swapOk && rssOk)
					s_lowMemory = false;
			}
			else if (availLow || swapLow || rssHigh)
				s_lowMemory = true;
		}
	}
	if (outTotalKB)
		*outTotalKB = s_totalKB;
	if (outAvailKB)
		*outAvailKB = s_availKB;
	return s_lowMemory;
#else
	if (outTotalKB)
		*outTotalKB = 0;
	if (outAvailKB)
		*outAvailKB = 0;
	return false;
#endif
}

static bool WyTexAllowSkippedRestorable()
{
#ifdef __ANDROID__
	// fix15h escape hatch: default rule C (only full successful RAM uploads are evictable);
	// debug.andwellu.texrb=1 switches the same build to rule B (skipped/mixed with cleared==0&&error==0)
	// when C's reclaim volume turns out to be insufficient. Read once per process (requires relaunch).
	static const bool s_allow = []() {
		char l_prop[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.texrb", l_prop) > 0 && l_prop[0] == '1';
	}();
	return s_allow;
#else
	return false;
#endif
}

static bool WyTextureCanEvictToRam(const LatteTexture* texture)
{
	if (!texture || !texture->wyRamRestorable)
		return false;
	// fix15h provenance guard: a texture whose live content was ever written by a non-own-RAM source
	// (relation/dynamic copy, HLE clear, clear-as-depth, PP writeback) must not be evicted/reloaded
	// from its stale guest RAM copy. Fix15d/e/f evicted such textures and produced bright cyan blocks
	// in BOTW within 2-8 minutes; fix15g (no eviction at all) grew to 2.4GB and was LMK-killed.
	if (texture->isUpdatedOnGPU || texture->wyDynSynced || texture->enableReadback ||
		texture->wyReadbackPending || texture->wyContentNotFromOwnRam)
		return false;
	// Rule C (default): positive proof = every mip/slice uploaded from own RAM on the last reload.
	// Rule B (debug.andwellu.texrb=1): also allow skipped/mixed textures with cleared==0&&error==0;
	// this is only safe while the provenance mark above catches every non-own-RAM write.
	if (!texture->wyLastReloadAllSlices && !WyTexAllowSkippedRestorable())
		return false;
	return true;
}

static uint64 WyTextureApproxBytes(const LatteTexture* texture)
{
	uint32 bpp = 4;
	switch (texture->format)
	{
	case Latte::E_GX2SURFFMT::R8_UNORM:
	case Latte::E_GX2SURFFMT::R8_SNORM:
	case Latte::E_GX2SURFFMT::R8_UINT:
	case Latte::E_GX2SURFFMT::R8_SINT:
		bpp = 1;
		break;
	case Latte::E_GX2SURFFMT::R8_G8_UNORM:
	case Latte::E_GX2SURFFMT::R8_G8_SNORM:
	case Latte::E_GX2SURFFMT::R8_G8_UINT:
	case Latte::E_GX2SURFFMT::R8_G8_SINT:
	case Latte::E_GX2SURFFMT::R16_UNORM:
	case Latte::E_GX2SURFFMT::R16_SNORM:
	case Latte::E_GX2SURFFMT::R16_FLOAT:
		bpp = 2;
		break;
	case Latte::E_GX2SURFFMT::R16_G16_UNORM:
	case Latte::E_GX2SURFFMT::R16_G16_SNORM:
	case Latte::E_GX2SURFFMT::R16_G16_FLOAT:
	case Latte::E_GX2SURFFMT::R32_FLOAT:
		bpp = 4;
		break;
	default:
		bpp = 4;
		break;
	}
	uint64 total = 0;
	sint32 mips = std::max(1, texture->mipLevels);
	for (sint32 m = 0; m < mips; m++)
	{
		uint32 w = (uint32)std::max(1, texture->width >> m);
		uint32 h = (uint32)std::max(1, texture->height >> m);
		uint32 d = texture->Is3DTexture() ? (uint32)std::max(1, texture->depth >> m) : (uint32)std::max(1, texture->depth);
		total += (uint64)w * h * d * bpp;
	}
	return total;
}

/*
 * Checks if the texture can be dropped from the cache and if yes, delete it
 * Returns true if the texture was deleted
 */
bool LatteTC_CleanupCheckTexture(LatteTexture* texture, uint32 currentTick, bool aggressive)
{
	uint32 currentFrameCount = LatteGPUState.frameCounter;
	uint32 ticksSinceLastAccess = currentTick - texture->lastAccessTick;
	uint32 framesSinceLastAccess = currentFrameCount - texture->lastAccessFrameCount;
	if (WyTextureCanEvictToRam(texture))
	{
		// RAM-only textures are safe to be deleted since we can always restore them from RAM.
		// Exceptions (enforced by WyTextureCanEvictToRam):
		//  - wyDynSynced: RAM copy is stale by design (relation-sync from a GPU-written texture),
		//    deleting it would make the recreated texture load stale RAM -> checkerboard/cyan artifacts.
		//  - enableReadback: CPU-mirrored texture, deletion while a readback is pending loses data.
		//  - wyRamRestorable == false: last RAM reload only partially uploaded (unbacked source
		//    slices), so evicting would lose the live host content.
		// Under memory pressure keep a moderate idle window; otherwise use the upstream Cemu limits.
		const uint32 tickLimit = aggressive ? 45000 : 120000;
		const uint32 frameLimit = aggressive ? 120 : 2000;
		if (ticksSinceLastAccess >= tickLimit && framesSinceLastAccess >= frameLimit)
		{
			LatteTexture_Delete(texture, "tickIdle");
			return true;
		}
	}

	// Never evict a GPU-synced / readback / foreign-content texture through the overwrite path:
	// RAM is stale by design for wyDynSynced/foreign textures and rebuild would lose live content.
	if (texture->wyRamRestorable && !texture->wyDynSynced && !texture->enableReadback &&
		!texture->wyReadbackPending && !texture->wyContentNotFromOwnRam &&
		(LatteGPUState.currentDrawCallTick - texture->lastAccessTick) >= 100 &&
		LatteTC_IsTextureDataOverwritten(texture))
	{
		LatteTexture_Delete(texture, "overwritten");
		return true;
	}
	// if unused for more than 5 seconds, start deleting views since they are cheap to recreate
	if (ticksSinceLastAccess >= 5 * 1000 && framesSinceLastAccess >= 30)
	{
		for (sint32 i = 0; i < 3; i++)
		{
			if (texture->views.size() <= 1)
				break;
			LatteTextureView* view = texture->views[0];
			if (view == texture->baseView)
				view = texture->views[1];
			delete view;
		}
	}
	return false;
}

void LatteTexture_RefreshInfoCache();

/*
 * Scans for unused textures and deletes them
 * Called at the end of every frame
 */
void LatteTC_CleanupUnusedTextures()
{
	static size_t currentScanIndex = 0;
	static uint64 s_deletedSinceStats = 0;
	static uint64 s_trimDeletedSinceStats = 0;
	static uint64 s_trimFreedSinceStats = 0;
	static uint64 s_trimReadbackEvictSinceStats = 0;
	static uint64 s_lastTrimLogTick = 0;
	uint32 currentTick = GetTickCount();
	// Default: keep the proven Cemu idle thresholds (120s / 2000 frames). The aggressive
	// low-memory path stays opt-in only (debug.andwellu.texgc=1) because evicting BOTW's
	// streaming working set early causes reload churn and visible texture corruption.
	bool aggressive = false;
#ifdef __ANDROID__
	{
		char l_gcProp[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.texgc", l_gcProp) > 0)
			aggressive = (l_gcProp[0] == '1');
	}
#endif
	static uint64 s_cachedMemTotalKB = 0, s_cachedMemAvailKB = 0;
	static bool s_cachedLowMem = false;
	static uint32 s_lastMemCheckFrame = 0;
	if (s_lastMemCheckFrame == 0 || LatteGPUState.frameCounter >= s_lastMemCheckFrame + 15 || aggressive)
	{
		s_lastMemCheckFrame = LatteGPUState.frameCounter;
		s_cachedLowMem = WyTextureCacheLowMemory(&s_cachedMemTotalKB, &s_cachedMemAvailKB);
	}
	uint64 memTotalKB = s_cachedMemTotalKB, memAvailKB = s_cachedMemAvailKB;
	const bool lowMem = s_cachedLowMem;
	// Host-resident texture memory (driver dedicated allocations + texture chunk heaps). The
	// legacy GC required 2000 idle frames, which at 3 FPS is ~11 minutes: far too slow to stop
	// scene loading from growing dedicated allocations past the LMK threshold. Apply a dynamic
	// budget derived from total/available system memory and trim only RAM-restorable textures.
	uint64 dedicatedBytes = 0, heapAllocBytes = 0, heapTotalBytes = 0;
	const bool hasTexMemStats = g_renderer &&
		g_renderer->GetTextureMemoryStats(dedicatedBytes, heapAllocBytes, heapTotalBytes);
	const uint64 texUsedBytes = dedicatedBytes + heapAllocBytes;
	uint64 budgetBytes = 0;
	if (memTotalKB > 0)
	{
		const uint64 totalBytes = memTotalKB * 1024ULL;
		const uint64 availRawBytes = memAvailKB * 1024ULL;
		const uint64 availBytes = availRawBytes > 0 ? availRawBytes : (totalBytes * 30ULL / 100ULL);
		// MemAvailable already excludes this process's resident texture allocations. Credit
		// texUsedBytes back when computing the budget ceiling so growing the working set does
		// not shrink budgetBytes into a self-inflicted trim feedback loop.
		const uint64 availPlusTexBytes = std::min<uint64>(totalBytes, availBytes + texUsedBytes);
		// Keep a device-relative floor so an unreachable tiny target does not leave overBudget
		// permanently set and churn the trim path; floor = min(768MB, total*15%).
		const uint64 floorBytes = std::min<uint64>(768ULL * 1024ULL * 1024ULL, totalBytes * 15ULL / 100ULL);
		const uint64 variableBudget = std::min<uint64>(totalBytes * 30ULL / 100ULL, availPlusTexBytes * 45ULL / 100ULL);
		budgetBytes = std::max<uint64>(floorBytes, variableBudget);
	}
	const bool overBudget = hasTexMemStats && budgetBytes > 0 && texUsedBytes > budgetBytes;

	sint32 maxDelete = aggressive ? 64 : 1;
	sint32 scanBudget = aggressive ? 512 : 16;
	const sint64 maxDeleteMs = aggressive ? 10 : 1;
	const Clock::time_point cleanupStart = Clock::now();
	std::vector<LatteTexture*>& allTextures = LatteTexture::GetAllTextures();
	if (!allTextures.empty())
	{
		for (sint32 c = 0; c < scanBudget; c++)
		{
			if (currentScanIndex >= allTextures.size())
				currentScanIndex = 0;
			LatteTexture* texItr = allTextures[currentScanIndex];
			currentScanIndex++;
			if (!texItr)
				continue;
			if (LatteTC_CleanupCheckTexture(texItr, currentTick, aggressive))
			{
				s_deletedSinceStats++;
				maxDelete--;
				if (maxDelete <= 0)
					break;
				// Time-sliced budget: avoid stalling LatteThread with multiple synchronous destroys in one frame.
				if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - cleanupStart).count() >= maxDeleteMs)
					break;
				if (allTextures.empty())
					break;
			}
		}
	}

	// Wall-clock + budget driven LRU trim for RAM-restorable textures. This is intentionally
	// independent of frame count so low FPS cannot postpone reclaim, and it never touches
	// GPU-written / dyn-synced / pending-readback / non-restorable textures.
	if (hasTexMemStats && budgetBytes > 0 && (overBudget || lowMem))
	{
		std::vector<LatteTexture*>& l_textures = LatteTexture::GetAllTextures();
		if (!l_textures.empty())
		{
			const uint32 l_idleMs = overBudget ? 30000 : 45000;
			const uint32 l_maxTrim = overBudget ? 24 : 8;
			const uint64 l_targetBytes = budgetBytes * 80ULL / 100ULL;
			const uint64 l_needBytes = (overBudget && texUsedBytes > l_targetBytes) ? (texUsedBytes - l_targetBytes) : 0;
			std::vector<LatteTexture*> l_candidates;
			l_candidates.reserve(64);
			for (LatteTexture* l_tex : l_textures)
			{
				if (!l_tex || !WyTextureCanEvictToRam(l_tex))
					continue;
				if (l_tex->lastAccessFrameCount == 0)
					continue;
				if ((uint32)(currentTick - l_tex->lastAccessTick) < l_idleMs)
					continue;
				l_candidates.push_back(l_tex);
			}
			if (!l_candidates.empty())
			{
				std::sort(l_candidates.begin(), l_candidates.end(), [](const LatteTexture* a, const LatteTexture* b)
				{
					return (sint32)(a->lastAccessTick - b->lastAccessTick) < 0;
				});
				const Clock::time_point l_trimStart = Clock::now();
				uint64 l_freedApprox = 0;
				uint32 l_deleted = 0;
				for (LatteTexture* l_tex : l_candidates)
				{
					if (l_deleted >= l_maxTrim)
						break;
					if (overBudget && l_needBytes > 0 && l_freedApprox >= l_needBytes)
						break;
					if (l_deleted != 0 && std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - l_trimStart).count() >= 8)
						break;
					if (!WyTextureCanEvictToRam(l_tex))
						continue;
					l_freedApprox += WyTextureApproxBytes(l_tex);
					if (l_tex->enableReadback)
						s_trimReadbackEvictSinceStats++;
					AndWellU_R17NoteTrim(l_tex, l_tex->isUpdatedOnGPU != 0);
					LatteTexture_Delete(l_tex, "trim");
					l_deleted++;
				}
				if (l_deleted != 0)
				{
					s_deletedSinceStats += l_deleted;
					s_trimDeletedSinceStats += l_deleted;
					s_trimFreedSinceStats += l_freedApprox;
					if (s_lastTrimLogTick == 0 || (currentTick - (uint32)s_lastTrimLogTick) >= 2000)
					{
						s_lastTrimLogTick = currentTick;
						cemuLog_log(LogType::Force, "AndWellUTexTrim: frame={} used={}MB budget={}MB dedicated={}MB heap={}MB lowMem={} over={} deleted={} freedApprox={}MB candidates={} target={}MB",
							LatteGPUState.frameCounter, texUsedBytes / (1024 * 1024), budgetBytes / (1024 * 1024),
							dedicatedBytes / (1024 * 1024), heapAllocBytes / (1024 * 1024), lowMem ? 1 : 0, overBudget ? 1 : 0,
							l_deleted, l_freedApprox / (1024 * 1024), (uint32)l_candidates.size(), l_targetBytes / (1024 * 1024));
					}
				}
			}
		}
	}

	static uint32 s_lastCacheStatsFrame = 0;
	// diagnostic breakdown: RAM-cached vs GPU-written textures, and how many old ones are never reclaimed
	if (LatteGPUState.frameCounter >= s_lastCacheStatsFrame + 300)
	{
		s_lastCacheStatsFrame = LatteGPUState.frameCounter;
		uint64 approxBytes = 0, ramBytes = 0, gpuBytes = 0, oldGpuBytes = 0, dynBytes = 0;
		uint32 texCount = 0, ramCount = 0, gpuCount = 0, oldGpuCount = 0, oldRamCount = 0, dynCount = 0;
		uint32 ramReadbackCount = 0, ramNonRestorableCount = 0, oldEvictableCount = 0, ramReadbackPendingCount = 0;
		uint32 ramForeignCount = 0, foreignCleanReloadCount = 0, bOnlyCandidateCount = 0;
		uint64 foreignCleanReloadBytes = 0, bOnlyCandidateBytes = 0;
		for (LatteTexture* tex : allTextures)
		{
			if (!tex)
				continue;
			texCount++;
			uint64 bytes = WyTextureApproxBytes(tex);
			approxBytes += bytes;
			uint32 idleFrames = LatteGPUState.frameCounter - tex->lastAccessFrameCount;
			if (tex->isUpdatedOnGPU)
			{
				gpuCount++;
				gpuBytes += bytes;
				if (idleFrames >= 30 && !tex->hasStencil)
				{
					oldGpuCount++;
					oldGpuBytes += bytes;
				}
			}
			else
			{
				ramCount++;
				ramBytes += bytes;
				if (tex->wyDynSynced)
				{
					dynCount++;
					dynBytes += bytes;
				}
				if (tex->enableReadback)
					ramReadbackCount++;
				if (tex->wyReadbackPending)
					ramReadbackPendingCount++;
				if (!tex->wyRamRestorable)
					ramNonRestorableCount++;
				if (tex->wyContentNotFromOwnRam)
				{
					ramForeignCount++;
					if (tex->wyLastReloadAllSlices)
					{
						// wouldClearIfReset: foreign bit + last reload fully uploaded from own RAM
						foreignCleanReloadCount++;
						foreignCleanReloadBytes += bytes;
					}
				}
				else if (!tex->wyDynSynced && !tex->enableReadback && !tex->wyReadbackPending && tex->wyRamRestorable && !tex->wyLastReloadAllSlices)
				{
					// would-be-B candidates excluded by rule C (reclaim headroom if texrb=1)
					bOnlyCandidateCount++;
					bOnlyCandidateBytes += bytes;
				}
				if (idleFrames >= 120)
				{
					oldRamCount++;
					if (WyTextureCanEvictToRam(tex))
						oldEvictableCount++;
				}
			}
		}
		cemuLog_log(LogType::Force, "AndWellUTexCache: frame={} textures={} approx={}MB lowMem={} aggressive={} deleted={} ram={}/{}MB dyn={}/{}MB gpu={}/{}MB oldGpu={}/{}MB oldRam={} texUsed={}MB(ded={}+heap={}) budget={}MB over={} trimDel={} trimFreed={}MB ramReadback={} ramNonRestore={} oldEvictable={} rdEvict={} pendingRb={} texrb={} ramForeign={} foreignClean={}/{}MB bCand={}/{}MB wyMark={}/{}/{}/{}/{}/{} ppMerge={}",
			LatteGPUState.frameCounter, texCount, approxBytes / (1024 * 1024), lowMem ? 1 : 0, aggressive ? 1 : 0,
			s_deletedSinceStats, ramCount, ramBytes / (1024 * 1024), dynCount, dynBytes / (1024 * 1024), gpuCount, gpuBytes / (1024 * 1024),
			oldGpuCount, oldGpuBytes / (1024 * 1024), oldRamCount,
			texUsedBytes / (1024 * 1024), dedicatedBytes / (1024 * 1024), heapAllocBytes / (1024 * 1024), budgetBytes / (1024 * 1024),
			overBudget ? 1 : 0, s_trimDeletedSinceStats, s_trimFreedSinceStats / (1024 * 1024),
			ramReadbackCount, ramNonRestorableCount, oldEvictableCount, s_trimReadbackEvictSinceStats, ramReadbackPendingCount,
			WyTexAllowSkippedRestorable() ? 1 : 0, ramForeignCount, foreignCleanReloadCount, foreignCleanReloadBytes / (1024 * 1024),
			bOnlyCandidateCount, bOnlyCandidateBytes / (1024 * 1024),
			LatteTexture_WyGetForeignMarkCount(WY_FOREIGN_SRC_COPY), LatteTexture_WyGetForeignMarkCount(WY_FOREIGN_SRC_DYN),
			LatteTexture_WyGetForeignMarkCount(WY_FOREIGN_SRC_CONVERT), LatteTexture_WyGetForeignMarkCount(WY_FOREIGN_SRC_RELATION),
			LatteTexture_WyGetForeignMarkCount(WY_FOREIGN_SRC_CLEAR), LatteTexture_WyGetForeignMarkCount(WY_FOREIGN_SRC_PP),
			g_wySubpassPpMergeTotal.load(std::memory_order_relaxed));
		s_deletedSinceStats = 0;
		s_trimDeletedSinceStats = 0;
		s_trimFreedSinceStats = 0;
		s_trimReadbackEvictSinceStats = 0;
	}
	LatteTexture_RefreshInfoCache(); // find a better place to call this from?
}

std::vector<LatteTexture*> LatteTC_GetDeleteableTextures()
{
	std::vector<LatteTexture*> texList;
	uint32 currentFrameCount = LatteGPUState.frameCounter;

	for (auto& itr : g_allTextures)
	{
		if(itr->lastAccessFrameCount == 0)
			continue; // not initialized
		// fix15h: RAM rebuild is also unsafe when content came from a non-own-RAM source, or when a
	// readback is pending. Under rule C (!isUpdatedOnGPU branch), also require a full successful RAM upload
	// (or debug.andwellu.texrb=1). If no safe candidate remains, let allocation failure take its normal
	// error path instead of deleting protected live textures.
		if (itr->wyDynSynced || itr->enableReadback || itr->wyReadbackPending || itr->wyContentNotFromOwnRam || !itr->wyRamRestorable)
			continue;
		if (!itr->isUpdatedOnGPU && !itr->wyLastReloadAllSlices && !WyTexAllowSkippedRestorable())
			continue;
		uint32 framesSinceLastAccess = currentFrameCount - itr->lastAccessFrameCount;
		if(framesSinceLastAccess < 3)
			continue;
		if (itr->isUpdatedOnGPU)
		{
			if (LatteTC_IsTextureDataOverwritten(itr))
				texList.emplace_back(itr);
		}
		else
		{
			texList.emplace_back(itr);
		}
	}

	return texList;
}

void LatteTC_UnloadAllTextures()
{
	std::vector<LatteTexture*> allTexturesCopy = LatteTexture::GetAllTextures();
	for (auto& itr : allTexturesCopy)
	{
		if(itr)
			LatteTexture_Delete(itr, "unload");
	}
	LatteRenderTarget_unloadAll();
}
