#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"

#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Core/LatteIndices.h"
#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#include "Cafe/OS/libs/gx2/GX2.h"
#include "imgui/imgui_impl_vulkan.h"
#include "Cafe/GameProfile/GameProfile.h"
#include "config/ActiveSettings.h"
#include "util/helpers/helpers.h"

#include <atomic>
#include <chrono>

extern bool hasValidFramebufferAttached;

static std::atomic<uint32> s_currentDrawIndex{0};
static std::atomic<uint32> s_padContentDrawIndex{0};
static std::atomic<uint32> s_lastTVDrawIndex{0};
static std::atomic<bool> s_padProbeRequested{false};
static std::atomic<bool> s_padProbeValid{false};
static std::atomic<bool> s_padContentVisible{false};
static std::atomic<uint64> s_padProbeTimeMs{0};
static std::atomic<uint32> s_padSurfacePhys{0xF4FF1800};

static uint64 PadProbeNowMs()
{
	return (uint64)std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The DRC draw-count heuristic is not enough: many games clear or cover the
// GamePad with a fullscreen black quad every frame. Only a pixel-level probe of
// the real DRC surface can tell a black Pad from actual UI content.
bool LatteRenderTarget_isPadContentActive()
{
	if (!s_padProbeValid.load())
		return false;
	if (!s_padContentVisible.load())
		return false;
	uint64 now = PadProbeNowMs();
	uint64 last = s_padProbeTimeMs.load();
	return last != 0 && now >= last && (now - last) < 3000;
}

void LatteRenderTarget_requestPadContentProbe()
{
	static std::atomic<uint32> s_requestLogCount{0};
	if (s_requestLogCount.fetch_add(1) < 5)
		cemuLog_log(LogType::Force, "PadProbe: request");
	s_padProbeRequested.store(true);
}

void LatteRenderTarget_setPadSurfacePhys(uint32 physAddress)
{
	s_padSurfacePhys.store(physAddress);
}

uint32 LatteRenderTarget_getPadSurfacePhys()
{
	return s_padSurfacePhys.load();
}

void LatteRenderTarget_probePadContentFromDRCSurface()
{
	static std::atomic<uint32> s_probeEntryLogCount{0};
	if (s_probeEntryLogCount.fetch_add(1) < 5)
		cemuLog_log(LogType::Force, "PadProbe: swap entry requested={}", s_padProbeRequested.load() ? "yes" : "no");
	if (!s_padProbeRequested.exchange(false))
		return;
	uint32 padPhys = s_padSurfacePhys.load();
	if (padPhys == 0)
	{
		s_padContentVisible.store(false);
		s_padProbeValid.store(true);
		s_padProbeTimeMs.store(PadProbeNowMs());
		return;
	}
	std::vector<LatteTexture*> textures;
	LatteTC_LookupTexturesByPhysAddr(padPhys, textures);
	LatteTextureView* drcView = nullptr;
	for (auto* tex : textures)
	{
		if (tex->baseView && (uint32)tex->format == 0x1A && tex->width >= 640 && tex->height >= 360)
		{
			drcView = tex->baseView;
			break;
		}
	}
	static std::atomic<uint32> s_probeLogCount{0};
	if (s_probeLogCount.fetch_add(1) < 5)
		cemuLog_log(LogType::Force, "PadProbe: enter phys={:08x} textures={} view={}", padPhys, textures.size(), drcView ? "yes" : "no");
	if (!drcView)
	{
		s_padContentVisible.store(false);
		s_padProbeValid.store(true);
		s_padProbeTimeMs.store(PadProbeNowMs());
		return;
	}
	s_padContentDrawIndex.store(s_currentDrawIndex.load());
	uint32 width = drcView->baseTexture->width;
	uint32 height = drcView->baseTexture->height;
	static std::atomic<uint32> s_probeResultLogCount{0};
	bool logThisResult = s_probeResultLogCount.fetch_add(1) < 5;
	if (logThisResult)
		cemuLog_log(LogType::Force, "PadProbe: view phys={:08x} {}x{} fmt={:04x} bits={} overwrite={}", padPhys, width, height, (uint32)drcView->baseTexture->format, Latte::GetFormatBits(drcView->baseTexture->format), drcView->baseTexture->overwriteInfo.hasResolutionOverwrite ? "yes" : "no");
	if (Latte::GetFormatBits(drcView->baseTexture->format) != 32)
	{
		s_padContentVisible.store(false);
		s_padProbeValid.store(true);
		s_padProbeTimeMs.store(PadProbeNowMs());
		return;
	}
	static std::vector<uint8> pixels;
	pixels.resize((size_t)width * height * 4);
	bool readbackOk = LatteTextureReadback_ReadbackToLinearBlocking(drcView, pixels.data(), width, height, width);
	bool hasVisiblePixel = false;
	if (readbackOk)
	{
		uint32 nonBlackCount = 0;
		for (size_t i = 0; i + 3 < pixels.size(); i += 4)
		{
			// DRC surfaces are commonly cleared to opaque black. Ignore alpha and
			// require a few non-black pixels so isolated compression noise does not
			// make an otherwise black Pad window appear.
			if (pixels[i] > 12 || pixels[i + 1] > 12 || pixels[i + 2] > 12)
			{
				if (++nonBlackCount >= 8)
				{
					hasVisiblePixel = true;
					break;
				}
			}
		}
	}
	if (logThisResult || s_padContentVisible.load() != hasVisiblePixel || !s_padProbeValid.load())
		cemuLog_log(LogType::Force, "PadProbe: phys={:08x} {}x{} readback={} visible={}", padPhys, width, height, readbackOk ? "ok" : "failed", hasVisiblePixel ? "yes" : "no");
	s_padContentVisible.store(hasVisiblePixel);
	s_padProbeValid.store(true);
	s_padProbeTimeMs.store(PadProbeNowMs());
}

bool LatteRenderTarget_isLastTVContentActive()
{
	uint32 current = s_currentDrawIndex.load();
	uint32 last = s_lastTVDrawIndex.load();
	return last != 0 && current >= last && (current - last) < 180;
}

// includes only states that may change during minimal drawcalls
uint64 VulkanRenderer::draw_calculateMinimalGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteContextRegister& lcr)
{
	uint64 stateHash = 0;

	// fetch shader
	for (auto& group : fetchShader->bufferGroups)
	{
		uint32 bufferStride = group.getCurrentBufferStride(lcr.GetRawView());
		stateHash = std::rotl<uint64>(stateHash, 7);
		stateHash += bufferStride * 3;
	}

	stateHash += fetchShader->getVkPipelineHashFragment();
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += lcr.GetRawView()[mmVGT_PRIMITIVE_TYPE];
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += lcr.GetRawView()[mmVGT_STRMOUT_EN];
	stateHash = std::rotl<uint64>(stateHash, 7);

	if(lcr.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL())
		stateHash += 0x333333;

	return stateHash;
}

uint64 VulkanRenderer::draw_calculateGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteDecompilerShader* vertexShader, const LatteDecompilerShader* geometryShader, const LatteDecompilerShader* pixelShader, const VKRObjectRenderPass* renderPassObj, const LatteContextRegister& lcr)
{
	// note: vertexShader references a fetchShader (vertexShader->fetchShader) but it's not necessarily the one that is currently active
	// this is because we try to separate dynamic state (mainly attribute offsets) from the actual attribute data layout and mapping (types and slots)
	// on Vulkan this causes issues because we bake the attribute offsets, which may not match vertexShader->compatibleFetchShader, into the pipeline
	// To avoid issues always use the active fetch shader. Not the one associated with the vertexShader object
	// note 2:
	// there is a secondary issue where we dont store all fetch shaders into the pipeline cache (only a single fetch shader is tied to each stored vertex shader)
	// but we can probably trust drivers to not require pipeline recompilation if only the offsets differ
	// An alternative would be to use VK_EXT_vertex_input_dynamic_state but it comes with minor overhead
	// Regardless, the extension is not well supported as of writing this (July 2021, only 10% of GPUs support it on Windows. Nvidia only)

	cemu_assert_debug(vertexShader->compatibleFetchShader->key == fetchShader->key); // fetch shaders must be layout compatible, but may have different offsets

	uint64 stateHash;
	stateHash = draw_calculateMinimalGraphicsPipelineHash(fetchShader, lcr);
	stateHash = (stateHash >> 8) + (stateHash * 0x370531ull) % 0x7F980D3BF9B4639Dull;

	uint32* ctxRegister = lcr.GetRawView();

	if (vertexShader)
		stateHash += vertexShader->baseHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	if (geometryShader)
		stateHash += geometryShader->baseHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	if (pixelShader)
		stateHash += pixelShader->baseHash + pixelShader->auxHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	uint32 polygonCtrl = lcr.PA_SU_SC_MODE_CNTL.getRawValue();
	stateHash += polygonCtrl;
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += ctxRegister[Latte::REGADDR::PA_CL_CLIP_CNTL];
	stateHash = std::rotl<uint64>(stateHash, 7);

	const auto colorControlReg = ctxRegister[Latte::REGADDR::CB_COLOR_CONTROL];
	stateHash += colorControlReg;

	stateHash += ctxRegister[Latte::REGADDR::CB_TARGET_MASK];

	const uint32 blendEnableMask = (colorControlReg >> 8) & 0xFF;
	if (blendEnableMask)
	{
		for (auto i = 0; i < 8; ++i)
		{
			if (((blendEnableMask & (1 << i))) == 0)
				continue;
			stateHash = std::rotl<uint64>(stateHash, 7);
			stateHash += ctxRegister[Latte::REGADDR::CB_BLEND0_CONTROL + i];
		}
	}

	stateHash += renderPassObj->m_hashForPipeline;

	uint32 depthControl = ctxRegister[Latte::REGADDR::DB_DEPTH_CONTROL];
	bool stencilTestEnable = depthControl & 1;
	if (stencilTestEnable)
	{
		stateHash += ctxRegister[mmDB_STENCILREFMASK];
		stateHash = std::rotl<uint64>(stateHash, 17);
		if(depthControl & (1<<7)) // back stencil enable
		{
			stateHash += ctxRegister[mmDB_STENCILREFMASK_BF];
			stateHash = std::rotl<uint64>(stateHash, 13);
		}
	}
	else
	{
		// zero out stencil related bits (8-31)
		depthControl &= 0xFF;
	}

	stateHash = std::rotl<uint64>(stateHash, 17);
	stateHash += depthControl;

	// step rate divisor is part of the pipeline
	uint32 stepRate0 = lcr.GetRawView()[Latte::REGADDR::VGT_INSTANCE_STEP_RATE_0];
	uint32 stepRate1 = lcr.GetRawView()[Latte::REGADDR::VGT_INSTANCE_STEP_RATE_1];
	if ( (fetchShader->stepRateRegMask&1) && stepRate0 != 1)
		stateHash += (0xcac61ffb * stepRate0);
	if ( (fetchShader->stepRateRegMask&2) && stepRate1 != 1)
		stateHash += (0x9c181711 * stepRate1);

	// polygon offset
	if (polygonCtrl & (1 << 11))
	{
		// front offset enabled
		stateHash += 0x1111;
	}

	return stateHash;
}

void VulkanRenderer::draw_debugPipelineHashState()
{
	cemu_assert_debug(false);
}

PipelineInfo* VulkanRenderer::draw_getCachedPipeline()
{
	// todo - optimize m_pipeline_info_cache away and store directly in vk vertex shader
	const auto fetchShader = LatteSHRC_GetActiveFetchShader();
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto it = m_pipeline_info_cache.find(vertexShader->baseHash);
	if (it == m_pipeline_info_cache.cend())
		return nullptr;

	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();
	auto cachedFboVk = (CachedFBOVk*)m_state.activeFBO;

	const uint64 stateHash = draw_calculateGraphicsPipelineHash(fetchShader, vertexShader, geometryShader, pixelShader, cachedFboVk->GetRenderPassObj(), LatteGPUState.contextNew);

	const auto innerit = it->second.find(stateHash);
	if (innerit == it->second.cend())
		return nullptr;

	return innerit->second;
}

void VulkanRenderer::unregisterGraphicsPipeline(PipelineInfo* pipelineInfo)
{
	bool removedFromCache = false;
	for (auto& topMapItr : m_pipeline_info_cache)
	{
		auto& subMap = topMapItr.second;
		for (auto it = subMap.cbegin(); it != subMap.cend();)
		{
			if (it->second == pipelineInfo)
			{
				subMap.erase(it);
				removedFromCache = true;
				break;
			}
			++it;
		}
		if (removedFromCache)
			break;
	}
}

// make a guess if a pipeline is not essential
// non-essential means that skipping these drawcalls shouldn't lead to permanently corrupted graphics
bool VulkanRenderer::IsAsyncPipelineAllowed(uint32 numIndices)
{
	// frame debuggers dont handle async well (as of 2020)
	if (IsTracingToolEnabled())
		return false;
	CachedFBOVk* currentFBO = m_state.activeFBO;

	if (CafeSystem::GetForegroundTitleCompatibility() == CafeSystem::TitleCompatibility::TekkenTagTournament2)
	{
		// stricter rules for Tekken Tag Tournament 2 which uses on-GPU texture compression and streamout for persistent vertex data
		if (LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0)
			return false;
		if (numIndices <= 6 && currentFBO->hasDepthBuffer() && !LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_Z_ENABLE())
			return false;
	}

	auto fboExtend = currentFBO->GetExtend();

	if (fboExtend.width == 1600 && fboExtend.height == 1600)
		return false; // Splatoon ink mechanics use 1600x1600 R8 and R8G8 framebuffers, this resolution is rare enough that we can just blacklist it globally

	if (currentFBO->hasDepthBuffer())
		return true; // aggressive filter but seems to work well so far

	// small index count (3,4,5,6) is often associated with full-viewport quads (which are considered essential due to often being used to generate persistent textures)
	if (numIndices <= 6)
	{

		return false;
	}

	return true;
}

// create graphics pipeline for current state
PipelineInfo* VulkanRenderer::draw_createGraphicsPipeline(uint32 indexCount)
{
	const auto fetchShader = LatteSHRC_GetActiveFetchShader();
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();
	auto cachedFboVk = (CachedFBOVk*)m_state.activeFBO;

	uint64 minimalStateHash = draw_calculateMinimalGraphicsPipelineHash(fetchShader, LatteGPUState.contextNew);
	uint64 pipelineHash = draw_calculateGraphicsPipelineHash(fetchShader, vertexShader, geometryShader, pixelShader, cachedFboVk->GetRenderPassObj(), LatteGPUState.contextNew);

	// create PipelineInfo
	auto vkFBO = (CachedFBOVk*)(VulkanRenderer::GetInstance()->m_state.activeFBO);
	PipelineInfo* pipelineInfo = new PipelineInfo(minimalStateHash, pipelineHash, fetchShader, vertexShader, pixelShader, geometryShader);

	// register pipeline
	uint64 vsBaseHash = vertexShader->baseHash;
	auto it = m_pipeline_info_cache.emplace(vsBaseHash, robin_hood::unordered_flat_map<uint64, PipelineInfo*>());
	auto& cache_map = it.first->second;
	cache_map.emplace(pipelineHash, pipelineInfo);

	// init pipeline compiler
	PipelineCompiler* pipelineCompiler = new PipelineCompiler();

	bool requiresRobustBufferAccess = PipelineCompiler::CalcRobustBufferAccessRequirement(vertexShader, pixelShader, geometryShader);
	pipelineCompiler->InitFromCurrentGPUState(pipelineInfo, LatteGPUState.contextNew, vkFBO->GetRenderPassObj(), requiresRobustBufferAccess);
	pipelineCompiler->TrackAsCached(vsBaseHash, pipelineHash);

	// use heuristics based on parameter patterns to determine if the current drawcall is essential (non-skipable)
	bool allowAsyncCompile = false;
	if (GetConfig().async_compile)
		allowAsyncCompile = IsAsyncPipelineAllowed(indexCount);

	if (allowAsyncCompile)
	{
		// even when async is allowed, attempt synchronous creation first (which will immediately fail if the pipeline is not cached)
		if (pipelineCompiler->Compile(false, true, true) == false)
		{
			// shaders or pipeline not cached -> asynchronous compilation
			PipelineCompiler::CompileThreadPool_QueueCompilation(pipelineCompiler);
		}
		else
		{
			delete pipelineCompiler;
		}
	}
	else
	{
		// synchronous compilation
		pipelineCompiler->Compile(true, true, true);
		delete pipelineCompiler;
	}

	return pipelineInfo;
}

PipelineInfo* VulkanRenderer::draw_getOrCreateGraphicsPipeline(uint32 indexCount)
{
	auto cache_object = draw_getCachedPipeline();
	if (cache_object != nullptr)
	{

#ifdef CEMU_DEBUG_ASSERT
		cemu_assert_debug(cache_object->vertexShader == LatteSHRC_GetActiveVertexShader());
		cemu_assert_debug(cache_object->geometryShader == LatteSHRC_GetActiveGeometryShader());
		cemu_assert_debug(cache_object->pixelShader == LatteSHRC_GetActivePixelShader());
		if (cache_object->fetchShader->key != LatteSHRC_GetActiveFetchShader()->key ||
			cache_object->fetchShader->vkPipelineHashFragment != LatteSHRC_GetActiveFetchShader()->vkPipelineHashFragment)
		{
			debug_printf("Incompatible fetch shader %p %p\n", cache_object->fetchShader, LatteSHRC_GetActiveFetchShader());
			assert_dbg();
		}
		uint64 calcMinimalHash = draw_calculateMinimalGraphicsPipelineHash(LatteSHRC_GetActiveFetchShader(), LatteGPUState.contextNew);
		auto currentPrimitiveMode = LatteGPUState.contextNew.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
		cemu_assert_debug(cache_object->primitiveMode == currentPrimitiveMode);
		cemu_assert_debug(cache_object->minimalStateHash == calcMinimalHash);
#endif
		return cache_object;
	}
	//draw_debugPipelineHashState();

	return draw_createGraphicsPipeline(indexCount);
}

Renderer::IndexAllocation VulkanRenderer::indexData_reserveIndexMemory(uint32 size)
{
	VKRSynchronizedHeapAllocator::AllocatorReservation* resv = memoryManager->GetIndexAllocator().AllocateBufferMemory(size, 32);
	return { resv->memPtr, resv };
}

void VulkanRenderer::indexData_releaseIndexMemory(IndexAllocation& allocation)
{
	memoryManager->GetIndexAllocator().FreeReservation((VKRSynchronizedHeapAllocator::AllocatorReservation*)allocation.rendererInternal);
}

void VulkanRenderer::indexData_uploadIndexMemory(IndexAllocation& allocation)
{
	memoryManager->GetIndexAllocator().FlushReservation((VKRSynchronizedHeapAllocator::AllocatorReservation*)allocation.rendererInternal);
}

float s_vkUniformDataVS[512 * 4];
float s_vkUniformDataPS[512 * 4];
float s_vkUniformDataGS[512 * 4];

uint32 VulkanRenderer::uniformData_uploadUniformDataBufferGetOffset(std::span<uint8> data)
{
	const uint32 bufferAlignmentM1 = m_featureControl.limits.calcUniformBufferAlignmentM1;
	const uint32 uniformSize = ((uint32)data.size() + bufferAlignmentM1) & ~bufferAlignmentM1;

	auto waitWhileCondition = [&]<class TCondition>(TCondition&& condition) {
		while (condition())
		{
			if (m_commandBufferSyncIndex == m_commandBufferIndex)
			{
				// we caught up to the current command buffer and there is still not enough space in the uniform ringbuffer
				// in this case we just accept the corruption. In practice this is very unlikely to happen with recent reductions to uniform size
				// If this does continue to be an issue then the likely easiest solution is to start a new command buffer at the end of a draw sequence if the ringbuffer is filled beyond a certain threshold
				// submitting the command buffere here is complicated because we'd have to restore all of the dynamic state
				cemuLog_log(LogType::Force, "Vulkan: Uniform ring buffer overflowed. Expect visual corruption");
				cemu_assert_suspicious();
				break;
			}
			WaitForNextFinishedCommandBuffer();
		}
	};

	// wrap around if it doesnt fit consecutively
	if (m_uniformVarBufferWriteIndex + uniformSize > UNIFORMVAR_RINGBUFFER_SIZE)
	{
		waitWhileCondition([&]() {
			return m_uniformVarBufferReadIndex > m_uniformVarBufferWriteIndex || m_uniformVarBufferReadIndex == 0;
		});
		m_uniformVarBufferWriteIndex = 0;
	}

	auto ringBufRemaining = [&]() {
		ssize_t ringBufferUsedBytes = (ssize_t)m_uniformVarBufferWriteIndex - m_uniformVarBufferReadIndex;
		if (ringBufferUsedBytes < 0)
			ringBufferUsedBytes += UNIFORMVAR_RINGBUFFER_SIZE;
		return UNIFORMVAR_RINGBUFFER_SIZE - 1 - ringBufferUsedBytes;
	};
	waitWhileCondition([&]() {
		return ringBufRemaining() < uniformSize;
	});

	const uint32 uniformOffset = m_uniformVarBufferWriteIndex;
	memcpy(m_uniformVarBufferPtr + uniformOffset, data.data(), data.size());
	m_uniformVarBufferWriteIndex += uniformSize;
	// flush if not coherent
	if (!m_uniformVarBufferMemoryIsCoherent)
	{
		VkMappedMemoryRange flushedRange{};
		flushedRange.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
		flushedRange.memory = m_uniformVarBufferMemory;
		flushedRange.offset = uniformOffset;
		flushedRange.size = uniformSize;
		vkFlushMappedMemoryRanges(m_logicalDevice, 1, &flushedRange);
	}
	return uniformOffset;
}

void VulkanRenderer::uniformData_updateUniformVars(uint32 shaderStageIndex, LatteDecompilerShader* shader, float* __restrict uniformBuf)
{
	auto GET_UNIFORM_DATA_PTR = [&uniformBuf](size_t index) { return uniformBuf + (index / 4); };
	if (shader->resourceMapping.uniformVarsBufferBindingPoint < 0)
		return;
	if (shader->uniform.list_ufTexRescale.empty() == false)
	{
		for (auto& entry : shader->uniform.list_ufTexRescale)
		{
			float* xyScale = LatteTexture_getEffectiveTextureScale(shader->shaderType, entry.texUnit);
			memcpy(entry.currentValue, xyScale, sizeof(float) * 2);
			memcpy(GET_UNIFORM_DATA_PTR(entry.uniformLocation), xyScale, sizeof(float) * 2);
		}
	}
	if (shader->uniform.loc_alphaTestRef >= 0)
	{
		*GET_UNIFORM_DATA_PTR(shader->uniform.loc_alphaTestRef) = LatteGPUState.contextNew.SX_ALPHA_REF.get_ALPHA_TEST_REF();
	}
	if (shader->uniform.loc_pointSize >= 0)
	{
		const auto& pointSizeReg = LatteGPUState.contextNew.PA_SU_POINT_SIZE;
		float pointWidth = (float)pointSizeReg.get_WIDTH() / 8.0f;
		if (pointWidth == 0.0f)
			pointWidth = 1.0f / 8.0f; // minimum size
		*GET_UNIFORM_DATA_PTR(shader->uniform.loc_pointSize) = pointWidth;
	}
	if (shader->uniform.loc_remapped >= 0)
	{
		LatteBufferCache_LoadRemappedUniforms(shader, GET_UNIFORM_DATA_PTR(shader->uniform.loc_remapped), true, (1<<LATTE_NUM_MAX_UNIFORM_BUFFERS)-1);
	}
	if (shader->uniform.loc_uniformRegister >= 0)
	{
		sint32 shaderAluConst;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			shaderAluConst = 0x400;
			break;
		case LatteConst::ShaderType::Pixel:
			shaderAluConst = 0;
			break;
		case LatteConst::ShaderType::Geometry:
			shaderAluConst = 0; // geometry shader has no ALU const
			break;
		default:
			UNREACHABLE;
		}
		uint32* uniformRegData = (uint32*)(LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + shaderAluConst);
		memcpy(GET_UNIFORM_DATA_PTR(shader->uniform.loc_uniformRegister), uniformRegData, shader->uniform.count_uniformRegister * 16);
	}
	if (shader->uniform.loc_windowSpaceToClipSpaceTransform >= 0)
	{
		sint32 viewportWidth;
		sint32 viewportHeight;
		LatteRenderTarget_GetCurrentVirtualViewportSize(&viewportWidth, &viewportHeight); // always call after _updateViewport()
		float* v = GET_UNIFORM_DATA_PTR(shader->uniform.loc_windowSpaceToClipSpaceTransform);
		v[0] = 2.0f / (float)viewportWidth;
		v[1] = 2.0f / (float)viewportHeight;
	}
	if (shader->uniform.loc_fragCoordScale >= 0)
	{
		LatteMRT::GetCurrentFragCoordScale(GET_UNIFORM_DATA_PTR(shader->uniform.loc_fragCoordScale));
	}
	if (shader->uniform.loc_verticesPerInstance >= 0)
	{
		*(int*)GET_UNIFORM_DATA_PTR(shader->uniform.loc_verticesPerInstance) = m_streamoutState.verticesPerInstance;
		for (sint32 b = 0; b < LATTE_NUM_STREAMOUT_BUFFER; b++)
		{
			if (shader->uniform.loc_streamoutBufferBase[b] >= 0)
			{
				*(uint32*)GET_UNIFORM_DATA_PTR(shader->uniform.loc_streamoutBufferBase[b]) = m_streamoutState.buffer[b].ringBufferOffset;
			}
		}
	}
	dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex] = uniformData_uploadUniformDataBufferGetOffset({(uint8*)uniformBuf, shader->uniform.uniformRangeSize});
}

void VulkanRenderer::uniformData_updateUniformVarsIncremental(uint32 shaderStageIndex, LatteDecompilerShader* shader, uint8& stageUniformModifiedMask, float* __restrict uniformBuf, bool aluConstDirty, uint32 uniformBufferDirtyMask)
{
	// similar to uniformData_updateUniformVars, but checks only the fields that can change during a fast draw sequence
	auto GET_UNIFORM_DATA_PTR = [&uniformBuf](size_t index) { return uniformBuf + (index / 4); };
	if (shader->resourceMapping.uniformVarsBufferBindingPoint < 0)
		return;
	// list_ufTexRescale -> Skipped because textures do not change
	// loc_alphaTestRef -> Skipped because modifying SX_ALPHA_REF ends sequence
	// loc_pointSize -> Skipped because modifying PA_SU_POINT_SIZE ends sequence
	// loc_windowSpaceToClipSpaceTransform/loc_fragCoordScale/ -> Skipped because viewport doesn't change
	// loc_verticesPerInstance -> Skipped because sequences with streamout enabled are not allowed

	bool hasChange = false; // todo - For loc_remapped and loc_uniformRegister we want to pass a mask of dirty uniform var / buffers. If nothing is dirty we can also skip it
	if (shader->uniform.loc_remapped >= 0)
	{
		cemu_assert_debug(shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_REMAPPED);
		hasChange = LatteBufferCache_LoadRemappedUniforms(shader, GET_UNIFORM_DATA_PTR(shader->uniform.loc_remapped), aluConstDirty, uniformBufferDirtyMask);
	}
	if (shader->uniform.loc_uniformRegister >= 0 && aluConstDirty)
	{
		cemu_assert_debug(shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE);
		sint32 shaderAluConst;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			shaderAluConst = 0x400;
			break;
		case LatteConst::ShaderType::Pixel:
			shaderAluConst = 0;
			break;
		case LatteConst::ShaderType::Geometry:
			cemu_assert_suspicious();
			shaderAluConst = 0;
			UNREACHABLE; // geometry shader has no ALU const
			break;
		default:
			UNREACHABLE;
		}
		hasChange = true;
		uint32* uniformRegData = (uint32*)(LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + shaderAluConst);
		memcpy(GET_UNIFORM_DATA_PTR(shader->uniform.loc_uniformRegister), uniformRegData, shader->uniform.count_uniformRegister * 16);
	}
	if (hasChange)
	{
		dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex] = uniformData_uploadUniformDataBufferGetOffset({(uint8*)uniformBuf, shader->uniform.uniformRangeSize});
		stageUniformModifiedMask |= (1 << shaderStageIndex);
	}
}

void VulkanRenderer::draw_prepareDynamicOffsetsForDescriptorSet(uint32 shaderStageIndex, uint32* dynamicOffsets, sint32& numDynOffsets, const PipelineInfo* pipeline_info)
{
	numDynOffsets = 0;
	if (pipeline_info->dynamicOffsetInfo.hasUniformVar[shaderStageIndex])
	{
		dynamicOffsets[0] = dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex];
		numDynOffsets++;
	}
	if (pipeline_info->dynamicOffsetInfo.hasUniformBuffers[shaderStageIndex])
	{
		for (auto& itr : pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex])
		{
			dynamicOffsets[numDynOffsets] = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[itr];
			numDynOffsets++;
		}
	}
}

uint64 VulkanRenderer::GetDescriptorSetStateHash(LatteDecompilerShader* shader)
{
	uint64 hash = 0;

	const sint32 textureCount = shader->resourceMapping.getTextureCount();

	LatteTextureViewVk** texViewBase = m_state.boundTexture;
	uint32* __restrict texRegBase = LatteGPUState.contextRegister;
	uint32 samplerBaseIndex = 0;
	switch (shader->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
		texViewBase += LATTE_CEMU_VS_TEX_UNIT_BASE;
		texRegBase += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS;
		samplerBaseIndex = Latte::SAMPLER_BASE_INDEX_VERTEX;
		break;
	case LatteConst::ShaderType::Pixel:
		texViewBase += LATTE_CEMU_PS_TEX_UNIT_BASE;
		texRegBase += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
		samplerBaseIndex = Latte::SAMPLER_BASE_INDEX_PIXEL;
		break;
	case LatteConst::ShaderType::Geometry:
		texViewBase += LATTE_CEMU_GS_TEX_UNIT_BASE;
		texRegBase += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_GS;
		samplerBaseIndex = Latte::SAMPLER_BASE_INDEX_GEOMETRY;
		break;
	default:
		UNREACHABLE;
	}


	for (int i = 0; i < textureCount; ++i)
	{
		const auto relative_textureUnit = shader->resourceMapping.getRelativeTextureUnitFromRelativeBindingPoint(i);
		uint32* __restrict texRegs = texRegBase + relative_textureUnit * 7;
		auto texture = texViewBase[relative_textureUnit];
		if (!texture)
			continue;
		const uint32 word4 = texRegs[4];
		uint32 samplerIndex = shader->textureUnitSamplerAssignment[relative_textureUnit];
		if (samplerIndex != LATTE_DECOMPILER_SAMPLER_NONE) [[likely]]
		{
			samplerIndex += samplerBaseIndex;
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 0];
			hash = std::rotl<uint64>(hash, 7);
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 1];
			hash = std::rotl<uint64>(hash, 7);
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 2];
			hash = std::rotl<uint64>(hash, 7);
		}
		hash = std::rotl<uint64>(hash, 7);
		// hash view id + swizzle mask
		hash += (uint64)texture->GetUniqueId();
		hash = std::rotr<uint64>(hash, 21);
		hash += (uint64)(word4 & 0x0FFF0000);
	}

	return hash;
}

VkDescriptorSetInfo* VulkanRenderer::draw_getOrCreateDescriptorSet(PipelineInfo* pipeline_info, LatteDecompilerShader* shader)
{
	const uint64 stateHash = GetDescriptorSetStateHash(shader);
	cemu_assert_debug(shader->shaderType == LatteConst::ShaderType::Vertex || shader->shaderType == LatteConst::ShaderType::Pixel || shader->shaderType == LatteConst::ShaderType::Geometry);
	auto& ds_cache = pipeline_info->GetDescriptorSetCache(shader->shaderType);
	const auto it = ds_cache.find(stateHash);
	if (it != ds_cache.cend())
		return it->second;

	VkDescriptorSetLayout descriptor_set_layout;
	switch (shader->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
	{
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_vertexDSL;
		break;
	}
	case LatteConst::ShaderType::Pixel:
	{
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_pixelDSL;
		break;
	}
	case LatteConst::ShaderType::Geometry:
	{
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_geometryDSL;
		break;
	}
	default:
		UNREACHABLE;
	}

	// create new descriptor set
	VkDescriptorSetInfo* dsInfo = new VkDescriptorSetInfo();
	dsInfo->stateHash = stateHash;
	dsInfo->shaderType = shader->shaderType;
	dsInfo->pipeline_info = pipeline_info;

	dsInfo->m_vkObjDescriptorSet = new VKRObjectDescriptorSet();
	auto vkObjDS = dsInfo->m_vkObjDescriptorSet;

	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &descriptor_set_layout;

	VkDescriptorSet result;
	if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &result) != VK_SUCCESS)
	{
		UnrecoverableError(fmt::format("Failed to allocate descriptor sets. Currently allocated: Descriptors={} TextureSamplers={} DynUniformBuffers={} StorageBuffers={}",
			performanceMonitor.vk.numDescriptorSets.get(),
			performanceMonitor.vk.numDescriptorSamplerTextures.get(),
			performanceMonitor.vk.numDescriptorDynUniformBuffers.get(),
			performanceMonitor.vk.numDescriptorStorageBuffers.get()
		).c_str());
	}
	vkObjDS->descriptorSet = result;

	sint32 textureCount = shader->resourceMapping.getTextureCount();

	std::vector<VkWriteDescriptorSet> descriptorWrites;
	std::vector<VkDescriptorImageInfo> textureArray;
	for (int i = 0; i < textureCount; ++i)
	{
		VkDescriptorImageInfo info{};
		const auto relative_textureUnit = shader->resourceMapping.getRelativeTextureUnitFromRelativeBindingPoint(i);
		auto hostTextureUnit = relative_textureUnit;
		auto textureDim = shader->textureUnitDim[relative_textureUnit];
		auto texUnitRegIndex = hostTextureUnit * 7;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			hostTextureUnit += LATTE_CEMU_VS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS;
			break;
		case LatteConst::ShaderType::Pixel:
			hostTextureUnit += LATTE_CEMU_PS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
			break;
		case LatteConst::ShaderType::Geometry:
			hostTextureUnit += LATTE_CEMU_GS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_GS;
			break;
		default:
			UNREACHABLE;
		}

		auto textureView = m_state.boundTexture[hostTextureUnit];
		if (!textureView)
		{
			if (textureDim == Latte::E_DIM::DIM_1D)
			{
				info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
				info.imageView = nullTexture1D.view;
				info.sampler = nullTexture1D.sampler;
				textureArray.emplace_back(info);
			}
			else
			{
				info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
				info.imageView = nullTexture2D.view;
				info.sampler = nullTexture2D.sampler;
				textureArray.emplace_back(info);
			}
			continue;
		}
		// safeguard to avoid using mismatching texture dimensions
		// if we properly support aux hash for vs/gs this should never trigger
		if (textureDim == Latte::E_DIM::DIM_1D && (textureView->dim != Latte::E_DIM::DIM_1D))
		{
			// should be 1D
			info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			info.imageView = nullTexture1D.view;
			info.sampler = nullTexture1D.sampler;
			textureArray.emplace_back(info);
			// cemuLog_log(LogType::Force, "Vulkan-Info: Shader 0x{:016x} uses 1D texture but bound texture has mismatching type (dim: 0x{:02x})", shader->baseHash, textureView->gx2Dim);
			continue;
		}
		else if (textureDim == Latte::E_DIM::DIM_2D && (textureView->dim != Latte::E_DIM::DIM_2D && textureView->dim != Latte::E_DIM::DIM_2D_MSAA))
		{
			// should be 2D
			// is GPU7 fine with 2D access to a 2D_ARRAY texture?
			info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			info.imageView = nullTexture2D.view;
			info.sampler = nullTexture2D.sampler;
			textureArray.emplace_back(info);
			// cemuLog_log(LogType::Force, "Vulkan-Info: Shader 0x{:016x} uses 2D texture but bound texture has mismatching type (dim: 0x{:02x})", shader->baseHash, textureView->gx2Dim);
			continue;
		}

		VkSamplerCustomBorderColorCreateInfoEXT samplerCustomBorderColor{};

		VkSamplerCreateInfo samplerInfo{};
		samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;

		LatteTextureVk* baseTexture = static_cast<LatteTextureVk*>(textureView->baseTexture);
		info.imageLayout = baseTexture->GetDefaultLayout();
		// get texture register word 0
		uint32 word4 = LatteGPUState.contextRegister[texUnitRegIndex + 4];

		auto imageViewObj = textureView->GetSamplerView(word4);
		info.imageView = imageViewObj->m_textureImageView;
		vkObjDS->addRef(imageViewObj);

		// track relation between view and descriptor set
		vectorAppendUnique(dsInfo->list_referencedViews, textureView);
		textureView->AddDescriptorSetReference(dsInfo);

		if (!baseTexture->IsCompressedFormat())
			vectorAppendUnique(dsInfo->list_fboCandidates, baseTexture);

		uint32 stageSamplerIndex = shader->textureUnitSamplerAssignment[relative_textureUnit];
		if (stageSamplerIndex != LATTE_DECOMPILER_SAMPLER_NONE)
		{
			uint32 samplerIndex = stageSamplerIndex + LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
			const _LatteRegisterSetSampler* samplerWords = LatteGPUState.contextNew.SQ_TEX_SAMPLER + samplerIndex;

			// lod
			uint32 iMinLOD = samplerWords->WORD1.get_MIN_LOD();
			uint32 iMaxLOD = samplerWords->WORD1.get_MAX_LOD();
			sint32 iLodBias = samplerWords->WORD1.get_LOD_BIAS();

			// apply relative lod bias from graphic pack
			if (baseTexture->overwriteInfo.hasRelativeLodBias)
				iLodBias += baseTexture->overwriteInfo.relativeLodBias;
			// apply absolute lod bias from graphic pack
			if (baseTexture->overwriteInfo.hasLodBias)
				iLodBias = baseTexture->overwriteInfo.lodBias;

			auto filterMip = samplerWords->WORD0.get_MIP_FILTER();
			if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::NONE)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.minLod = 0;
				samplerInfo.maxLod = 0.25f;
			}
			else if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::POINT)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}
			else if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::LINEAR)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}
			else
			{
				// fallback for invalid constants
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}

			auto filterMin = samplerWords->WORD0.get_XY_MIN_FILTER();
			cemu_assert_debug(filterMin != Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::BICUBIC); // todo
			samplerInfo.minFilter = (filterMin == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::POINT || filterMin == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::ANISO_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

			auto filterMag = samplerWords->WORD0.get_XY_MAG_FILTER();
			samplerInfo.magFilter = (filterMag == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::POINT || filterMag == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::ANISO_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

			auto filterZ = samplerWords->WORD0.get_Z_FILTER();
			// todo: z-filter for texture array samplers is customizable for GPU7 but OpenGL/Vulkan doesn't expose this functionality?

			static const VkSamplerAddressMode s_vkClampTable[] = {
				VK_SAMPLER_ADDRESS_MODE_REPEAT, // WRAP
				VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, // MIRROR
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // CLAMP_LAST_TEXEL
				VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE, // MIRROR_ONCE_LAST_TEXEL
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // unsupported HALF_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, // unsupported MIRROR_ONCE_HALF_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, // CLAMP_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER // MIRROR_ONCE_BORDER
			};

			auto clampX = samplerWords->WORD0.get_CLAMP_X();
			auto clampY = samplerWords->WORD0.get_CLAMP_Y();
			auto clampZ = samplerWords->WORD0.get_CLAMP_Z();

			samplerInfo.addressModeU = s_vkClampTable[(size_t)clampX];
			samplerInfo.addressModeV = s_vkClampTable[(size_t)clampY];
			samplerInfo.addressModeW = s_vkClampTable[(size_t)clampZ];

			auto maxAniso = samplerWords->WORD0.get_MAX_ANISO_RATIO();

			if (baseTexture->overwriteInfo.anisotropicLevel >= 0)
				maxAniso = baseTexture->overwriteInfo.anisotropicLevel;

			if (maxAniso > 0)
			{
				samplerInfo.anisotropyEnable = VK_TRUE;
				samplerInfo.maxAnisotropy = (float)(1 << maxAniso);
			}
			else
			{
				samplerInfo.anisotropyEnable = VK_FALSE;
				samplerInfo.maxAnisotropy = 1.0f;
			}

			samplerInfo.mipLodBias = (float)iLodBias / 64.0f;

			// Adreno can hang/device-lost when implicit-LOD sampling selects a mip level beyond the view's mip range.
			// Clamp the sampler's maxLod to the number of mips actually present in the view.
			if (textureView->numMip > 0)
				samplerInfo.maxLod = std::min(samplerInfo.maxLod, (float)(textureView->numMip - 1));

			// depth compare
			uint8 depthCompareMode = shader->textureUsesDepthCompare[relative_textureUnit] ? 1 : 0;
			static const VkCompareOp s_vkCompareOps[]
			{
				VK_COMPARE_OP_NEVER,
				VK_COMPARE_OP_LESS,
				VK_COMPARE_OP_EQUAL,
				VK_COMPARE_OP_LESS_OR_EQUAL,
				VK_COMPARE_OP_GREATER,
				VK_COMPARE_OP_NOT_EQUAL,
				VK_COMPARE_OP_GREATER_OR_EQUAL,
				VK_COMPARE_OP_ALWAYS,
			};
			if (depthCompareMode == 1)
			{
				samplerInfo.compareEnable = VK_TRUE;
				samplerInfo.compareOp = s_vkCompareOps[(size_t)samplerWords->WORD0.get_DEPTH_COMPARE_FUNCTION()];
			}
			else
			{
				samplerInfo.compareEnable = VK_FALSE;
			}

			// border
			auto borderType = samplerWords->WORD0.get_BORDER_COLOR_TYPE();

			if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::TRANSPARENT_BLACK)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
			else if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::OPAQUE_BLACK)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
			else if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::OPAQUE_WHITE)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
			else
			{
				if (this->m_featureControl.deviceExtensions.custom_border_color_without_format)
				{
					samplerCustomBorderColor.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
					samplerCustomBorderColor.format = VK_FORMAT_UNDEFINED;

					_LatteRegisterSetSamplerBorderColor* borderColorReg;
					if (shader->shaderType == LatteConst::ShaderType::Vertex)
						borderColorReg = LatteGPUState.contextNew.TD_VS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					else if (shader->shaderType == LatteConst::ShaderType::Pixel)
						borderColorReg = LatteGPUState.contextNew.TD_PS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					else // geometry
						borderColorReg = LatteGPUState.contextNew.TD_GS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					samplerCustomBorderColor.customBorderColor.float32[0] = borderColorReg->red.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[1] = borderColorReg->green.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[2] = borderColorReg->blue.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[3] = borderColorReg->alpha.get_channelValue();

					samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
					samplerInfo.pNext = &samplerCustomBorderColor;
				}
				else
				{
					// default to transparent black if custom border color is not supported
					samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
				}
			}
		}

		// Compatibility fallback for formats which cannot be sampled with linear filtering.
		// Some Adreno drivers additionally hang when RGBA32F is sampled with linear filtering even though
		// the format advertises support, so force nearest filtering for that format on Adreno.
		{
			const VkFormat sampleFormat = textureView->GetFormat();
			static std::array<int8_t, 256> s_formatLinearSupport{};
			int8_t& support = s_formatLinearSupport[(uint32)sampleFormat & 0xFF];
			if (support == 0)
			{
				VkFormatProperties formatProperties{};
				vkGetPhysicalDeviceFormatProperties(m_physicalDevice, sampleFormat, &formatProperties);
				support = (formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? 1 : -1;
			}
			if (support == -1 || (ActiveSettings::IsAdrenoVulkan() && sampleFormat == VK_FORMAT_R32G32B32A32_SFLOAT))
			{
				samplerInfo.minFilter = VK_FILTER_NEAREST;
				samplerInfo.magFilter = VK_FILTER_NEAREST;
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.anisotropyEnable = VK_FALSE;
			}
		}
		VKRObjectSampler* samplerObj = VKRObjectSampler::GetOrCreateSampler(&samplerInfo);
		vkObjDS->addRef(samplerObj);
		info.sampler = samplerObj->GetSampler();
		textureArray.emplace_back(info);
	}

	if (textureCount > 0)
	{
		for (sint32 i = 0; i < textureCount; i++)
		{
			VkWriteDescriptorSet write_descriptor{};
			write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			write_descriptor.dstSet = result;
			write_descriptor.dstBinding = shader->resourceMapping.getTextureBaseBindingPoint() + i;
			write_descriptor.dstArrayElement = 0;
			write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			write_descriptor.descriptorCount = 1;
			write_descriptor.pImageInfo = textureArray.data() + i;
			descriptorWrites.emplace_back(write_descriptor);
			performanceMonitor.vk.numDescriptorSamplerTextures.increment();
			dsInfo->statsNumSamplerTextures++;
		}
	}

	// descriptor for uniform vars (as buffer)

	VkDescriptorBufferInfo uniformVarsBufferInfo{};

	if (shader->resourceMapping.uniformVarsBufferBindingPoint >= 0)
	{
		uniformVarsBufferInfo.buffer = m_uniformVarBuffer;
		uniformVarsBufferInfo.offset = 0; // fixed offset is always zero since we only use dynamic offsets
		uniformVarsBufferInfo.range = shader->uniform.uniformRangeSize;

		VkWriteDescriptorSet write_descriptor{};
		write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write_descriptor.dstSet = result;
		write_descriptor.dstBinding = shader->resourceMapping.uniformVarsBufferBindingPoint;
		write_descriptor.dstArrayElement = 0;
		write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		write_descriptor.descriptorCount = 1;
		write_descriptor.pBufferInfo = &uniformVarsBufferInfo;
		descriptorWrites.emplace_back(write_descriptor);
		performanceMonitor.vk.numDescriptorDynUniformBuffers.increment();
		dsInfo->statsNumDynUniformBuffers++;
	}

	// descriptor for uniform buffers

	VkDescriptorBufferInfo uniformBufferInfo{};
	uniformBufferInfo.buffer = m_useHostMemoryForCache ? m_importedMem : m_bufferCache;
	uniformBufferInfo.offset = 0; // fixed offset is always zero since we only use dynamic offsets

	if (m_vendor == GfxVendor::AMD)
	{
		// on AMD we enable robust buffer access and map the remaining range of the buffer
		uniformBufferInfo.range = VK_WHOLE_SIZE;
	}
	else
	{
		// on other vendors (which may not allow large range values) we disable robust buffer access and use a fixed size
		// update: starting with their Vulkan 1.2 drivers Nvidia now also prevents out-of-bounds access. Unlike on AMD, we can't use VK_WHOLE_SIZE due to 64KB size limit of uniforms
		// as a workaround we set the size to the allowed maximum. A proper solution would be to use SSBOs for large uniforms / uniforms with unknown size?
		uniformBufferInfo.range = 1024 * 16 * 4; // XCX
	}

	for (sint32 i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
	{
		if (shader->resourceMapping.uniformBuffersBindingPoint[i] >= 0)
		{
			VkWriteDescriptorSet write_descriptor{};
			write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			write_descriptor.dstSet = result;
			write_descriptor.dstBinding = shader->resourceMapping.uniformBuffersBindingPoint[i];
			write_descriptor.dstArrayElement = 0;
			write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			write_descriptor.descriptorCount = 1;
			write_descriptor.pBufferInfo = &uniformBufferInfo;
			descriptorWrites.emplace_back(write_descriptor);
			performanceMonitor.vk.numDescriptorDynUniformBuffers.increment();
			dsInfo->statsNumDynUniformBuffers++;
		}
	}


	VkDescriptorBufferInfo tfStorageBufferInfo{};

	if (shader->resourceMapping.tfStorageBindingPoint >= 0)
	{
		tfStorageBufferInfo.buffer = m_xfbRingBuffer;
		tfStorageBufferInfo.offset = 0; // offset is calculated in shader
		tfStorageBufferInfo.range = VK_WHOLE_SIZE;

		VkWriteDescriptorSet write_descriptor{};
		write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write_descriptor.dstSet = result;
		write_descriptor.dstBinding = shader->resourceMapping.tfStorageBindingPoint;
		write_descriptor.dstArrayElement = 0;
		write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		write_descriptor.descriptorCount = 1;
		write_descriptor.pBufferInfo = &tfStorageBufferInfo;
		descriptorWrites.emplace_back(write_descriptor);
		performanceMonitor.vk.numDescriptorStorageBuffers.increment();
		dsInfo->statsNumStorageBuffers++;
	}

	if (!descriptorWrites.empty())
		vkUpdateDescriptorSets(m_logicalDevice, (uint32)descriptorWrites.size(), descriptorWrites.data(), 0, nullptr);

	ds_cache[stateHash] = dsInfo;

	return dsInfo;
}

void VulkanRenderer::SurfaceSync(Latte::E_COHER_CNTL coher, MPTR address, uint32 size)
{
	if (static_cast<uint32>(coher & Latte::E_COHER_CNTL::CB_ALL_DEST_BASE_ENA) != 0)
		m_state.colorBufferSyncPending = true;
}

void VulkanRenderer::sync_inputTexturesChanged(bool withinFeedbackLoopRenderPass)
{
	bool writeFlushRequired = withinFeedbackLoopRenderPass; // feedback loop still requires us to emit a barrier

	if (m_state.activeVertexDS)
	{
		for (auto& tex : m_state.activeVertexDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (tex->m_vkFlushIndex_write == m_state.currentFlushIndex)
				writeFlushRequired = true;
		}
	}
	if (m_state.activeGeometryDS)
	{
		for (auto& tex : m_state.activeGeometryDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (tex->m_vkFlushIndex_write == m_state.currentFlushIndex)
				writeFlushRequired = true;
		}
	}
	if (m_state.activePixelDS)
	{
		for (auto& tex : m_state.activePixelDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (tex->m_vkFlushIndex_write == m_state.currentFlushIndex)
				writeFlushRequired = true;
		}
	}
	// barrier here
	if (writeFlushRequired)
	{
		// Continued draws with unchanged descriptors in the same renderpass only introduce feedback hazards.
		// Relax color feedback without a guest sync, but keep the read indices above updated for later passes.
		if (withinFeedbackLoopRenderPass && !m_state.descriptorSetsChanged && !m_state.colorBufferSyncPending
			&& m_state.m_curRenderpassSelfDependencyInfo.GetAspectMask() == VK_IMAGE_ASPECT_COLOR_BIT)
			return;

		VkMemoryBarrier memoryBarrier{};
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.srcAccessMask = 0;
		memoryBarrier.dstAccessMask = 0;

		VkPipelineStageFlags srcStage = 0;
		VkPipelineStageFlags dstStage = 0;

		// src
		srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		if (withinFeedbackLoopRenderPass)
		{
			// this renderpass has a pixel self dependency. Feedback loop extension allows barriers during renderpass, but they must be BY_REGION
			dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

			dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
		}
		else
		{
			// dst
			dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

			dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
		}

		VkDependencyFlags dependencyFlags = withinFeedbackLoopRenderPass ? VK_DEPENDENCY_BY_REGION_BIT : 0;
		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, dependencyFlags, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

		performanceMonitor.vk.numDrawBarriersPerFrame.increment();

		m_state.currentFlushIndex++;
	}
}

void VulkanRenderer::sync_RenderPassLoadTextures(CachedFBOVk* fboVk)
{
	bool readFlushRequired = false;
	// always called after draw_inputTexturesChanged()
	for (auto& tex : fboVk->GetTextures())
	{
		LatteTextureVk* texVk = (LatteTextureVk*)tex;
		// write-before-write
		if (texVk->m_vkFlushIndex_write == m_state.currentFlushIndex)
			readFlushRequired = true;


		texVk->m_vkFlushIndex_write = m_state.currentFlushIndex;
		// todo - also check for write-before-write ?
		if (texVk->m_vkFlushIndex_read == m_state.currentFlushIndex)
			readFlushRequired = true;
	}
	// barrier here
	if (readFlushRequired)
	{
		VkMemoryBarrier memoryBarrier{};
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.srcAccessMask = 0;
		memoryBarrier.dstAccessMask = 0;

		VkPipelineStageFlags srcStage = 0;
		VkPipelineStageFlags dstStage = 0;

		// src
		srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		// dst
		dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

		dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

		performanceMonitor.vk.numDrawBarriersPerFrame.increment();

		m_state.currentFlushIndex++;
	}
}

void VulkanRenderer::sync_RenderPassStoreTextures(CachedFBOVk* fboVk)
{
	uint32 flushIndex = m_state.currentFlushIndex;
	for (auto& tex : fboVk->GetTextures())
	{
		LatteTextureVk* texVk = (LatteTextureVk*)tex;
		texVk->m_vkFlushIndex_write = flushIndex;
	}
}

void VulkanRenderer::draw_prepareDescriptorSets(PipelineInfo* pipeline_info, VkDescriptorSetInfo*& vertexDS, VkDescriptorSetInfo*& pixelDS, VkDescriptorSetInfo*& geometryDS)
{
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();

	auto prepareShaderDescriptors = [this, &pipeline_info](LatteDecompilerShader* shader) -> VkDescriptorSetInfo* {
		if (!shader)
			return nullptr;
		auto descriptorSetInfo = draw_getOrCreateDescriptorSet(pipeline_info, shader);
		descriptorSetInfo->m_vkObjDescriptorSet->flagForCurrentCommandBuffer();
		return descriptorSetInfo;
	};

	vertexDS = prepareShaderDescriptors(vertexShader);
	pixelDS = prepareShaderDescriptors(pixelShader);
	geometryDS = prepareShaderDescriptors(geometryShader);
}

void VulkanRenderer::draw_updateVkBlendConstants()
{
	uint32* blendColorConstant = LatteGPUState.contextRegister + Latte::REGADDR::CB_BLEND_RED;
	vkCmdSetBlendConstants(m_state.currentCommandBuffer, (const float*)blendColorConstant);
}

void VulkanRenderer::draw_updateDepthBias(bool forceUpdate)
{
	uint32 frontScaleU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_SCALE.getRawValue();
	uint32 frontOffsetU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_OFFSET.getRawValue();
	uint32 offsetClampU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_CLAMP.getRawValue();

	if (forceUpdate == false &&
		m_state.prevPolygonFrontScaleU32 == frontScaleU32 &&
		m_state.prevPolygonFrontOffsetU32 == frontOffsetU32 &&
		m_state.prevPolygonFrontClampU32 == offsetClampU32)
		return;

	m_state.prevPolygonFrontScaleU32 = frontScaleU32;
	m_state.prevPolygonFrontOffsetU32 = frontOffsetU32;
	m_state.prevPolygonFrontClampU32 = offsetClampU32;

	float frontScale = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_SCALE.get_SCALE();
	float frontOffset = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_OFFSET.get_OFFSET();
	float offsetClamp = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_CLAMP.get_CLAMP();

	frontScale /= 16.0f;

	vkCmdSetDepthBias(m_state.currentCommandBuffer, frontOffset, offsetClamp, frontScale);
}

bool s_syncOnNextDraw = false;

void VulkanRenderer::draw_setRenderPass()
{
	CachedFBOVk* fboVk = m_state.activeFBO;
	// note - vertex/geometry self dependency needs renderpass split

	auto& currentSelfDependencyInfo = m_state.m_curRenderpassSelfDependencyInfo;
	if (m_state.descriptorSetsChanged || m_state.activeRenderpassFBO != fboVk)
	{
		currentSelfDependencyInfo = fboVk->CheckForSelfDependency(m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS);
	}

	auto vkObjRenderPass = fboVk->GetRenderPassObj();
	auto vkObjFramebuffer = fboVk->GetFramebufferObj();

	bool feedbackLoopHandlesSelfDependency = UseAttachmentFeedbackLoop() && currentSelfDependencyInfo.HasSelfDependency() && !currentSelfDependencyInfo.HasVertexOrGeometrySelfDependency();
	bool selfDependencyNeedsPassSplit = currentSelfDependencyInfo.HasSelfDependency() && !feedbackLoopHandlesSelfDependency;
	bool overridePassReuse = selfDependencyNeedsPassSplit && (GetConfig().vk_accurate_barriers || m_state.activePipelineInfo->neverSkipAccurateBarrier);

	if (!overridePassReuse && m_state.activeRenderpassFBO == fboVk)
	{
		if (m_state.descriptorSetsChanged || feedbackLoopHandlesSelfDependency)
			sync_inputTexturesChanged(feedbackLoopHandlesSelfDependency);
		if (UseAttachmentFeedbackLoop() && currentSelfDependencyInfo.GetAspectMask() != m_state.feedbackLoopImageAspect)
		{
			m_state.feedbackLoopImageAspect = currentSelfDependencyInfo.GetAspectMask();
			vkCmdSetAttachmentFeedbackLoopEnableEXT(m_state.currentCommandBuffer, currentSelfDependencyInfo.GetAspectMask());
		}
		return;
	}
	draw_endRenderPass();
	if (m_state.descriptorSetsChanged)
		sync_inputTexturesChanged();

	sync_RenderPassLoadTextures(fboVk);

	if (m_featureControl.deviceExtensions.dynamic_rendering)
	{
		vkCmdBeginRenderingKHR(m_state.currentCommandBuffer, fboVk->GetRenderingInfo());
	}
	else
	{
		VkRenderPass renderPass = vkObjRenderPass->m_renderPass;
		VkFramebuffer framebuffer = vkObjFramebuffer->m_frameBuffer;
		VkExtent2D extend = fboVk->GetExtend();

		VkRenderPassBeginInfo renderPassInfo{};
		renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		renderPassInfo.renderPass = renderPass;
		renderPassInfo.framebuffer = framebuffer;
		renderPassInfo.renderArea.offset = { 0, 0 };
		renderPassInfo.renderArea.extent = extend;
		renderPassInfo.clearValueCount = 0;
		vkCmdBeginRenderPass(m_state.currentCommandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);
	}

	m_state.activeRenderpassFBO = fboVk;
	// WellYou fix: vkCmdClearDepthStencilImage issued between renderpasses is not reliably
	// observed by the next renderpass on Adreno 650 (tiled depth). If the depth texture that
	// was just bound has a pending GX2 clear, re-issue it as an in-pass attachment clear,
	// which every driver orders strictly before the draws of this pass.
	{
		LatteTextureView* pendingDepthView = LatteMRT::GetDepthAttachment();
		if (pendingDepthView)
		{
			float pendingDepthValue = 0.0f;
			uint32 pendingStencilValue = 0;
			if (texture_takePendingDepthClear(pendingDepthView->baseTexture, pendingDepthValue, pendingStencilValue))
			{
				VkClearAttachment clearAttachment{};
				clearAttachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
				if (pendingDepthView->baseTexture->hasStencil)
					clearAttachment.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
				clearAttachment.clearValue.depthStencil.depth = pendingDepthValue;
				clearAttachment.clearValue.depthStencil.stencil = pendingStencilValue;
				vkCmdClearAttachments(m_state.currentCommandBuffer, 1, &clearAttachment, 0, nullptr);
				static std::atomic<uint32> s_inPassDepthClearCount{0};
				uint32 logIdx = s_inPassDepthClearCount.fetch_add(1);
				if (logIdx < 40 || (logIdx % 500) == 0)
					cemuLog_log(LogType::Force, "VKInPassDepthClear #{}: f={} phys={:08x} depth={:.6g} stencil={}",
						logIdx, LatteGPUState.frameCounter, pendingDepthView->baseTexture->physAddress, (double)pendingDepthValue, pendingStencilValue);
				// OE325: unconditional windowed log (rate limiter hides the compose-frame clears)
				{
					const uint32 fNow = LatteGPUState.frameCounter;
					if (fNow >= 7000 && fNow <= 8200)
						cemuLog_log(LogType::Force, "VKInPassDepthClearW: f={} phys={:08x} depth={:.6g} stencil={}",
							fNow, pendingDepthView->baseTexture->physAddress, (double)pendingDepthValue, pendingStencilValue);
				}
			}
		}
	}
	// OE326: one-shot in-pass magenta clear on the atlas RT (renderpass/attachment/store chain discriminator).
	// If the compose RT dumps show magenta afterwards, the pass chain works and the DRAW is at fault;
	// if they stay black, the renderpass/framebuffer/store chain itself is broken.
	{
		static std::atomic<bool> s_wyMagentaTried{false};
		if (!s_wyMagentaTried.exchange(true))
		{
			LatteTextureView* c0 = LatteMRT::GetColorAttachment(0);
			if (c0 && c0->baseTexture->physAddress == 0x144c2b00)
			{
				VkClearAttachment magenta{};
				magenta.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				magenta.colorAttachment = 0;
				magenta.clearValue.color.float32[0] = 1.0f;
				magenta.clearValue.color.float32[1] = 0.0f;
				magenta.clearValue.color.float32[2] = 1.0f;
				magenta.clearValue.color.float32[3] = 1.0f;
				VkClearRect clearRect{};
				clearRect.rect.offset = { 0, 0 };
				clearRect.rect.extent = { (uint32)c0->baseTexture->width, (uint32)c0->baseTexture->height };
				clearRect.baseArrayLayer = 0;
				clearRect.layerCount = 1;
				vkCmdClearAttachments(m_state.currentCommandBuffer, 1, &magenta, 1, &clearRect);
				cemuLog_log(LogType::Force, "OE326Magenta: in-pass clear recorded on 144c2b00 f={}", LatteGPUState.frameCounter);
			}
			else
			{
				s_wyMagentaTried.store(false); // not the atlas pass - retry on the next pass
			}
		}
	}
	if (UseAttachmentFeedbackLoop() && currentSelfDependencyInfo.GetAspectMask() != m_state.feedbackLoopImageAspect)
	{
		m_state.feedbackLoopImageAspect = currentSelfDependencyInfo.GetAspectMask();
		vkCmdSetAttachmentFeedbackLoopEnableEXT(m_state.currentCommandBuffer, currentSelfDependencyInfo.GetAspectMask());
	}

	vkObjRenderPass->flagForCurrentCommandBuffer();
	vkObjFramebuffer->flagForCurrentCommandBuffer();

	performanceMonitor.vk.numBeginRenderpassPerFrame.increment();
}

void VulkanRenderer::draw_endRenderPass()
{
	if (!m_state.activeRenderpassFBO)
		return;
	if (m_featureControl.deviceExtensions.dynamic_rendering)
		vkCmdEndRenderingKHR(m_state.currentCommandBuffer);
	else
		vkCmdEndRenderPass(m_state.currentCommandBuffer);
	sync_RenderPassStoreTextures(m_state.activeRenderpassFBO);
	m_state.activeRenderpassFBO = nullptr;
}

// Defined in the Common renderer
void LatteDraw_handleSpecialState8_clearAsDepth();

// transfer depth buffer data to color buffer
void VulkanRenderer::draw_handleSpecialState5()
{
	LatteMRT::UpdateCurrentFBO();
	LatteRenderTarget_updateViewport();

	LatteTextureView* colorBuffer = LatteMRT::GetColorAttachment(0);
	LatteTextureView* depthBuffer = LatteMRT::GetDepthAttachment();

	sint32 vpWidth, vpHeight;
	LatteMRT::GetVirtualViewportDimensions(vpWidth, vpHeight);

	surfaceCopy_copySurfaceWithFormatConversion(
		depthBuffer->baseTexture, depthBuffer->firstMip, depthBuffer->firstSlice,
		colorBuffer->baseTexture, colorBuffer->firstMip, colorBuffer->firstSlice,
		vpWidth, vpHeight);
}

void VulkanRenderer::draw_beginSequence()
{
	m_state.drawSequenceSkip = false;

	bool streamoutEnable = LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0;

	// update shader state
	LatteSHRC_UpdateActiveShaders();
	if (LatteGPUState.activeShaderHasError)
	{
		cemuLog_logDebugOnce(LogType::Force, "Skipping drawcalls due to shader error");
		m_state.drawSequenceSkip = true;
		cemu_assert_debug(false);
		return;
	}

	// update render target and texture state
	LatteGPUState.requiresTextureBarrier = false;
	while (true)
	{
		LatteGPUState.repeatTextureInitialization = false;
		if (!LatteMRT::UpdateCurrentFBO())
		{
			debug_printf("Rendertarget invalid\n");
			m_state.drawSequenceSkip = true;
			return; // no render target
		}

		if (!hasValidFramebufferAttached && !streamoutEnable)
		{
			debug_printf("Drawcall with no color buffer or depth buffer attached\n");
			m_state.drawSequenceSkip = true;
			return; // no render target
		}
		LatteTexture_updateTextures();
		if (!LatteGPUState.repeatTextureInitialization)
			break;
	}

	// apply render target
	LatteMRT::ApplyCurrentState();

	// viewport and scissor box
	LatteRenderTarget_updateViewport();
	LatteRenderTarget_updateScissorBox();

	// check for conditions which would turn the drawcalls into no-ops
	bool rasterizerEnable = LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL() == false;

	// GX2SetSpecialState(0, true) enables DX_RASTERIZATION_KILL, but still expects depth writes to happen? -> Research which stages are disabled by DX_RASTERIZATION_KILL exactly
	// for now we use a workaround:
	if (!LatteGPUState.contextNew.PA_CL_VTE_CNTL.get_VPORT_X_OFFSET_ENA())
		rasterizerEnable = true;

	if (rasterizerEnable == false && streamoutEnable == false)
		m_state.drawSequenceSkip = true;
}

// ---- WellYou diagnostic: read-only draw-state logger -----------------------------------------------
// Everything in this section only *reads* GX2 registers, emulated memory and already-bound
// renderer objects, then writes to the log. It never modifies pipeline state, bindings, caches,
// command buffers, GPU synchronization or any game-visible behaviour.
static bool DebugPhysReadable(uint32 physAddr, uint32 size)
{
	// Wii U physical map: MEM1 0x00000000+0x02000000, MEM2 0x10000000+0x40000000,
	// FGBUCKET/TILINGAPERTURE 0xE0000000+0x0A000000, MEM1 aperture 0xF4000000+0x02000000
	auto inRange = [](uint32 a, uint32 base, uint32 len) -> bool { return a >= base && (a - base) < len; };
	const uint32 end = physAddr + size;
	if (end < physAddr)
		return false;
	if (inRange(physAddr, 0x00000000, 0x02000000) && inRange(end, 0x00000000, 0x02000000)) return true;
	if (inRange(physAddr, 0x10000000, 0x40000000) && inRange(end, 0x10000000, 0x40000000)) return true;
	if (inRange(physAddr, 0xE0000000, 0x0A000000) && inRange(end, 0xE0000000, 0x0A000000)) return true;
	if (inRange(physAddr, 0xF4000000, 0x02000000) && inRange(end, 0xF4000000, 0x02000000)) return true;
	return false;
}

static float DebugBitsToFloat(uint32 x)
{
	float f;
	memcpy(&f, &x, 4);
	return f;
}

static float DebugHalfToFloat(uint16 h)
{
	const uint32 sign = ((uint32)(h >> 15)) << 31;
	uint32 exp = (h >> 10) & 0x1F;
	uint32 man = h & 0x3FF;
	uint32 out;
	if (exp == 0)
	{
		if (man == 0)
			out = sign;
		else
		{
			exp = 127 - 15 + 1;
			while ((man & 0x400) == 0)
			{
				man <<= 1;
				exp--;
			}
			man &= 0x3FF;
			out = sign | (exp << 23) | (man << 13);
		}
	}
	else if (exp == 31)
		out = sign | 0x7F800000 | (man << 13);
	else
		out = sign | ((exp - 15 + 127) << 23) | (man << 13);
	return DebugBitsToFloat(out);
}

static std::string DebugDecodeAttr(const uint8* p, const LatteParsedFetchShaderAttribute* a)
{
	const uint32 fmt = (uint32)a->format;
	const uint32 endian = (uint32)a->endianSwap;
	auto rd32 = [&](uint32 k) -> uint32 { uint32 x; memcpy(&x, p + k * 4, 4); return endian == 2 ? _swapEndianU32(x) : x; };
	auto rd16 = [&](uint32 k) -> uint16 { uint16 x; memcpy(&x, p + k * 2, 2); return (endian == 1 || endian == 2) ? _swapEndianU16(x) : x; };
	char buf[192];
	std::string s;
	switch (fmt)
	{
	case 0x0E: // 32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g)", DebugBitsToFloat(rd32(0)));
		s = buf;
		break;
	case 0x1E: // 32_32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g,%.4g)", DebugBitsToFloat(rd32(0)), DebugBitsToFloat(rd32(1)));
		s = buf;
		break;
	case 0x30: // 32_32_32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g,%.4g,%.4g)", DebugBitsToFloat(rd32(0)), DebugBitsToFloat(rd32(1)), DebugBitsToFloat(rd32(2)));
		s = buf;
		break;
	case 0x23: // 32_32_32_32_FLOAT
		snprintf(buf, sizeof(buf), "f(%.4g,%.4g,%.4g,%.4g)", DebugBitsToFloat(rd32(0)), DebugBitsToFloat(rd32(1)), DebugBitsToFloat(rd32(2)), DebugBitsToFloat(rd32(3)));
		s = buf;
		break;
	case 0x1A: // 8_8_8_8
	{
		const uint8* b = p;
		if (a->nfa == 0 && a->isSigned)
			snprintf(buf, sizeof(buf), "sn8(%d,%d,%d,%d)->(%.3f,%.3f,%.3f,%.3f)", (sint8)b[0], (sint8)b[1], (sint8)b[2], (sint8)b[3], (sint8)b[0] / 127.0f, (sint8)b[1] / 127.0f, (sint8)b[2] / 127.0f, (sint8)b[3] / 127.0f);
		else if (a->nfa == 0)
			snprintf(buf, sizeof(buf), "un8(%u,%u,%u,%u)->(%.3f,%.3f,%.3f,%.3f)", b[0], b[1], b[2], b[3], b[0] / 255.0f, b[1] / 255.0f, b[2] / 255.0f, b[3] / 255.0f);
		else
			snprintf(buf, sizeof(buf), "%s8(%u,%u,%u,%u)", a->isSigned ? "s" : "u", b[0], b[1], b[2], b[3]);
		s = buf;
		break;
	}
	case 0x19: // 2_10_10_10
	{
		const uint32 x = rd32(0);
		snprintf(buf, sizeof(buf), "2_10_10_10 raw=%08x -> (%u,%u,%u,%u) / (%.3f,%.3f,%.3f,%.3f)", x, x & 0x3FF, (x >> 10) & 0x3FF, (x >> 20) & 0x3FF, (x >> 30) & 0x3FF,
			(x & 0x3FF) / 1023.0f, ((x >> 10) & 0x3FF) / 1023.0f, ((x >> 20) & 0x3FF) / 1023.0f, ((x >> 30) & 0x3FF) / 3.0f);
		s = buf;
		break;
	}
	case 0x1F: // 16_16_16_16
		snprintf(buf, sizeof(buf), "un16(%u,%u,%u,%u)->(%.4f,%.4f,%.4f,%.4f)", rd16(0), rd16(1), rd16(2), rd16(3), rd16(0) / 65535.0f, rd16(1) / 65535.0f, rd16(2) / 65535.0f, rd16(3) / 65535.0f);
		s = buf;
		break;
	case 0x20: // 16_16_16_16_FLOAT
		snprintf(buf, sizeof(buf), "hf(%.4g,%.4g,%.4g,%.4g)", DebugHalfToFloat(rd16(0)), DebugHalfToFloat(rd16(1)), DebugHalfToFloat(rd16(2)), DebugHalfToFloat(rd16(3)));
		s = buf;
		break;
	default:
		snprintf(buf, sizeof(buf), "raw(%08x %08x %08x %08x)", rd32(0), rd32(1), rd32(2), rd32(3));
		s = buf;
		break;
	}
	return s;
}

static std::string DebugFloats(const float* f, uint32 n)
{
	std::string s;
	char buf[48];
	for (uint32 i = 0; i < n; i++)
	{
		uint32 bits;
		memcpy(&bits, f + i, 4);
		snprintf(buf, sizeof(buf), "%s%.4g@%08x", i ? " " : "", (double)f[i], bits);
		s += buf;
	}
	return s;
}

static std::string DebugDescribeView(LatteTextureView* v)
{
	if (!v)
		return "none";
	LatteTexture* t = v->baseTexture;
	char buf[160];
	snprintf(buf, sizeof(buf), "%08x %dx%dx%d fmt=%04x dim=%d mip=%d/%d slice=%d/%d depth=%d gpuUpd=%d updFrame=%u",
		t->physAddress, t->width, t->height, t->depth, (uint32)t->format, (uint32)t->dim,
		v->firstMip, v->numMip, v->firstSlice, v->numSlice, t->isDepth ? 1 : 0, t->isUpdatedOnGPU ? 1 : 0, t->lastDataUpdateFrameCounter);
	return buf;
}

// OE326: stash of the live index allocation of the draw currently being processed
// (filled in draw_execute_first, consumed by the GPU-side dump probe in debug_logDrawState)
static VkBuffer s_wyIdxVkBuffer = VK_NULL_HANDLE;
static uint32 s_wyIdxOffset = 0;
static uint32 s_wyIdxSize = 0;

void VulkanRenderer::debug_logDrawState(PipelineInfo* pipeline_info, uint32 count, uint32 instanceCount, uint32 baseVertex, uint32 baseInstance, LattePrimitiveMode primitiveMode, MPTR indexDataMPTR, LatteIndexType indexType)
{
	LatteTextureView* rt0 = LatteMRT::GetColorAttachment(0);
	LatteTextureView* depthView = LatteMRT::GetDepthAttachment();
	const uint32 rt0Phys = rt0 ? rt0->baseTexture->physAddress : 0;
	const uint64 psHash = pipeline_info->pixelShader ? pipeline_info->pixelShader->baseHash : 0;
	const uint64 vsHash = pipeline_info->vertexShader ? pipeline_info->vertexShader->baseHash : 0;
	const uint32 frame = LatteGPUState.frameCounter;

	// Gating: Isaac room render target (1974EB00) and TV target (F4000800). Log the first three
	// frames after the room shader (5badd) is first seen on the room target, then every 90th
	// frame; additionally log the three room-related pixel shaders wherever they are drawn
	// during those first frames. Rate limited per frame to keep the log readable.
	static std::atomic<uint32> s_roomEntryFrame{0xFFFFFFFF};
	static std::atomic<bool> s_roomSeen{false};
	static std::atomic<uint32> s_loggedFrame{0xFFFFFFFF};
	static std::atomic<uint32> s_loggedInFrame{0};
	if (rt0Phys == 0x1974EB00 && psHash == 0x5badd66a69a7aa72ULL && !s_roomSeen.exchange(true))
		s_roomEntryFrame.store(frame);
	const uint32 sinceEntry = s_roomSeen.load() ? (frame - s_roomEntryFrame.load()) : 0xFFFFFFFFu;
	const bool isRoomOrTV = (rt0Phys == 0x1974EB00 || rt0Phys == 0xF4000800);
	// WellYou: draws into the Isaac atlas surfaces are always logged (compose sessions are short)
	const bool isAtlasRT = (rt0Phys == 0x144c2b00 || rt0Phys == 0x1a24dc00 || rt0Phys == 0x13de4600 || rt0Phys == 0x19f4db00 || rt0Phys == 0x146c2c00);
	const bool psInteresting = (psHash == 0x5badd66a69a7aa72ULL || psHash == 0x035d46aa14a37ab0ULL || psHash == 0x448e2fc307f6841fULL);
	const bool doLog = (((isRoomOrTV || psInteresting || isAtlasRT) && sinceEntry < 3) || (frame % 90) == 0 || isAtlasRT);
	if (!doLog)
		return;
	uint32 loggedFrame = s_loggedFrame.load();
	if (loggedFrame != frame && s_loggedFrame.compare_exchange_strong(loggedFrame, frame))
		s_loggedInFrame.store(0);
	if (s_loggedInFrame.fetch_add(1) >= 400)
		return;

	const auto& lcr = LatteGPUState.contextNew;
	const uint32 drawId = s_currentDrawIndex.load();
	char tag[48];
	snprintf(tag, sizeof(tag), "DS#%u f=%u", drawId, frame);
	const bool halfZ = lcr.PA_CL_CLIP_CNTL.get_DX_CLIP_SPACE_DEF() != 0;

	// render targets, shaders, draw parameters
	const VkExtent2D fboExt = m_state.activeFBO ? m_state.activeFBO->GetExtend() : VkExtent2D{0, 0};
	const uint32 depthLastClear = depthView ? debug_lookupDepthClearFrame(depthView->baseTexture->physAddress) : 0xFFFFFFFF;
	cemuLog_log(LogType::Force, "{} rt0=[{}] depth=[{}] depthLastClear={} fbo={}x{} vs={:016x} ps={:016x} gs={:016x} count={} inst={} prim={} idxType={} idxMPTR={:08x} baseV={} baseI={}",
		tag, DebugDescribeView(rt0), DebugDescribeView(depthView), depthLastClear, fboExt.width, fboExt.height, vsHash, psHash,
		pipeline_info->geometryShader ? pipeline_info->geometryShader->baseHash : 0,
		count, instanceCount, (uint32)primitiveMode, (uint32)indexType, indexDataMPTR, baseVertex, baseInstance);
	// WellYou diagnostic: one-shot GPU-content dumps for the room-blit investigation.
	// Dumps the failing room blit's bound atlases (GPU content) on room draws, and the
	// room render target on the composite draw that samples it.
	if (frame > 6800 && pipeline_info->pixelShader)
	{
		static std::atomic<bool> s_dumpedBgAtlas{false};
		static std::atomic<bool> s_dumpedAtlas144{false};
		static std::atomic<bool> s_dumpedRoomRT{false};
		static std::atomic<bool> s_dumpedWallAtlas{false};
		static std::atomic<bool> s_dumpedFloorAtlas{false};
		LatteTextureView* tex0View = nullptr;
		for (sint32 unit = 0; unit < LATTE_NUM_MAX_TEX_UNITS; unit++)
		{
			if (!pipeline_info->pixelShader->textureUnitMask2[unit])
				continue;
			tex0View = m_state.boundTexture[LATTE_CEMU_PS_TEX_UNIT_BASE + unit];
			break;
		}
		if (tex0View && rt0Phys == 0x1974EB00 && psHash == 0x5badd66a69a7aa72ULL)
		{
			const uint32 texPhys = tex0View->baseTexture->physAddress;
			if (texPhys == 0x1a24dc00 && !s_dumpedBgAtlas.exchange(true))
				debug_dumpTextureRGBA(tex0View, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_dump_1a24dc00.rgba");
			else if (texPhys == 0x144c2b00 && !s_dumpedAtlas144.exchange(true))
				debug_dumpTextureRGBA(tex0View, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_dump_144c2b00.rgba");
			else if (texPhys == 0x13de4600 && !s_dumpedWallAtlas.exchange(true))
				debug_dumpTextureRGBA(tex0View, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_dump_13de4600.rgba");
			else if (texPhys == 0x1a44dd00 && !s_dumpedFloorAtlas.exchange(true))
				debug_dumpTextureRGBA(tex0View, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_dump_1a44dd00.rgba");
		}
		else if (tex0View && rt0Phys == 0x1984EC00 && tex0View->baseTexture->physAddress == 0x1974eb00 && !s_dumpedRoomRT.exchange(true))
		{
			// only in the room era, shortly after the room entry so the title screen cannot consume the one-shot
			const uint32 roomEntryFrame = s_roomSeen.load() ? s_roomEntryFrame.load() : 0xFFFFFFFFu;
			if (roomEntryFrame != 0xFFFFFFFFu && frame > roomEntryFrame + 30)
				debug_dumpTextureRGBA(tex0View, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_dump_room_1974eb00.rgba");
			else
				s_dumpedRoomRT.store(false);
		}
		// WellYou: do the 5badd draws actually produce content in the pad-scan / TV passes?
		else if (rt0 && psHash == 0x5badd66a69a7aa72ULL)
		{
			static std::atomic<bool> s_dumpedPadScan{false};
			static std::atomic<bool> s_dumpedTV{false};
			const uint32 roomEntryFrame = s_roomSeen.load() ? s_roomEntryFrame.load() : 0xFFFFFFFFu;
			if (roomEntryFrame != 0xFFFFFFFFu && frame > roomEntryFrame + 30)
			{
				if (rt0Phys == 0xF4FF1800 && !s_dumpedPadScan.exchange(true))
					debug_dumpTextureRGBA(rt0, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_dump_padscan_f4ff1800.rgba");
				else if (rt0Phys == 0xF4000800 && !s_dumpedTV.exchange(true))
					debug_dumpTextureRGBA(rt0, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_dump_tv_f4000800.rgba");
			}
		}
	}
	// WellYou: per-draw truth for the atlas compose passes (floor+wall tiles)
	if (psHash == 0x5badd66a69a7aa72ULL && (rt0Phys == 0x144c2b00 || rt0Phys == 0x146c2c00) && pipeline_info->pixelShader)
	{
		static std::atomic<uint64> s_compLastDraw{0};
		static std::atomic<uint32> s_compLogCount{0};
		static std::atomic<bool> s_compSrcDumped146{false};
		static std::atomic<bool> s_compSrcDumped144{false};
		const uint64 dc = LatteGPUState.drawCallCounter;
		if (s_compLastDraw.load() != dc && s_compLogCount.load() < 60)
		{
			s_compLastDraw.store(dc);
			s_compLogCount.fetch_add(1);
			std::string texList;
			char tbuf[256];
			for (sint32 unit = 0; unit < LATTE_NUM_MAX_TEX_UNITS; unit++)
			{
				if (!pipeline_info->pixelShader->textureUnitMask2[unit])
					continue;
				LatteTextureView* v = m_state.boundTexture[LATTE_CEMU_PS_TEX_UNIT_BASE + unit];
				if (!v) { snprintf(tbuf, sizeof(tbuf), " u%d=null;", unit); texList += tbuf; continue; }
				snprintf(tbuf, sizeof(tbuf), " u%d=[%08x %dx%d obj=%p gpu=%d reloads=%d]", unit,
					v->baseTexture->physAddress, v->baseTexture->width, v->baseTexture->height, (void*)v->baseTexture,
					v->baseTexture->isUpdatedOnGPU ? 1 : 0,
					v->baseTexture->reloadCount);
				texList += tbuf;
				// one-shot: dump the sources the wall-atlas compose samples
				if (rt0Phys == 0x146c2c00 && !s_compSrcDumped146.exchange(true))
				{
					char p[160];
					snprintf(p, sizeof(p), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_compsrc146_u%d.rgba", unit);
					debug_dumpTextureRGBA(v, p);
				}
				// OE321: same for the 144c2b00 compose (its u0=1a04dc00 was never captured)
				if (rt0Phys == 0x144c2b00 && !s_compSrcDumped144.exchange(true))
				{
					char p2[160];
					snprintf(p2, sizeof(p2), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_compsrc144_u%d.rgba", unit);
					debug_dumpTextureRGBA(v, p2);
				}
			}
			const float vpX = lcr.PA_CL_VPORT_XOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_XSCALE.get_SCALE();
			const float vpW = lcr.PA_CL_VPORT_XSCALE.get_SCALE() * 2.0f;
			const float vpY = lcr.PA_CL_VPORT_YOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_YSCALE.get_SCALE();
			const float vpH = lcr.PA_CL_VPORT_YSCALE.get_SCALE() * 2.0f;
			const uint32 sx = lcr.PA_SC_GENERIC_SCISSOR_TL.get_TL_X();
			const uint32 sy = lcr.PA_SC_GENERIC_SCISSOR_TL.get_TL_Y();
			const uint32 sbrx = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_X();
			const uint32 sbry = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y();
			const VkViewport& vp = m_state.currentViewport;
			const VkRect2D& sc = m_state.currentScissorRect;
			const bool atEnable = lcr.SX_ALPHA_TEST_CONTROL.get_ALPHA_TEST_ENABLE();
			const float atRef = lcr.SX_ALPHA_REF.get_ALPHA_TEST_REF();
			const bool zEnable = lcr.DB_DEPTH_CONTROL.get_Z_ENABLE();
			const bool zWrite = lcr.DB_DEPTH_CONTROL.get_Z_WRITE_ENABLE();
			const uint32 zFunc = static_cast<uint32>(lcr.DB_DEPTH_CONTROL.get_Z_FUNC());
			const uint32 atFunc = static_cast<uint32>(lcr.SX_ALPHA_TEST_CONTROL.get_ALPHA_FUNC());
			const uint32 specialOp = static_cast<uint32>(lcr.CB_COLOR_CONTROL.get_SPECIAL_OP());
			// WellYou: dump first indices (U16_BE view) to expose in-place arena rewrites / stale cache effects
			char idxStr[128] = "";
			if (indexDataMPTR != 0 && count >= 2 && memory_isAddressRangeAccessible(indexDataMPTR, count * 2))
			{
				const uint16be* idxPtr = (const uint16be*)memory_getPointerFromVirtualOffset(indexDataMPTR);
				char* p = idxStr;
				p += snprintf(p, sizeof(idxStr) - 1, " idx=");
				for (uint32 i = 0; i < 8 && i < count; i++)
					p += snprintf(p, 8, "%u,", (uint32)*idxPtr++);
			}
			cemuLog_log(LogType::Force, "WellYouComp rt0={:08x} count={} | gx2vp=({:.2f},{:.2f},{:.2f},{:.2f}) vkvp=({:.1f},{:.1f},{:.1f},{:.1f}) gx2sc=({},{})-({},{}) vks=({},{},{},{}) | at={} func={} ref={:.3f} zEn={} zw={} zf={} sop={}{}{}",
				rt0Phys, count,
				vpX, vpY, vpW, vpH, (double)vp.x, (double)vp.y, (double)vp.width, (double)vp.height,
				sx, sy, sbrx, sbry, sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height,
				atEnable ? 1 : 0, atFunc, (double)atRef, zEnable ? 1 : 0, zWrite ? 1 : 0, zFunc, specialOp, idxStr, texList);
			// OE318 diagnostic: HLE special-state trigger values decide whether this draw is consumed as a
			// depth->color resolve (state 5) or clear-as-depth (state 8) instead of a normal draw.
			{
				const uint32* ss = LatteGPUState.contextNew.GetSpecialStateValues();
				cemuLog_log(LogType::Force, "DS#{} ss=[{} {} {} {} {} {} {} {} {}] skip={}",
					LatteGPUState.drawCallCounter, ss[0], ss[1], ss[2], ss[3], ss[4], ss[5], ss[6], ss[7], ss[8],
					m_state.drawSequenceSkip ? 1 : 0);
			}
			// one-shot: capture RT content right after each distinct compose draw
			{
				static std::atomic<bool> s_compOutA{false}, s_compOutB{false}, s_compOutC{false};
				std::atomic<bool>* flag = (count == 24) ? &s_compOutA : (count == 6 ? &s_compOutB : &s_compOutC);
				if (rt0 && !flag->exchange(true))
				{
					char p[160];
					snprintf(p, sizeof(p), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_compout_%08x_%u.rgba", rt0Phys, count);
					debug_dumpTextureRGBA(rt0, p);
				}
			}
			// one-shot: capture RT content right BEFORE the compose draw (does the upload/sync chain populate it?)
			{
				static std::atomic<bool> s_compPreDumped{false};
				if (rt0 && !s_compPreDumped.exchange(true))
				{
					char p[160];
					snprintf(p, sizeof(p), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_comppre_%08x_%u.rgba", rt0Phys, count);
					debug_dumpTextureRGBA(rt0, p);
				}
			}
			// OE325: one-shot GPU-side DEPTH dumps at the compose draw (depth-rejection discriminator).
			// pre = depth state after the renderpass' in-pass clear, before the compose fragments;
			// post = after the compose renderpass ended - a tile-z pattern proves fragments PASSED depth
			// (then the bug is in color write), a flat buffer proves they were rejected or never rasterized.
			{
				static std::atomic<bool> s_compDepthPre{false}, s_compDepthPost{false};
				std::atomic<bool>* dFlag = (count == 24) ? &s_compDepthPre : &s_compDepthPost;
				if (rt0 && !dFlag->exchange(true))
				{
					LatteTextureView* depthView = LatteMRT::GetDepthAttachment();
					if (depthView)
					{
						char p[160];
						snprintf(p, sizeof(p), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_depth_%s_%08x.rgba",
							(count == 24) ? "pre" : "post", depthView->baseTexture->physAddress);
						debug_dumpDepthRaw(depthView, p);
					}
				}
			}
			// OE326: GPU-side byte truth for the compose draw (one-shot, count==24 only).
			// Dumps what the GPU will actually consume: vertex-cache bytes at the snapshot bind
			// offset, index-buffer bytes, and the uniform-ring floats at the live VS dynamic offset.
			{
				static std::atomic<bool> s_wyGpuTruth{false};
				if (rt0 && count == 24 && !s_wyGpuTruth.exchange(true))
				{
					char p[160];
					const uint32 vsOff = dynamicOffsetInfo.uniformVarBufferOffset[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX];
					// vertex cache bytes around the snapshot serve offset
					if (g_wySnapAddr != 0)
					{
						const uint32 lo = g_wySnapOff >= 0x40 ? g_wySnapOff - 0x40 : 0;
						snprintf(p, sizeof(p), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_vc_%08x.bin", g_wySnapAddr);
						debug_dumpBufferRange(m_bufferCache, lo, g_wySnapSize + 0x80, p);
					}
					// index buffer bytes as bound
					if (s_wyIdxVkBuffer != VK_NULL_HANDLE && s_wyIdxSize > 0)
					{
						snprintf(p, sizeof(p), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_idx_%u.bin", count);
						debug_dumpBufferRange(s_wyIdxVkBuffer, s_wyIdxOffset, s_wyIdxSize, p);
					}
					// uniform ring floats at the live dynamic offset (host-mapped: direct read)
					if (m_uniformVarBufferPtr)
					{
						float m16[16];
						memcpy(m16, m_uniformVarBufferPtr + vsOff, sizeof(m16));
						cemuLog_log(LogType::Force, "OE326Uni: vsOff={:06x} m=[{:.6g} {:.6g} {:.6g} {:.6g} | {:.6g} {:.6g} {:.6g} {:.6g} | {:.6g} {:.6g} {:.6g} {:.6g} | {:.6g} {:.6g} {:.6g} {:.6g}]",
							vsOff,
							(double)m16[0], (double)m16[1], (double)m16[2], (double)m16[3],
							(double)m16[4], (double)m16[5], (double)m16[6], (double)m16[7],
							(double)m16[8], (double)m16[9], (double)m16[10], (double)m16[11],
							(double)m16[12], (double)m16[13], (double)m16[14], (double)m16[15]);
						snprintf(p, sizeof(p), "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_uni_%06x.bin", vsOff);
						debug_dumpBufferRange(m_uniformVarBuffer, vsOff, 1024, p);
					}
					cemuLog_log(LogType::Force, "OE326: snap addr={:08x} off={:05x} size={} | idx off={} size={} | vsOff={:06x}",
						g_wySnapAddr, g_wySnapOff, g_wySnapSize, s_wyIdxOffset, s_wyIdxSize, vsOff);
				}
			}
			// OE321: one-shot dump of the uniform blocks the compose draws actually consume
			// (uniform upload reads live RAM at draw time - same arena-reuse hazard as attribs)
			{
				static std::atomic<bool> s_compUniDumped{false};
				if (!s_compUniDumped.exchange(true))
				{
					auto dumpUni = [&](LatteDecompilerShader* sh, const char* tag, uint32 regStart)
					{
						if (!sh || sh->uniformMode != LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
							return;
						for (const auto& qb : sh->list_quickBufferList)
						{
							const uint32 regBase = regStart + qb.index * 7;
							const uint32 physAddr = LatteGPUState.contextRegister[regBase + 0];
							const uint32 uniSize = LatteGPUState.contextRegister[regBase + 1] + 1;
							cemuLog_log(LogType::Force, "{}: buf={} phys={:08x} size={}", tag, qb.index, physAddr, uniSize);
							if (physAddr == MPTR_NULL || !memory_isAddressRangeAccessible(physAddr, uniSize))
								continue;
							const uint8* rp = (const uint8*)memory_getPointerFromPhysicalOffset(physAddr);
							const uint32 nFloat = std::min<uint32>(uniSize / 4, 64);
							std::string hex;
							char hb[16];
							for (uint32 k = 0; k < nFloat; k++)
							{
								uint32 raw;
								memcpy(&raw, rp + k * 4, 4);
								raw = _swapEndianU32(raw);
								float fv;
								memcpy(&fv, &raw, 4);
								snprintf(hb, sizeof(hb), "%s%.4g", k ? " " : "", (double)fv);
								hex += hb;
							}
							cemuLog_log(LogType::Force, "{}: f[0..{}] = {}", tag, nFloat - 1, hex);
						}
					};
					dumpUni(LatteSHRC_GetActiveVertexShader(), "WellYouUniVS", mmSQ_VTX_UNIFORM_BLOCK_START);
					dumpUni(LatteSHRC_GetActivePixelShader(), "WellYouUniPS", mmSQ_PS_UNIFORM_BLOCK_START);
				}
			}
		}
	}
	// WellYou: object-level truth for the failing room blit (always log, 1 per frame, session-capped)
	if (psHash == 0x5badd66a69a7aa72ULL && rt0Phys == 0x1974EB00 && frame > 2000 && pipeline_info->pixelShader)
	{
		static std::atomic<uint32> s_blitLogFrame{0xFFFFFFFF};
		static std::atomic<uint32> s_blitLogCount{0};
		static std::atomic<bool> s_blitSrcDumped{false};
		const uint32 roomEntryFrame = s_roomSeen.load() ? s_roomEntryFrame.load() : 0xFFFFFFFFu;
		if (roomEntryFrame != 0xFFFFFFFFu && s_blitLogFrame.load() != frame && s_blitLogCount.load() < 80)
		{
			s_blitLogFrame.store(frame);
			s_blitLogCount.fetch_add(1);
			LatteTextureView* btex0 = nullptr;
			for (sint32 unit = 0; unit < LATTE_NUM_MAX_TEX_UNITS; unit++)
			{
				if (!pipeline_info->pixelShader->textureUnitMask2[unit])
					continue;
				btex0 = m_state.boundTexture[LATTE_CEMU_PS_TEX_UNIT_BASE + unit];
				break;
			}
			if (btex0)
			{
				// OE312: the FBO-cache bypasses GetColorAttachmentTexture for the compose RT, so the
				// attachment-side reload never runs; this blit is the consumer of the CPU-composited
				// result - reload it here, immediately before sampling.
				LatteTexture* btPre = btex0->baseTexture;
				static std::atomic<uint32> s_wyBlitTexProbe{0};
				(void)btPre;
				if (s_wyBlitTexProbe.fetch_add(1) < 5)
					cemuLog_log(LogType::Force, "WellYouBlitTex#{}: {:08x} {}x{} tile {} fmt {:04x} depth {} mips {} | TM1D={} fmtRGBA={} match {}", s_wyBlitTexProbe.load(), btPre->physAddress, btPre->width, btPre->height, (uint32)btPre->tileMode, (uint32)btPre->format, btPre->depth, btPre->mipLevels, (uint32)Latte::E_HWTILEMODE::TM_1D_TILED_THIN1, (uint32)Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM, btPre->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 && btPre->format == Latte::E_GX2SURFFMT::R8_G8_B8_A8_UNORM && btPre->width == 1024 && btPre->height >= 256 && btPre->height <= 512 && btPre->depth == 1 && btPre->mipLevels == 1);
				// OE312's reload here was wrong: this texture is GPU-updated (gpuUpd=1) and its RAM
				// mirror is not a copy of the composed image (it reads back as zeros), so reloading
				// from RAM erased the freshly composed room background before it was sampled.
				// The compose chain is GPU -> GPU (RT 144c2b00 1024x468 -> alias 1024x512 via
				// LatteTexture_SyncSlice), so no RAM reload belongs on this path.
				// LatteTexture_UpdateDataToLatest(btex0->baseTexture);
				LatteTexture* bt = btex0->baseTexture;
				std::string texList;
				char tbuf[256];
				for (sint32 unit = 0; unit < LATTE_NUM_MAX_TEX_UNITS; unit++)
				{
					if (!pipeline_info->pixelShader->textureUnitMask2[unit])
						continue;
					LatteTextureView* v = m_state.boundTexture[LATTE_CEMU_PS_TEX_UNIT_BASE + unit];
					if (!v) { snprintf(tbuf, sizeof(tbuf), " u%d=null;", unit); texList += tbuf; continue; }
					snprintf(tbuf, sizeof(tbuf), " u%d=[%08x %dx%d obj=%p gpu=%d reloads=%d]", unit,
						v->baseTexture->physAddress, v->baseTexture->width, v->baseTexture->height, (void*)v->baseTexture,
						v->baseTexture->isUpdatedOnGPU ? 1 : 0,
						v->baseTexture->reloadCount);
					texList += tbuf;
				}
				const float vpX = lcr.PA_CL_VPORT_XOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_XSCALE.get_SCALE();
				const float vpW = lcr.PA_CL_VPORT_XSCALE.get_SCALE() * 2.0f;
				const float vpY = lcr.PA_CL_VPORT_YOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_YSCALE.get_SCALE();
				const float vpH = lcr.PA_CL_VPORT_YSCALE.get_SCALE() * 2.0f;
				const uint32 sx = lcr.PA_SC_GENERIC_SCISSOR_TL.get_TL_X();
				const uint32 sy = lcr.PA_SC_GENERIC_SCISSOR_TL.get_TL_Y();
				const uint32 sbrx = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_X();
				const uint32 sbry = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y();
				const VkViewport& vp = m_state.currentViewport;
				const VkRect2D& sc = m_state.currentScissorRect;
				cemuLog_log(LogType::Force, "WellYouBlit f={} entry={} rt0=[{}] rt0obj={:p} tex0phys={:08x} base={}x{} obj={:p} gpuUpd={} hash2={:08x}{} | gx2vp=({:.2f},{:.2f},{:.2f},{:.2f}) vkvp=({:.1f},{:.1f},{:.1f},{:.1f}) gx2sc=({},{})-({},{}) vks=({},{},{},{})",
					frame, roomEntryFrame, DebugDescribeView(rt0), (void*)rt0->baseTexture,
					bt->physAddress,
					bt->width, bt->height, (void*)bt, bt->isUpdatedOnGPU ? 1 : 0, bt->texDataHash2, texList,
					vpX, vpY, vpW, vpH, (double)vp.x, (double)vp.y, (double)vp.width, (double)vp.height,
					sx, sy, sbrx, sbry, sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height);
				// one-shot dump of what the blit actually samples (after the deletes era)
				if (!s_blitSrcDumped.exchange(true) && frame > roomEntryFrame + 400)
					debug_dumpTextureRGBA(btex0, "/sdcard/Android/data/dev.wellyou.emulator.debug/files/wy_blitsrc_tex0.rgba");
			}
		}
	}
	// detail lines are only needed for the first frames after room entry; skip for periodic frames
	// WellYou: atlas compose draws always get full detail (fetch/attr/verts/uniforms) for debugging
	// OE324: the menu fullscreen quads use the SAME vs+ps pair and RENDER - log the first 40 of
	// them in full detail as the working differential against the failing compose draws
	static std::atomic<uint32> s_wyMenuPairDetail{0};
	const bool isMenuPairDraw = (psHash == 0x5badd66a69a7aa72ULL && (rt0Phys == 0xF4FF1800 || rt0Phys == 0xF4000800));
	if (sinceEntry >= 3 && !isAtlasRT && !(isMenuPairDraw && s_wyMenuPairDetail.fetch_add(1) < 40))
		return;

	// viewport / scissor: GX2 register values plus the Vulkan values that were actually recorded
	{
		const float zs = lcr.PA_CL_VPORT_ZSCALE.get_SCALE();
		const float zo = lcr.PA_CL_VPORT_ZOFFSET.get_OFFSET();
		const float vpX = lcr.PA_CL_VPORT_XOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_XSCALE.get_SCALE();
		const float vpW = lcr.PA_CL_VPORT_XSCALE.get_SCALE() * 2.0f;
		const float vpY = lcr.PA_CL_VPORT_YOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_YSCALE.get_SCALE();
		const float vpH = lcr.PA_CL_VPORT_YSCALE.get_SCALE() * 2.0f;
		const float nearZ = halfZ ? zo : (zo - zs);
		const float farZ = halfZ ? (zo + zs) : (zo + zs);
		const uint32 sx = lcr.PA_SC_GENERIC_SCISSOR_TL.get_TL_X();
		const uint32 sy = lcr.PA_SC_GENERIC_SCISSOR_TL.get_TL_Y();
		const uint32 sbrx = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_X();
		const uint32 sbry = lcr.PA_SC_GENERIC_SCISSOR_BR.get_BR_Y();
		const VkViewport& vp = m_state.currentViewport;
		const VkRect2D& sc = m_state.currentScissorRect;
		cemuLog_log(LogType::Force, "{} gx2vp=({:.2f},{:.2f},{:.2f},{:.2f}) z=[{:.4g}..{:.4g}] halfZ={} gx2scissor=({},{})-({},{}) | vkvp=({:.1f},{:.1f},{:.1f},{:.1f}) z=[{:.3g}..{:.3g}] vkscissor=({},{},{},{})",
			tag, vpX, vpY, vpW, vpH, nearZ, farZ, halfZ ? 1 : 0, sx, sy, sbrx, sbry,
			(double)vp.x, (double)vp.y, (double)vp.width, (double)vp.height, (double)vp.minDepth, (double)vp.maxDepth,
			sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height);
	}

	// depth / color / blend / alpha test / rasterizer / clip state
	{
		const uint32 depthCtl = lcr.DB_DEPTH_CONTROL.getRawValue();
		const uint32 colorCtl = lcr.CB_COLOR_CONTROL.getRawValue();
		const uint32 targetMask = lcr.CB_TARGET_MASK.getRawValue();
		const uint32 alphaCtl = lcr.SX_ALPHA_TEST_CONTROL.getRawValue();
		const uint32 alphaRef = lcr.SX_ALPHA_REF.get_ALPHA_TEST_REF();
		const uint32 polyCtl = lcr.PA_SU_SC_MODE_CNTL.getRawValue();
		const uint32 clipCtl = lcr.PA_CL_CLIP_CNTL.getRawValue();
		const float* bc = (const float*)(LatteGPUState.contextRegister + Latte::REGADDR::CB_BLEND_RED);
		const uint32 blendMask = lcr.CB_COLOR_CONTROL.get_BLEND_MASK();
		cemuLog_log(LogType::Force, "{} depthCtl={:08x} [zEn={} zWrite={} zFunc={} stEn={}] colorCtl={:08x} [blendMask={:02x} rop={} specialOp={}] targetMask={:08x} alphaTest={:08x} [en={} func={} ref={}] polyCtl={:08x} [cullF={} cullB={}] clipCtl={:08x} [halfZ={} rastKill={} clipDis={}] blendConst=({:.3f},{:.3f},{:.3f},{:.3f})",
			tag, depthCtl, lcr.DB_DEPTH_CONTROL.get_Z_ENABLE(), lcr.DB_DEPTH_CONTROL.get_Z_WRITE_ENABLE(), (uint32)lcr.DB_DEPTH_CONTROL.get_Z_FUNC(), lcr.DB_DEPTH_CONTROL.get_STENCIL_ENABLE(),
			colorCtl, blendMask, (uint32)lcr.CB_COLOR_CONTROL.get_ROP(), (uint32)lcr.CB_COLOR_CONTROL.get_SPECIAL_OP(), targetMask,
			alphaCtl, lcr.SX_ALPHA_TEST_CONTROL.get_ALPHA_TEST_ENABLE(), (uint32)lcr.SX_ALPHA_TEST_CONTROL.get_ALPHA_FUNC(), alphaRef,
			polyCtl, lcr.PA_SU_SC_MODE_CNTL.get_CULL_FRONT(), lcr.PA_SU_SC_MODE_CNTL.get_CULL_BACK(),
			clipCtl, halfZ ? 1 : 0, lcr.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL(), lcr.PA_CL_CLIP_CNTL.get_CLIP_DISABLE(),
			(double)bc[0], (double)bc[1], (double)bc[2], (double)bc[3]);
		std::string blends;
		for (uint32 i = 0; i < 8; i++)
		{
			if ((blendMask & (1u << i)) == 0)
				continue;
			const auto& b = lcr.CB_BLENDN_CONTROL[i];
			char buf[200];
			snprintf(buf, sizeof(buf), " b%u: col src=%u fn=%u dst=%u | alpha src=%u fn=%u dst=%u sep=%u | raw=%08x",
				i, b.get_COLOR_SRCBLEND(), b.get_COLOR_COMB_FCN(), b.get_COLOR_DSTBLEND(),
				b.get_ALPHA_SRCBLEND(), b.get_ALPHA_COMB_FCN(), b.get_ALPHA_DSTBLEND(), b.get_SEPARATE_ALPHA_BLEND(), b.getRawValue());
			blends += buf;
		}
		if (!blends.empty())
			cemuLog_log(LogType::Force, "{} blend:{}", tag, blends);
	}

	// texture units + samplers (PS, then VS)
	auto logTextures = [&](LatteDecompilerShader* shader, const char* stageName, uint32 texUnitBase, uint32 resRegBase)
	{
		if (!shader)
			return;
		const sint32 samplerBase = LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
		for (sint32 unit = 0; unit < LATTE_NUM_MAX_TEX_UNITS; unit++)
		{
			if (!shader->textureUnitMask2[unit])
				continue;
			uint32 words[7];
			for (int k = 0; k < 7; k++)
				words[k] = LatteGPUState.contextRegister[resRegBase + unit * 7 + k];
			const uint16 smp = shader->textureUnitSamplerAssignment[unit];
			uint32 smpWords[3] = {0, 0, 0};
			bool hasSampler = false;
			if (smp != LATTE_DECOMPILER_SAMPLER_NONE)
			{
				const uint32 sidx = (uint32)smp + (uint32)samplerBase;
				if (sidx < 18 * 3)
				{
					smpWords[0] = lcr.SQ_TEX_SAMPLER[sidx].WORD0.getRawValue();
					smpWords[1] = lcr.SQ_TEX_SAMPLER[sidx].WORD1.getRawValue();
					smpWords[2] = lcr.SQ_TEX_SAMPLER[sidx].WORD2.getRawValue();
					hasSampler = true;
				}
			}
			LatteTextureView* v = (texUnitBase + unit < 128) ? m_state.boundTexture[texUnitBase + unit] : nullptr;
			cemuLog_log(LogType::Force, "{} {}tex{}: bound=[{}] res=w0:{:08x} w1:{:08x} w2:{:08x} w3:{:08x} w4:{:08x} w5:{:08x} w6:{:08x} smp={} sw0={:08x} sw1={:08x} sw2={:08x}",
				tag, stageName, unit, DebugDescribeView(v),
				words[0], words[1], words[2], words[3], words[4], words[5], words[6],
				hasSampler ? (uint32)smp : 0xFFFFFFFFu, smpWords[0], smpWords[1], smpWords[2]);
		}
	};
	logTextures(pipeline_info->pixelShader, "ps", LATTE_CEMU_PS_TEX_UNIT_BASE, Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS);
	logTextures(pipeline_info->vertexShader, "vs", LATTE_CEMU_VS_TEX_UNIT_BASE, Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS);

	// fetch shader: attribute layout and the first vertices actually consumed by this draw
	LatteFetchShader* fs = pipeline_info->fetchShader;
	if (fs)
	{
		const bool indexed = (indexType != LatteIndexType::AUTO) && (indexDataMPTR != MPTR_NULL);
		uint32 idxVal[40] = {0, 0, 0, 0, 0, 0, 0, 0};
		uint32 idxN = 0;
		if (indexed)
		{
			if (!memory_isAddressRangeAccessible(indexDataMPTR, count * ((indexType == LatteIndexType::U32_BE || indexType == LatteIndexType::U32_LE) ? 4 : 2)))
				cemuLog_log(LogType::Force, "{} index buffer {:08x} not accessible", tag, indexDataMPTR);
			else
			{
				const uint8* ib = memory_getPointerFromVirtualOffset(indexDataMPTR);
				const uint32 n = std::min<uint32>(count, isAtlasRT ? 40u : 8u);
				for (uint32 i = 0; i < n; i++)
				{
					switch (indexType)
					{
					case LatteIndexType::U16_BE: { uint16 x; memcpy(&x, ib + i * 2, 2); idxVal[idxN++] = _swapEndianU16(x); break; }
					case LatteIndexType::U32_BE: { uint32 x; memcpy(&x, ib + i * 4, 4); idxVal[idxN++] = _swapEndianU32(x); break; }
					case LatteIndexType::U16_LE: { uint16 x; memcpy(&x, ib + i * 2, 2); idxVal[idxN++] = x; break; }
					case LatteIndexType::U32_LE: { uint32 x; memcpy(&x, ib + i * 4, 4); idxVal[idxN++] = x; break; }
					default: break;
					}
				}
			}
		}
		std::string idxStr;
		for (uint32 i = 0; i < idxN; i++)
		{
			char buf[16];
			snprintf(buf, sizeof(buf), "%s%u", i ? " " : "", idxVal[i]);
			idxStr += buf;
		}
		cemuLog_log(LogType::Force, "{} fetch: groups={} indexed={} idx=[{}]", tag, (uint32)fs->bufferGroups.size(), indexed ? 1 : 0, idxStr);
		// OE324: log the active pipeline's hashes - correlate with VkPipe creation lines to detect
		// a compose draw bound to a pipeline baked for different vertex input (stride collision)
		cemuLog_log(LogType::Force, "{} pipe: msh={:016x} sh={:016x} vs={:016x} ps={:016x}", tag,
			pipeline_info->minimalStateHash, pipeline_info->stateHash,
			pipeline_info->vertexShader ? pipeline_info->vertexShader->baseHash : 0,
			pipeline_info->pixelShader ? pipeline_info->pixelShader->baseHash : 0);
		const uint32 nVerts = std::min<uint32>(indexed ? idxN : count, isAtlasRT ? 40u : 4u);
		for (auto& bg : fs->bufferGroups)
		{
			for (sint32 f = 0; f < bg.attribCount; f++)
			{
				LatteParsedFetchShaderAttribute* a = bg.attrib + f;
				const uint32 bufIdx = a->attributeBufferIndex;
				if (bufIdx >= 0x10)
					continue;
				const uint32 rbase = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufIdx * 7;
				const uint32 bufAddr = LatteGPUState.contextRegister[rbase + 0];
				const uint32 bufSize = LatteGPUState.contextRegister[rbase + 1] + 1;
				const uint32 stride = (LatteGPUState.contextRegister[rbase + 2] >> 11) & 0xFFFF;
				uint32 vsIn = 0xFFFFFFFF;
				for (uint32 sIdx = 0; sIdx < 32; sIdx++)
				{
					if (LatteGPUState.contextRegister[mmSQ_VTX_SEMANTIC_0 + sIdx] == a->semanticId)
					{
						vsIn = sIdx;
						break;
					}
				}
				cemuLog_log(LogType::Force, "{} attr sem={} -> vsIn={} buf={} fmt={:02x} nfa={} sgn={} end={} type={} ds={}{}{}{} off={} div={} | bufBase={:08x} bufSize={} stride={}",
					tag, a->semanticId, vsIn, bufIdx, (uint32)a->format, a->nfa, a->isSigned, (uint32)a->endianSwap, (uint32)a->fetchType,
					a->ds[0], a->ds[1], a->ds[2], a->ds[3], a->offset, a->GetInstanceDivisor(LatteGPUState.contextRegister), bufAddr, bufSize, stride);
				if (bufAddr == MPTR_NULL || nVerts == 0)
					continue;
				std::string verts;
				for (uint32 i = 0; i < nVerts; i++)
				{
					uint32 element = indexed ? (idxVal[i] + baseVertex) : (i + baseVertex);
					if (a->fetchType != LatteConst::VERTEX_DATA)
						element = baseInstance;
					const uint32 ea = bufAddr + element * stride + a->offset;
					char vb[24];
					if (!DebugPhysReadable(ea, 16))
					{
						snprintf(vb, sizeof(vb), " v%u:unrd@%08x", i, ea);
						verts += vb;
						continue;
					}
					verts += " v";
					snprintf(vb, sizeof(vb), "%u:", i);
					verts += vb;
					verts += DebugDecodeAttr(memory_getPointerFromPhysicalOffset(ea), a);
				}
				cemuLog_log(LogType::Force, "{} attr sem={} verts:{}", tag, a->semanticId, verts);
				// OE320 probe: decode the same vertices from the SNAPSHOT the GPU actually consumes
				// (the RAM decode above may show garbage from the game's arena reuse while the
				// snapshot still holds the freshly-setup data - or vice versa)
				if (isAtlasRT)
				{
					std::vector<uint8> wySnapDbg;
					if (LatteBufferCache_WyTryGetSnapshot(bufAddr, 4096, wySnapDbg))
					{
						std::string sverts;
						for (uint32 i = 0; i < nVerts; i++)
						{
							uint32 element = indexed ? (idxVal[i] + baseVertex) : (i + baseVertex);
							if (a->fetchType != LatteConst::VERTEX_DATA)
								element = baseInstance;
							const uint32 ea = element * stride + a->offset;
							if (ea + 16 > wySnapDbg.size())
							{
								char vb2[48];
								snprintf(vb2, sizeof(vb2), " v%u:oob(ea=%u snap=%u)", i, ea, (uint32)wySnapDbg.size());
								sverts += vb2;
								continue;
							}
							sverts += " v";
							char vb3[8];
							snprintf(vb3, sizeof(vb3), "%u:", i);
							sverts += vb3;
							sverts += DebugDecodeAttr(wySnapDbg.data() + ea, a);
						}
						cemuLog_log(LogType::Force, "{} attr sem={} snap(size={}) verts:{}", tag, a->semanticId, (uint32)wySnapDbg.size(), sverts);
					}
					else
						cemuLog_log(LogType::Force, "{} attr sem={} snap: none", tag, a->semanticId);
				}
				// WellYou: raw hex of the first 32 bytes at the first vertex, to compare with WellYouAttribMem at setup time
				if (isAtlasRT && a->offset == 0 && DebugPhysReadable(bufAddr, 32))
				{
					const uint8* rp = (const uint8*)memory_getPointerFromPhysicalOffset(bufAddr);
					std::string hex;
					char hb[8];
					for (uint32 i = 0; i < 32; i++)
					{
						snprintf(hb, sizeof(hb), "%s%02x", i ? " " : "", (uint32)rp[i]);
						hex += hb;
					}
					cemuLog_log(LogType::Force, "{} attrRaw: {}", tag, hex);
					// WellYou: coverage map - dump 64B before the buffer and compare with the index buffer content
					if (DebugPhysReadable(bufAddr - 0x40, 0x40))
					{
						const uint8* rp2 = (const uint8*)memory_getPointerFromPhysicalOffset(bufAddr - 0x40);
						std::string hex2;
						for (uint32 i = 0; i < 0x40; i++)
						{
							snprintf(hb, sizeof(hb), "%s%02x", i ? " " : "", (uint32)rp2[i]);
							hex2 += hb;
						}
						cemuLog_log(LogType::Force, "{} attrBefore64: {}", tag, hex2);
					}
					if (DebugPhysReadable(indexDataMPTR, 32) && indexDataMPTR != MPTR_NULL)
					{
						const uint8* rp3 = (const uint8*)memory_getPointerFromPhysicalOffset(indexDataMPTR);
						std::string hex3;
						for (uint32 i = 0; i < 32; i++)
						{
							snprintf(hb, sizeof(hb), "%s%02x", i ? " " : "", (uint32)rp3[i]);
							hex3 += hb;
						}
						cemuLog_log(LogType::Force, "{} idxRaw@{:08x}: {}", tag, indexDataMPTR, hex3);
					}
				}
			}
		}
	}

	// uniform variables (first 16 floats each stage)
	if (pipeline_info->vertexShader)
		cemuLog_log(LogType::Force, "{} uniVS size={}: {}", tag, pipeline_info->vertexShader->uniform.uniformRangeSize, DebugFloats(s_vkUniformDataVS, 16));
	if (pipeline_info->pixelShader)
		cemuLog_log(LogType::Force, "{} uniPS size={}: {}", tag, pipeline_info->pixelShader->uniform.uniformRangeSize, DebugFloats(s_vkUniformDataPS, 16));
}
void VulkanRenderer::draw_execute_first(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext)
{
	if (m_state.drawSequenceSkip)
	{
		return;
	}

	// fast clear color as depth
	if (LatteGPUState.contextNew.GetSpecialStateValues()[8] != 0)
	{
		LatteDraw_handleSpecialState8_clearAsDepth();
		return;
	}
	else if (LatteGPUState.contextNew.GetSpecialStateValues()[5] != 0)
	{
		draw_handleSpecialState5();
		return;
	}

	// prepare streamout
	m_streamoutState.verticesPerInstance = count;
	LatteStreamout_PrepareDrawcall(count, instanceCount);

	// update uniform vars
	LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();

	if (vertexShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, vertexShader, s_vkUniformDataVS);
	if (pixelShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, pixelShader, s_vkUniformDataPS);
	if (geometryShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, geometryShader, s_vkUniformDataGS);
	// store where the read pointer should go after command buffer execution
	m_cmdBufferUniformRingbufIndices[m_commandBufferIndex] = m_uniformVarBufferWriteIndex;

	// process index data
	const LattePrimitiveMode primitiveMode = static_cast<LattePrimitiveMode>(LatteGPUState.contextRegister[mmVGT_PRIMITIVE_TYPE]);

	Renderer::INDEX_TYPE hostIndexType;
	uint32 hostIndexCount;
	uint32 indexMax = 0;
	Renderer::IndexAllocation indexAllocation;
	LatteIndices_decode(memory_getPointerFromVirtualOffset(indexDataMPTR), indexType, count, primitiveMode, indexMax, hostIndexType, hostIndexCount, indexAllocation);
	VKRSynchronizedHeapAllocator::AllocatorReservation* indexReservation = (VKRSynchronizedHeapAllocator::AllocatorReservation*)indexAllocation.rendererInternal;
	// update index binding
	if (hostIndexType != INDEX_TYPE::NONE)
	{
		uint32 indexBufferIndex = indexReservation->bufferIndex;
		uint32 indexBufferOffset = indexReservation->bufferOffset;
		if (m_state.activeIndexBufferOffset != indexBufferOffset || m_state.activeIndexBufferIndex != indexBufferIndex || m_state.activeIndexType != hostIndexType)
		{
			m_state.activeIndexType = hostIndexType;
			m_state.activeIndexBufferOffset = indexBufferOffset;
			m_state.activeIndexBufferIndex = indexBufferIndex;
			VkIndexType vkType;
			if (hostIndexType == INDEX_TYPE::U16)
				vkType = VK_INDEX_TYPE_UINT16;
			else if (hostIndexType == INDEX_TYPE::U32)
				vkType = VK_INDEX_TYPE_UINT32;
			else
				cemu_assert(false);
			vkCmdBindIndexBuffer(m_state.currentCommandBuffer, indexReservation->vkBuffer, indexBufferOffset, vkType);
			// WellYou: shadow-record for buffer_wyRebindIfOrphaned() (mid-draw submit repair)
			m_state.wyIndexBoundBuffer = indexReservation->vkBuffer;
			m_state.wyIndexBoundOffset = indexBufferOffset;
			m_state.wyIndexBoundBufferIndex = indexBufferIndex;
			m_state.wyIndexBoundType = vkType;
			m_state.wyIndexBindGen = m_state.wyBindGeneration;
			m_state.wyIndexBindValid = true;
		}
		// OE326: stash the live index allocation for the GPU-side dump probe (read back in debug_logDrawState)
		s_wyIdxVkBuffer = indexReservation->vkBuffer;
		s_wyIdxOffset = indexReservation->bufferOffset;
		s_wyIdxSize = hostIndexCount * ((hostIndexType == INDEX_TYPE::U16) ? 2 : 4);
	}

	if (m_useHostMemoryForCache)
	{
		// direct memory access (Wii U memory space imported as a Vulkan buffer), update buffer bindings
		draw_updateVertexBuffersDirectAccess();
		LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
		if (vertexShader)
			draw_updateUniformBuffersDirectAccess(vertexShader, mmSQ_VTX_UNIFORM_BLOCK_START, LatteConst::ShaderType::Vertex);
		LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();
		if (geometryShader)
			draw_updateUniformBuffersDirectAccess(geometryShader, mmSQ_GS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Geometry);
		LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
		if (pixelShader)
			draw_updateUniformBuffersDirectAccess(pixelShader, mmSQ_PS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Pixel);
	}
	else
	{
		// synchronize vertex and uniform cache and update buffer bindings
		uint8 stageUniformModifiedMask = 0;
		LatteBufferCache_Sync(indexMax + baseVertex, baseInstance, instanceCount, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, stageUniformModifiedMask);
	}

	PipelineInfo* pipeline_info = draw_getOrCreateGraphicsPipeline(count);
	m_state.activePipelineInfo = pipeline_info;
	debug_recordDrawcall();
	debug_logDrawState(pipeline_info, count, instanceCount, baseVertex, baseInstance, primitiveMode, indexDataMPTR, indexType);
	{
		static std::atomic<uint32> s_drawLogCount{0};
		uint32 drawIndex = s_drawLogCount.fetch_add(1);
		s_currentDrawIndex.store(drawIndex);
		LatteTextureView* trackC0 = LatteMRT::GetColorAttachment(0);
		bool padHasPixelShader = pipeline_info->pixelShader != nullptr;
		bool padClearShader = padHasPixelShader && pipeline_info->pixelShader->baseHash == 0xd2a97b2fb99411a5ULL;
		if (trackC0 && trackC0->baseTexture->physAddress == 0xF4FF1800 && (count > 3 || (padHasPixelShader && !padClearShader)))
			s_padContentDrawIndex.store(drawIndex);
		if (trackC0 && trackC0->baseTexture->physAddress == 0xF4FF1800)
			LatteRenderTarget_setPadSurfacePhys(0xF4FF1800);
		if (trackC0 && trackC0->baseTexture->width >= 1920 && trackC0->baseTexture->height >= 1080 &&
			(uint32)trackC0->baseTexture->format == 0x001A && trackC0->baseTexture->physAddress != 0xF4000800 &&
			!trackC0->baseTexture->isDepth && !padClearShader)
		{
			LatteRenderTarget_setLastTVColorPhys(trackC0->baseTexture->physAddress);
			s_lastTVDrawIndex.store(drawIndex);
			LatteTC_MarkTextureStillInUse(trackC0->baseTexture);
		}
		DebugLastDrawcall& rec = m_lastDrawcalls[(m_lastDrawcallIndex + (uint32)m_lastDrawcalls.size() - 1) % (uint32)m_lastDrawcalls.size()];
		rec.vertexShaderHash = pipeline_info->vertexShader ? pipeline_info->vertexShader->baseHash : 0;
		rec.pixelShaderHash = pipeline_info->pixelShader ? pipeline_info->pixelShader->baseHash : 0;
		rec.vertexCount = count;
		rec.instanceCount = instanceCount;
		rec.baseVertex = (sint32)baseVertex;
		rec.baseInstance = (sint32)baseInstance;
		rec.primitiveMode = (uint32)primitiveMode;
	}

	auto vkObjPipeline = pipeline_info->m_vkrObjPipeline;
	if (vkObjPipeline->GetPipeline() == VK_NULL_HANDLE)
	{
		// invalid/uninitialized pipeline
		m_state.activeVertexDS = nullptr;
		m_state.drawSequenceSkip = true;
		return;
	}

	VkDescriptorSetInfo *vertexDS = nullptr, *pixelDS = nullptr, *geometryDS = nullptr;
	draw_prepareDescriptorSets(pipeline_info, vertexDS, pixelDS, geometryDS);
	m_state.activeVertexDS = vertexDS;
	m_state.activePixelDS = pixelDS;
	m_state.activeGeometryDS = geometryDS;
	m_state.descriptorSetsChanged = true;

	draw_setRenderPass();

	if (m_state.currentPipeline != vkObjPipeline->GetPipeline())
	{
		vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->GetPipeline());
		vkObjPipeline->flagForCurrentCommandBuffer();
		m_state.currentPipeline = vkObjPipeline->GetPipeline();
		// depth bias
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(true);
	}
	else
	{
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(false);
	}
	// update blend constants
	if (pipeline_info->usesBlendConstants)
		draw_updateVkBlendConstants();
	// update descriptor sets
	uint32_t dynamicOffsets[17 * 2];
	if (vertexDS && pixelDS)
	{
		// update vertex and pixel descriptor set in a single call to vkCmdBindDescriptorSets
		sint32 numDynOffsetsVS;
		sint32 numDynOffsetsPS;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsetsVS, pipeline_info);
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets + numDynOffsetsVS, numDynOffsetsPS, pipeline_info);

		VkDescriptorSet dsArray[2];
		dsArray[0] = vertexDS->m_vkObjDescriptorSet->descriptorSet;
		dsArray[1] = pixelDS->m_vkObjDescriptorSet->descriptorSet;

		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 0, 2, dsArray, numDynOffsetsVS + numDynOffsetsPS, dynamicOffsets);
	}
	else if (vertexDS)
	{
		sint32 numDynOffsets;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsets, pipeline_info);
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 0, 1, &vertexDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	}
	else if (pixelDS)
	{
		sint32 numDynOffsets;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets, numDynOffsets, pipeline_info);
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 1, 1, &pixelDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	}
	if (geometryDS)
	{
		sint32 numDynOffsets;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, dynamicOffsets, numDynOffsets, pipeline_info);
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 2, 1, &geometryDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	}
	// draw
	buffer_wyRebindIfOrphaned(); // WellYou: repair vertex/index binds orphaned by a mid-draw submit
	if (hostIndexType != INDEX_TYPE::NONE)
		vkCmdDrawIndexed(m_state.currentCommandBuffer, hostIndexCount, instanceCount, 0, baseVertex, baseInstance);
	else
		vkCmdDraw(m_state.currentCommandBuffer, count, instanceCount, baseVertex, baseInstance);
	LatteStreamout_FinishDrawcall(m_useHostMemoryForCache);
}

void VulkanRenderer::draw_execute_continued(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext)
{
	if (m_state.drawSequenceSkip)
	{
		return;
	}

	// fast clear color as depth
	if (LatteGPUState.contextNew.GetSpecialStateValues()[8] != 0)
	{
		LatteDraw_handleSpecialState8_clearAsDepth();
		return;
	}
	else if (LatteGPUState.contextNew.GetSpecialStateValues()[5] != 0)
	{
		draw_handleSpecialState5();
		return;
	}

	// prepare streamout
	m_streamoutState.verticesPerInstance = count;
	LatteStreamout_PrepareDrawcall(count, instanceCount);

	// update uniform vars
	LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();

	uint8 stageUniformModifiedMask = 0; // one bit for each stage (using SHADER_STAGE_INDEX_* as bit index). Set if any uniform data has been modified and needs to be reuploaded
	if (vertexShader)
		uniformData_updateUniformVarsIncremental(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, vertexShader, stageUniformModifiedMask, s_vkUniformDataVS, drawcallContext.aluConstVSDirty, drawcallContext.vsUniformBufferDirtyMask);
	if (pixelShader)
		uniformData_updateUniformVarsIncremental(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, pixelShader, stageUniformModifiedMask, s_vkUniformDataPS, drawcallContext.aluConstPSDirty, drawcallContext.psUniformBufferDirtyMask);
	if (geometryShader)
		uniformData_updateUniformVarsIncremental(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, geometryShader, stageUniformModifiedMask, s_vkUniformDataGS, false, drawcallContext.gsUniformBufferDirtyMask);
	// store where the read pointer should go after command buffer execution
	m_cmdBufferUniformRingbufIndices[m_commandBufferIndex] = m_uniformVarBufferWriteIndex;

	// process index data
	const LattePrimitiveMode primitiveMode = static_cast<LattePrimitiveMode>(LatteGPUState.contextRegister[mmVGT_PRIMITIVE_TYPE]);

	Renderer::INDEX_TYPE hostIndexType;
	uint32 hostIndexCount;
	uint32 indexMax = 0;
	Renderer::IndexAllocation indexAllocation;
	LatteIndices_decode(memory_getPointerFromVirtualOffset(indexDataMPTR), indexType, count, primitiveMode, indexMax, hostIndexType, hostIndexCount, indexAllocation);
	VKRSynchronizedHeapAllocator::AllocatorReservation* indexReservation = (VKRSynchronizedHeapAllocator::AllocatorReservation*)indexAllocation.rendererInternal;
	// update index binding
	if (hostIndexType != INDEX_TYPE::NONE)
	{
		uint32 indexBufferIndex = indexReservation->bufferIndex;
		uint32 indexBufferOffset = indexReservation->bufferOffset;
		if (m_state.activeIndexBufferOffset != indexBufferOffset || m_state.activeIndexBufferIndex != indexBufferIndex || m_state.activeIndexType != hostIndexType)
		{
			m_state.activeIndexType = hostIndexType;
			m_state.activeIndexBufferOffset = indexBufferOffset;
			m_state.activeIndexBufferIndex = indexBufferIndex;
			VkIndexType vkType;
			if (hostIndexType == INDEX_TYPE::U16)
				vkType = VK_INDEX_TYPE_UINT16;
			else if (hostIndexType == INDEX_TYPE::U32)
				vkType = VK_INDEX_TYPE_UINT32;
			else
				cemu_assert(false);
			vkCmdBindIndexBuffer(m_state.currentCommandBuffer, indexReservation->vkBuffer, indexBufferOffset, vkType);
			// WellYou: shadow-record for buffer_wyRebindIfOrphaned() (mid-draw submit repair)
			m_state.wyIndexBoundBuffer = indexReservation->vkBuffer;
			m_state.wyIndexBoundOffset = indexBufferOffset;
			m_state.wyIndexBoundBufferIndex = indexBufferIndex;
			m_state.wyIndexBoundType = vkType;
			m_state.wyIndexBindGen = m_state.wyBindGeneration;
			m_state.wyIndexBindValid = true;
		}
	}

	if (m_useHostMemoryForCache)
	{
		// direct memory access (Wii U memory space imported as a Vulkan buffer), update buffer bindings
		draw_updateVertexBuffersDirectAccess();
		LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
		if (vertexShader)
			draw_updateUniformBuffersDirectAccess(vertexShader, mmSQ_VTX_UNIFORM_BLOCK_START, LatteConst::ShaderType::Vertex);
		LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();
		if (geometryShader)
			draw_updateUniformBuffersDirectAccess(geometryShader, mmSQ_GS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Geometry);
		LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
		if (pixelShader)
			draw_updateUniformBuffersDirectAccess(pixelShader, mmSQ_PS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Pixel);
	}
	else
	{
		// synchronize vertex and uniform cache and update buffer bindings
		LatteBufferCache_Sync(indexMax + baseVertex, baseInstance, instanceCount, drawcallContext.vertexBufferDirtyMask, drawcallContext.vsUniformBufferDirtyMask, drawcallContext.psUniformBufferDirtyMask, drawcallContext.gsUniformBufferDirtyMask, stageUniformModifiedMask, true);
	}

	m_state.descriptorSetsChanged = false;
	PipelineInfo* pipeline_info = m_state.activePipelineInfo;
	// recalculate the part of the pipeline hash that can change during fast draws
	if (m_state.activePipelineInfo->minimalStateHash != draw_calculateMinimalGraphicsPipelineHash(vertexShader->compatibleFetchShader, LatteGPUState.contextNew)) [[unlikely]]
	{
		// pipeline changed
		pipeline_info = draw_getOrCreateGraphicsPipeline(count);
		m_state.activePipelineInfo = pipeline_info;
		// if the pipeline is changed then we also need to get the descriptor sets
		draw_prepareDescriptorSets(pipeline_info, m_state.activeVertexDS, m_state.activePixelDS, m_state.activeGeometryDS);
		m_state.descriptorSetsChanged = true;
		stageUniformModifiedMask = 0x7;
	}
	else
	{
		// sanity check that we are using the right pipeline
#ifdef CEMU_DEBUG_ASSERT
		auto pipeline_info2 = draw_getOrCreateGraphicsPipeline(count);
		if (pipeline_info != pipeline_info2)
		{
			cemu_assert_debug(false);
		}
#endif
	}

	auto vkObjPipeline = pipeline_info->m_vkrObjPipeline;
	if (vkObjPipeline->GetPipeline() == VK_NULL_HANDLE)
	{
		// invalid/uninitialized pipeline
		m_state.drawSequenceSkip = true;
		return;
	}

	VkDescriptorSetInfo *vertexDS = nullptr, *pixelDS = nullptr, *geometryDS = nullptr;
	if (m_state.activeVertexDS)
	{
		vertexDS = m_state.activeVertexDS;
		pixelDS = m_state.activePixelDS;
		geometryDS = m_state.activeGeometryDS;
	}
	else
	{
		cemu_assert(false); // should never happen unless draw_prepareDescriptorSets can fail?
	}

	draw_setRenderPass();

	if (m_state.currentPipeline != vkObjPipeline->GetPipeline())
	{
		vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->GetPipeline());
		vkObjPipeline->flagForCurrentCommandBuffer();
		m_state.currentPipeline = vkObjPipeline->GetPipeline();
		// depth bias
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(true);
	}
	else
	{
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(false);
	}

	// update blend constants
	if (pipeline_info->usesBlendConstants)
		draw_updateVkBlendConstants();

	// update descriptor sets
	uint32_t dynamicOffsets[17 * 2];
	VkDescriptorSet dsArray[2];
	sint32 dsArraySize = 0;
	sint32 dsArrayBase = 0;
	sint32 numDynOffsets = 0;
	if (vertexDS && (stageUniformModifiedMask&(1<<VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX)))
	{
		sint32 tmpNumDynOffsets = 0;
		dsArray[0] = vertexDS->m_vkObjDescriptorSet->descriptorSet;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, tmpNumDynOffsets, pipeline_info);
		dsArraySize = 1;
		numDynOffsets += tmpNumDynOffsets;
	}
	if (pixelDS && (stageUniformModifiedMask&(1<<VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT)))
	{
		sint32 tmpNumDynOffsets = 0;
		dsArrayBase = 1 - dsArraySize;
		dsArray[dsArraySize] = pixelDS->m_vkObjDescriptorSet->descriptorSet;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets + numDynOffsets, tmpNumDynOffsets, pipeline_info);
		dsArraySize++;
		numDynOffsets += tmpNumDynOffsets;
	}
	if (dsArraySize > 0)
	{
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, dsArrayBase, dsArraySize, dsArray, numDynOffsets, dynamicOffsets);
	}

	// if (vertexDS && pixelDS)
	// {
	// 	// update vertex and pixel descriptor set in a single call to vkCmdBindDescriptorSets
	// 	sint32 numDynOffsetsVS;
	// 	sint32 numDynOffsetsPS;
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsetsVS, pipeline_info);
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets + numDynOffsetsVS, numDynOffsetsPS, pipeline_info);
	//
	// 	VkDescriptorSet dsArray[2];
	// 	dsArray[0] = vertexDS->m_vkObjDescriptorSet->descriptorSet;
	// 	dsArray[1] = pixelDS->m_vkObjDescriptorSet->descriptorSet;
	//
	// 	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 0, 2, dsArray, numDynOffsetsVS + numDynOffsetsPS, dynamicOffsets);
	// }
	// else if (vertexDS)
	// {
	// 	sint32 numDynOffsets;
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsets, pipeline_info);
	// 	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 0, 1, &vertexDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	// }
	// else if (pixelDS)
	// {
	// 	sint32 numDynOffsets;
	// 	draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets, numDynOffsets, pipeline_info);
	// 	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 1, 1, &pixelDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	// }
	if (geometryDS)
	{
		sint32 numDynOffsets;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, dynamicOffsets, numDynOffsets, pipeline_info);
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->m_pipelineLayout, 2, 1, &geometryDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets, dynamicOffsets);
	}

	// draw
	buffer_wyRebindIfOrphaned(); // WellYou: repair vertex/index binds orphaned by a mid-draw submit
	if (hostIndexType != INDEX_TYPE::NONE)
		vkCmdDrawIndexed(m_state.currentCommandBuffer, hostIndexCount, instanceCount, 0, baseVertex, baseInstance);
	else
		vkCmdDraw(m_state.currentCommandBuffer, count, instanceCount, baseVertex, baseInstance);

	LatteStreamout_FinishDrawcall(m_useHostMemoryForCache);
}

void VulkanRenderer::draw_execute(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, const LatteDrawcallContext& drawcallContext)
{
	if (drawcallContext.isFirst)
		draw_execute_first(baseVertex, baseInstance, instanceCount, count, indexDataMPTR, indexType, drawcallContext);
	else
		draw_execute_continued(baseVertex, baseInstance, instanceCount, count, indexDataMPTR, indexType, drawcallContext);
	m_state.colorBufferSyncPending = false;
	LatteGPUState.drawCallCounter++;
}

// used in place of vertex/uniform caching when direct memory access is possible
void VulkanRenderer::draw_updateVertexBuffersDirectAccess()
{
	LatteFetchShader* parsedFetchShader = LatteSHRC_GetActiveFetchShader();
	if (!parsedFetchShader)
		return;
	for (auto& bufferGroup : parsedFetchShader->bufferGroups)
	{
		uint32 bufferIndex = bufferGroup.attributeBufferIndex;
		uint32 bufferBaseRegisterIndex = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufferIndex * 7;
		MPTR bufferAddress = LatteGPUState.contextRegister[bufferBaseRegisterIndex + 0];
		uint32 bufferSize = LatteGPUState.contextRegister[bufferBaseRegisterIndex + 1] + 1;
		uint32 bufferStride = (LatteGPUState.contextRegister[bufferBaseRegisterIndex + 2] >> 11) & 0xFFFF;

		if (bufferAddress == MPTR_NULL) [[unlikely]]
		{
			bufferAddress = 0x10000000;
		}
		if (m_state.currentVertexBinding[bufferIndex].offset == bufferAddress)
			continue;
		cemu_assert_debug(bufferAddress < 0x50000000);
		VkBuffer attrBuffer = m_importedMem;
		VkDeviceSize attrOffset = bufferAddress - m_importedMemBaseAddress;
		vkCmdBindVertexBuffers(m_state.currentCommandBuffer, bufferIndex, 1, &attrBuffer, &attrOffset);
	}
}

void VulkanRenderer::draw_updateUniformBuffersDirectAccess(LatteDecompilerShader* shader, const uint32 uniformBufferRegOffset, LatteConst::ShaderType shaderType)
{
	if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
	{
		for(const auto& buf : shader->list_quickBufferList)
		{
			sint32 i = buf.index;
			MPTR physicalAddr = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 0];
			uint32 uniformSize = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 1] + 1;

			if (physicalAddr == MPTR_NULL) [[unlikely]]
			{
				cemu_assert_unimplemented();
				continue;
			}
			uniformSize = std::min<uint32>(uniformSize, buf.size);

			cemu_assert_debug(physicalAddr < 0x50000000);

			uint32 bufferIndex = i;
			cemu_assert_debug(bufferIndex < 16);

			switch (shaderType)
			{
			case LatteConst::ShaderType::Vertex:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			case LatteConst::ShaderType::Geometry:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			case LatteConst::ShaderType::Pixel:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			default:
				UNREACHABLE;
			}
		}
	}
}

void VulkanRenderer::debug_recordDrawcall()
{
	if (!m_state.activePipelineInfo)
		return;
	DebugLastDrawcall& rec = m_lastDrawcalls[m_lastDrawcallIndex];
	rec.stateHash = m_state.activePipelineInfo->stateHash;
	rec.minimalStateHash = m_state.activePipelineInfo->minimalStateHash;
	rec.viewportX = m_state.currentViewport.x;
	rec.viewportY = m_state.currentViewport.y;
	rec.viewportWidth = m_state.currentViewport.width;
	rec.viewportHeight = m_state.currentViewport.height;
	m_lastDrawcallIndex = (m_lastDrawcallIndex + 1) % (uint32)m_lastDrawcalls.size();
}

void VulkanRenderer::draw_endSequence()
{
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	// post-drawcall logic
	if (pixelShader)
		LatteRenderTarget_trackUpdates();
	bool hasReadback = LatteTextureReadback_Update();
	debug_recordDrawcall();
	m_recordedDrawcalls++;
	if (m_recordedDrawcalls >= m_submitThreshold || hasReadback)
	{
		SubmitCommandBuffer();
	}
}

void VulkanRenderer::debug_genericBarrier()
{
	draw_endRenderPass();

	VkMemoryBarrier memoryBarrier{};
	memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	memoryBarrier.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
		VK_ACCESS_INDEX_READ_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT |
		VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_HOST_READ_BIT |
		VK_ACCESS_HOST_WRITE_BIT |
		VK_ACCESS_MEMORY_READ_BIT |
		VK_ACCESS_MEMORY_WRITE_BIT;

	memoryBarrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
		VK_ACCESS_INDEX_READ_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT |
		VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_HOST_READ_BIT |
		VK_ACCESS_HOST_WRITE_BIT |
		VK_ACCESS_MEMORY_READ_BIT |
		VK_ACCESS_MEMORY_WRITE_BIT;

	vkCmdPipelineBarrier(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
}
