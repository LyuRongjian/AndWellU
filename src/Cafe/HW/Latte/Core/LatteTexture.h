#pragma once
#include <atomic>
#include "Cafe/HW/Latte/Core/LatteConst.h"

struct LatteSamplerState
{
	uint8 clampS;
	uint8 clampT;
	uint8 clampR;
	uint32 filterMag; // openGL constant
	uint32 filterMin; // openGL constant
	uint8 maxAniso;
	uint8 maxMipLevels;
	uint8 depthCompareMode;
	uint8 depthCompareFunc;
	uint16 minLod;
	uint16 maxLod;
	sint16 lodBias;
	uint8 borderType;
	float borderColor[4];
};

#include "Cafe/HW/Latte/Core/LatteTextureView.h"

class LatteTexture
{
public:
	LatteTexture(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth);
	virtual ~LatteTexture();

	virtual void AllocateOnHost() = 0;

	LatteTextureView* GetOrCreateView(Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
	{
		for (auto& itr : views)
		{
			if (itr->firstMip == firstMip && itr->numMip == mipCount && itr->firstSlice == firstSlice && itr->numSlice == sliceCount &&
				itr->dim == dim && itr->format == format)
				return itr;
		}
		return CreateView(dim, format, firstMip, mipCount, firstSlice, sliceCount);
	}

	LatteTextureView* GetOrCreateView(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
	{
		return GetOrCreateView(this->dim, this->format, firstMip, mipCount, firstSlice, sliceCount);
	}

	bool IsCompressedFormat() const
	{
		return Latte::IsCompressedFormat(format);
	}

	uint32 GetBPP() const
	{
		return Latte::GetFormatBits(format);
	}

	bool Is3DTexture() const { return dim == Latte::E_DIM::DIM_3D; };

	void GetSize(sint32& width, sint32& height, sint32 mipLevel) const
	{
		width = std::max(1, this->width >> mipLevel);
		height = std::max(1, this->height >> mipLevel);
	}

	// similar to GetSize, but returns the real size of the texture taking into account any resolution overwrite by gfx pack rules
	void GetEffectiveSize(sint32& effectiveWidth, sint32& effectiveHeight, sint32 mipLevel) const
	{
		if( overwriteInfo.hasResolutionOverwrite )
		{
			effectiveWidth = overwriteInfo.width;
			effectiveHeight = overwriteInfo.height;
		}
		else
		{
			effectiveWidth = this->width;
			effectiveHeight = this->height;
		}
		effectiveWidth = std::max(1, effectiveWidth >> mipLevel);
		effectiveHeight = std::max(1, effectiveHeight >> mipLevel);
	}

	sint32 GetMipDepth(sint32 mipIndex)
	{
		cemu_assert_debug(mipIndex >= 0 && mipIndex < this->mipLevels);
		if (Is3DTexture())
			return std::max(depth >> mipIndex, 1);
		return depth;
	}

	sint32 GetMipWidth(sint32 mipIndex)
	{
		cemu_assert_debug(mipIndex >= 0 && mipIndex < this->mipLevels);
		return std::max(width >> mipIndex, 1);
	}

	sint32 GetMipHeight(sint32 mipIndex)
	{
		cemu_assert_debug(mipIndex >= 0 && mipIndex < this->mipLevels);
		return std::max(height >> mipIndex, 1);
	}

	// return the size necessary for a 1D array to store one entry per slice/mip combo (using getSliceMipArrayIndex)
	sint32 GetSliceMipArraySize()
	{
		cemu_assert_debug(this->depth > 0);
		cemu_assert_debug(this->mipLevels > 0);
		return this->depth * this->mipLevels;
	}

	// calculate index within slice/mip array
	sint32 GetSliceMipArrayIndex(sint32 sliceIndex, sint32 mipIndex)
	{
		cemu_assert_debug(sliceIndex < depth);
		cemu_assert_debug(mipIndex < mipLevels);
		// to keep the computation fast, we ignore that 3D textures have decreasing slice count per mip and leave some indices empty
		return this->depth * mipIndex + sliceIndex;
	}

	struct LatteTextureSliceMipInfo* GetSliceMipArrayEntry(sint32 sliceIndex, sint32 mipIndex);
	static std::vector<LatteTexture*>& GetAllTextures(); // note: can contain nullptr entries

protected:
	virtual LatteTextureView* CreateView(Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount) = 0;

public:

	// Latte texture info
	MPTR physAddress;
	MPTR physMipAddress;
	Latte::E_DIM dim;
	Latte::E_GX2SURFFMT format;
	Latte::E_HWTILEMODE tileMode;
	sint32 width;
	sint32 height;
	sint32 depth;
	sint32 pitch;
	sint32 mipLevels; // number of used mip levels (must be at least 1)
	sint32 maxPossibleMipLevels{}; // number of mips that can potentially be used (uses resolution from texture rules)
	uint32 swizzle;
	uint32 lastRenderTargetSwizzle{}; // set to rt swizzle bits whenever the texture is being rendered to
	// data info
	bool isDataDefined{};
	bool isDepth;
	bool hasStencil{}; // for depth textures
	// info per mip/slice
	struct LatteTextureSliceMipInfo* sliceMipInfo{};
	// physical offsets for start and end of data (calculated on texture load)
	MPTR texDataPtrLow{};
	MPTR texDataPtrHigh{};
	uint32 texDataHash2{};
	// state
	bool isUpdatedOnGPU{ false }; // set if any GPU-side operation modified this texture and strict one-way RAM->VRAM memory mirroring no longer applies
	bool enableReadback{ false }; // if true, texture will be mirrored back to CPU RAM under specific circumstances
	bool wyDynSynced{ false }; // AndWellU: set when content was populated via relation-sync from a GPU-written same-phys counterpart; RAM copy is stale by design and must not be reloaded over it
	bool wyRamRestorable{ true }; // AndWellU: false when a RAM reload was overwritten/failed (Cleared/Error); evicting it could lose live host content
	bool wyReadbackPending{ false }; // AndWellU: a GPU->CPU readback referencing this texture is queued/in flight (defense-in-depth eviction guard)
	bool wyContentNotFromOwnRam{ false }; // AndWellU fix15h: content was written by a non-own-RAM source (copy/relation sync/HLE clear/PP writeback/clear-as-depth). Monotonic first round; blocks RAM eviction and overwrite/emergency delete
	bool wyLastReloadAllSlices{ false }; // AndWellU fix15h: last LatteTexture_ReloadData uploaded every mip/slice from guest RAM successfully (C rule positive evidence; debug.andwellu.texrb=1 allows skipped/mixed B rule)
	uint64 wyInUseBfsEpoch{ 0 }; // AndWellU: independent generation stamp for LatteTC_MarkTextureStillInUse traversal
	// AndWellU fix15i-diag: observation-only fields (must never be used in eviction predicates)
	uint64 wyDiagId{ 0 };
	uint32 wyDiagCreateFrame{ 0 };
	uint32 wyDiagLastDrawFrame{ 0 };
	uint32 wyDiagLastDrawTick{ 0 };
	uint32 wyDiagDrawUseCount{ 0 };
	bool wyDiagSeenDraw{ false };
	// AndWellU fix15j-diag: upload-time source fingerprint + recreate first-touch observation (never used by eviction predicates)
	uint64 wyDiagUploadHash{ 0 };
	uint32 wyDiagUploadHashBytes{ 0 };
	bool wyDiagUploadHashEligible{ false };
	bool wyDiagUploadHashValid{ false };
	// AndWellU fix15k-diag: decoded upload payload fingerprint + per-slice read coverage evidence (observation only)
	uint64 wyDiagPayloadHash{ 0 };
	uint32 wyDiagPayloadHashBytes{ 0 };
	bool wyDiagPayloadHashEligible{ false };
	bool wyDiagPayloadHashValid{ false };
	uint32 wyDiagSourceSkipMask{ 0 };
	uint32 wyDiagPayloadSkipMask{ 0 };
	uint32 wyDiagReadSlicesTracked{ 0 };
	uint32 wyDiagReadSlicesUntracked{ 0 };
	uint32 wyDiagReadSlicesOverrun{ 0 };
	uint32 wyDiagReadMaxSpan{ 0 };
	uint32 wyDiagReadMaxOverrun{ 0 };
	uint32 wyDiagReadTotalOps{ 0 };
	uint32 wyDiagTraceReloadCount{ 0 };
	uint32 wyDiagTraceDroppedMipLines{ 0 };
	uint64 wyDiagRecreateOfId{ 0 };
	bool wyDiagRecreateSameKey{ false };
	uint8 wyDiagRecreatedTouchMask{ 0 };
	std::atomic<bool> wySyncDeferred{ false }; // AndWellU: deferred same-phys color RT sync waiting for first-draw coverage check
	// OE381m: source-side update attribution between successive depth->color alias syncs (0=readonly draw,1=depth-write draw,2=other write,3=unknown)
	uint32 wyAliasUpdEv[4]{};
	uint8 wyAliasLastKind{ 4 };
	// invalidation
	bool forceInvalidate{};
	// cache control
	bool reloadFromDynamicTextures{};
	// last update (dynamic)
	uint64 lastWriteEventCounter;
	// OE382: last event that actually changed texture content. For depth textures, render-target
	// tracking also bumps lastWriteEventCounter for read-only attachment draws (wyKind==0); those
	// do not modify depth content and must not be treated as writes by the 720p depth diagnostic.
	uint64 lastContentWriteEventCounter{};
	uint64 lastUpdateEventCounter;
	// G-2B Round 54 (G34): deduplicate redundant non-depth alias clears triggered by depth-buffer clears
	uint64 wyDepthAliasClearEv{ 0 };
	float wyDepthAliasClearVal{ 0.0f };
	uint32 wyDepthAliasClearSlice{ 0xFFFFFFFFu };
	uint32 lastUpdateFrameCounter{};
	uint32 reloadCount{};
	// last update (from RAM data)
	uint32 lastDataUpdateFrameCounter{};
	// optimization
	bool useLightHash{};
	// overwrite info
	struct
	{
		// resolution
		bool hasResolutionOverwrite;
		sint32 width;
		sint32 height;
		sint32 depth;
		// format
		bool hasFormatOverwrite;
		sint32 format;
		// lod bias
		sint16 lodBias; // in 1/64th steps
		bool hasLodBias;
		// relative lod bias
		sint16 relativeLodBias; // in 1/64th steps
		bool hasRelativeLodBias;
		// anisotropic
		sint8 anisotropicLevel{ -1 }; // 1<<n, 0 is disabled
	}overwriteInfo{};
	// for detecting multiple references during the same drawcall
	uint32 lockTextureUpdateId{}; // set to current texture update id whenever texture is bound and used
	uint32 lockCount{};
	// usage
	uint32 lastAccessTick{};
	uint32 lastAccessFrameCount{};
	// detection of render feedback loops (see OpenGL 4.5 spec, 9.3)
	uint32 lastUnflushedRTDrawcallIndex{};
	// views
	LatteTextureView* baseView{};
	std::vector<LatteTextureView*> views; // list of all views created for this texture, including baseView
	// texture relations (overlapping memory)
	std::vector<struct LatteTextureRelation*> list_compatibleRelations; // list of other data-compatible textures that share the same memory ranges
	// index in global texture list
	size_t globalListIndex;
};

struct LatteTextureDefinition // todo - actually use this in LatteTexture class
{
	MPTR physAddress;
	MPTR physMipAddress;
	Latte::E_DIM dim;
	Latte::E_GX2SURFFMT format;
	uint32 width;
	uint32 height;
	uint32 depth;
	uint32 pitch;
	uint32 mipLevels;
	uint32 swizzle;
	Latte::E_HWTILEMODE tileMode;
	bool isDepth;

	LatteTextureDefinition() = default;
	LatteTextureDefinition(const LatteTexture* tex)
	{
		physAddress = tex->physAddress;
		physMipAddress = tex->physMipAddress;
		dim = tex->dim;
		format = tex->format;
		width = tex->width;
		height = tex->height;
		depth = tex->depth;
		pitch = tex->pitch;
		mipLevels = tex->mipLevels;
		swizzle = tex->swizzle;
		tileMode = tex->tileMode;
		isDepth = tex->isDepth;
	}
};

class LatteTextureView;

struct LatteTextureSliceMipDataOverlap_t
{
	LatteTexture* destTexture;
	struct LatteTextureSliceMipInfo* destMipSliceInfo;
};

struct LatteTextureSliceMipInfo
{
	uint32 addrStart; // same as physAddr if this mip were it's own texture
	uint32 addrEnd;
	uint32 subIndex; // for thick tiles, multiple (4) slices can be interleaved into the same data range. This stores the index
	LatteTexture* texture;
	sint32 sliceIndex;
	sint32 mipIndex;
	// change tracking
	uint32 dataChecksum;
	uint64 lastDynamicUpdate;
	// format info
	Latte::E_HWTILEMODE tileMode;
	sint32 pitch;
	// data overlap tracking
	uint32 estDataAddrStart;
	uint32 estDataAddrEnd;
	std::vector<LatteTextureSliceMipDataOverlap_t> list_dataOverlap;
};

struct LatteTextureRelation
{
	LatteTexture* baseTexture;
	LatteTexture* subTexture; // texture which is contained within baseTexture
	sint32 baseSliceIndex;
	sint32 baseMipIndex;
	sint32 sliceCount;
	sint32 mipCount;
	//sint32 xOffset;
	sint32 yOffset;
};

// used if external modules want to retrieve texture cache information
struct LatteTextureViewInformation
{
	MPTR physAddress;
	MPTR physMipAddress;
	sint32 width;
	sint32 height;
	sint32 pitch;
	sint32 firstMip;
	sint32 numMip;
	sint32 firstSlice;
	sint32 numSlice;
	Latte::E_GX2SURFFMT format;
	Latte::E_DIM dim;
};

struct LatteTextureInformation 
{
	MPTR physAddress;
	MPTR physMipAddress;
	sint32 width;
	sint32 height;
	sint32 depth;
	sint32 pitch;
	sint32 mipLevels;
	Latte::E_GX2SURFFMT format;
	bool isDepth;
	Latte::E_DIM dim;
	Latte::E_HWTILEMODE tileMode;
	// access
	uint32 lastAccessTick;
	uint32 lastAccessFrameCount;
	bool isUpdatedOnGPU;
	// misc
	uint32 alternativeViewCount;
	// overwrite info
	struct
	{
		// resolution
		bool hasResolutionOverwrite;
		sint32 width;
		sint32 height;
		sint32 depth;
	}overwriteInfo{};

	std::vector<LatteTextureViewInformation> views;
};

void LatteTexture_init();
void LatteTexture_updateTextures();

std::vector<LatteTextureInformation> LatteTexture_QueryCacheInfo();

float* LatteTexture_getEffectiveTextureScale(LatteConst::ShaderType shaderType, sint32 texUnit);

LatteTextureView* LatteTexture_CreateTexture(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth);
void LatteTexture_Delete(LatteTexture* texture, const char* wyDiagChannel = "other");
bool LatteTexture_WyDiagEnabled();
void LatteTexture_WyDiagOnCreateBegin(LatteTexture* texture);
void LatteTexture_WyDiagOnCreate(LatteTexture* texture);
void LatteTexture_WyDiagOnDrawTexture(LatteTexture* texture, bool wyDiagCopyTouch = false);
bool LatteTexture_WyDiagHashCurrentSource(LatteTexture* texture, uint64& outHash, uint32& outBytes);

void LatteTextureLoader_writeReadbackTextureToMemory(LatteTextureDefinition* textureData, uint32 sliceIndex, uint32 mipIndex, uint8* linearPixelData, uint32 sourceRowPitch);

sint32 LatteTexture_getEffectiveWidth(LatteTexture* texture);
bool LatteTexture_doesEffectiveRescaleRatioMatch(LatteTexture* texture1, sint32 mipLevel1, LatteTexture* texture2, sint32 mipLevel2);
void LatteTexture_scaleToEffectiveSize(LatteTexture* texture, sint32* x, sint32* y, sint32 mipLevel);
uint64 LatteTexture_getNextUpdateEventCounter();

void LatteTexture_UpdateCacheFromDynamicTextures(LatteTexture* texture);
void LatteTexture_MarkConnectedTexturesForReloadFromDynamicTextures(LatteTexture* texture);
void LatteTexture_TrackTextureGPUWrite(LatteTexture* texture, uint32 slice, uint32 mip, uint64 eventCounter, uint8 wyKind = 2);

// AndWellU fix15h: content provenance marks for RAM-eviction safety (per-texture flag + diagnostic counters)
enum LatteTextureWyForeignSource : uint32
{
	WY_FOREIGN_SRC_COPY = 0,      // VulkanRenderer::texture_copyImageSubData (recorded or accepted into G2B defer queue)
	WY_FOREIGN_SRC_DYN = 1,       // LatteTexture_MarkDynamicTextureAsChanged (covers HLE clears + TrackTextureGPUWrite)
	WY_FOREIGN_SRC_CONVERT = 2,   // reserved for surface format conversion paths that do not pass through COPY/DYN
	WY_FOREIGN_SRC_RELATION = 3,  // LatteTexture_SyncSlice (relation snapshot target)
	WY_FOREIGN_SRC_CLEAR = 4,     // RendererCore clear-as-depth direct clear bypassing MarkDynamicTextureAsChanged
	WY_FOREIGN_SRC_PP = 5,        // wyPpMaterialize PP image -> guest texture writeback
	WY_FOREIGN_SRC_COUNT = 6
};
void LatteTexture_WyMarkContentNotFromOwnRam(LatteTexture* texture, uint32 source);
uint64 LatteTexture_WyGetForeignMarkCount(uint32 source);

void LatteTexture_InitSliceAndMipInfo(LatteTexture* texture);
void LatteTexture_RegisterTextureMemoryOccupancy(LatteTexture* texture);
void LatteTexture_UnregisterTextureMemoryOccupancy(LatteTexture* texture);

void LatteTexture_Invalidate(uint32 physAddr, uint32 size);

void LatteTexture_DeleteTextureRelations(LatteTexture* texture);
void LatteTexture_DeleteDataOverlapTracking(LatteTexture* texture);

LatteTextureView* LatteTexture_CreateMapping(MPTR physAddr, MPTR physMipAddr, sint32 width, sint32 height, sint32 depth, sint32 pitch, Latte::E_HWTILEMODE tileMode, uint32 swizzle, sint32 firstMip, sint32 numMip, sint32 firstSlice, sint32 numSlice, Latte::E_GX2SURFFMT format, Latte::E_DIM dimBase, Latte::E_DIM dimView, bool isDepth, bool allowCreateNewDataTexture = true);

LatteTextureView* LatteTC_LookupTextureByData(MPTR physAddr, sint32 width, sint32 height, sint32 pitch, sint32 firstMip, sint32 numMip, sint32 firstSlice, sint32 numSlice, sint32* searchIndex);
void LatteTC_LookupTexturesByPhysAddr(MPTR physAddr, std::vector<LatteTexture*>& list_textures);

LatteTextureView* LatteTC_GetTextureSliceViewOrTryCreate(MPTR srcImagePtr, MPTR srcMipPtr, Latte::E_GX2SURFFMT srcFormat, Latte::E_HWTILEMODE srcTileMode, uint32 srcWidth, uint32 srcHeight, uint32 srcDepth, uint32 srcPitch, uint32 srcSwizzle, uint32 srcSlice, uint32 srcMip, const bool requireExactResolution = false);

void LatteTexture_MarkDynamicTextureAsChanged(LatteTextureView* textureView, sint32 sliceIndex, sint32 mipIndex, uint64 eventCounter, uint8 wyKind = 2);
void LatteTexture_UpdateTextureFromDynamicChanges(LatteTexture* texture);

void LatteTexture_UpdateDataToLatest(LatteTexture* texture);
void LatteTexture_UpdateDataToLatestDeferRt(LatteTexture* texture);
bool LatteTexture_HasAnyDeferredRtSync();
bool LatteTexture_IsDrcTrackable(const LatteTexture* texture);
void LatteTexture_GetPhysicalRange(const LatteTexture* texture, uint32& outStart, uint32& outSize);
void LatteTexture_FlushDeferredRtSync(LatteTexture* tex);
void LatteTexture_FlushAllDeferredRtSyncs(LatteTexture* exceptTex = nullptr);
void LatteTexture_ConsumeDeferredRtSyncClipped(LatteTexture* tex, sint32 covX0, sint32 covY0, sint32 covX1, sint32 covY1);