#pragma once

#include <mutex>
#include "Cafe/HW/Latte/Renderer/Renderer.h"
struct WyGpuPassMeta;
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureViewVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/CachedFBOVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyD720ShadowState.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VKRMemoryManager.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/SwapchainInfoVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/G2BEventLog.h"
#include "util/math/vector2.h"
#include "util/helpers/Semaphore.h"
#include "util/containers/flat_hash_map.hpp"
#include "util/containers/robin_hood.h"

// OE383i: copy-shadow diagnostic hooks called from barrier templates (defined in LattePerformanceMonitor.cpp)
bool WyPerf_CopyShadowEnabled();
void WyPerf_CopyShadowOnBarrier(uint64 cmdBufId);

// OE403 V3: standard-Vulkan mutable-format experiment (default off, strictly opt-in).
// It only gates a standard image-creation flag; every unlock is driver-internal and optional.
bool WyOptMutableEnabled();
void WyOptMutableDisableRuntime();

struct WyD720SnapshotResource;

struct VkSupportedFormatInfo_t
{
	bool fmt_d24_unorm_s8_uint{};
	bool fmt_r4g4_unorm_pack{};
	bool fmt_r5g6b5_unorm_pack{};
	bool fmt_r4g4b4a4_unorm_pack{};
	bool fmt_a1r5g5b5_unorm_pack{};
	bool fmt_bc1{};
	bool fmt_bc2{};
	bool fmt_bc3{};
	bool fmt_bc4{};
	bool fmt_bc5{};
	bool fmt_astc_4x4{};
};

struct VkDescriptorSetInfo
{
	VKRObjectDescriptorSet* m_vkObjDescriptorSet{};

	~VkDescriptorSetInfo();

	std::vector<LatteTextureViewVk*> list_referencedViews;
	uint32 wyLastMarkedFrame{ 0xFFFFFFFFu }; // last frame where referenced textures were marked in-use for cache GC
	std::vector<LatteTextureVk*> list_fboCandidates; // prefiltered list of textures which may need a barrier
	LatteConst::ShaderType shaderType{};
	uint64 stateHash{};
	class PipelineInfo* pipeline_info{};

	// tracking for allocated descriptors
	uint8 statsNumSamplerTextures{ 0 };
	uint8 statsNumDynUniformBuffers{ 0 };
	uint8 statsNumStorageBuffers{ 0 };

	// AndWellU: fallback for pixel-shader self-sampled render targets on drivers without
	// VK_EXT_attachment_feedback_loop_layout. The self-sampled texture is snapshotted via a
	// GPU copy and a shadow descriptor set binds that snapshot instead of the live attachment.
	struct WyTexBinding
	{
		uint32 binding;
		VkDescriptorImageInfo imageInfo;
		LatteTextureVk* baseTexture;
		LatteTextureViewVk* view{};
		uint32 samplerSwizzle{}; // raw GX2 sampler swizzle word captured when the binding was built
		VKRObjectTextureView* imageViewObj{}; // actual Vulkan image view object backing imageInfo.imageView
		VKRObjectSampler* samplerObj{};       // actual Vulkan sampler object backing imageInfo.sampler
		// S1c sampler flags captured when the binding was built (0 when probe unused)
		uint8 wyFilterLinear{}; // any of min/mag/mip filter is not NEAREST
		uint8 wyAniso{};        // anisotropy enabled with maxAnisotropy > 1
		uint8 wyLodBiasNz{};    // mipLodBias != 0
		uint8 wyViewMips{};     // view numMip clamped to 255 (0 = unknown)
	};
	std::vector<WyTexBinding> wyTexBindings;
	std::vector<uint32> wyBindings;
	uint64 wyContentEpoch{ 0 }; // bumped whenever list_referencedViews/wyTexBindings/wyShadow*Target mutate
	VkDescriptorSet wyShadowDS{ VK_NULL_HANDLE };
	LatteTextureVk* wyShadowTarget{};
	uint64 wyShadowSnapKey{}; // depth prototype: snapshot slot/generation identity bound by wyShadowDS
	// OE375: lazy descriptor variant whose dynamic uniform-buffer bindings point at the
	// authoritative m_bufferCache mirror. Used only when the ring cannot provide a slot.
	struct WyMirrorUniformBinding { uint32 binding; VkDeviceSize range; };
	std::vector<WyMirrorUniformBinding> wyMirrorUniformBindings;
	uint64 wyMirrorMaxRange{ 0 };
	VkDescriptorSet wyMirrorDS{ VK_NULL_HANDLE };
	VkDescriptorSet wyShadowMirrorDS{ VK_NULL_HANDLE };
	LatteTextureVk* wyShadowMirrorTarget{};
	// Standard-Vulkan fsovw ping-pong descriptor variants (zero cost when unused).
	VkDescriptorSet wyPpReadDS[2]{};
	VkDescriptorSet wyPpReadMirrorDS[2]{};
	LatteTextureVk* wyPpReadTarget[2]{};
	std::vector<uint64> wyPpReadSig[2]; // exact descriptor signature for cached ping-pong read DS
	std::vector<uint64> wyShadowPpSig;   // pp-alt binding signature for wyShadowDS
	VkDescriptorSet wyPpAltDS{ VK_NULL_HANDLE };
	VkDescriptorSet wyPpAltMirrorDS{ VK_NULL_HANDLE };
	uint64 wyPpAltKey{ 0 };
	std::vector<uint64> wyPpAltSig; // exact binding signature for wyPpAltDS / wyPpAltMirrorDS
};

class VkException : public std::runtime_error
{
public:
	VkException(VkResult result, const std::string& message)
		: runtime_error(message), m_result(result)
	{}

	VkResult GetResult() const { return m_result; }

private:
	VkResult m_result;
};

namespace VulkanRendererConst
{
	static const inline int SHADER_STAGE_INDEX_VERTEX = static_cast<int>(LatteConst::ShaderType::Vertex);
	static const inline int SHADER_STAGE_INDEX_FRAGMENT = static_cast<int>(LatteConst::ShaderType::Pixel);
	static const inline int SHADER_STAGE_INDEX_GEOMETRY = static_cast<int>(LatteConst::ShaderType::Geometry);
	static const inline int SHADER_STAGE_INDEX_COUNT = 4;
};

// the order doesnt really matter but the types should cover range 0-2 since we use them as an array index
static_assert(static_cast<int>(LatteConst::ShaderType::Vertex) == 0);
static_assert(static_cast<int>(LatteConst::ShaderType::Pixel) == 1);
static_assert(static_cast<int>(LatteConst::ShaderType::Geometry) == 2);

class PipelineInfo
{
public:
	PipelineInfo(uint64 minimalStateHash, uint64 pipelineHash, struct LatteFetchShader* fetchShader, LatteDecompilerShader* vertexShader, LatteDecompilerShader* pixelShader, LatteDecompilerShader* geometryShader);
	PipelineInfo(const PipelineInfo& info) = delete;
	~PipelineInfo();

	bool operator==(const PipelineInfo& pipeline_info) const
	{
		return true;
	}


	template<typename T>
	struct direct_hash
	{
		size_t operator()(const uint64& k) const noexcept
		{
			return k;
		}
	};
	using DescriptorSetCache = ska::flat_hash_map<uint64, VkDescriptorSetInfo*, direct_hash<uint64>>;

	FORCE_INLINE DescriptorSetCache& GetDescriptorSetCache(LatteConst::ShaderType shaderType)
	{
		cemu_assert_debug(shaderType == LatteConst::ShaderType::Vertex || shaderType == LatteConst::ShaderType::Pixel || shaderType == LatteConst::ShaderType::Geometry);
		return ds_cache[static_cast<size_t>(shaderType)];
	}

	// std::unordered_map<uint64, VkDescriptorSetInfo*> 3.16% (total CPU time)
	// robin_hood::unordered_flat_map<uint64, VkDescriptorSetInfo*> descriptor set cache; ~1.80%
	// ska::bytell_hash_map<uint64, VkDescriptorSetInfo*, direct_hash<uint64>> descriptor set cache; -> 1.91%
	DescriptorSetCache ds_cache[VulkanRendererConst::SHADER_STAGE_INDEX_COUNT]; // 1.71%

	VKRObjectPipeline* m_vkrObjPipeline;

	LatteDecompilerShader* vertexShader = nullptr;
	LatteDecompilerShader* geometryShader = nullptr;
	LatteDecompilerShader* pixelShader = nullptr;
	LatteFetchShader* fetchShader = nullptr;
	Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode{};

	RendererShaderVk* vertexShaderVk = nullptr;
	RendererShaderVk* geometryShaderVk = nullptr;
	RendererShaderVk* pixelShaderVk = nullptr;

	uint64 minimalStateHash;
	uint64 stateHash;

	bool usesBlendConstants{ false };
	bool usesDepthBias{ false };

	struct
	{
		bool hasUniformVar[VulkanRendererConst::SHADER_STAGE_INDEX_COUNT];
		bool hasUniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_COUNT];
		std::vector<uint8> list_uniformBuffers[VulkanRendererConst::SHADER_STAGE_INDEX_COUNT];
	}dynamicOffsetInfo{};

	// primitive rects emulation
	RendererShaderVk* rectEmulationGS = nullptr;

	// hack - accurate barrier needed for this pipeline
	bool neverSkipAccurateBarrier{false};
};

namespace WindowSystem
{
	struct WindowHandleInfo;
};

class VulkanRenderer : public Renderer
{
	friend class LatteQueryObjectVk;
	friend class LatteTextureReadbackInfoVk;
	friend class PipelineCompiler;

	using VSync = SwapchainInfoVk::VSync;

	static const inline int UNIFORMVAR_RINGBUFFER_SIZE = 1024 * 1024 * 16; // 16MB

	static const inline int TEXTURE_READBACK_SIZE = 32 * 1024 * 1024; // 32 MB

	static const inline int OCCLUSION_QUERY_POOL_SIZE = 1024;

public:

	// memory management
	std::unique_ptr<VKRMemoryManager> memoryManager;
	VKRMemoryManager* GetMemoryManager() const { return memoryManager.get(); };
	bool GetTextureMemoryStats(uint64& dedicatedBytes, uint64& heapAllocBytes, uint64& heapTotalBytes) const override;

	VkSupportedFormatInfo_t m_supportedFormatInfo;

	typedef struct
	{
		// Vulkan image info
		VkFormat vkImageFormat;
		VkImageAspectFlags vkImageAspect;
		bool isCompressed;
		bool isAlternateFormat; // true if the host pixel format doesn't 1:1 match the emulated format

		// texture decoder info
		TextureDecoder* decoder;

		sint32 texelCountX;
		sint32 texelCountY;
	}FormatInfoVK;

	struct DeviceInfo
	{
		DeviceInfo(const std::string name, std::span<uint8, VK_UUID_SIZE> uuid)
			: name(name)
		{
			std::copy(uuid.begin(), uuid.end(), this->uuid.begin());
		}

		std::string name;
		std::array<uint8, VK_UUID_SIZE> uuid;
	};

	static std::vector<DeviceInfo> GetDevices();
	VulkanRenderer();
	virtual ~VulkanRenderer();

	static VulkanRenderer* GetInstance();

	void UnrecoverableError(const char* errMsg) const;

	void GetDeviceFeatures();
	void DetermineVendor();
	void InitializeSurface(const Vector2i& size, bool mainWindow);

	const std::unique_ptr<SwapchainInfoVk>& GetChainInfoPtr(bool mainWindow) const;
	SwapchainInfoVk& GetChainInfo(bool mainWindow) const;

	void StopUsingPadAndWait();
#if BOOST_PLAT_ANDROID
	static void SetPadPresentationVisible(bool visible);
#endif
	bool IsPadWindowActive() override;

	void HandleScreenshotRequest(LatteTextureView* texView, bool padView) override;

	void QueryMemoryInfo();
	void QueryAvailableFormats();

#if BOOST_OS_WINDOWS
	static VkSurfaceKHR CreateWinSurface(VkInstance instance, HWND hwindow);
#endif
#if BOOST_PLAT_ANDROID
	static VkSurfaceKHR CreateAndroidSurface(VkInstance instance, ANativeWindow* window);
#elif BOOST_OS_LINUX || BOOST_OS_BSD
	static VkSurfaceKHR CreateXlibSurface(VkInstance instance, Display* dpy, Window window);
    static VkSurfaceKHR CreateXcbSurface(VkInstance instance, xcb_connection_t* connection, xcb_window_t window);
#ifdef HAS_WAYLAND
	static VkSurfaceKHR CreateWaylandSurface(VkInstance instance, wl_display* display, wl_surface* surface);
#endif // HAS_WAYLAND
#endif

#if BOOST_PLAT_ANDROID
	static VkSurfaceKHR CreateFramebufferSurface(VkInstance instance, struct WindowSystem::WindowHandleInfo& windowInfo, ANativeWindow** nativeWindow = nullptr);
#else
	static VkSurfaceKHR CreateFramebufferSurface(VkInstance instance, struct WindowSystem::WindowHandleInfo& windowInfo);
#endif
	void AppendOverlayDebugInfo() override;

	void ImguiInit();
	VkInstance GetVkInstance() const { return m_instance; }
	VkDevice GetLogicalDevice() const { return m_logicalDevice; }
	VkPhysicalDevice GetPhysicalDevice() const { return m_physicalDevice; }

	VkDescriptorPool GetDescriptorPool() const { return m_descriptorPool; }

	void WaitDeviceIdle() const { vkDeviceWaitIdle(m_logicalDevice); }

	void Initialize() override;
	void Shutdown() override;

	void SwapBuffers(bool swapTV = true, bool swapDRC = true) override;

	void Flush(bool waitIdle = false) override;
	void WaitForGPUIdle() override { WaitDeviceIdle(); }
	void NotifyLatteCommandProcessorIdle() override;
	void SurfaceSync(Latte::E_COHER_CNTL coher, MPTR address, uint32 size) override;

	uint64 GenUniqueId(); // return unique id (uses incrementing counter)

	void DrawEmptyFrame(bool mainWindow) override;

	void InitFirstCommandBuffer();
	void ProcessFinishedCommandBuffers();
	void WaitForNextFinishedCommandBuffer();
	// AndWellU: used by the staging ring budget. Reclaims completed command buffers first and
	// then waits for the oldest in-flight one if available; returns true if any fence retired.
	bool WyReclaimStagingBudget();
	// AndWellU: safe-boundary staging coordinator. Called by upload paths after ending any
	// active render pass; rotates the command buffer (and retires fences) only when the next
	// staging request cannot fit inside the fixed 128 MiB reservation ceiling. Never called
	// from inside the allocator itself.
	bool WyEnsureStagingCapacity(uint32 size, uint32 alignment);
	bool WyStagingBudgetFlushInProgress() const { return m_wyStagingBudgetFlush; }
	void SubmitCommandBuffer(VkSemaphore signalSemaphore = VK_NULL_HANDLE, VkSemaphore waitSemaphore = VK_NULL_HANDLE);
	void RequestSubmitSoon();
	void RequestSubmitOnIdle();

	// command buffer synchronization
	uint64 GetCurrentCommandBufferId() const;
	uint32 GetCurrentCommandBufferIndex() const { return (uint32)m_commandBufferIndex; }
	bool HasCommandBufferFinished(uint64 commandBufferId) const;
	void WaitCommandBufferFinished(uint64 commandBufferId);

	// resource destruction queue
	void ReleaseDestructibleObject(VKRDestructibleObject* destructibleObject);
	void ProcessDestructionQueue();
	// AndWellU: defer freeing a descriptor set that may still be referenced by in-flight command buffers
	void wyReleaseDescriptorSetLater(VkDescriptorSet descriptorSet, VkDescriptorPool descriptorPool = VK_NULL_HANDLE);
	// OE382: retire depth-shadow snapshots owned by a texture being destroyed (deferred if in flight)
	void wyD720OnTextureDestroyed(LatteTextureVk* texture);
	void wySubpassPpOnTextureDestroyed(LatteTextureVk* tex);

	struct WyDeferredDescriptorSetFree
	{
		VkDescriptorSet descriptorSet;
		uint64 commandBufferId;
		VkDescriptorPool descriptorPool; // null = m_descriptorPool
	};
	std::vector<WyDeferredDescriptorSetFree> m_wyDeferredDescriptorSetFree;

	FSpinlock m_spinlockDestructionQueue;
	std::vector<VKRDestructibleObject*> m_destructionQueue;

	void PipelineCacheSaveThread(size_t cache_size);

	void ClearColorbuffer(bool padView) override;
	void ClearColorImageRaw(VkImage image, uint32 sliceIndex, uint32 mipIndex, const VkClearColorValue& color, VkImageLayout inputLayout, VkImageLayout outputLayout);
	void ClearColorImage(LatteTextureVk* vkTexture, uint32 sliceIndex, uint32 mipIndex, const VkClearColorValue& color, VkImageLayout outputLayout);
	// OE371: 把“非当前 FBO 附件”的 clear 延迟到当前 pass 自然结束/被采样前，避免打断 HDR pass
	void wyFlushDeferredClears();
	bool wyFlushClearsIfSampled();
	// OE400: clear-on-load in dynamic rendering (replace standalone transfer clear + attachment LOAD)
	bool wyClrLoadEnabled();
	bool wyHasPendingAttachClear(LatteTexture* tex);
	bool wyHasAnyPendingAttachClear() const;
	bool wyConsumePendingColorClear(LatteTexture* tex, uint32 slice, VkClearColorValue& out);
	bool wyConsumePendingDepthClear(LatteTexture* tex, uint32 slice, VkClearDepthStencilValue& out, bool& clearDepth, bool& clearStencil);
	void wyFlushAttachClears(int reason = 0, LatteTexture* onlyTex = nullptr);
	void wyDiscardPendingClears(LatteTexture* tex);
	void wyG2BGuardBeforeDestroy(LatteTexture* tex);

	void DrawBackbufferQuad(LatteTextureView* texView, RendererOutputShader* shader, bool useLinearTexFilter, sint32 imageX, sint32 imageY, sint32 imageWidth, sint32 imageHeight, bool padView, bool clearBackground, sint32 sourceVisibleWidth = 0, sint32 sourceVisibleHeight = 0) override;
	void CreateDescriptorPool();
	VkDescriptorSet backbufferBlit_createDescriptorSet(VkDescriptorSetLayout descriptor_set_layout, LatteTextureViewVk* texViewVk, bool useLinearTexFilter);

	robin_hood::unordered_flat_map<uint64, robin_hood::unordered_flat_map<uint64, PipelineInfo*> > m_pipeline_info_cache; // using robin_hood::unordered_flat_map is twice as fast (1-2% overall CPU time reduction)
	void draw_debugPipelineHashState();
	PipelineInfo* draw_getCachedPipeline();

	// pipeline state hash
	static uint64 draw_calculateMinimalGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteContextRegister& lcr);
	static uint64 draw_calculateGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteDecompilerShader* vertexShader, const LatteDecompilerShader* geometryShader, const LatteDecompilerShader* pixelShader, const VKRObjectRenderPass* renderPassObj, const LatteContextRegister& lcr);

	// rendertarget
	void renderTarget_setViewport(float x, float y, float width, float height, float nearZ, float farZ, bool halfZ = false) override;
	void renderTarget_setScissor(sint32 scissorX, sint32 scissorY, sint32 scissorWidth, sint32 scissorHeight) override;

	LatteCachedFBO* rendertarget_createCachedFBO(uint64 key) override;
	void rendertarget_deleteCachedFBO(LatteCachedFBO* cfbo) override;
	void rendertarget_bindFramebufferObject(LatteCachedFBO* cfbo) override;

	// texture functions
	void* texture_acquireTextureUploadBuffer(uint32 size) override;
	void texture_releaseTextureUploadBuffer(uint8* mem) override;

	TextureDecoder* texture_chooseDecodedFormat(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, uint32 width, uint32 height) override;

	void texture_clearSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex) override;
	void texture_clearColorSlice(LatteTexture* hostTexture, sint32 sliceIndex, sint32 mipIndex, float r, float g, float b, float a) override;
	void texture_clearDepthSlice(LatteTexture* hostTexture, uint32 sliceIndex, sint32 mipIndex, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue) override;

	void texture_beginBatchUpload(LatteTexture* hostTexture) override;
	void texture_endBatchUpload(LatteTexture* hostTexture) override;
	void* texture_beginZeroCopyUpload(LatteTexture* hostTexture, uint32 uploadSize) override;
	bool texture_supportsBcGpuDecode(LatteTexture* hostTexture, sint32 width, sint32 height) override;
	bool texture_loadSliceBcGpu(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedBytes, bool isBc3) override;
	void texture_verifyBcGpuSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 sliceIndex, sint32 mipIndex, const void* cpuGoldRgba8, uint32 byteSize) override;
	bool texture_loadSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedImageSize) override;

	LatteTexture* texture_createTextureEx(Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth) override;

	void texture_setLatteTexture(LatteTextureView* textureView, uint32 textureUnit) override;

	void texture_copyImageSubData(LatteTexture* src, sint32 srcMip, sint32 effectiveSrcX, sint32 effectiveSrcY, sint32 srcSlice, LatteTexture* dst, sint32 dstMip, sint32 effectiveDstX, sint32 effectiveDstY, sint32 dstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight, sint32 srcDepth) override;
	LatteTextureReadbackInfo* texture_createReadback(LatteTextureView* textureView, LatteTextureReadbackCreateResult& resultOut) override;
	void texture_releaseReadbackBuffer(uint32 offset);

	// surface copy
	void surfaceCopy_copySurfaceWithFormatConversion(LatteTexture* sourceTexture, sint32 srcMip, sint32 srcSlice, LatteTexture* destinationTexture, sint32 dstMip, sint32 dstSlice, sint32 width, sint32 height) override;
	void surfaceCopy_notifyTextureRelease(LatteTextureVk* hostTexture);

	private:
	void surfaceCopy_viaDrawcall(LatteTextureVk* srcTextureVk, sint32 texSrcMip, sint32 texSrcSlice, LatteTextureVk* dstTextureVk, sint32 texDstMip, sint32 texDstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight);
	bool surfaceCopy_viaDcTransfer(LatteTextureVk* srcTextureVk, sint32 texSrcMip, sint32 texSrcSlice, LatteTextureVk* dstTextureVk, sint32 texDstMip, sint32 texDstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight);

	void surfaceCopy_cleanup();

private:
	void copySurface_initShaders();
	uint64 copySurface_getPipelineStateHash(struct VkCopySurfaceState_t& state);
	struct CopySurfacePipelineInfo* copySurface_getCachedPipeline(struct VkCopySurfaceState_t& state);
	struct CopySurfacePipelineInfo* copySurface_getOrCreateGraphicsPipeline(struct VkCopySurfaceState_t& state);
	VKRObjectTextureView* surfaceCopy_createImageView(LatteTextureVk* textureVk, uint32 sliceIndex, uint32 mipIndex);
	VKRObjectFramebuffer* surfaceCopy_getOrCreateFramebuffer(struct VkCopySurfaceState_t& state, struct CopySurfacePipelineInfo* pipelineInfo);
	VKRObjectDescriptorSet* surfaceCopy_getOrCreateDescriptorSet(struct VkCopySurfaceState_t& state, struct CopySurfacePipelineInfo* pipelineInfo);

	VKRObjectRenderPass* copySurface_createRenderpass(struct VkCopySurfaceState_t& state);

	std::unordered_map<uint64, struct CopySurfacePipelineInfo*> m_copySurfacePipelineCache;

public:
	// renderer interface
	void bufferCache_init(const sint32 bufferSize) override;
	void bufferCache_upload(const uint8* buffer, sint32 size, uint32 bufferOffset) override;
	void bufferCache_uploadParts(std::span<const BufferCacheUploadPart> parts, uint32 bufferOffset) override;
	void bufferCache_copy(uint32 srcOffset, uint32 dstOffset, uint32 size) override;

	void buffer_bindVertexBuffers(std::span<BindBufferParam> bindings) override;
	bool buffer_wyVertexBindingStillValid(uint32 index, uint32 cacheOffset, uint32 fixedBufferSize, uint32 guestAddress, uint32 stride) override;
	void buffer_wyPrepareOrphanedRebind(); // OE375: resolve orphaned binds BEFORE draw_setRenderPass (spill may end a pass)
	void buffer_wyRebindIfOrphaned(); // AndWellU: re-record vertex/index binds orphaned by a mid-draw submit
	void buffer_bindVertexStrideWorkaroundBuffer(VkBuffer fixedBuffer, uint32 offset, uint32 bufferIndex, uint32 size);
	std::pair<VkBuffer, uint32> buffer_genStrideWorkaroundVertexBuffer(MPTR buffer, uint32 size, uint32 oldStride);
	void buffer_bindUniformBuffer(LatteConst::ShaderType shaderType, uint32 bufferIndex, uint32 offset, uint32 size) override;

	RendererShader* shader_create(RendererShader::ShaderType type, uint64 baseHash, uint64 auxHash, const std::string& source, bool isGameShader, bool isGfxPackShader) override;

	IndexAllocation indexData_reserveIndexMemory(uint32 size) override;
	void indexData_releaseIndexMemory(IndexAllocation& allocation) override;
	void indexData_uploadIndexMemory(IndexAllocation& allocation) override;

	// externally callable
	void GetTextureFormatInfoVK(Latte::E_GX2SURFFMT format, bool isDepth, Latte::E_DIM dim, sint32 width, sint32 height, FormatInfoVK* formatInfoOut);
	void unregisterGraphicsPipeline(PipelineInfo* pipelineInfo);

private:
	struct VkRendererState
	{
		VkRendererState() = default;
		VkRendererState(const VkRendererState&) = delete;
		VkRendererState(VkRendererState&&) noexcept = delete;

		// textures
		LatteTextureViewVk* boundTexture[128]{};

		// rendertarget
		CachedFBOVk* activeFBO{}; // the FBO active for the emulated GPU

		// command buffer
		VkCommandBuffer currentCommandBuffer{};

		// pipeline
		VkPipeline currentPipeline{ VK_NULL_HANDLE };

		// renderpass
		CachedFBOVk* activeRenderpassFBO{}; // the FBO of the currently active Vulkan renderpass
		bool wyPassDepthReadOnly{}; // true when activeRenderpassFBO was opened with kWyRpMaskDepthReadOnly
		bool wyFirstDrawUsesPp{}; // true when wy_tryFsOvwPingPong flipped colorBuffer[0] for this draw
		bool wyPassHasPartialRenderArea{}; // true when activeRenderpassFBO was opened with partial renderArea + DONT_CARE
		VkRect2D wyPassRenderArea{};
		bool wySubpassPpActive{};
		uint8 wySubpassPpStage{}; // 0 = writing srcImg (att 0), 1 = writing dstImg (att 1)
		int wySubpassPpSrcParity{};
		CachedFBOVk* wySubpassPpFbo{};
		LatteTextureVk* wySubpassPpTarget{};
		uint64 wyPassOpenVsHash{};
		uint64 wyPassOpenPsHash{};
		uint64 wyTransferWriteSeq{}; // monotonic counter incremented on image transfer/clear writes
		uint64 wyVsTransferSyncSeq{}; // last wyTransferWriteSeq synced to VERTEX_SHADER stage
		uint64 wyGsTransferSyncSeq{}; // last wyTransferWriteSeq synced to GEOMETRY_SHADER stage

		// drawcall state
		PipelineInfo* activePipelineInfo{ nullptr };
		VkDescriptorSetInfo* activeVertexDS{ nullptr };
		VkDescriptorSetInfo* activePixelDS{ nullptr };
		VkDescriptorSetInfo* activeGeometryDS{ nullptr };
		bool descriptorSetsChanged{ false };
		CachedFBOVk::RendertargetSelfDependencyMask m_curRenderpassSelfDependencyInfo{};
		VkImageAspectFlags feedbackLoopImageAspect{0xFFFFFFFF};
		// viewport and scissor box
		VkViewport currentViewport{};
		VkRect2D currentScissorRect{};

		// vertex bindings
		struct
		{
			uint32 offset;
			VkBuffer buffer{ VK_NULL_HANDLE }; // OE349o66: ring slot vs static mirror
		}currentVertexBinding[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};

		// index buffer
		Renderer::INDEX_TYPE activeIndexType{};
		uint32 activeIndexBufferIndex{};
		uint32 activeIndexBufferOffset{};

		// AndWellU: mid-draw-submit orphan detection. Any SubmitCommandBuffer between the
		// vertex/index binds and the draw begins a new command buffer and resetCommandBufferState()
		// clears the dedup state, so those binds are never re-recorded -> Adreno silently produces
		// no fragments for the affected draw. The generation counter is bumped on every reset and
		// shadow copies let the draw path force a rebind right before vkCmdDrawIndexed.
		uint64 wyBindGeneration{ 0 };
		uint64 wyVertexBindGen{ 0 };
		bool wyVertexBoundValid[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		uint32 wyVertexBoundOffset[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		VkBuffer wyVertexBoundBuffer[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{}; // OE349o66
		// OE375: keep the original cache binding so an orphaned rebind re-resolves against the
		// current ring generation instead of replaying a potentially stale ring offset.
		uint32 wyVertexBoundCacheOffset[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		uint32 wyVertexBoundCacheSize[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		uint32 wyVertexBoundRingGen[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		uint8 wyVertexBoundFromMirror[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		// VtxDirty: extra shadow authority needed to prove a previous bind is still current.
		uint32 wyVertexBoundGuestAddr[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		uint32 wyVertexBoundStride[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{};
		uint32 wyVertexBoundRingRecId[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS]{}; // 1-based WyRingRec id, 0 = not a single direct ring record
		uint64 wyIndexBindGen{ 0 };
		bool wyIndexBindValid{ false };
		VkBuffer wyIndexBoundBuffer{ VK_NULL_HANDLE };
		uint32 wyIndexBoundOffset{ 0 };
		uint32 wyIndexBoundBufferIndex{ 0 };
		uint32 wyIndexBoundGuestAddr{ 0 };
		uint32 wyIndexBoundGuestSize{ 0 };
		VkIndexType wyIndexBoundType{ VK_INDEX_TYPE_MAX_ENUM };

		// polygon offset
		uint32 prevPolygonFrontOffsetU32{ 0xFFFFFFFF };
		uint32 prevPolygonFrontScaleU32{ 0xFFFFFFFF };
		uint32 prevPolygonFrontClampU32{ 0xFFFFFFFF };

		// G-2B Round 3: blend constants & descriptor set bind dedup cache
		bool prevBlendConstantsValid{ false };
		uint32 prevBlendConstantsU32[4]{};

		VkPipelineLayout boundDescPipelineLayout{ VK_NULL_HANDLE };
		struct BoundDescSetSlot
		{
			VkDescriptorSet set{ VK_NULL_HANDLE };
			uint32 dynCount{ 0 };
			uint32 dynOffsets[17]{};
		} boundDescSets[3]{};

		void invalidateDescriptorSetCache()
		{
			boundDescPipelineLayout = VK_NULL_HANDLE;
			boundDescSets[0].set = VK_NULL_HANDLE;
			boundDescSets[1].set = VK_NULL_HANDLE;
			boundDescSets[2].set = VK_NULL_HANDLE;
		}

		void resetCommandBufferState()
		{
			prevPolygonFrontOffsetU32 = 0xFFFFFFFF;
			prevPolygonFrontScaleU32 = 0xFFFFFFFF;
			prevPolygonFrontClampU32 = 0xFFFFFFFF;
			prevBlendConstantsValid = false;
			invalidateDescriptorSetCache();
			currentPipeline = VK_NULL_HANDLE;
			for (auto& itr : currentVertexBinding)
			{
				itr.offset = 0xFFFFFFFF;
			}
			activeIndexType = Renderer::INDEX_TYPE::NONE;
			activeIndexBufferIndex = std::numeric_limits<uint32>::max();
			activeIndexBufferOffset = std::numeric_limits<uint32>::max();
			feedbackLoopImageAspect = 0xFFFFFFFF;
			wyBindGeneration++; // AndWellU: bindings recorded before this reset are orphaned
		}

		// invalidation / flushing
		uint64 currentFlushIndex{0};
		// Read-after-write visibility per shader stage (VS=0, GS=1, FS=2). A narrow barrier may only
		// cover a subset of reader stages, so treating currentFlushIndex as globally synchronized is
		// only valid for stages recorded here. ~0ull means no barrier has synchronized this class yet.
		uint64 wyColorReadSyncEpoch[3]{ ~0ull, ~0ull, ~0ull };
		uint64 wyDepthReadSyncEpoch[3]{ ~0ull, ~0ull, ~0ull };
		bool colorBufferSyncPending{false}; // guest color-buffer sync since the previous draw; survives command-buffer resets
		bool requestFlush{ false }; // flush after every draw operation. The renderpass dependencies dont handle dependencies across multiple drawcalls inside a single renderpass

		// draw sequence
		bool drawSequenceSkip; // if true, skip draw_execute()
		uint32 drawSequenceSkipReason{}; // OE349o80 1=rastkill 2=noRT 3=shadererr
	}m_state;

	// OE382 prototype: live 720p depth texture whose pixel descriptor sample is redirected to an
	// independent shadow copy for the current draw. Cleared/updated before draw_setRenderPass.
	LatteTextureVk* m_wyDepthShadowTarget{};
	LatteTextureVk* m_wyColorShadowTargets[8]{}; // color attachments redirected to clean snapshot for current draw
	uint32 m_wyColorShadowTargetCount{ 0 };
	bool wyIsColorShadowTarget(const LatteTexture* tex) const
	{
		for (uint32 i = 0; i < m_wyColorShadowTargetCount; ++i)
			if ((const LatteTexture*)m_wyColorShadowTargets[i] == tex)
				return true;
		return false;
	}
	struct WyFirstDrawInfo
	{
		bool valid = false;
		uint32 baseVertex = 0;
		uint32 baseInstance = 0;
		uint32 instanceCount = 0;
		uint32 count = 0;
		Renderer::INDEX_TYPE indexType = Renderer::INDEX_TYPE::NONE;
		uint32 hostIndexCount = 0;
		const void* hostIndexMem = nullptr;
		Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode{};
		bool hasPixelShadowOverride = false;
		bool useMirrorVS = false;
		const uint32* dynamicOffsetsVS = nullptr;
		sint32 numDynOffsetsVS = 0;
	} m_wyFirstDrawInfo;
	bool wyProveFirstDrawCoveredRect(CachedFBOVk* fboVk, VKRObjectRenderPass* rp, bool hasUnhandledSelfDep, bool allowPartialVp, sint32& outCovX0, sint32& outCovY0, sint32& outCovX1, sint32& outCovY1, uint32& outMask, const char** outReason, uint32& outDetail);
	bool wyCanDontCareFullscreenColorPass(CachedFBOVk* fboVk, VKRObjectRenderPass* rp, bool hasUnhandledSelfDep, uint32& outMask, const char** outReason, uint32& outDetail);
	bool m_wyPrevDrawUsedDepthShadow{}; // next continued draw must reapply/bind the shadow
	bool m_wyPrevDrawUsedColorShadow{}; // next continued draw must reapply/bind the color feedback shadow
	uint64 m_wyColorSyncEpoch{ 0 }; // bumped on guest SurfaceSync(CB_ALL_DEST_BASE_ENA)
	bool m_wyPrevVertexShadowBound{}; // OE403 V3.2: previous continued/current draw bound an opt vertex shadow
	bool m_wyPrevPixelShadowBound{}; // OE403 V3.2: previous draw bound any pixel self-feedback shadow
	bool m_wyForceRecomputeSelfDep{};

	// OE382: per-snapshot depth-shadow bookkeeping (clean generation + lifecycle + LRU eviction)
	// and GPU resources keyed by snapshot uid. Resources are released after the recording command
	// buffer finishes so in-flight draws never read a destroyed image/view.
	AndWellUD720::SnapshotBook m_wyD720SnapshotBook{ 64 };
	std::map<uint64_t, WyD720SnapshotResource*> m_wyD720SnapshotResources;
	AndWellUD720::DeferredFreeQueue<WyD720SnapshotResource*> m_wyDeferredSnapshotFree;
	bool m_wyD720Shutdown{};

	std::unique_ptr<SwapchainInfoVk> m_mainSwapchainInfo{}, m_padSwapchainInfo{};
	std::atomic_flag m_destroyPadSwapchainNextAcquire{};
	bool IsSwapchainInfoValid(bool mainWindow) const;

	VkRenderPass m_imguiRenderPass = VK_NULL_HANDLE;
	void wyEndSwapchainPassIfOpen();
	bool m_wySwapchainPassOpen = false;
	bool m_wySwapchainPassMainWindow = false;
	bool m_wyImguiInSwapchainPass = false;
	sint32 m_wySwapchainPassImageIndex = -1;
	VkFramebuffer m_wyImguiDeferredFb = VK_NULL_HANDLE;
	VkExtent2D m_wyImguiDeferredExt{};

	VkDescriptorPool m_descriptorPool;

  public:
	struct QueueFamilyIndices
	{
		int32_t graphicsFamily = -1;
		int32_t presentFamily = -1;

		bool IsComplete() const	{ return graphicsFamily >= 0 && presentFamily >= 0;	}
	};
	static QueueFamilyIndices FindQueueFamilies(VkSurfaceKHR surface, VkPhysicalDevice device);

  private:

	struct FeatureControl
	{
		struct
		{
			// if using new optional extensions add to CheckDeviceExtensionSupport and CreateDeviceCreateInfo
			bool tooling_info = false; // VK_EXT_tooling_info
			bool depth_range_unrestricted = false;
			bool nv_fill_rectangle = false; // NV_fill_rectangle
			bool pipeline_feedback = false;
			bool pipeline_creation_cache_control = false; // VK_EXT_pipeline_creation_cache_control
			bool custom_border_color = false; // VK_EXT_custom_border_color
			bool custom_border_color_without_format = false; // VK_EXT_custom_border_color (specifically customBorderColorWithoutFormat)
			bool cubic_filter = false; // VK_EXT_FILTER_CUBIC_EXTENSION_NAME
			bool driver_properties = false; // VK_KHR_driver_properties
			bool external_memory_host = false; // VK_EXT_external_memory_host
			bool synchronization2 = false; // VK_KHR_synchronization2
			bool dynamic_rendering = false; // VK_KHR_dynamic_rendering
			bool shader_float_controls = false; // VK_KHR_shader_float_controls
			bool present_wait = false; // VK_KHR_present_wait
			bool depth_clip_enable = false; // VK_EXT_depth_clip_enable
			bool pipeline_robustness = false; // VK_EXT_pipeline_robustness
			bool vertex_attribute_divisor = false; // VK_KHR_vertex_attribute_divisor (with supportsNonZeroFirstInstance, vertexAttributeInstanceRateDivisor and maxVertexAttribDivisor >= 0xFFFF)
			bool attachment_feedback_loop_layout = false; // VK_EXT_attachment_feedback_loop_layout
			bool attachment_feedback_loop_dynamic_state = false; // VK_EXT_attachment_feedback_loop_dynamic_state (this is forced to false if VK_EXT_attachment_feedback_loop_layout is not supported)
			bool device_fault = false; // VK_EXT_device_fault
			bool load_store_op_none = false; // VK_KHR_load_store_op_none / VK_EXT_load_store_op_none
			bool load_store_op_none_khr = false;
			bool load_store_op_none_ext = false;
			// S1e featx (opt-in debug.andwellu.featx=1): extensions actually requested in the feature chain
			bool wy_featx_roaa_ext = false;
			bool wy_featx_roaa_arm = false;
			bool wy_featx_tile_image = false;
			bool wy_featx_sep_ds = false;
		}deviceExtensions;

		struct
		{
			bool shaderRoundingModeRTEFloat32{ false };
		}shaderFloatControls; // from VK_KHR_shader_float_controls

		struct
		{
			bool debug_utils = false; // VK_EXT_DEBUG_UTILS
		}instanceExtensions;

		struct
		{
			uint32 minUniformBufferOffsetAlignment = 256;
			uint32 nonCoherentAtomSize = 256;
			// calculated
			uint32 calcUniformBufferAlignmentM1{};
		}limits;

		bool usingDebugMarkerTool{ false }; // validation layer or other tool capable of handling debug markers is used
		bool usingTracingTool{ false }; // frame debugger or other API replaying tool is used
		bool disableMultithreadedCompilation{ false }; // for old nvidia drivers

	}m_featureControl{};
	static bool CheckDeviceExtensionSupport(const VkPhysicalDevice device, FeatureControl& info);
	static std::vector<const char*> CheckInstanceExtensionSupport(FeatureControl& info);

	bool UpdateSwapchainProperties(bool mainWindow);
	void SwapBuffer(bool mainWindow);

	VkDescriptorSetLayout m_swapchainDescriptorSetLayout;

	VkQueue m_graphicsQueue, m_presentQueue;

	// swapchain

	std::vector<VkDeviceQueueCreateInfo> CreateQueueCreateInfos(const std::set<int>& uniqueQueueFamilies) const;
	VkDeviceCreateInfo CreateDeviceCreateInfo(const std::vector<VkDeviceQueueCreateInfo>& queueCreateInfos, const VkPhysicalDeviceFeatures& deviceFeatures, const void* deviceExtensionStructs, std::vector<const char*>& used_extensions) const;
	static bool IsDeviceSuitable(VkSurfaceKHR surface, const VkPhysicalDevice& device);

	void CreateCommandPool();
	void CreateCommandBuffers();

	void swapchain_createDescriptorSetLayout();

	// shader

	bool IsAsyncPipelineAllowed(uint32 numIndices);

	uint64 GetDescriptorSetStateHash(LatteDecompilerShader* shader);

	// imgui
	bool ImguiBegin(bool mainWindow) override;
	void ImguiEnd() override;
	ImTextureID GenerateTexture(const std::vector<uint8>& data, const Vector2i& size) override;
	void DeleteTexture(ImTextureID id) override;
	void DeleteFontTextures() override;
	bool BeginFrame(bool mainWindow) override;

	bool UseTFViaSSBO() const override
	{
		return true;
	}

	// drawcall emulation
	PipelineInfo* draw_createGraphicsPipeline(uint32 indexCount);
	PipelineInfo* draw_getOrCreateGraphicsPipeline(uint32 indexCount);

	void draw_updateVkBlendConstants();
	void draw_updateDepthBias(bool forceUpdate);

	void draw_setRenderPass();
	void draw_endRenderPass(uint8 wyReason = 0, const struct WyCopyBreakAttr* wyCopyAttr = nullptr); // OE381v/OE383g: optional caller category + copy attribution

	void draw_beginSequence() override;
	void draw_execute(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext) override;
	void draw_endSequence() override;

	void draw_updateVertexBuffersDirectAccess();
	void draw_updateUniformBuffersDirectAccess(LatteDecompilerShader* shader, const uint32 uniformBufferRegOffset, LatteConst::ShaderType shaderType);

	bool draw_prepareDynamicOffsetsForDescriptorSet(uint32 shaderStageIndex, uint32* dynamicOffsets, sint32& numDynOffsets, const PipelineInfo* pipeline_info, VkDescriptorSetInfo* dsInfo);
	VkDescriptorSet wyEnsureMirrorDescriptorSet(VkDescriptorSetInfo* dsInfo); // OE375
	VkDescriptorSetInfo* draw_getOrCreateDescriptorSet(PipelineInfo* pipeline_info, LatteDecompilerShader* shader);
	VkDescriptorSet wy_getSelfFeedbackSnapshotDS(VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex, bool reuseIfClean = false);
	VkDescriptorSet wy_getSelfFeedbackSnapshotDSMulti(VkDescriptorSetInfo* pixelDS, LatteTextureVk* const* targets, uint32 numTargets);
	VkDescriptorSet wy_resolveColorReadOnlyShadow(VkDescriptorSetInfo* pixelDS);
	VkDescriptorSet wy_tryFsOvwPingPong(VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex, VkDescriptorSet& outMirrorDS);
	VkDescriptorSet wyResolvePpAltDS(VkDescriptorSetInfo* ds, bool useMirror, bool allowMaterializeOnFail = true);
	bool wyHasPendingG2BForTexture(LatteTexture* tex);
	void wyPpMaterialize(LatteTextureVk* tex);
	void wyPpDiscard(LatteTextureVk* tex);
	void wySubpassPpShutdown();
	bool wySubpassPpCreatePool(uint32 maxSets = 0);
	VkResult wySubpassPpAllocateSets(const VkDescriptorSetLayout* layouts, uint32 count, VkDescriptorSet* outSets, VkDescriptorPool* outPool);
	bool wySubpassPpPrepareFallbackDS(CachedFBOVk* fboVk, LatteTextureVk* targetTex, int srcParity);
	bool wySubpassPpPreparePairLayouts(CachedFBOVk* fboVk, int srcParity);
	bool wySubpassPpEnsurePoolAndFallback(VkFormat colorFmt);
	void wySubpassPpFallbackCopy();
	void wySubpassPpRecordCandidate(CachedFBOVk* fboVk, LatteTextureVk* targetTex, int srcParity, VkDescriptorSetInfo* pixelDS);
	bool wySubpassPpTryOpenPass(CachedFBOVk* fboVk, VkRenderPass& outRp, VkFramebuffer& outFb);
	bool wySubpassPpTryFlipDraw(PipelineInfo* pi, VkDescriptorSetInfo* vertexDS, VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex,
		const uint32_t* dynOffsetsVS, sint32 numDynVS, bool useMirrorVS,
		const uint32_t* dynOffsetsPS, sint32 numDynPS, bool useMirrorPS,
		INDEX_TYPE hostIndexType, uint32 hostIndexCount, const void* hostIndexMem, uint32 count, uint32 instanceCount, uint32 baseVertex, uint32 baseInstance,
		Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode);
	VkPipeline wySubpassPpGetOrBuildSubpass0Pipe(PipelineInfo* pi, CachedFBOVk* fboVk);
	VkPipeline wySubpassPpGetOrBuildSubpass1Pipe(PipelineInfo* pi, CachedFBOVk* fboVk);
	bool wySubpassReorderEnsurePool();
	bool wySubpassReorderTryBegin(CachedFBOVk* fboVk);
	bool wySubpassReorderTryMergeWithFlip(CachedFBOVk* fboVk, LatteTextureVk* targetTex, int srcParity);
	void wySubpassReorderRecordReads(VkDescriptorSetInfo* vertexDS, VkDescriptorSetInfo* pixelDS);
	void wySubpassReorderEndRecording();
	void wySubpassReorderFlush(const char* reason);
	bool wySubpassReorderHasConflictTex(LatteTexture* tex, bool isWrite) const;
	void wySubpassReorderCheckConflictTex(LatteTexture* tex, bool isWrite, const char* reason);
	bool wySubpassReorderHasConflictPhys(uint32 phys, uint32 size, bool isWrite) const;
	void wySubpassReorderCheckConflictFbo(CachedFBOVk* fboVk, const char* reason);
	void wySubpassReorderNoteColorPassOpen(CachedFBOVk* fboVk, int srcParity, uint64 openVs, uint64 openPs);
	bool wyProveIdentityUvFullscreenTri(PipelineInfo* pi, uint32 attrLoc, bool byteSwapped,
		const uint32_t* dynOffsetsVS, sint32 numDynVS, bool useMirrorVS,
		INDEX_TYPE hostIndexType, uint32 hostIndexCount, const void* hostIndexMem, uint32 count, uint32 instanceCount, uint32 baseVertex, uint32 baseInstance,
		Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode,
		float outDebugVerts[3][4]);
	struct WySubpassPpPlan
	{
		bool valid = false;
		bool isReorderPlan = false;
		uint64 openPairs[4][2]{}; // up to 4 recent (openVsHash, openPsHash) entries
		uint32 openCount = 0;
		uint32 openNext = 0;
		uint64 vsHash = 0;
		uint64 psHash = 0;
		uint32 targetBinding = 0;
		uint32 compSelPacked = 0;
		uint32 missStreak = 0;
		uint32 cooldownUntilFrame = 0;
	};
	struct WySubpassPpMultiDS
	{
		VkDescriptorSet ds = VK_NULL_HANDLE;
		VkDescriptorPool pool = VK_NULL_HANDLE;
		LatteTextureVk* boundTex = nullptr;
		uint64 boundTexUid = 0;
		std::vector<uint32> otherBindings;
		std::vector<VkImageView> otherViews;
		std::vector<VkSampler> otherSamplers;
		std::vector<VKRObjectTextureView*> otherViewObjs;
		std::vector<VKRObjectSampler*> otherSamplerObjs;
		uint64 lastUseFrame = 0;
	};
	struct WySubpassPpPipeEntry
	{
		bool failed = false;
		VkShaderModule fragMod = VK_NULL_HANDLE;
		VkDescriptorSetLayout pixelDSL = VK_NULL_HANDLE;
		VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
		VkPipeline pipe = VK_NULL_HANDLE;
		VkDescriptorSet inputAttDS[2]{};
		VkDescriptorPool inputAttPool = VK_NULL_HANDLE;
		VKRObjectTextureView* inputAttViewObjs[2]{};
		std::vector<uint32> allBindings; // sorted complete binding signature owned by this entry
		std::vector<WySubpassPpMultiDS> multiDS[2];
		LatteTextureVk* boundTex = nullptr;
		uint64 boundTexUid = 0;
		uint64 vertexDSL = 0;
		uint32 targetBinding = 0;
		uint32 compSelPacked = 0;
	};
	struct WySubpassPpLastColorOpen
	{
		bool valid = false;
		uint32 frame = 0;
		uint64 openVs = 0;
		uint64 openPs = 0;
		bool sawOtherPass = false;
	};
	struct WySubpassReorderRange
	{
		LatteTextureVk* tex = nullptr;
		uint32 phys = 0;
		uint32 size = 0;
	};
	VkDescriptorPool m_wySubpassPpPool = VK_NULL_HANDLE; // current allocation pool
	std::vector<VkDescriptorPool> m_wySubpassPpPools;   // all pools owned by subpasspp (freed at shutdown)
	VkDescriptorSetLayout m_wySubpassPpFbDSL = VK_NULL_HANDLE;
	VkPipelineLayout m_wySubpassPpFbLayout = VK_NULL_HANDLE;
	VkShaderModule m_wySubpassPpFbVs = VK_NULL_HANDLE;
	VkShaderModule m_wySubpassPpFbPs = VK_NULL_HANDLE;
	std::unordered_map<uint32, VkPipeline> m_wySubpassPpFbPipeByFmt;
	VkDescriptorSet m_wySubpassPpFbDS[2]{};
	VkDescriptorPool m_wySubpassPpFbDSPool = VK_NULL_HANDLE;
	LatteTextureVk* m_wySubpassPpFbTex = nullptr;
	uint64 m_wySubpassPpFbTexUid = 0;
	std::unordered_map<uint64, WySubpassPpPlan> m_wySubpassPpPlans;
	std::unordered_map<uint64, WySubpassPpPipeEntry> m_wySubpassPpPipes;
	std::unordered_map<uint64, WySubpassPpLastColorOpen> m_wySubpassPpLastColorOpen;
	// Generic fail-closed non-adjacent pass reordering via secondary CB (RENDER_PASS_CONTINUE_BIT).
	static constexpr uint32 kWySubpassReorderSecPerSlot = 4;
	VkCommandPool m_wySubpassReorderPool = VK_NULL_HANDLE;
	bool m_wySubpassReorderRecording = false;
	bool m_wySubpassReorderDeferred = false;
	bool m_wySubpassReorderInFlush = false;
	VkCommandBuffer m_wySubpassReorderSavedPrimary = VK_NULL_HANDLE;
	VkCommandBuffer m_wySubpassReorderActiveSec = VK_NULL_HANDLE;
	CachedFBOVk* m_wySubpassReorderFbo = nullptr;
	LatteTextureVk* m_wySubpassReorderTarget = nullptr;
	int m_wySubpassReorderSrcParity = 0;
	uint32 m_wySubpassReorderWritePhys = 0;
	uint32 m_wySubpassReorderWriteSize = 0;
	std::vector<WySubpassReorderRange> m_wySubpassReorderReads;
	VkDescriptorSet wy_getDepth720SnapshotDS(VkDescriptorSetInfo* pixelDS, LatteTextureVk* targetTex);
	VkDescriptorSet wy_resolveDepth720Shadow(VkDescriptorSetInfo* pixelDS);
	void wyD720RetireSnapshot(uint64_t uid);
	void wyD720DestroySnapshotResource(WyD720SnapshotResource* res);
	void wyD720Shutdown();
	void draw_prepareDescriptorSets(PipelineInfo* pipeline_info, VkDescriptorSetInfo*& vertexDS, VkDescriptorSetInfo*& pixelDS, VkDescriptorSetInfo*& geometryDS);
	void draw_handleSpecialState5();

	// draw synchronization helper
	void sync_inputTexturesChanged(bool withinFeedbackLoopRenderPass = false);
	void sync_RenderPassLoadTextures(CachedFBOVk* fboVk, bool depthReadOnly = false);
	void sync_RenderPassStoreTextures(CachedFBOVk* fboVk);

	// command buffer
	VkCommandBuffer getCurrentCommandBuffer() const { return m_state.currentCommandBuffer; }

	// uniform
	uint32 uniformData_uploadUniformDataBufferGetOffset(std::span<uint8, std::dynamic_extent> data);
	void uniformData_updateUniformVars(uint32 shaderStageIndex, LatteDecompilerShader* shader, float* __restrict uniformBuf);
	void uniformData_updateUniformVarsIncremental(uint32 shaderStageIndex, LatteDecompilerShader* shader, uint8& stageUniformModifiedMask, float* __restrict uniformBuf, bool aluConstDirty, uint32 uniformBufferDirtyMask);

	// misc
	void CreatePipelineCache();
	VkPipelineShaderStageCreateInfo CreatePipelineShaderStageCreateInfo(VkShaderStageFlagBits stage, VkShaderModule& module, const char* entryName) const;
	VkPipeline backbufferBlit_createGraphicsPipeline(VkDescriptorSetLayout descriptorLayout, bool padView, RendererOutputShader* shader);
	bool AcquireNextSwapchainImage(bool mainWindow);
	void RecreateSwapchain(bool mainWindow, bool skipCreate = false);

	// streamout
	void streamout_setupXfbBuffer(uint32 bufferIndex, sint32 ringBufferOffset, uint32 rangeAddr, uint32 rangeSize) override;
	void streamout_begin() override;
	void bufferCache_copyStreamoutToMainBuffer(uint32 srcOffset, uint32 dstOffset, uint32 size) override;
	void streamout_rendererFinishDrawcall() override;

	// occlusion queries
	LatteQueryObject* occlusionQuery_create() override;
	void occlusionQuery_destroy(LatteQueryObject* queryObj) override;
	void occlusionQuery_flush() override;
	void occlusionQuery_updateState() override;
	void occlusionQuery_notifyEndCommandBuffer();
	void occlusionQuery_notifyBeginCommandBuffer();

private:
	std::vector<const char*> m_layerNames;
	VkInstance m_instance = VK_NULL_HANDLE;
	VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
	VkDevice  m_logicalDevice = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT m_debugCallback = nullptr;
	volatile bool m_destructionRequested = false;

	QueueFamilyIndices m_indices{};

	Semaphore m_pipeline_cache_semaphore;
	std::shared_mutex m_pipeline_cache_save_mutex;
	std::thread m_pipeline_cache_save_thread;
	VkPipelineCache m_pipeline_cache{ nullptr };
	std::unordered_map<uint64, VkPipeline> m_backbufferBlitPipelineCache;
	std::unordered_map<uint64, VkDescriptorSet> m_backbufferBlitDescriptorSetCache;
	VkPipelineLayout m_pipelineLayout{nullptr};
	VkCommandPool m_commandPool{ nullptr };
	// C1: per-slot command pools for m_commandBuffers[0..127] when debug.andwellu.cmdpool=1 (default empty)
	std::vector<VkCommandPool> m_commandPools;
	// OE345b: GPU execution time measurement (one begin/end timestamp pair per command buffer)
	VkQueryPool m_gpuTsQueryPool{ nullptr };
	double m_gpuTsPeriodNs{ 1.0 };
	// OE361: 每个 render pass 的 GPU 时间归因：每个命令缓冲预留 kWyGpuPassTsMax 对时间戳（begin 前 / end 后各一个）
	static constexpr uint32 kWyGpuPassTsMax = 4096;
	VkQueryPool m_gpuPassTsPool{ VK_NULL_HANDLE };
	bool m_wyGpuProbeAlways{ false };
	bool m_wyGpuProbeOneShotDone{ false };
	bool* m_gpuPassTsActive = nullptr;
	uint32* m_gpuPassTsKey = nullptr;	// [cmdBuf * kWyGpuPassTsMax] 每个 pass 的 RT 尺寸 key (w<<16|h)
	uint32* m_gpuPassTsNum = nullptr;	// [cmdBuf] 已记录 start 时间戳的 pass 数
	sint32* m_gpuPassTsOpen = nullptr;	// [cmdBuf] 当前打开的 pass 槽位（-1 = 无）
	uint64* m_gpuPassTsAux = nullptr;	// OE366b: [cmdBuf * kWyGpuPassTsMax] FBO/格式归因 pack
	WyGpuPassMeta* m_gpuPassTsMeta = nullptr;	// OE386: [cmdBuf * kWyGpuPassTsMax] opt-in f7a7e pass detail (nullptr when disabled)
	// OE367b: 非 render pass 操作（独立 clear / copyImage）的 GPU 时间探针，结果显示在 [Q]
	sint32 wyGpuProbeBegin(uint32 id);
	void wyGpuProbeEnd(sint32 slot);
	void wyGpuProbeMarkBreak(sint32 slot); // S1d: tag a probe slot as nested inside a self-snap break TS
	void wyS1cFeatureCensusOnce();         // S1d: one-shot [CENSUS] feature/extension capability table

	// buffer to cache uniform vars
	VkBuffer m_uniformVarBuffer = VK_NULL_HANDLE;
	VkDeviceMemory m_uniformVarBufferMemory = VK_NULL_HANDLE;
	bool m_uniformVarBufferMemoryIsCoherent{false};
	uint8* m_uniformVarBufferPtr = nullptr;
	uint32 m_uniformVarBufferWriteIndex = 0;
	uint32 m_uniformVarBufferReadIndex = 0;

	// transform feedback ringbuffer
	VkBuffer m_xfbRingBuffer = VK_NULL_HANDLE;
	VkDeviceMemory m_xfbRingBufferMemory = VK_NULL_HANDLE;

	// buffer cache (attributes, uniforms and streamout)
	VkBuffer m_bufferCache = VK_NULL_HANDLE;
	VkDeviceMemory m_bufferCacheMemory = VK_NULL_HANDLE;

	// OE349o66: host-visible upload ring (see bufferCache_upload). Opt-in: debug.andwellu.bcring=1 enables
	// (default off). Combo-only gain: needs bushadow/c2/vtxlazyrec etc. full stack; alone it regresses CP/wall.
	static constexpr uint32 kWyRingPageSize = 0x400; // == CACHE_PAGE_SIZE in LatteBufferCache
	static constexpr uint64 kWyRingSize = 64ull * 1024 * 1024; // OE349o67d: was 8MB -- wrapped every ~3-6 frames (uploads+fills), inside the 3-frame in-flight window; in-flight draws bound to old slots read overwritten bytes. 64MB wraps every ~25-45 frames
	static constexpr uint64 kWyRingSlack = 65536; // OE349o67: descriptor fixed 64KB range must stay in-bounds for end-of-ring slots
	// OE373e: uniform 解析失败的兜底区。descriptor 的 range 固定 64KB，动态 offset 必须落在合法对齐位置，
	// 旧代码失败时回退 offset 0 会读到 ring 起始处的任意字节。ring 头部预留 9 个 64KB scratch 槽，
	// 按 frameNo % 9 轮转（inflight 最大 8，同槽上一使用者必已完成），失败时把 mirror 的权威字节复制进去。
	static constexpr uint32 kWyRingScratchSlotSize = 64u * 1024u;
	static constexpr uint32 kWyRingScratchSlotsPerFrame = 8; // OE375: per-frame bump slots (same-frame collisions fixed)
	static constexpr uint32 kWyRingScratchSlots = 9; // frames in flight (max 8) + current frame
	static constexpr uint32 kWyRingScratchSize = kWyRingScratchSlotSize * kWyRingScratchSlotsPerFrame * kWyRingScratchSlots;
	// OE374: ring 分成 4 个轮转区域。旧 wrap 在单圈内直接回到头部，跨帧复用的旧记录
	// （例如长期不变化的顶点快照）仍可能被已录制 draw 引用，覆盖会读坏数据。改为区域轮转：
	// 只有离开足够多帧、确定没有在途/当前帧 draw 再引用该区域的槽时才复用它。
	static constexpr uint32 kWyRingRegionCount = 4;
	static constexpr uint64 kWyRingRegionSize = ((kWyRingSize - kWyRingScratchSize) / kWyRingRegionCount) & ~255ull;
	struct WyRingPage
	{
		uint32 cacheBase;	// cache offset of the upload that owns this page
		uint32 ringBase;	// where that upload starts inside m_wyRing
		uint32 len;			// upload size in bytes
		uint32 gen;			// ring generation, bumped on every wrap
		uint32 mirrorStale;	// mirror no longer holds the newest bytes for this page
	};
	VkBuffer m_wyRing = VK_NULL_HANDLE;
	VkDeviceMemory m_wyRingMemory = VK_NULL_HANDLE;
	uint8* m_wyRingPtr = nullptr;
	WyRingPage* m_wyRingPages = nullptr;
	uint32 m_wyRingPageCount = 0;
	VkDeviceSize m_wyRingCur = 0;
	uint32 m_wyRingGen = 0;
	// OE349fix: ring cursor at the start of every frame, so a CPU memcpy into the ring can skip
	// the byte range that draws submitted up to m_wyInflightDepth frames ago may still read.
	uint32 m_wyRingFrameBase[16] = {};
	uint64 m_wyRingFrameNo = 0;
	uint32 m_wyInflightDepth = 1; // OE372: restore upstream default
	uint32 m_wyRingFrameLap[16] = {};
	uint32 m_wyRingLapLimit = 0; // 当前轮转区域的可写上限（OE374: 区域末尾）
	uint32 m_wyRingCurRegion = 0;
	uint32 m_wyRingRegionLastUse[kWyRingRegionCount] = {}; // 离开该区域时的 frameNo
	bool m_wyRingRegionUsed[kWyRingRegionCount] = {}; // OE375: separate valid flag (0 is a valid frameNo)
	uint64 m_wyRingScratchAllocFrame = ~0ull; // OE375: per-frame bump state for uniform scratch slots
	uint32 m_wyRingScratchUsed = 0;
	void wyBarrierRingCopyBegin(); // OE375: wait prior shader/transfer accesses before overwriting ring/mirror bytes
	void wyBarrierRingCopyDone();  // OE375: publish transfer writes to later copies and shader/vertex reads
	// r123: optional compute-shader scatter for coalesced ring->bufferCache writebacks (debug.andwellu.ringscatter=1)
	static constexpr uint32 kWyRingScatterSpanCap = 65536;
	bool m_wyRingScatterReady = false;
	VkShaderModule m_wyRingScatterMod = VK_NULL_HANDLE;
	VkDescriptorSetLayout m_wyRingScatterDSL = VK_NULL_HANDLE;
	VkPipelineLayout m_wyRingScatterPipeLayout = VK_NULL_HANDLE;
	VkPipeline m_wyRingScatterPipe = VK_NULL_HANDLE;
	VkDescriptorPool m_wyRingScatterPool = VK_NULL_HANDLE;
	VkDescriptorSet m_wyRingScatterDS = VK_NULL_HANDLE;
	VkBuffer m_wyRingScatterSpanBuf = VK_NULL_HANDLE;
	VkDeviceMemory m_wyRingScatterSpanMem = VK_NULL_HANDLE;
	uint32* m_wyRingScatterSpanPtr = nullptr;
	uint32 m_wyRingScatterSpanCur = 0;
	uint64 m_wyRingScatterLastCmdId = 0;
	// RingScatter validation diagnostics (cumulative since init).
	uint64 m_wyRingScatterDispatchCalls = 0;
	uint64 m_wyRingScatterDispatchSpans = 0;
	uint64 m_wyRingScatterSpanResets = 0;
	uint64 m_wyRingScatterFallbackCalls = 0;
	uint64 m_wyRingScatterPassOpenSkips = 0;
	uint32 m_wyRingScatterMaxSpanCur = 0;
	uint64 m_wyRingScatterStatFrame = 0;
	void wyRingScatterInit();
	void wyRingScatterShutdown();
	// OE349fix2-diag: last frame whose CPU write landed in each host-visible cache page, so the
	// in-place memcpy fast path can report writes into bytes an unfinished frame may still read.
	uint16* m_bchPageFrame = nullptr;
	uint32 m_bchPageCount = 0;
	void bchTrackWrite(uint32 off, uint32 size);
	// OE401: CPU shadow of the buffer cache, used to fill vertex/uniform snapshot mirror gaps by CPU memcpy
	// instead of a mirror->ring GPU copy (which has to end the render pass). 4-byte word validity bitmap.
	uint8* m_wyCpuShadow = nullptr;
	uint64* m_wyCpuShadowBits = nullptr;
	uint32 m_wyCpuShadowSize = 0;
	uint32 m_wyCpuShadowBitWords = 0;
	void wyCpuShadowInit(uint32 bufferSize);
	void wyCpuShadowShutdown();
	void wyCpuShadowWrite(const uint8* data, uint32 size, uint32 bufferOffset);
	void wyCpuShadowInvalidate(uint32 bufferOffset, uint32 size);
	void wyCpuShadowMarkValid(uint32 bufferOffset, uint32 size);
	bool wyCpuShadowRangeValid(uint32 bufferOffset, uint32 size) const;
	// B-1R: CPU RAM mirror of the host-visible ring slots used by record pieces. Indexed by
	// physical ring offset; 64MB + 32KB 256B-unit validity bitmap. Opt-in: debug.andwellu.vtxshadowsrc=1
	// enables (default off; requires ring via bcring=1 and the full stack for net gain; never in alias/bchost mode).
	uint8* m_wyRingShadow = nullptr;
	uint64* m_wyRingShadowBits = nullptr;
	uint32 m_wyRingShadowSize = 0;
	bool m_wyRingShadowBanned = false;
	uint64 m_wyRingShadowSampleSeq = 0; // monotonic sampling clock for 1/64 (normal) or 1/8 (diag) verification
	void wyRingShadowInit();
	void wyRingShadowShutdown();
	bool wyRingShadowActive() const;
	bool wyRingShadowSampleDue(bool diag);
	void wyRingShadowMarkRange(uint32 ringOff, uint32 size);
	void wyRingShadowClearRange(uint32 ringOff, uint32 size);
	bool wyRingShadowRangeValid(uint32 ringOff, uint32 size) const;
	void wyRingShadowOnGpuWrite(uint32 ringOff, uint32 size);
	void wyRingShadowBanProcess(uint32 ringOff, uint32 size, bool coalesce);
	bool m_wyRingActive = false;
	uint32 m_wyRingCacheSize = 0; // OE349o66b: cache extent, for flush range checks
	uint64 m_wyRingAllocSize = 0;
	bool m_wyRingAlias = false; // OE349o68: ring == 1:1 host-visible alias of the cache (no cursor, no fill/spill)
	bool m_wyRingCpuFill = false; // OE402-A: direct CPU-shadow->ring/scratch uniform fill (debug.andwellu.ringshadow=1)
	bool m_wyRingCached = false; // OE402-A: ring memory type is HOST_CACHED (and HOST_COHERENT)
	// OE349o68b: host-visible buffer cache. Vertex/index binds reference m_bufferCache itself, so this is
	// the only way to make uploads copy-free without touching every bind site. debug.andwellu.bchost=1
	bool m_bchost = false;
	uint8* m_bchPtr = nullptr;
	uint32 m_bchSize = 0;
	struct WyRingPending
	{
		uint32 cacheOff;
		uint32 ringOff;
		uint32 len;
	};
	std::vector<WyRingPending> m_wyRingPending; // OE349o66b: 旧统计字段保留，不再参与数据路径
	// OE373: 每次 ring 上传保留独立记录，按 256B 粒度追踪最新数据归属。
	// 旧实现每 4KB 页只保存一条记录，同页多次局部上传会互相覆盖，导致本可命中
	// ring 的 vertex/uniform bind 解析失败并 spill，每个 draw 都被迫切 pass。
	struct WyRingRec
	{
		uint32 cacheOff;
		uint32 len;
		uint32 ringOff;
		uint32 gen;
		uint32 stale;	// 1 = mirror 尚未同步这条记录
		uint32 shadowValid;	// 1 = B-1R ring shadow owns this record's complete ring range
	};
	static constexpr uint32 kWyRingOwnerShift = 8; // 256B
	static constexpr uint32 kWyRingLivePageShift = 12; // 4KB live-record presence bitmap
	static constexpr uint32 kWyRingBucketShift = 14;   // 16KB spatial bucket list for O(K) overlap queries
	struct WyRingBucketNode
	{
		uint32 recIdx;
		uint32 next;
	};
	std::vector<WyRingRec> m_wyRingRecs;
	std::vector<uint32> m_wyRingOwner; // record index + 1，0 表示当前代无 CPU 上传覆盖
	std::vector<uint32> m_wyRingPageLiveCnt;
	std::vector<uint64> m_wyRingPageLiveBits;
	std::vector<uint32> m_wyRingBucketHead;
	std::vector<WyRingBucketNode> m_wyRingBucketNodes;
	struct WyRingVtxResolveL1Entry
	{
		uint32 cacheOff{ 0 };
		uint32 size{ 0 };
		uint32 ringOff{ 0 };
		uint32 gen{ 0xFFFFFFFFu };
		uint64 invSeq{ 0 };
		uint64 dropSeq{ 0 };
		uint32 validatedRecCount{ 0 };
		uint32 recId{ 0 };
		uint32 snapSlot{ 0xFFFFFFFFu }; // < kWyRingVtxSnapCount if backed by WyRingVertexSnap
	};
	static constexpr uint32 kWyRingVtxResolveL1Size = 2048;
	WyRingVtxResolveL1Entry m_wyRingVtxResolveL1[kWyRingVtxResolveL1Size]{};
	WyRingVtxResolveL1Entry m_wyRingUnifResolveL1[kWyRingVtxResolveL1Size]{};
	uint64 m_wyRingDropSeq = 0;
	std::vector<uint32> m_wyRingVtxSnapLiveSlots;
	std::unordered_map<uint64, uint32> m_wyRingExact; // OE373: (cacheOff<<32)|size -> record index+1，小范围/同单元碰撞兜底
	std::vector<uint32> m_wyRingPendingRecs; // 按上传顺序记录待回写的 record index
	struct WyRingFindDbg { uint32 path = 0; uint32 ownerUnits = 0; uint64 recScan = 0; }; // path 1=owner hit 2=exact hit 0=miss
	uint32 wyRingFindRecordForRange(uint32 cacheOff, uint32 size, WyRingFindDbg* dbg = nullptr) const;
	void wyRingIndexRecordAdd(uint32 recIdx, uint32 cacheOff, uint32 len);
	void wyRingIndexRecordDrop(uint32 cacheOff, uint32 len);
	bool wyRingHasAnyLiveRecord(uint32 cacheOff, uint32 size) const;
	bool wyRingRangeOverlapsLiveRecord(uint32 cacheOff, uint32 size, uint32 minRecIdx = 0, uint64* outScans = nullptr) const;
	void wyRingCollectOverlappingRecs(uint32 cacheOff, uint32 size, uint32 minRecIdx, bool ascending, std::vector<uint32>& outRecs, uint64* outScans = nullptr) const;
	void wyRingOwnerSet(uint32 cacheOff, uint32 size, uint32 recId);
	void wyRingOwnerClear(uint32 cacheOff, uint32 size);
	void wyRingClearGenRecords();
	struct WyRingFill // OE349o67: mirror->ring snapshots for binds no single upload record covers
	{
		uint32 cacheOff;
		uint32 len;
		uint32 ringOff;
		uint32 gen;
	};
	static constexpr uint32 kWyRingFillMax = 256;
	WyRingFill m_wyRingFills[kWyRingFillMax]{};
	uint32 m_wyRingFillCur = 0;
	void wyRingInit(sint32 bufferSize);
	void wyRingShutdown();
	bool wyRingReserve(uint64 aligned, uint32& outOff); // OE349fix in-flight aware cursor advance
	bool wyRingTryRotateRegion();                      // OE374: rotate to next safe region
	uint32 wyRingInflightBegin() const;                 // OE349fix first byte of the live range
	bool wyRingResolve(uint32 cacheOff, uint32 size, VkBuffer& outBuf, uint32& outOff, WyRingFindDbg* dbg = nullptr, uint32* outRecId = nullptr);
	// OE375c: assemble a vertex binding spanning multiple CPU upload records into an immutable ring snapshot.
	// OE381h: allowMirrorOnlySkip is true only for vertex-bind callers; uniform callers keep the old path.
	bool wyRingAssembleVertexRange(uint32 cacheOff, uint32 size, uint32& outRingOff, bool allowMirrorOnlySkip = false, uint32 wyAsmSource = 2, uint32* outSnapSlot = nullptr); // OE384 wyAsmSource: 0=vertex bind, 1=orphan rebind, 2=uniform
	struct WyRingVertexSnap
	{
		uint32 cacheOff = 0;
		uint32 size = 0;
		uint32 ringOff = 0;
		uint32 gen = 0;
		uint32 builtRecCount = 0; // record count when assembled; later overlapping records invalidate
		uint32 validatedRecCount = 0; // OE381: records already checked clean for direct-hit reuse
		uint32 directHitBlocked = 0; // OE381: newer overlap seen; still usable as CPU base, not as direct hit
		uint64 invSeq = 0;        // drop/invalidate sequence when assembled
		uint32 cpuReadable = 0;   // OE375c9: 1 only if every byte was written by CPU memcpy (or a completed GPU copy), safe as CPU base
		uint32 gpuCopyPending = 0; // OE381b: mirror gaps were copied by vkCmdCopyBuffer; CPU read allowed after fence window
		uint64 builtFrameNo = 0;  // OE381b: ring frame number when the snapshot/copy was recorded
		uint64 builtCmdBufferId = 0; // OE381g: command buffer id that records the GPU copy; promotion waits for HasCommandBufferFinished(id)
		uint32 serial = 0;        // OE381c: unique per build; validates deferred GPU-copy promotion entries
	};
	static constexpr uint32 kWyRingVtxSnapCount = 8192;
	WyRingVertexSnap m_wyRingVtxSnaps[kWyRingVtxSnapCount];
	std::unordered_map<uint64, uint32> m_wyRingVtxSnapMap; // OE381: (cacheOff<<32)|size -> newest live slot
	std::unordered_map<uint64, uint32> m_wyRingVtxSnapCpuMap; // OE381b: (cacheOff<<32)|size -> newest CPU-readable slot
	// OE381y: diagnostic shadow state for vertex window cache simulation (see debug.andwellu.vtxwindiag)
	struct WyVtxWinShadow
	{
		uint32 gen = 0;
		uint32 builtRecCount = 0;
		uint32 validatedRecCount = 0;
		uint64 invSeq = 0;
		uint64 allocId = 0;
	};
	std::unordered_map<uint64, WyVtxWinShadow> m_wyVtxWinShadow[2];
	void wyVtxWinShadowDropRecords(uint32 cacheOff, uint32 size);
	struct WyRingVtxSnapPending { uint32 slot; uint32 serial; };
	std::vector<WyRingVtxSnapPending> m_wyRingVtxSnapPending; // OE381c: FIFO of GPU-copy snapshots awaiting fence window
	size_t m_wyRingVtxSnapPendingHead = 0;
	uint32 m_wyRingVtxSnapSerial = 0;
	uint32 m_wyRingVtxSnapCur = 0;
	uint32 m_wyRingVtxSnapActiveCount = 0;
	uint64 m_wyRingInvalidateSeq = 0;
	void wyRingSpillIfNeeded(uint32 cacheOff, uint32 size, uint32 site = 7);
	void wyRingMarkFresh(uint32 cacheOff, uint32 size);
	void wyRingDropRecords(uint32 cacheOff, uint32 size);
	void wyRingFlushPending();
	void wyRingFlushIfPossible(); // OE349o66b
	bool wyRingResolveUniform(uint32 cacheOff, uint32 size, VkBuffer& outBuf, uint32& outOff); // OE349o67
	void wyRingCacheUniformSnapL1(uint32 cacheOff, uint32 size, uint32 ringOff, uint32 snapSlot);
	void wyRingFillUniform(uint32 cacheOff, uint32 size); // OE349o67
	uint32 wyRingFillUniformScratch(uint32 cacheOff, uint32 size); // OE373e: return scratch ring offset or UINT32_MAX
	void wyRingDropPendingForRange(uint32 cacheOff, uint32 size); // OE349o67
	void wyRingMirrorSupersedesRange(uint32 cacheOff, uint32 size); // OE349o67

	// texture readback
	VkBuffer m_textureReadbackBuffer = VK_NULL_HANDLE;
	VkDeviceMemory m_textureReadbackBufferMemory = VK_NULL_HANDLE;
	uint8* m_textureReadbackBufferPtr = nullptr;
	uint32 m_textureReadbackBufferWriteIndex = 0;
	struct TextureReadbackAllocation
	{
		uint32 offset = 0;
		uint32 size = 0;
	};
	std::vector<TextureReadbackAllocation> m_textureReadbackActive;
	std::mutex m_textureReadbackMutex;

	// OE377: opt-in narrow D16 depth -> R16 color transfer path (debug.andwellu.dctransfer=1)
	struct WyDcTransferSlot
	{
		VkBuffer buffer = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		uint64 lastCommandBufferId = 0;
		bool everUsed = false;
	};
	static constexpr uint32 kWyDcTransferSlotCount = 16;
	static constexpr uint32 kWyDcTransferSlotSize = 2u * 1024u * 1024u;
	WyDcTransferSlot m_wyDcTransferSlots[kWyDcTransferSlotCount]{};
	void wyDcTransferShutdown();

	// placeholder objects to simulate NULL buffers and textures
	struct NullTexture
	{
		VkImage image;
		VkImageView view;
		VkSampler sampler;
		VkImageMemAllocation* allocation;
	};

	NullTexture nullTexture1D{};
	NullTexture nullTexture2D{};

	void CreateNullTexture(NullTexture& nullTex, VkImageType imageType);
	void CreateNullObjects();
	void DeleteNullTexture(NullTexture& nullTex);
	void DeleteNullObjects();

	// if VK_EXT_external_memory_host is supported we can (optionally) import all of the Wii U memory into a Vulkan memory object
	// this allows us to skip any vertex/uniform caching logic and let the GPU directly read the memory from main RAM
	// Wii U memory imported into a buffer
	static constexpr bool m_useHostMemoryForCache{ false }; // currently disabled and made constexpr so the compiler eliminates the branches that will never be taken
	VkBuffer m_importedMem = VK_NULL_HANDLE;
	VkDeviceMemory m_importedMemMemory = VK_NULL_HANDLE;
	MPTR m_importedMemBaseAddress = 0;

	// command buffer, garbage collection, synchronization
	static constexpr uint32 kCommandBufferPoolSize = 128;
	// Optional cap on in-flight Vulkan command buffers (debug.andwellu.maxinflightcb, default 0 = disabled,
	// relying on SwapBuffer()'s frame-level debug.andwellu.inflight limiter so multi-CB frames do not
	// stall mid-frame and serialize CPU/GPU execution).
	static uint32 WyMaxInFlightCmdBuffers();

	size_t m_commandBufferIndex = 0; // current buffer being filled
	size_t m_commandBufferSyncIndex = 0; // latest buffer that finished execution (updated on submit)
	size_t m_commandBufferIDOfPrevFrame = 0;
	std::array<size_t, kCommandBufferPoolSize> m_cmdBufferUniformRingbufIndices {}; // read index in the uniform ringbuffer after the command buffer finishes
	std::array<VkFence, kCommandBufferPoolSize> m_cmdBufferFences;
	std::array<std::array<VkCommandBuffer, kWySubpassReorderSecPerSlot>, kCommandBufferPoolSize> m_wySubpassReorderSecCbs{};
	uint32 m_wySubpassReorderSecUsed[kCommandBufferPoolSize]{};
	std::array<VkCommandBuffer, kCommandBufferPoolSize> m_commandBuffers;
	std::array<VkSemaphore, kCommandBufferPoolSize> m_commandBufferSemaphores;

	VkSemaphore GetLastSubmittedCmdBufferSemaphore()
	{
		return m_commandBufferSemaphores[(m_commandBufferIndex + m_commandBufferSemaphores.size() - 1) % m_commandBufferSemaphores.size()];
	}

	// G-2B (frame pipeline): swapchain acquire semaphores whose GPU-side wait is deferred from the
	// submit that carries the frame's rendering to the *next* submit (backbuffer/present work only).
	// Gated by debug.andwellu.g2b_acqlate (default on, "0" restores the old behaviour).
	static constexpr uint32 kWyPendingAcquireMax = 4;
	VkSemaphore m_wyPendingAcquireSems[kWyPendingAcquireMax]{};
	uint32 m_wyPendingAcquireCount{};
	static bool WyG2BAcquireLateEnabled();
	static bool WyG2BAcquireFenceLateEnabled();
	static bool WyG2BOptLayoutEnabled();
	static bool WyG2BNoPrevSemEnabled();
	static bool WyG2BNarrowBarrierEnabled();
	static uint32 WyG2BSubmitThreshold();
	static bool WyG2BCpuFastEnabled();
	static bool WyG2BCopyDeferEnabled();
	// Stage 3 S3-1A: defer bufferCache_copyStreamoutToMainBuffer() while a render pass is open
	// and flush as a single batched barrier + vkCmdCopyBuffer when the pass ends or a consumer/ring overlaps.
	static bool WyStreamoutDeferEnabled();
	struct WyPendingStreamoutCopy
	{
		uint32 srcOffset;
		uint32 dstOffset;
		uint32 size;
	};
	std::vector<WyPendingStreamoutCopy> m_wyPendingStreamoutCopies;
	uint64 m_wyPendingStrmDstMin{ UINT64_MAX };
	uint64 m_wyPendingStrmDstMax{ 0 };
	bool m_wyFlushingStreamoutCopies{ false };
	void wyFlushPendingStreamoutCopies();
	void wyFlushStreamoutIfDstOverlaps(uint32 offset, uint32 size);
	void wyFlushStreamoutIfSrcOverlaps(uint32 offset, uint32 size);
	// Stage 3 S3-1B: keep occlusion queries inside open render passes (pre-reset + deferred result copy)
	static bool WyQueryInPassEnabled();
	void occlusionQuery_notifyBeforeEndRenderPass();
	void occlusionQuery_notifyAfterEndRenderPass();
	// Stage 3 S3-1C: keep superset FBO render pass open when a subset-FBO draw writes only a subset
	// of color attachments (other slots masked off by CB_TARGET_MASK or pixelColorOutputMask and unsampled).
	static bool WyFboSubsetStayInPassEnabled();
	void wyTrySubsetFboStayInPass();
	CachedFBOVk* m_wySubsetOrigFbo{ nullptr };
	bool m_wyPendingThresholdSubmit{ false };
	bool m_wyStagingBudgetFlush{ false };

	// G-2B Round 3: L1 direct-mapped caches for pipeline & descriptor set lookups (invalidated on destroy)
	static constexpr uint32 kWyPipelineL1Size = 256;
	struct WyPipelineL1Entry
	{
		uint64 vsHash{ 0 };
		uint64 stateHash{ 0 };
		PipelineInfo* info{ nullptr };
	};
	WyPipelineL1Entry m_wyPipelineL1[kWyPipelineL1Size]{};

	static constexpr uint32 kWyDescSetL1Size = 512;
	struct WyDescSetL1Entry
	{
		PipelineInfo* pipeline{ nullptr };
		uint64 stateHash{ 0 };
		uint8 shaderType{ 0 };
		VkDescriptorSetInfo* ds{ nullptr };
	};
	WyDescSetL1Entry m_wyDescSetL1[kWyDescSetL1Size]{};
	friend struct VkDescriptorSetInfo;
	void wyInvalidateDescSetL1(VkDescriptorSetInfo* dsInfo);

	void draw_bindDescriptorSetStage(VkPipelineLayout layout, uint32 setIdx, VkDescriptorSet set, uint32 dynCount, const uint32* dynOffsets);
	void draw_bindDescriptorSetsVSPS(VkPipelineLayout layout, VkDescriptorSet vsSet, uint32 vsDynCount, VkDescriptorSet psSet, uint32 psDynCount, const uint32* combinedDynOffsets);

	uint64 m_numSubmittedCmdBuffers{};
	uint64 m_countCommandBufferFinished{};

	uint32 m_recordedDrawcalls{}; // number of drawcalls recorded into current command buffer
	uint32 m_submitThreshold{}; // submit current buffer if recordedDrawcalls exceeds this number
	bool m_submitOnIdle{}; // submit current buffer if Latte command processor goes into idle state (no more commands or waiting for externally signaled condition)

	// Diagnostic ring buffer for the last draw calls submitted. Used when vkQueueSubmit fails.
	struct DebugLastDrawcall
	{
		uint64 stateHash{};
		uint64 minimalStateHash{};
		uint64 vertexShaderHash{};
		uint64 pixelShaderHash{};
		uint32 vertexCount{};
		uint32 instanceCount{};
		sint32 baseVertex{};
		sint32 baseInstance{};
		uint32 primitiveMode{};
		float viewportX{};
		float viewportY{};
		float viewportWidth{};
		float viewportHeight{};
	};
	std::array<DebugLastDrawcall, 16> m_lastDrawcalls{};
	uint32 m_lastDrawcallIndex{};

	// drawcall handling
	void draw_execute_first(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext);
	void draw_execute_continued(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext);
	void g2bLogDraw(uint32 count, uint32 hostIndexCount, uint32 instanceCount, uint32 baseVertex, uint32 primitiveMode, bool indexed, class PipelineInfo* pipeline_info, VkDescriptorSet dsV, VkDescriptorSet dsP, VkDescriptorSet dsG);
	void debug_recordDrawcall();
	// AndWellU diagnostic: frame counter of the last depth clear per depth texture phys address
	uint32 debug_lookupDepthClearFrame(uint32 physAddress);
	void debug_noteDepthClearFrame(uint32 physAddress);
	// AndWellU fix: pending depth clears re-issued as in-pass vkCmdClearAttachments.
	// vkCmdClearDepthStencilImage between renderpasses is not reliably observed by the
	// next renderpass on Adreno 650 (tiled depth attachment + transfer-stage hazard),
	// so each cleared depth texture stores its pending clear value and the next
	// renderpass that binds it clears the attachment inside the pass.
	// AndWellU: gate for the in-pass pending depth clear re-issue, debug.andwellu.inpassclear
	// 0 = never record/re-issue (upstream behaviour), 1 = legacy re-issue, 2 = strict re-issue.
	static int wyInPassClearMode();
	// G-2C: pass-preserving active color attachment clear (debug.andwellu.g2b_passmerge=1, default off)
	static bool wyG2BPassMergeEnabled();
	void wyG2BPassResetSampled();
	void wyG2BPassNoteSampled();
	bool wyTryInPassColorClear(LatteTextureVk* vkTexture, sint32 sliceIndex, sint32 mipIndex, float r, float g, float b, float a);
	bool wyTryInPassDepthClear(LatteTextureVk* vkTexture, sint32 sliceIndex, sint32 mipIndex, bool clearDepth, bool clearStencil, float depthValue, uint32 stencilValue);
	// G-2C.2: pass-preserving FIFO deferral for clears targeting non-current-FBO attachments
	bool wyTryDeferG2BNonCurrentClear(LatteTextureVk* vkTexture, sint32 sliceIndex, sint32 mipIndex, uint8 kind,
		const VkClearColorValue* color, float depth, uint32 stencil, bool clearDepth, bool clearStencil);
	bool wyG2BAnyPendingOverlapsRange(uint32 rangeStart, uint32 rangeEnd, const char* why = nullptr);
	bool wyG2BAnyPendingOverlapsTexture(LatteTexture* tex, const char* why = nullptr);
	void wyDropG2BPendingClearsCoveredByCopy(LatteTextureVk* srcVk, LatteTextureVk* dstVk, sint32 dstMip, sint32 dstSlice, sint32 layerCount, sint32 dstX, sint32 dstY, sint32 copyW, sint32 copyH);
	void wyFlushG2BPendingClears(uint8 reason);
	void wyFlushG2BConflictingClearsForTexture(LatteTexture* tex, uint8 reason, bool exactTexOnly = false);
	void wyFlushG2BConflictingClearsForRange(uint32 rangeStart, uint32 rangeEnd, uint8 reason);
	// G-2B Round 4: pass-preserving deferred vkCmdCopyImage (debug.andwellu.g2b_copydefer, default on)
	bool wyTryDeferG2BCopyImage(LatteTextureVk* srcVk, sint32 srcMip, sint32 effectiveSrcX, sint32 effectiveSrcY, sint32 srcSlice,
		LatteTextureVk* dstVk, sint32 dstMip, sint32 effectiveDstX, sint32 effectiveDstY, sint32 dstSlice,
		sint32 effectiveCopyWidth, sint32 effectiveCopyHeight, sint32 srcDepth);
	void wyFlushG2BPendingCopies(const char* why = nullptr);
	bool wyG2BPendingCopiesOverlapTexture(LatteTexture* tex, bool checkSrc, bool checkDst, const char* why = nullptr);
	bool wyG2BHasPendingCopies() const;
	// G-2C.3: peek-then-commit consumption of queued clears as renderpass loadOp=CLEAR
	bool wyG2BPeekColorClear(LatteTexture* tex, LatteTextureView* view, uint32 slice, uint32 mip, uint32 areaW, uint32 areaH,
		VkClearColorValue& out, uint64& token, uint64& bytes);
	bool wyG2BPeekDepthClear(LatteTexture* tex, LatteTextureView* view, uint32 slice, uint32 mip, uint32 areaW, uint32 areaH,
		VkClearDepthStencilValue& out, bool& outClearDepth, bool& outClearStencil, uint64& token, uint64& bytes);
	bool wyG2BCommitConsumed(uint64 token, uint64 bytes);
	bool wyG2BAnyPendingOverlapsExactTexture(LatteTexture* tex);
	void wyG2BGuardRange(uint32 rangeStart, uint32 rangeEnd, uint32 size, const char* why);
	void texture_setPendingDepthClear(LatteTexture* hostTexture, float depthValue, uint32 stencilValue);
	bool texture_takePendingDepthClear(LatteTexture* hostTexture, float& depthValue, uint32& stencilValue);

	// tracking for dynamic offsets
	struct
	{
		uint32 uniformVarBufferOffset[VulkanRendererConst::SHADER_STAGE_INDEX_COUNT];
		struct
		{
			uint32 uniformBufferOffset[LATTE_NUM_MAX_UNIFORM_BUFFERS];
			uint32 uniformBufferSize[LATTE_NUM_MAX_UNIFORM_BUFFERS]; // OE349o67b: for live ring resolve at draw time
		}shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_COUNT];
	}dynamicOffsetInfo{};

	// streamout
	struct
	{
		struct
		{
			bool enabled;
			uint32 ringBufferOffset;
		}buffer[LATTE_NUM_STREAMOUT_BUFFER];
		sint32 verticesPerInstance;
	}m_streamoutState{};

	struct
	{
		VkQueryPool queryPool{VK_NULL_HANDLE};
		sint32 currentQueryIndex{};
		std::vector<class LatteQueryObjectVk*> list_cachedQueries;
		std::vector<class LatteQueryObjectVk*> list_currentlyActiveQueries;
		uint64 m_lastCommandBuffer{};
		// query result buffer
		VkBuffer bufferQueryResults;
		VkDeviceMemory memoryQueryResults;
		uint64* ptrQueryResults;
		std::vector<uint16> list_availableQueryIndices;
		std::vector<uint16> list_pendingResetIndices;
		std::vector<uint16> list_pendingResultCopies;
		bool wyPoolInitiallyReset{ false };
	}m_occlusionQueries;

	// barrier

	enum SYNC_OP : uint32
	{
		/* name */						/* operations */
		HOST_WRITE			= 0x01,
		HOST_READ			= 0x02,

		// BUFFER_INDEX_READ (should be separated?)
		BUFFER_SHADER_READ	= 0x04,		// any form of shader read access
		BUFFER_SHADER_WRITE	= 0x08,		// any form of shader write access
		ANY_TRANSFER		= 0x10,		// previous transfer to/from buffer or image
		TRANSFER_READ		= 0x80,		// transfer from image/buffer
		TRANSFER_WRITE		= 0x100,	// transfer to image/buffer


		IMAGE_READ			= 0x20,
		IMAGE_WRITE			= 0x40,

	};

	template<uint32 TSyncOp>
	void barrier_calcStageAndMask(VkPipelineStageFlags& stages, VkAccessFlags& accessFlags)
	{
		stages = 0;
		accessFlags = 0;
		if constexpr ((TSyncOp & BUFFER_SHADER_READ) != 0)
		{
			// in theory: VK_ACCESS_INDEX_READ_BIT should be set here too but indices are currently separated
			stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			accessFlags |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
		}

		if constexpr ((TSyncOp & BUFFER_SHADER_WRITE) != 0)
		{
			stages |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			accessFlags |= VK_ACCESS_SHADER_WRITE_BIT;
		}

		if constexpr ((TSyncOp & ANY_TRANSFER) != 0)
		{
			//stages |= VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
			//accessFlags |= VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT;
			stages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
			accessFlags |= VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

			//accessFlags |= VK_ACCESS_MEMORY_READ_BIT;
			//accessFlags |= VK_ACCESS_MEMORY_WRITE_BIT;
		}

		if constexpr ((TSyncOp & TRANSFER_READ) != 0)
		{
			stages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
			accessFlags |= VK_ACCESS_TRANSFER_READ_BIT;

			//accessFlags |= VK_ACCESS_MEMORY_READ_BIT;
		}

		if constexpr ((TSyncOp & TRANSFER_WRITE) != 0)
		{
			stages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
			accessFlags |= VK_ACCESS_TRANSFER_WRITE_BIT;

			//accessFlags |= VK_ACCESS_MEMORY_WRITE_BIT;
		}

		if constexpr ((TSyncOp & HOST_WRITE) != 0)
		{
			stages |= VK_PIPELINE_STAGE_HOST_BIT;
			accessFlags |= VK_ACCESS_HOST_WRITE_BIT;
		}

		if constexpr ((TSyncOp & HOST_READ) != 0)
		{
			stages |= VK_PIPELINE_STAGE_HOST_BIT;
			accessFlags |= VK_ACCESS_HOST_READ_BIT;
		}

		if constexpr ((TSyncOp & IMAGE_READ) != 0)
		{
			stages |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			accessFlags |= VK_ACCESS_SHADER_READ_BIT;

			stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			accessFlags |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

			stages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			accessFlags |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
		}

		if constexpr ((TSyncOp & IMAGE_WRITE) != 0)
		{
			stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			accessFlags |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

			stages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			accessFlags |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		}
	}

	template<uint32 TSrcSyncOp, uint32 TDstSyncOp>
	void barrier_bufferRange(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size)
	{
		VkBufferMemoryBarrier bufMemBarrier{};
		bufMemBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		bufMemBarrier.pNext = nullptr;
		bufMemBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bufMemBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

		VkPipelineStageFlags srcStages = 0;
		VkPipelineStageFlags dstStages = 0;

		bufMemBarrier.srcAccessMask = 0;
		bufMemBarrier.dstAccessMask = 0;

		barrier_calcStageAndMask<TSrcSyncOp>(srcStages, bufMemBarrier.srcAccessMask);
		barrier_calcStageAndMask<TDstSyncOp>(dstStages, bufMemBarrier.dstAccessMask);

		bufMemBarrier.buffer = buffer;
		bufMemBarrier.offset = offset;
		bufMemBarrier.size = size;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStages, dstStages, 0, 0, nullptr, 1, &bufMemBarrier, 0, nullptr);
	}

	template<uint32 TSrcSyncOpA, uint32 TDstSyncOpA, uint32 TSrcSyncOpB, uint32 TDstSyncOpB>
	void barrier_bufferRange(VkBuffer bufferA, VkDeviceSize offsetA, VkDeviceSize sizeA,
							 VkBuffer bufferB, VkDeviceSize offsetB, VkDeviceSize sizeB)
	{
		VkPipelineStageFlags srcStagesA = 0;
		VkPipelineStageFlags dstStagesA = 0;
		VkPipelineStageFlags srcStagesB = 0;
		VkPipelineStageFlags dstStagesB = 0;

		VkBufferMemoryBarrier bufMemBarrier[2];

		bufMemBarrier[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		bufMemBarrier[0].pNext = nullptr;
		bufMemBarrier[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bufMemBarrier[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bufMemBarrier[0].srcAccessMask = 0;
		bufMemBarrier[0].dstAccessMask = 0;
		barrier_calcStageAndMask<TSrcSyncOpA>(srcStagesA, bufMemBarrier[0].srcAccessMask);
		barrier_calcStageAndMask<TDstSyncOpA>(dstStagesA, bufMemBarrier[0].dstAccessMask);
		bufMemBarrier[0].buffer = bufferA;
		bufMemBarrier[0].offset = offsetA;
		bufMemBarrier[0].size = sizeA;

		bufMemBarrier[1].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
		bufMemBarrier[1].pNext = nullptr;
		bufMemBarrier[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bufMemBarrier[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bufMemBarrier[1].srcAccessMask = 0;
		bufMemBarrier[1].dstAccessMask = 0;
		barrier_calcStageAndMask<TSrcSyncOpB>(srcStagesB, bufMemBarrier[1].srcAccessMask);
		barrier_calcStageAndMask<TDstSyncOpB>(dstStagesB, bufMemBarrier[1].dstAccessMask);
		bufMemBarrier[1].buffer = bufferB;
		bufMemBarrier[1].offset = offsetB;
		bufMemBarrier[1].size = sizeB;

		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStagesA|srcStagesB, dstStagesA|dstStagesB, 0, 0, nullptr, 2, bufMemBarrier, 0, nullptr);
	}

	void barrier_sequentializeTransfer()
	{
		VkMemoryBarrier memBarrier{};
		memBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memBarrier.pNext = nullptr;

		// OE375: the old source stage was TRANSFER_BIT only, which does not order earlier
		// vertex/shader reads before a transfer that overwrites the same buffer.
		VkPipelineStageFlags srcStages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		VkPipelineStageFlags dstStages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

		memBarrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
			VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

		memBarrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
			VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStages, dstStages, 0, 1, &memBarrier, 0, nullptr, 0, nullptr);
	}

	void barrier_sequentializeCommand()
	{
		VkPipelineStageFlags srcStages = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
		VkPipelineStageFlags dstStages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStages, dstStages, 0, 0, nullptr, 0, nullptr, 0, nullptr);
	}

	template<uint32 TSrcSyncOp, uint32 TDstSyncOp>
	void barrier_image(VkImage imageVk, VkImageSubresourceRange& subresourceRange, VkImageLayout oldLayout, VkImageLayout newLayout)
	{
		VkPipelineStageFlags srcStages = 0;
		VkPipelineStageFlags dstStages = 0;

		VkImageMemoryBarrier imageMemBarrier{};
		imageMemBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		imageMemBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageMemBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		imageMemBarrier.srcAccessMask = 0;
		imageMemBarrier.dstAccessMask = 0;
		barrier_calcStageAndMask<TSrcSyncOp>(srcStages, imageMemBarrier.srcAccessMask);
		barrier_calcStageAndMask<TDstSyncOp>(dstStages, imageMemBarrier.dstAccessMask);
		imageMemBarrier.image = imageVk;
		imageMemBarrier.subresourceRange = subresourceRange;
		imageMemBarrier.oldLayout = oldLayout;
		imageMemBarrier.newLayout = newLayout;

		if (WyPerf_CopyShadowEnabled())
			WyPerf_CopyShadowOnBarrier(0);
		G2B::Barrier((uint64_t)(uintptr_t)imageVk, 0, 0, (uint32_t)oldLayout, (uint32_t)newLayout,
			(uint32_t)srcStages, (uint32_t)dstStages, subresourceRange.aspectMask,
			subresourceRange.baseMipLevel, subresourceRange.levelCount, subresourceRange.baseArrayLayer, subresourceRange.layerCount,
			(oldLayout != newLayout) ? "layout_transition" : "barrier_image");
		vkCmdPipelineBarrier(m_state.currentCommandBuffer,
							 srcStages, dstStages,
							 0,
							 0, NULL,
							 0, NULL,
							 1, &imageMemBarrier);
	}

	template<uint32 TSrcSyncOp, uint32 TDstSyncOp>
	void barrier_image(LatteTextureVk* vkTexture, VkImageSubresourceLayers& subresourceLayers, VkImageLayout newLayout)
	{
		VkImage imageVk = vkTexture->GetImageObj()->m_image;

		VkImageSubresourceRange subresourceRange;
		subresourceRange.aspectMask = subresourceLayers.aspectMask;
		subresourceRange.baseArrayLayer = subresourceLayers.baseArrayLayer;
		subresourceRange.layerCount = subresourceLayers.layerCount;
		subresourceRange.baseMipLevel = subresourceLayers.mipLevel;
		subresourceRange.levelCount = 1;

		barrier_image<TSrcSyncOp, TDstSyncOp>(imageVk, subresourceRange, vkTexture->GetImageLayout(subresourceRange), newLayout);

		vkTexture->SetImageLayout(subresourceRange, newLayout);
	}


public:
	bool GetDisableMultithreadedCompilation() const { return m_featureControl.disableMultithreadedCompilation; }
	bool HasSPRIVRoundingModeRTE32() const { return m_featureControl.shaderFloatControls.shaderRoundingModeRTEFloat32; }
	bool IsDebugMarkersEnabled() const { return m_featureControl.usingDebugMarkerTool; }
	bool IsTracingToolEnabled() const { return m_featureControl.usingTracingTool; }
	bool UseAttachmentFeedbackLoop() const { return m_featureControl.deviceExtensions.attachment_feedback_loop_dynamic_state; }
	bool UseG2BOptLayout() const { return WyG2BOptLayoutEnabled() && !UseAttachmentFeedbackLoop() && !m_featureControl.deviceExtensions.dynamic_rendering; }
	bool UseG2BNarrowBarrier() const { return WyG2BNarrowBarrierEnabled(); }
	bool SupportsLoadStoreOpNone() const { return m_featureControl.deviceExtensions.load_store_op_none; }

private:

	// debug
	void debug_genericBarrier();

	// Batched mip/slice upload state (single-texture reload inside LatteTexture_ReloadData)
	void wyFlushBatchUpload();
	LatteTextureVk* m_wyBatchUploadTex{};
	bool m_wyBatchUploadPrepped{};
	VkBuffer m_wyBatchUploadBuf{ VK_NULL_HANDLE };
	VkDeviceMemory m_wyBatchUploadMem{ VK_NULL_HANDLE };
	uint32 m_wyBatchUploadFlushMin{ 0xFFFFFFFFu };
	uint32 m_wyBatchUploadFlushMax{ 0 };
	VkImageAspectFlags m_wyBatchUploadAspect{};
	std::vector<VkBufferImageCopy> m_wyBatchUploadRegions;
	// Zero-copy direct decode reservation (consumed by the immediately following texture_loadSlice)
	bool m_wyZeroCopyActive{};
	LatteTextureVk* m_wyZeroCopyTex{};
	uint32 m_wyZeroCopySize{};
	VKRSynchronizedRingAllocator::AllocatorReservation_t m_wyZeroCopyResv{};

	// GPU compute BC1/BC3 -> RGBA8 decode (debug.andwellu.bcgpu=1)
	struct WyBcGpuPendingSlice
	{
		VkBuffer vkBuffer{ VK_NULL_HANDLE };
		VkDeviceMemory vkMem{ VK_NULL_HANDLE };
		uint32 bufferOffset{};
		uint32 size{};
		uint32 mipIndex{};
		uint32 sliceIndex{};
		uint32 width{};
		uint32 height{};
		uint32 blkW{};
		uint32 blkH{};
		uint32 isBc3{};
	};
	struct WyBcGpuPool
	{
		VkDescriptorPool pool{ VK_NULL_HANDLE };
		uint32 used{ 0 };
		uint32 capacity{ 0 };
		uint64 lastCmdBufId{ 0 };
	};
	struct WyBcGpuRetiredView
	{
		VkImageView view{ VK_NULL_HANDLE };
		uint64 cmdBufId{ 0 };
	};
	bool wyBcGpuEnsureInit();
	void wyBcGpuShutdown();
	void wyBcGpuRecycle(uint64 finishedCmdBufId);
	VkDescriptorSet wyBcGpuAllocDescriptorSet();
	void wyFlushBcGpuBatch();
	bool m_wyBcGpuInitTried{};
	bool m_wyBcGpuReady{};
	VkDeviceSize m_wyBcGpuOffsetAlign{ 256 };
	VkDeviceSize m_wyBcGpuMaxRange{ 128ull * 1024ull * 1024ull };
	VkDescriptorSetLayout m_wyBcGpuDSL{ VK_NULL_HANDLE };
	VkPipelineLayout m_wyBcGpuPipeLayout{ VK_NULL_HANDLE };
	VkShaderModule m_wyBcGpuMod{ VK_NULL_HANDLE };
	VkPipeline m_wyBcGpuPipe{ VK_NULL_HANDLE };
	std::vector<WyBcGpuPool> m_wyBcGpuPools;
	std::vector<WyBcGpuRetiredView> m_wyBcGpuRetiredViews;
	std::vector<WyBcGpuPendingSlice> m_wyBcGpuPending;
	uint64 m_wyBcGpuDispatches{ 0 };
	uint64 m_wyBcGpuBytesIn{ 0 };
	uint64 m_wyBcGpuPixelsOut{ 0 };

	// shaders
	struct
	{
		RendererShaderVk* copySurface_vs{};
		RendererShaderVk* copySurface_psDepth2Color{};
		RendererShaderVk* copySurface_psColor2Depth{};
	}defaultShaders;


};
