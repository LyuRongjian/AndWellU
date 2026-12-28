#include "Cafe/HW/Latte/ISA/RegDefines.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompiler.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/GameProfile/GameProfile.h"

#include "Cafe/HW/Latte/Core/LatteBufferCache.h"
#ifdef ENABLE_VULKAN
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#endif


template<int vectorLen>
void rectGenerate4thVertex(uint32be* output, uint32be* input0, uint32be* input1, uint32be* input2)
{
	float* v = (float*)output;

	for (sint32 i = 0; i < vectorLen; i++)
		output[vectorLen * 0 + i] = _swapEndianU32(input0[i]);
	for (sint32 i = 0; i < vectorLen; i++)
		output[vectorLen * 1 + i] = _swapEndianU32(input1[i]);
	for (sint32 i = 0; i < vectorLen; i++)
		output[vectorLen * 2 + i] = _swapEndianU32(input2[i]);

	float minX = std::min(v[vectorLen * 0 + 0], std::min(v[vectorLen * 1 + 0], v[vectorLen * 2 + 0]));
	float maxX = std::max(v[vectorLen * 0 + 0], std::max(v[vectorLen * 1 + 0], v[vectorLen * 2 + 0]));
	float minY = std::min(v[vectorLen * 0 + 1], std::min(v[vectorLen * 1 + 1], v[vectorLen * 2 + 1]));;
	float maxY = std::max(v[vectorLen * 0 + 1], std::max(v[vectorLen * 1 + 1], v[vectorLen * 2 + 1]));;

	float totalX = minX;
	totalX += maxY;
	float halfX = totalX / 2.0f;

	float totalY = minY;
	totalY += maxY;
	float halfY = totalY / 2.0f;

	sint32 countX =
		((v[vectorLen * 0 + 0] < halfX) ? 1 : 0) +
		((v[vectorLen * 1 + 0] < halfX) ? 1 : 0) +
		((v[vectorLen * 2 + 0] < halfX) ? 1 : 0);

	sint32 countY =
		((v[vectorLen * 0 + 1] < halfY) ? 1 : 0) +
		((v[vectorLen * 1 + 1] < halfY) ? 1 : 0) +
		((v[vectorLen * 2 + 1] < halfY) ? 1 : 0);

	if (countX < 2)
		v[vectorLen * 3 + 0] = minX;
	else
		v[vectorLen * 3 + 0] = maxX;
	if (countY < 2)
		v[vectorLen * 3 + 1] = minY;
	else
		v[vectorLen * 3 + 1] = maxY;

	if (vectorLen >= 3)
		v[vectorLen * 3 + 2] = v[vectorLen * 0 + 2]; // z from v0
	if (vectorLen >= 4)
		v[vectorLen * 3 + 3] = v[vectorLen * 0 + 3]; // w from v0

	// order of rectangle vertices is
	// v0 v1
	// v2 v3

	for (sint32 f = 0; f < vectorLen*4; f++)
		output[f] = _swapEndianU32(output[f]);
}

bool LatteBufferCache_LoadRemappedUniforms(LatteDecompilerShader* shader, float* uniformData, bool aluConstDirty, uint32 uniformBufferDirtyMask)
{
	bool hasChange = false;
	if (LatteGPUState.contextNew.SQ_CONFIG.get_DX9_CONSTS())
	{
		// ALU const only
		uint32 shaderAluConst;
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
		// sourced from uniform registers
		if (aluConstDirty && shader->list_remappedUniformEntries_register.size() > 0)
		{
			uint32* aluConstBase = LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + shaderAluConst;
			for (auto it : shader->list_remappedUniformEntries_register)
			{
				uint64* __restrict uniformRegData = (uint64*)(aluConstBase + it.indexOffset / 4);
				uint64* __restrict regDest = (uint64*)((uint8*)uniformData + it.mappedIndexOffset);
				regDest[0] = uniformRegData[0];
				regDest[1] = uniformRegData[1];
			}
			hasChange = true;
		}
		// uniform blocks should read as zero
		for (auto& bufferGroup : shader->list_remappedUniformEntries_bufferGroups)
		{
			if ((uniformBufferDirtyMask&(1<<bufferGroup.bufferId)) == 0)
				continue;
			for (auto& it : bufferGroup.entries)
			{
				uint64* regDest = (uint64*)((uint8*)uniformData + it.mappedIndexOffset);
				regDest[0] = 0;
				regDest[1] = 0;
			}
			hasChange = true;
		}
	}
	else
	{
		// uniform blocks only
		uint32 shaderUniformRegisterOffset;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			shaderUniformRegisterOffset = mmSQ_VTX_UNIFORM_BLOCK_START;
			break;
		case LatteConst::ShaderType::Pixel:
			shaderUniformRegisterOffset = mmSQ_PS_UNIFORM_BLOCK_START;
			break;
		case LatteConst::ShaderType::Geometry:
			shaderUniformRegisterOffset = mmSQ_GS_UNIFORM_BLOCK_START;
			break;
		default:
			UNREACHABLE;
		}
		// sourced from uniform buffers
		if (uniformBufferDirtyMask)
		{
			for (auto& bufferGroup : shader->list_remappedUniformEntries_bufferGroups)
			{
				if ((uniformBufferDirtyMask&(1<<bufferGroup.bufferId)) == 0)
					continue;
				MPTR physicalAddr = LatteGPUState.contextRegister[shaderUniformRegisterOffset + bufferGroup.kcacheBankIdOffset / 4];
				if (physicalAddr)
				{
					uint8* __restrict uniformBase = memory_base + physicalAddr;
					for (auto& it : bufferGroup.entries)
					{
						uint64* __restrict regDest = (uint64*)((uint8*)uniformData + it.mappedIndexOffset);
						uint64* __restrict uniformEntrySrc = (uint64*)(uniformBase + it.indexOffset);
						memcpy(regDest, uniformEntrySrc, 16);
					}
				}
				else
				{
					for (auto& it : bufferGroup.entries)
					{
						uint64* regDest = (uint64*)((uint8*)uniformData + it.mappedIndexOffset);
						regDest[0] = 0;
						regDest[1] = 0;
					}
				}
				hasChange = true;
			}
		}
		// uniform registers should read as zero
		if (aluConstDirty && shader->list_remappedUniformEntries_register.size() > 0)
		{
			for (auto it : shader->list_remappedUniformEntries_register)
			{
				uint64* __restrict regDest = (uint64*)((uint8*)uniformData + it.mappedIndexOffset);
				regDest[0] = 0;
				regDest[1] = 0;
			}
			hasChange = true;
		}
	}
	return hasChange;
}

bool LatteBufferCache_syncGPUUniformBuffers(LatteDecompilerShader* shader, const uint32 uniformBufferRegOffset, LatteConst::ShaderType shaderType, uint32 bufferDirtyMask)
{
	cemu_assert_debug(shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK);
	bool hasChange = false;
	for(const auto& buf : shader->list_quickBufferList)
	{
		sint32 i = buf.index;
		if ((bufferDirtyMask&(1<<i)) == 0)
			continue;
		hasChange = true;
		MPTR physicalAddr = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 0];
		uint32 uniformSize = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 1] + 1;
		if (physicalAddr == MPTR_NULL) [[unlikely]]
		{
			g_renderer->buffer_bindUniformBuffer(shaderType, i, 0, 0);
			continue;
		}
		uniformSize = std::min<uint32>(uniformSize, buf.size);
		uint32 bindOffset = LatteBufferCache_retrieveDataInCache(physicalAddr, uniformSize);
		g_renderer->buffer_bindUniformBuffer(shaderType, i, bindOffset, uniformSize);
	}
	return hasChange;
}

// for detecting when vertex buffer size needs to be extended during incremental rendering
static sint32 s_vtxStateMaxIndex{};
static sint32 s_vtxStateMaxInstance{};

void LatteBufferCache_ProcessQueues()
{
	static uint32 s_syncBufferCounter = 0;

	s_syncBufferCounter++;
	if (s_syncBufferCounter >= 25)
	{
		LatteBufferCache_incrementalCleanup();
		s_syncBufferCounter = 0;
	}
	LatteBufferCache_processDCFlushQueue();
	// process queued deallocations from previous drawcall
	LatteBufferCache_processDeallocations();
}

// upload vertex and uniform buffers and update bindings
void LatteBufferCache_Sync(uint32 maxVtxIndex, uint32 baseInstance, uint32 instanceCount, uint32 attribBufferDirtyMask, uint32 vsUniformBufferDirtyMask, uint32 psUniformBufferDirtyMask, uint32 gsUniformBufferDirtyMask, uint8& stageUniformModifiedMask, bool isIncremental, uint32 attribBufferCleanMask)
{
	LatteFetchShader* parsedFetchShader = LatteSHRC_GetActiveFetchShader();
	cemu_assert_debug(parsedFetchShader);
	uint32 maxInstance = baseInstance + instanceCount - 1;
	const bool l_wyStageTiming = WyPerf_StageTimingEnabled();
	const bool l_wyCmdStats = WyCmdStatsEnabled();

	// todo - vertex attribute offsets may eventually be allowed to change between incremental draws, we should set the attrib dirty bits in that case
	if (isIncremental)
	{
		// dont process flush queue and dont process deallocations yet, we are in the middle of a sequence of drawcalls that (most likely) reuse previous bindings
		uint32 maxInstance = baseInstance + instanceCount - 1;
		bool hasBufferChange = attribBufferDirtyMask != 0;
		attribBufferCleanMask &= ~attribBufferDirtyMask; // dirty always overrides clean
		if ( maxVtxIndex > s_vtxStateMaxIndex )
		{
			attribBufferDirtyMask = 0xFFFFFFFF;
			attribBufferCleanMask = 0;
			s_vtxStateMaxIndex = maxVtxIndex;
		}
		if ( maxInstance > s_vtxStateMaxInstance )
		{
			attribBufferDirtyMask = 0xFFFFFFFF;
			attribBufferCleanMask = 0;
			s_vtxStateMaxInstance = maxInstance;
		}
		if (hasBufferChange)
		{
			s_vtxStateMaxIndex = maxVtxIndex;
			s_vtxStateMaxInstance = maxInstance;
		}
	}
	else
	{
		uint64 wyQ0 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0;
		LatteBufferCache_ProcessQueues();
		if (l_wyStageTiming)
			performanceMonitor.dcSubStageNs[5] += PPCTimer_getRawTsc() - wyQ0;
		s_vtxStateMaxIndex = maxVtxIndex;
		s_vtxStateMaxInstance = maxInstance;
		attribBufferCleanMask = 0;
	}
	attribBufferDirtyMask &= parsedFetchShader->attributeBufferMask;
	attribBufferCleanMask &= parsedFetchShader->attributeBufferMask;
	attribBufferCleanMask &= ~attribBufferDirtyMask;
	const uint32 processMask = attribBufferDirtyMask | attribBufferCleanMask;

	// sync and bind dirty vertex buffers (clean candidates are proven individually, otherwise they fall back to the original path)
	uint64 wyA0 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0; // OE346
	if (processMask != 0)
	{
		uint32* __restrict bufferRegStartPtr = LatteGPUState.contextRegister + mmSQ_VTX_ATTRIBUTE_BLOCK_START;

		Renderer::BindBufferParam bindBufferArray[Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS];
		size_t bindBufferArraySize = 0;

		cemu_assert_debug(parsedFetchShader->bufferGroups.size() < Latte::GPU_LIMITS::NUM_VERTEX_BUFFERS);
		for (auto& bufferGroup : parsedFetchShader->bufferGroups)
		{
			uint32 bufferIndex = bufferGroup.attributeBufferIndex;
			if ((processMask&(1u<<bufferIndex)) == 0)
				continue;
			uint32* __restrict bufferRegs = bufferRegStartPtr + bufferIndex * 7;
			MPTR bufferAddress = bufferRegs[0];
			uint32 bufferStride = (bufferRegs[2] >> 11) & 0xFFFF;
			bindBufferArray[bindBufferArraySize].index = bufferIndex;
			bindBufferArray[bindBufferArraySize].stride = bufferStride;
			bindBufferArray[bindBufferArraySize].guestAddress = bufferAddress;
			// todo - respect buffer max size

			if (bufferAddress == MPTR_NULL) [[unlikely]]
			{
				bindBufferArray[bindBufferArraySize].bindOffset = 0;
				bindBufferArray[bindBufferArraySize].bindSize = 0;
				bindBufferArraySize++;
				continue;
			}

			// get max stride index
			uint32 tmpMaxVtxIndex = bufferGroup.hasVtxIndexAccess ? maxVtxIndex : 0;
			uint32 tmpMaxInstance = bufferGroup.hasInstanceIndexAccess ? maxInstance : 0;
			uint32 maxStrideIndex = std::max<uint32>(tmpMaxVtxIndex, tmpMaxInstance);

			// dont rely on buffer size given by game for upload as it may be very large. Only upload the accessed range
			uint32 fixedBufferSize = bufferStride * (maxStrideIndex) + bufferGroup.totalAttribRangeSize;
			fixedBufferSize = (fixedBufferSize + 127) & ~127;
			uint32 lookupRangeSize = fixedBufferSize;
			if ( lookupRangeSize == 0 )
				lookupRangeSize = 1;
			// Reject a guest range that would overflow 32-bit physical address space before it
			// reaches either the snapshot or RAM cache path (and its page-aligned reserve).
			if ((uint64)bufferAddress + (uint64)lookupRangeSize + 0x3FFull > 0xFFFFFFFFull)
			{
				bindBufferArray[bindBufferArraySize].bindOffset = 0;
				bindBufferArray[bindBufferArraySize].bindSize = 0;
				bindBufferArraySize++;
				continue;
			}

			// VtxDirty: clean command packet -> prove snapshot/watch and the existing ring binding,
			// then skip both the snapshot bind and buffer_bindVertexBuffers entirely.
			if ((attribBufferDirtyMask & (1u << bufferIndex)) == 0)
			{
				if (l_wyCmdStats)
					performanceMonitor.vtxFastCand.fetch_add(1, std::memory_order_relaxed);
				uint32 wyFastCacheOffset = 0;
				const bool wyFastCacheOk = WyVtxDirtyEnabled() &&
					LatteBufferCache_WyFastBindFromSnapshot(bufferIndex, bufferAddress, fixedBufferSize, bufferStride, wyFastCacheOffset);
				const bool wyFastBindingOk = wyFastCacheOk &&
					g_renderer->buffer_wyVertexBindingStillValid(bufferIndex, wyFastCacheOffset, fixedBufferSize, bufferAddress, bufferStride);
				if (wyFastBindingOk)
				{
					if (l_wyCmdStats)
						performanceMonitor.vtxFastHits.fetch_add(1, std::memory_order_relaxed);
					continue;
				}
				if (l_wyCmdStats)
					performanceMonitor.vtxFastDrawFail.fetch_add(1, std::memory_order_relaxed);
				// fall through to the original snapshot/RAM bind path below
			}

#if BOOST_OS_MACOS && defined(ENABLE_VULKAN)
			if(bufferStride % 4 != 0)
			{
				if (g_renderer->GetType() == RendererAPI::Vulkan)
				{
					if (VulkanRenderer* vkRenderer = VulkanRenderer::GetInstance())
					{
						auto fixedBuffer = vkRenderer->buffer_genStrideWorkaroundVertexBuffer(bufferAddress, fixedBufferSize, bufferStride);
						vkRenderer->buffer_bindVertexStrideWorkaroundBuffer(fixedBuffer.first, fixedBuffer.second, bufferIndex, fixedBufferSize);
						continue;
					}
				}
			}
#endif

			// AndWellU: prefer the snapshot captured at GX2SetAttribBuffer time; RAM content of this
			// buffer may already have been overwritten by the game's arena reuse before consumption
			// OE345: uploads deduped per frame inside the snapshot bind path
			uint32 bindOffset;
			// OE396 S1(c): when wysnapoff=1 bypass Wy snapshot binding entirely and use exact upstream cache path
			if (WyPerf_AttribSnapOffEnabled() || !LatteBufferCache_WyBindFromSnapshot(bufferIndex, bufferAddress, lookupRangeSize, &bindOffset))
			{
				uint64 wyR1 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0; // OE347
				bindOffset = LatteBufferCache_retrieveDataInCache(bufferAddress, lookupRangeSize);
				if (l_wyStageTiming)
					performanceMonitor.dcSubStageNs[18] += PPCTimer_getRawTsc() - wyR1; // OE347 retrieve
				performanceMonitor.wyRetCnt++; // OE347
			}
			else
			{
				performanceMonitor.wyBindCnt++; // OE347
			}
			performanceMonitor.dcSubStageNs[19] += 0; // OE347 (wyBind+retrieve per-call kept in 17/18)
			bindBufferArray[bindBufferArraySize].bindOffset = bindOffset;
			bindBufferArray[bindBufferArraySize].bindSize = fixedBufferSize;
			bindBufferArraySize++;
		}
		// update vertex buffer bindings
		uint64 wyV0 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0; // OE347
		if (bindBufferArraySize > 0)
			g_renderer->buffer_bindVertexBuffers({bindBufferArray, bindBufferArraySize});
		if (l_wyStageTiming)
			performanceMonitor.dcSubStageNs[20] += PPCTimer_getRawTsc() - wyV0; // OE347 bindVertexBuffers
	}
	if (l_wyStageTiming)
		performanceMonitor.dcSubStageNs[8] += PPCTimer_getRawTsc() - wyA0; // OE346 attrib bind stage
	uint64 wyN0 = l_wyStageTiming ? PPCTimer_getRawTsc() : 0; // OE346
	// sync uniform buffers
	LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
	LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	// todo - if we AND the shader uniform buffer mask and the dirty mask we can completely skip calling syncGPUUniformBuffers if no relevant buffer was updated
	if (vertexShader && vertexShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
	{
		if (LatteBufferCache_syncGPUUniformBuffers(vertexShader, mmSQ_VTX_UNIFORM_BLOCK_START, LatteConst::ShaderType::Vertex, vsUniformBufferDirtyMask))
			stageUniformModifiedMask |= (1<<VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX);
	}
	if (pixelShader && pixelShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
	{
		if (LatteBufferCache_syncGPUUniformBuffers(pixelShader, mmSQ_PS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Pixel, psUniformBufferDirtyMask))
			stageUniformModifiedMask |= (1<<VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT); // todo - move this enum to Latte?
	}
	if (geometryShader && geometryShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
	{
		if ( LatteBufferCache_syncGPUUniformBuffers(geometryShader, mmSQ_GS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Geometry, gsUniformBufferDirtyMask) )
			stageUniformModifiedMask |= (1<<VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY);
	}
	if (l_wyStageTiming)
		performanceMonitor.dcSubStageNs[9] += PPCTimer_getRawTsc() - wyN0; // OE346 uniform stage
}
