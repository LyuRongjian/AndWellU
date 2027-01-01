#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineStableCache.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/OS/libs/gx2/GX2.h"
#include "config/ActiveSettings.h"
#include "util/helpers/helpers.h"
#include "util/helpers/Serializer.h"
#include <spirv-tools/optimizer.hpp>
#include "Cafe/HW/Latte/Common/RegisterSerializer.h"
#include "HW/Latte/Renderer/RendererCore.h"
#include <algorithm>
#include <fstream>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_set>
#include <vector>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

RendererShaderVk* rectsEmulationGS_generate(LatteDecompilerShader* vertexShader, const LatteContextRegister& latteRegister)
{
	std::string gsSrc;

	gsSrc.append("#version 450\r\n");

	LatteShaderPSInputTable* psInputTable = LatteSHRC_GetPSInputTable();

	// layout
	gsSrc.append("layout(triangles) in;\r\n");
	gsSrc.append("layout(triangle_strip) out;\r\n");
	gsSrc.append("layout(max_vertices = 4) out;\r\n");

	// inputs & outputs
	auto parameterMask = vertexShader->outputParameterMask;
	for (sint32 f = 0; f < 2; f++)
	{
		for (uint32 i = 0; i < 32; i++)
		{
			if ((parameterMask & (1 << i)) == 0)
				continue;
			sint32 vsSemanticId = psInputTable->getVertexShaderOutParamSemanticId(latteRegister.GetRawView(), i);
			if (vsSemanticId < 0)
				continue;
			auto psImport = psInputTable->getPSImportBySemanticId(vsSemanticId);
			if (psImport == nullptr)
				continue;

			gsSrc.append(fmt::format("layout(location = {}) ", psInputTable->getPSImportLocationBySemanticId(vsSemanticId)));
			if (psImport->isFlat)
				gsSrc.append("flat ");
			if (psImport->isNoPerspective)
				gsSrc.append("noperspective ");

			if (f == 0)
				gsSrc.append("in");
			else
				gsSrc.append("out");

			if (f == 0)
				gsSrc.append(fmt::format(" vec4 passParameterSem{}In[];\r\n", vsSemanticId));
			else
				gsSrc.append(fmt::format(" vec4 passParameterSem{}Out;\r\n", vsSemanticId));
		}
	}

	// gen function
	gsSrc.append("vec4 gen4thVertexA(vec4 a, vec4 b, vec4 c)\r\n");
	gsSrc.append("{\r\n");
	gsSrc.append("return b - (c - a);\r\n");
	gsSrc.append("}\r\n");

	gsSrc.append("vec4 gen4thVertexB(vec4 a, vec4 b, vec4 c)\r\n");
	gsSrc.append("{\r\n");
	gsSrc.append("return c - (b - a);\r\n");
	gsSrc.append("}\r\n");

	gsSrc.append("vec4 gen4thVertexC(vec4 a, vec4 b, vec4 c)\r\n");
	gsSrc.append("{\r\n");
	gsSrc.append("return c + (b - a);\r\n");
	gsSrc.append("}\r\n");

	// main
	gsSrc.append("void main()\r\n");
	gsSrc.append("{\r\n");

	// there are two possible winding orders that need different triangle generation:
	// 0 1
	// 2 3
	// and
	// 0 1
	// 3 2
	// all others are just symmetries of these cases

	// we can determine the case by comparing the distance 0<->1 and 0<->2

	gsSrc.append("float dist0_1 = length(gl_in[1].gl_Position.xy - gl_in[0].gl_Position.xy);\r\n");
	gsSrc.append("float dist0_2 = length(gl_in[2].gl_Position.xy - gl_in[0].gl_Position.xy);\r\n");
	gsSrc.append("float dist1_2 = length(gl_in[2].gl_Position.xy - gl_in[1].gl_Position.xy);\r\n");

	// emit vertices
	gsSrc.append("if(dist0_1 > dist0_2 && dist0_1 > dist1_2)\r\n");
	gsSrc.append("{\r\n");
	// p0 to p1 is diagonal
	rectsEmulationGS_outputVerticesCode(gsSrc, vertexShader, psInputTable, 2, 1, 0, 3, "A", latteRegister);
	gsSrc.append("} else if ( dist0_2 > dist0_1 && dist0_2 > dist1_2 ) {\r\n");
	// p0 to p2 is diagonal
	rectsEmulationGS_outputVerticesCode(gsSrc, vertexShader, psInputTable, 1, 2, 0, 3, "B", latteRegister);
	gsSrc.append("} else {\r\n");
	// p1 to p2 is diagonal
	rectsEmulationGS_outputVerticesCode(gsSrc, vertexShader, psInputTable, 0, 1, 2, 3, "C", latteRegister);
	gsSrc.append("}\r\n");

	gsSrc.append("}\r\n");

	auto vkShader = new RendererShaderVk(RendererShader::ShaderType::kGeometry, 0, 0, false, false, gsSrc);
	vkShader->PreponeCompilation(true);
	return vkShader;
}

/* pipeline compiler and cache helper */

extern std::atomic_int g_compiling_pipelines;
extern std::atomic_int g_compiling_pipelines_async;
extern std::atomic_uint64_t g_compiling_pipelines_syncTimeSum;

PipelineCompiler::PipelineCompiler() {};
PipelineCompiler::~PipelineCompiler()
{
	if (m_vkrObjPipeline)
		m_vkrObjPipeline->decRef();
	if (m_renderPassObj)
		m_renderPassObj->decRef();
};

VkFormat PipelineCompiler::GetVertexFormat(Latte::E_HWFMT format)
{
	switch (format)
	{
	case Latte::E_HWFMT::HWFMT_32_32_32_32_FLOAT:
		return VK_FORMAT_R32G32B32A32_UINT;
	case Latte::E_HWFMT::HWFMT_32_32_32_FLOAT:
#ifdef __ANDROID__
		// OE339 (Adreno device lost workaround): 3-component 32-bit vertex input formats are a known
		// hang trigger on Adreno 5xx/6xx (KGSL GPU_COMMAND submit fails with
		// EDEADLK -> VK_ERROR_DEVICE_LOST). Serve the attribute through the
		// 4-component format instead; legal per Vulkan because a vertex input
		// format may declare more components than the shader attribute consumes
		// (the extra component is discarded), and the binding stride covers 4 words.
		return VK_FORMAT_R32G32B32A32_UINT;
#endif // __ANDROID__
		return VK_FORMAT_R32G32B32_UINT;
	case Latte::E_HWFMT::HWFMT_32_32_FLOAT:
		return VK_FORMAT_R32G32_UINT;
	case Latte::E_HWFMT::HWFMT_32_FLOAT:
		return VK_FORMAT_R32_UINT;
	case Latte::E_HWFMT::HWFMT_8_8_8_8:
		return VK_FORMAT_R8G8B8A8_UINT;
	case Latte::E_HWFMT::HWFMT_8_8_8:
		return VK_FORMAT_R8G8B8_UINT;
	case Latte::E_HWFMT::HWFMT_8_8:
		return VK_FORMAT_R8G8_UINT;
	case Latte::E_HWFMT::HWFMT_8:
		return VK_FORMAT_R8_UINT;
	case Latte::E_HWFMT::HWFMT_32_32_32_32:
		return VK_FORMAT_R32G32B32A32_UINT;
	case Latte::E_HWFMT::HWFMT_32_32_32:
#ifdef __ANDROID__
		// OE339 (Adreno device lost workaround): 3-component 32-bit vertex input formats are a known
		// hang trigger on Adreno 5xx/6xx (KGSL GPU_COMMAND submit fails with
		// EDEADLK -> VK_ERROR_DEVICE_LOST). Serve the attribute through the
		// 4-component format instead; legal per Vulkan because a vertex input
		// format may declare more components than the shader attribute consumes
		// (the extra component is discarded), and the binding stride covers 4 words.
		return VK_FORMAT_R32G32B32A32_UINT;
#endif // __ANDROID__
		return VK_FORMAT_R32G32B32_UINT;
	case Latte::E_HWFMT::HWFMT_32_32:
		return VK_FORMAT_R32G32_UINT;
	case Latte::E_HWFMT::HWFMT_32:
		return VK_FORMAT_R32_UINT;
	case Latte::E_HWFMT::HWFMT_16_16_16_16:
		return VK_FORMAT_R16G16B16A16_UINT; // verified to match OpenGL
	case Latte::E_HWFMT::HWFMT_16_16_16:
		return VK_FORMAT_R16G16B16_UINT;
	case Latte::E_HWFMT::HWFMT_16_16:
		return VK_FORMAT_R16G16_UINT;
	case Latte::E_HWFMT::HWFMT_16:
		return VK_FORMAT_R16_UINT;
	case Latte::E_HWFMT::HWFMT_16_16_16_16_FLOAT:
		return VK_FORMAT_R16G16B16A16_UINT; // verified to match OpenGL
	case Latte::E_HWFMT::HWFMT_16_16_16_FLOAT:
		return VK_FORMAT_R16G16B16_UINT;
	case Latte::E_HWFMT::HWFMT_16_16_FLOAT:
		return VK_FORMAT_R16G16_UINT;
	case Latte::E_HWFMT::HWFMT_16_FLOAT:
		return VK_FORMAT_R16_UINT;
	case Latte::E_HWFMT::HWFMT_2_10_10_10:
		return VK_FORMAT_R32_UINT; // verified to match OpenGL
	default:
		cemuLog_log(LogType::Force, "Unsupported vertex format: {:02x}", (uint32)format);
		assert_dbg();
		return VK_FORMAT_UNDEFINED;
	}
}

static size_t GetPipelineCompileQueueSize(); // defined next to the compile thread pool below

static VkBlendOp GetVkBlendOp(Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC combineFunc)
{
	switch (combineFunc)
	{
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::DST_PLUS_SRC:
		return VK_BLEND_OP_ADD;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::SRC_MINUS_DST:
		return VK_BLEND_OP_SUBTRACT;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::MIN_DST_SRC:
		return VK_BLEND_OP_MIN;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::MAX_DST_SRC:
		return VK_BLEND_OP_MAX;
	case Latte::LATTE_CB_BLENDN_CONTROL::E_COMBINEFUNC::DST_MINUS_SRC:
		return VK_BLEND_OP_REVERSE_SUBTRACT;
	default:
		cemu_assert_suspicious();
		return VK_BLEND_OP_ADD;
	}
}

static VkBlendFactor GetVkBlendFactor(Latte::LATTE_CB_BLENDN_CONTROL::E_BLENDFACTOR factor)
{
	const VkBlendFactor factors[] =
	{
		/* 0x00 */ VK_BLEND_FACTOR_ZERO,
		/* 0x01 */ VK_BLEND_FACTOR_ONE,
		/* 0x02 */ VK_BLEND_FACTOR_SRC_COLOR,
		/* 0x03 */ VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
		/* 0x04 */ VK_BLEND_FACTOR_SRC_ALPHA,
		/* 0x05 */ VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
		/* 0x06 */ VK_BLEND_FACTOR_DST_ALPHA,
		/* 0x07 */ VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
		/* 0x08 */ VK_BLEND_FACTOR_DST_COLOR,
		/* 0x09 */ VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
		/* 0x0A */ VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
		/* 0x0B */ VK_BLEND_FACTOR_MAX_ENUM, // todo
		/* 0x0C */ VK_BLEND_FACTOR_MAX_ENUM, // todo
		/* 0x0D */ VK_BLEND_FACTOR_CONSTANT_COLOR,
		/* 0x0E */ VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
		/* 0x0F */ VK_BLEND_FACTOR_SRC1_COLOR,
		/* 0x10 */ VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
		/* 0x11 */ VK_BLEND_FACTOR_SRC1_ALPHA,
		/* 0x12 */ VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
		/* 0x13 */ VK_BLEND_FACTOR_CONSTANT_ALPHA,
		/* 0x14 */ VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA
	};
	cemu_assert_debug((uint32)factor < std::size(factors));
	return factors[(uint32)factor];
}

bool PipelineCompiler::ConsumesBlendConstants(VkBlendFactor blendFactor)
{
	if (blendFactor == VK_BLEND_FACTOR_CONSTANT_COLOR ||
		blendFactor == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR ||
		blendFactor == VK_BLEND_FACTOR_CONSTANT_ALPHA ||
		blendFactor == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA)
		return true;
	return false;
}

void PipelineCompiler::CreateDescriptorSetLayout(VulkanRenderer* vkRenderer, LatteDecompilerShader* shader, VkDescriptorSetLayout& layout, PipelineInfo* vkrPipelineInfo)
{
	// create vertex shader descriptor set
	std::vector<VkDescriptorSetLayoutBinding> descriptorSetLayoutBindings;

	VkShaderStageFlags stageFlags = 0;
	uint32 stageIndex = 0;
	if (shader->shaderType == LatteConst::ShaderType::Vertex)
	{
		stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
		stageIndex = VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX;
	}
	else if (shader->shaderType == LatteConst::ShaderType::Pixel)
	{
		stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		stageIndex = VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT;
	}
	else if (shader->shaderType == LatteConst::ShaderType::Geometry)
	{
		stageFlags = VK_SHADER_STAGE_GEOMETRY_BIT;
		stageIndex = VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY;
	}
	// attributes
	// -> not part of descriptor

	// textures
	sint32 textureBindingBase = shader->resourceMapping.getTextureBaseBindingPoint();
	if (textureBindingBase >= 0)
	{
		sint32 textureCount = shader->resourceMapping.getTextureCount();
		for (sint32 i = 0; i < textureCount; i++)
		{
			VkDescriptorSetLayoutBinding entry{};
			entry.binding = (uint32)textureBindingBase + i;
			entry.descriptorCount = 1;
			entry.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			entry.pImmutableSamplers = nullptr;
			entry.stageFlags = stageFlags;
			descriptorSetLayoutBindings.emplace_back(entry);
		}
	}

	// uniform buffers
	if (shader->resourceMapping.uniformVarsBufferBindingPoint >= 0)
	{
		VkDescriptorSetLayoutBinding entry{};
		entry.binding = shader->resourceMapping.uniformVarsBufferBindingPoint;
		entry.descriptorCount = 1;
		entry.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		entry.pImmutableSamplers = nullptr;
		entry.stageFlags = stageFlags;
		descriptorSetLayoutBindings.emplace_back(entry);
	}

	for (sint32 i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
	{
		if (shader->resourceMapping.uniformBuffersBindingPoint[i] >= 0)
		{
			VkDescriptorSetLayoutBinding entry{};
			entry.binding = shader->resourceMapping.uniformBuffersBindingPoint[i];
			entry.descriptorCount = 1;
			entry.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			entry.pImmutableSamplers = nullptr;
			entry.stageFlags = stageFlags;
			descriptorSetLayoutBindings.emplace_back(entry);

			vkrPipelineInfo->dynamicOffsetInfo.list_uniformBuffers[stageIndex].emplace_back((uint8)i);
		}
	}

	// storage buffer for TF
	if (shader->resourceMapping.tfStorageBindingPoint >= 0)
	{
		VkDescriptorSetLayoutBinding entry{};
		entry.binding = shader->resourceMapping.tfStorageBindingPoint;
		entry.descriptorCount = 1;
		entry.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		entry.pImmutableSamplers = nullptr;
		entry.stageFlags = stageFlags;
		descriptorSetLayoutBindings.emplace_back(entry);
	}

	if (shader->resourceMapping.uniformVarsBufferBindingPoint >= 0)
		vkrPipelineInfo->dynamicOffsetInfo.hasUniformVar[stageIndex] = true;
	if (shader->resourceMapping.hasUniformBuffers())
		vkrPipelineInfo->dynamicOffsetInfo.hasUniformBuffers[stageIndex] = true;

	VkDescriptorSetLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = descriptorSetLayoutBindings.size();
	layoutInfo.pBindings = descriptorSetLayoutBindings.data();

	if (vkCreateDescriptorSetLayout(vkRenderer->m_logicalDevice, &layoutInfo, nullptr, &layout) != VK_SUCCESS)
		vkRenderer->UnrecoverableError(fmt::format("Failed to create descriptor set layout for shader {0:#x}", shader->baseHash).c_str());
}

bool PipelineCompiler::InitShaderStages(VulkanRenderer* vkRenderer, RendererShaderVk* vkVertexShader, RendererShaderVk* vkPixelShader, RendererShaderVk* vkGeometryShader)
{
	// prepare shader stages
	cemu_assert_debug(vkVertexShader == nullptr || vkVertexShader->IsCompiled());
	cemu_assert_debug(vkPixelShader == nullptr || vkPixelShader->IsCompiled());
	cemu_assert_debug(vkGeometryShader == nullptr || vkGeometryShader->IsCompiled());

	if ((vkVertexShader && vkVertexShader->GetShaderModule() == VK_NULL_HANDLE) ||
		(vkGeometryShader && vkGeometryShader->GetShaderModule() == VK_NULL_HANDLE) ||
		(vkPixelShader && vkPixelShader->GetShaderModule() == VK_NULL_HANDLE))
	{
		cemuLog_log(LogType::Force, "Vulkan-Info: Pipeline creation failed due to invalid shader(s)");
		return false;
	}

	if (vkVertexShader)
		shaderStages.emplace_back(vkRenderer->CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, vkVertexShader->GetShaderModule(), "main"));

	if (vkGeometryShader)
		shaderStages.emplace_back(vkRenderer->CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_GEOMETRY_BIT, vkGeometryShader->GetShaderModule(), "main"));
	else if (m_rectEmulationGS)
		shaderStages.emplace_back(vkRenderer->CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_GEOMETRY_BIT, m_rectEmulationGS->GetShaderModule(), "main"));

	if (vkPixelShader)
	{
		bool omitFragmentStage = false;
		// Generic standard-Vulkan depth-only FS omission guarded by WySpirvDepthOnlyGuard.
		// Default ON on Android; opt-out via debug.andwellu.depthonlyskip=0.
		static const bool s_depthOnlySkip = []() {
#if defined(__ANDROID__)
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.depthonlyskip", p) > 0 && p[0] == '0')
				return false;
			return true;
#else
			return false;
#endif
		}();
		if (s_depthOnlySkip && m_renderPassObj)
		{
			bool hasColorAtt = false;
			for (size_t i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
			{
				if (m_renderPassObj->GetColorFormat(i) != VK_FORMAT_UNDEFINED)
				{
					hasColorAtt = true;
					break;
				}
			}
			const bool hasDepthAtt = (m_renderPassObj->GetDepthFormat() != VK_FORMAT_UNDEFINED);
			const bool singleSampleNoCoverage =
				multisampling.rasterizationSamples == VK_SAMPLE_COUNT_1_BIT &&
				multisampling.sampleShadingEnable == VK_FALSE &&
				multisampling.alphaToCoverageEnable == VK_FALSE &&
				multisampling.alphaToOneEnable == VK_FALSE;
			if (!hasColorAtt && hasDepthAtt && singleSampleNoCoverage && !colorBlending.logicOpEnable)
			{
				if (vkPixelShader->IsPureColorOutputOnly())
				{
					omitFragmentStage = true;
					static std::atomic<uint32> s_omitLogCnt{ 0 };
					const uint32 idx = s_omitLogCnt.fetch_add(1, std::memory_order_relaxed);
					if (idx < 24 || (idx % 200) == 0)
						cemuLog_log(LogType::Force, "WYDEPTHONLYSKIP #{}: omit FS ps={:016x} vs={:016x} df={}",
							idx, vkPixelShader->GetBaseHash(), vkVertexShader ? vkVertexShader->GetBaseHash() : 0ULL,
							(uint32)m_renderPassObj->GetDepthFormat());
				}
				else
				{
					static std::atomic<uint32> s_rejLogCnt{ 0 };
					const uint32 idx = s_rejLogCnt.fetch_add(1, std::memory_order_relaxed);
					if (idx < 16)
						cemuLog_log(LogType::Force, "WYDEPTHONLYSKIP reject #{}: ps={:016x} reason={} detail={}",
							idx, vkPixelShader->GetBaseHash(), vkPixelShader->GetDepthOnlyRejectReason(), vkPixelShader->GetDepthOnlyRejectDetail());
				}
			}
		}
		if (!omitFragmentStage)
			shaderStages.emplace_back(vkRenderer->CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_FRAGMENT_BIT, vkPixelShader->GetShaderModule(), "main"));
	}

	return true;
}

void PipelineCompiler::InitVertexInputState(const LatteContextRegister& latteRegister, LatteDecompilerShader* vertexShader, LatteFetchShader* fetchShader)
{
	vertexInputAttributeDescription.reserve(16);
	vertexInputBindingDescription.reserve(fetchShader->bufferGroups.size());

	for (auto& bufferGroup : fetchShader->bufferGroups)
	{
		std::optional<LatteConst::VertexFetchType2> fetchType;
		std::optional<uint32> bufferInstanceDivisor; // instance divisor for this buffer

		for (sint32 j = 0; j < bufferGroup.attribCount; ++j)
		{
			auto& attr = bufferGroup.attrib[j];

			uint32 semanticId = vertexShader->resourceMapping.attributeMapping[attr.semanticId];
			if (semanticId == (uint32)-1)
				continue; // attribute not used?

			VkVertexInputAttributeDescription entry{};
			entry.location = semanticId;
			entry.offset = attr.offset;
			entry.binding = attr.attributeBufferIndex;
			entry.format = GetVertexFormat(attr.format);
			vertexInputAttributeDescription.emplace_back(entry);

			if (fetchType.has_value())
				cemu_assert_debug(fetchType == attr.fetchType);
			else
				fetchType = attr.fetchType;

			if (attr.fetchType == LatteConst::INSTANCE_DATA)
			{
				uint32 divisor = attr.GetInstanceDivisor(latteRegister.GetRawView());
				cemu_assert_debug(!bufferInstanceDivisor.has_value() || bufferInstanceDivisor == divisor); // Latte can set different divisors per attribute and thus have more than one divisor per buffer, but we don't support this yet
				bufferInstanceDivisor = divisor;
			}
		}

		uint32 bufferIndex = bufferGroup.attributeBufferIndex;
		uint32 bufferBaseRegisterIndex = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufferIndex * 7;
		uint32 bufferStride = (latteRegister.GetRawView()[bufferBaseRegisterIndex + 2] >> 11) & 0xFFFF;

		VkVertexInputBindingDescription entry{};
#if BOOST_OS_MACOS
		if (bufferStride % 4 != 0) {
			bufferStride = bufferStride + (4-(bufferStride % 4));
		}
#endif
		entry.stride = bufferStride;
		if (!fetchType.has_value() || fetchType == LatteConst::VertexFetchType2::VERTEX_DATA)
			entry.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
		else if (fetchType == LatteConst::VertexFetchType2::INSTANCE_DATA)
			entry.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
		else
		{
			cemu_assert(false);
		}
		entry.binding = bufferIndex;
		vertexInputBindingDescription.emplace_back(entry);

		if (bufferInstanceDivisor.has_value() && entry.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE && bufferStride != 0 && bufferInstanceDivisor != 1)
		{
			uint32 instanceDivisor = *bufferInstanceDivisor;
			auto vkRenderer = VulkanRenderer::GetInstance();
			if (instanceDivisor == 0 || instanceDivisor > 0xFFFF || !vkRenderer->m_featureControl.deviceExtensions.vertex_attribute_divisor)
			{
				cemuLog_log(LogType::Force, "Vulkan: Unsupported vertex attribute divisor {}", instanceDivisor);
			}
			else
				m_vertexInputBindingDivisors.push_back({bufferIndex, instanceDivisor});
		}
	}

	vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vertexInputInfo.vertexBindingDescriptionCount = vertexInputBindingDescription.size();
	vertexInputInfo.pVertexBindingDescriptions = vertexInputBindingDescription.data();
	vertexInputInfo.vertexAttributeDescriptionCount = vertexInputAttributeDescription.size();
	vertexInputInfo.pVertexAttributeDescriptions = vertexInputAttributeDescription.data();
	if (!m_vertexInputBindingDivisors.empty())
	{
		m_vertexInputDivisorState.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR;
		m_vertexInputDivisorState.vertexBindingDivisorCount = static_cast<uint32>(m_vertexInputBindingDivisors.size());
		m_vertexInputDivisorState.pVertexBindingDivisors = m_vertexInputBindingDivisors.data();
		vertexInputInfo.pNext = &m_vertexInputDivisorState;
	}
}

void PipelineCompiler::InitInputAssemblyState(const Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode)
{
	inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	inputAssembly.primitiveRestartEnable = VK_TRUE;
	switch (primitiveMode)
	{
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::POINTS:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
		inputAssembly.primitiveRestartEnable = false;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINES:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
		inputAssembly.primitiveRestartEnable = false;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINE_STRIP:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINE_LOOP:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; // line loops are emulated as line strips with an extra connecting strip at the end
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::LINE_STRIP_ADJACENT: // Tropical Freeze level 3-6
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::TRIANGLES:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		inputAssembly.primitiveRestartEnable = false;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::TRIANGLE_FAN:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::TRIANGLE_STRIP:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::QUADS:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; // quads are emulated as 2 triangles
		inputAssembly.primitiveRestartEnable = false;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::QUAD_STRIP:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; // quad strips are emulated as (count-2)/2 triangles
		inputAssembly.primitiveRestartEnable = false;
		break;
	case Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::RECTS:
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; // rects are emulated as 2 triangles
		inputAssembly.primitiveRestartEnable = false;
		break;
	default:
		cemuLog_logDebug(LogType::Force, "Vulkan-Unsupported: Graphics pipeline with primitive mode {} created", primitiveMode);
		cemu_assert_debug(false);
	}
}

void PipelineCompiler::InitViewportState()
{
	viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;
}

void PipelineCompiler::InitRasterizerState(const LatteContextRegister& latteRegister, VulkanRenderer* vkRenderer, bool isPrimitiveRect, bool& usesDepthBias)
{
	// polygon control
	const auto& polygonControlReg = latteRegister.PA_SU_SC_MODE_CNTL;
	const auto frontFace = polygonControlReg.get_FRONT_FACE();
	uint32 cullFront = polygonControlReg.get_CULL_FRONT();
	uint32 cullBack = polygonControlReg.get_CULL_BACK();
	uint32 polyOffsetFrontEnable = polygonControlReg.get_OFFSET_FRONT_ENABLED();

	cemu_assert_debug(LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_ZCLIP_NEAR_DISABLE() == LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_ZCLIP_FAR_DISABLE()); // near or far clipping can be disabled individually
	bool zClipEnable = LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_ZCLIP_FAR_DISABLE() == false;

	// z-clipping
	rasterizerExt.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT;
	rasterizerExt.depthClipEnable = zClipEnable;
	rasterizerExt.flags = 0;

	rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterizer.rasterizerDiscardEnable = LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL();
	rasterizer.pNext = VulkanRenderer::GetInstance()->m_featureControl.deviceExtensions.depth_clip_enable ? &rasterizerExt : nullptr;
	// GX2SetSpecialState(0, true) workaround
	if (!LatteGPUState.contextNew.PA_CL_VTE_CNTL.get_VPORT_X_OFFSET_ENA())
		rasterizer.rasterizerDiscardEnable = false;

	rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
	if (vkRenderer->m_featureControl.deviceExtensions.nv_fill_rectangle && isPrimitiveRect)
		rasterizer.polygonMode = VK_POLYGON_MODE_FILL_RECTANGLE_NV;

	rasterizer.depthClampEnable = VK_TRUE; // depth clamping is always enabled

	rasterizer.lineWidth = 1.0f; // TODO -> mmPA_SU_LINE_CNTL

	usesDepthBias = polyOffsetFrontEnable;
	if (polyOffsetFrontEnable)
	{
		rasterizer.depthBiasEnable = VK_TRUE;
		// initialize to zero, set dynamically via vkCmdSetDepthBias
		rasterizer.depthBiasConstantFactor = 0.0f;
		rasterizer.depthBiasSlopeFactor = 0.0f;
		rasterizer.depthBiasClamp = 0.0f;
	}
	else
		rasterizer.depthBiasEnable = VK_FALSE;

	// todo - how does culling behave with rects?
	// right now we just assume that their winding is always CW
	if (isPrimitiveRect)
	{
		if (frontFace == Latte::LATTE_PA_SU_SC_MODE_CNTL::E_FRONTFACE::CW)
			cullFront = cullBack;
		else
			cullBack = cullFront;
	}

	if (cullFront && cullBack)
		rasterizer.cullMode = VK_CULL_MODE_FRONT_AND_BACK;
	else if (cullFront)
		rasterizer.cullMode = VK_CULL_MODE_FRONT_BIT;
	else if (cullBack)
		rasterizer.cullMode = VK_CULL_MODE_BACK_BIT;
	else
		rasterizer.cullMode = VK_CULL_MODE_NONE;

	if (frontFace == Latte::LATTE_PA_SU_SC_MODE_CNTL::E_FRONTFACE::CCW)
		rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	else
		rasterizer.frontFace = VK_FRONT_FACE_CLOCKWISE;

	// multisampling
	multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisampling.sampleShadingEnable = VK_FALSE;
	multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
}

bool _IsVkIntegerFormat(VkFormat fmt)
{
	return
		// 8bit integer formats
		fmt == VK_FORMAT_R8_UINT || fmt == VK_FORMAT_R8_SINT ||
		fmt == VK_FORMAT_R8G8_UINT || fmt == VK_FORMAT_R8G8_SINT ||
		fmt == VK_FORMAT_R8G8B8_UINT || fmt == VK_FORMAT_R8G8B8_SINT ||
		fmt == VK_FORMAT_R8G8B8A8_UINT || fmt == VK_FORMAT_R8G8B8A8_SINT ||
		fmt == VK_FORMAT_B8G8R8A8_UINT || fmt == VK_FORMAT_B8G8R8A8_SINT ||
		// 16bit integer formats
		fmt == VK_FORMAT_R16_UINT || fmt == VK_FORMAT_R16_SINT ||
		fmt == VK_FORMAT_R16G16_UINT || fmt == VK_FORMAT_R16G16_SINT ||
		fmt == VK_FORMAT_R16G16B16_UINT || fmt == VK_FORMAT_R16G16B16_SINT ||
		fmt == VK_FORMAT_R16G16B16A16_UINT || fmt == VK_FORMAT_R16G16B16A16_SINT ||
		// 32bit integer formats
		fmt == VK_FORMAT_R32_UINT || fmt == VK_FORMAT_R32_SINT ||
		fmt == VK_FORMAT_R32G32_UINT || fmt == VK_FORMAT_R32G32_SINT ||
		fmt == VK_FORMAT_R32G32B32_UINT || fmt == VK_FORMAT_R32G32B32_SINT ||
		fmt == VK_FORMAT_R32G32B32A32_UINT || fmt == VK_FORMAT_R32G32B32A32_SINT;
}


void PipelineCompiler::InitBlendState(const LatteContextRegister& latteRegister, PipelineInfo* pipelineInfo, bool& usesBlendConstants, VKRObjectRenderPass* renderPassObj)
{
	const Latte::LATTE_CB_COLOR_CONTROL& colorControlReg = latteRegister.CB_COLOR_CONTROL;
	uint32 blendEnableMask = colorControlReg.get_BLEND_MASK();
	uint32 renderTargetMask = latteRegister.CB_TARGET_MASK.get_MASK();

	usesBlendConstants = false;

	for (size_t i = 0; i < colorBlendAttachments.size(); i++)
	{
		auto& entry = colorBlendAttachments[i];
		if (((blendEnableMask & (1 << i))) != 0)
			entry.blendEnable = VK_TRUE;
		else
			entry.blendEnable = VK_FALSE;

		if (entry.blendEnable != VK_FALSE && _IsVkIntegerFormat(renderPassObj->GetColorFormat(i)))
		{
			// force-disable blending for integer formats
			entry.blendEnable = VK_FALSE;
		}
		
		const auto& blendControlReg = latteRegister.CB_BLENDN_CONTROL[i];

		entry.colorWriteMask = (renderTargetMask >> (i * 4)) & 0xF;
		if (pipelineInfo && pipelineInfo->pixelShader && ((pipelineInfo->pixelShader->pixelColorOutputMask & (1u << i)) == 0))
		{
			entry.colorWriteMask = 0;
			entry.blendEnable = VK_FALSE;
		}
		entry.colorBlendOp = GetVkBlendOp(blendControlReg.get_COLOR_COMB_FCN());
		entry.srcColorBlendFactor = GetVkBlendFactor(blendControlReg.get_COLOR_SRCBLEND());
		entry.dstColorBlendFactor = GetVkBlendFactor(blendControlReg.get_COLOR_DSTBLEND());
		if (blendControlReg.get_SEPARATE_ALPHA_BLEND())
		{
			entry.alphaBlendOp = GetVkBlendOp(blendControlReg.get_ALPHA_COMB_FCN());
			entry.srcAlphaBlendFactor = GetVkBlendFactor(blendControlReg.get_ALPHA_SRCBLEND());
			entry.dstAlphaBlendFactor = GetVkBlendFactor(blendControlReg.get_ALPHA_DSTBLEND());
		}
		else
		{
			entry.alphaBlendOp = entry.colorBlendOp;
			entry.srcAlphaBlendFactor = entry.srcColorBlendFactor;
			entry.dstAlphaBlendFactor = entry.dstColorBlendFactor;
		}

		usesBlendConstants |= ConsumesBlendConstants(entry.srcColorBlendFactor);
		usesBlendConstants |= ConsumesBlendConstants(entry.dstColorBlendFactor);
		usesBlendConstants |= ConsumesBlendConstants(entry.srcAlphaBlendFactor);
		usesBlendConstants |= ConsumesBlendConstants(entry.dstAlphaBlendFactor);
	}

	// setup VkPipelineColorBlendStateCreateInfo
	colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;

	const auto logicOp = colorControlReg.get_ROP();
	if (logicOp == Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::COPY)
	{
		colorBlending.logicOpEnable = VK_FALSE;
		colorBlending.logicOp = VK_LOGIC_OP_COPY;
	}
	else
	{
		colorBlending.logicOpEnable = VK_TRUE;
		switch (logicOp)
		{
		case Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::SET:
			colorBlending.logicOp = VK_LOGIC_OP_SET;
			break;
		case Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::CLEAR:
			colorBlending.logicOp = VK_LOGIC_OP_CLEAR;
			break;
		case Latte::LATTE_CB_COLOR_CONTROL::E_LOGICOP::OR:
			colorBlending.logicOp = VK_LOGIC_OP_OR;
			break;
		default:
			colorBlending.logicOp = VK_LOGIC_OP_COPY;
			cemu_assert_unimplemented();
		}
	}

	colorBlending.attachmentCount = colorBlendAttachments.size();
	colorBlending.pAttachments = colorBlendAttachments.data();

	// we use VK_DYNAMIC_STATE_BLEND_CONSTANTS, the blend constants here don't matter
	colorBlending.blendConstants[0] = 0;
	colorBlending.blendConstants[1] = 0;
	colorBlending.blendConstants[2] = 0;
	colorBlending.blendConstants[3] = 0;
}

void PipelineCompiler::InitDescriptorSetLayouts(VulkanRenderer* vkRenderer, PipelineInfo* vkrPipelineInfo, LatteDecompilerShader* vertexShader, LatteDecompilerShader* pixelShader, LatteDecompilerShader* geometryShader)
{
	auto vkObjPipeline = vkrPipelineInfo->m_vkrObjPipeline;

	if (vertexShader)
	{
		cemu_assert_debug(descriptorSetLayoutCount == 0);
		CreateDescriptorSetLayout(vkRenderer, vertexShader, descriptorSetLayout[descriptorSetLayoutCount], vkrPipelineInfo);
		vkObjPipeline->m_vertexDSL = descriptorSetLayout[descriptorSetLayoutCount];
		descriptorSetLayoutCount++;
	}

	if (pixelShader)
	{
		cemu_assert_debug(descriptorSetLayoutCount == 1);
		CreateDescriptorSetLayout(vkRenderer, pixelShader, descriptorSetLayout[descriptorSetLayoutCount], vkrPipelineInfo);
		vkObjPipeline->m_pixelDSL = descriptorSetLayout[descriptorSetLayoutCount];
		descriptorSetLayoutCount++;
	}
	else if (geometryShader)
	{
		// if no pixel shader is present, create empty placeholder descriptor set layout (geometry shader set must be at index 2)
		VkDescriptorSetLayoutCreateInfo layoutInfo = {};
		layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		layoutInfo.bindingCount = 0;
		layoutInfo.pBindings = nullptr;
		if (vkCreateDescriptorSetLayout(vkRenderer->m_logicalDevice, &layoutInfo, nullptr, &descriptorSetLayout[descriptorSetLayoutCount]) != VK_SUCCESS)
			vkRenderer->UnrecoverableError(fmt::format("Failed to create placeholder descriptor set layout for shader {0:#x}", geometryShader->baseHash).c_str());
		descriptorSetLayoutCount++;
	}

	if (geometryShader)
	{
		cemu_assert_debug(descriptorSetLayoutCount == 2);
		CreateDescriptorSetLayout(vkRenderer, geometryShader, descriptorSetLayout[descriptorSetLayoutCount], vkrPipelineInfo);
		vkObjPipeline->m_geometryDSL = descriptorSetLayout[descriptorSetLayoutCount];
		descriptorSetLayoutCount++;
	}
}

void PipelineCompiler::InitDepthStencilState()
{
	// get depth control parameters
	bool depthEnable = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_Z_ENABLE();
	auto depthFunc = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_Z_FUNC();
	bool depthWriteEnable = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_Z_WRITE_ENABLE();

	// setup VkPipelineDepthStencilStateCreateInfo
	depthStencilState.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	depthStencilState.depthTestEnable = depthEnable ? VK_TRUE : VK_FALSE;
	depthStencilState.depthWriteEnable = depthWriteEnable ? VK_TRUE : VK_FALSE;

	static const VkCompareOp vkDepthCompareTable[8] =
	{
		VK_COMPARE_OP_NEVER,
		VK_COMPARE_OP_LESS,
		VK_COMPARE_OP_EQUAL,
		VK_COMPARE_OP_LESS_OR_EQUAL,
		VK_COMPARE_OP_GREATER,
		VK_COMPARE_OP_NOT_EQUAL,
		VK_COMPARE_OP_GREATER_OR_EQUAL,
		VK_COMPARE_OP_ALWAYS
	};

	depthStencilState.depthCompareOp = vkDepthCompareTable[(size_t)depthFunc];

	depthStencilState.depthBoundsTestEnable = false; // todo
	depthStencilState.minDepthBounds = 0.0f;
	depthStencilState.maxDepthBounds = 1.0f;

	// get stencil control parameters
	bool stencilEnable = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_ENABLE();
	bool backStencilEnable = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_BACK_STENCIL_ENABLE();
	auto frontStencilFunc = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_FUNC_F();
	auto frontStencilZPass = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_ZPASS_F();
	auto frontStencilZFail = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_ZFAIL_F();
	auto frontStencilFail = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_FAIL_F();
	auto backStencilFunc = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_FUNC_B();
	auto backStencilZPass = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_ZPASS_B();
	auto backStencilZFail = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_ZFAIL_B();
	auto backStencilFail = LatteGPUState.contextNew.DB_DEPTH_CONTROL.get_STENCIL_FAIL_B();
	// get stencil control parameters
	uint32 stencilCompareMaskFront = LatteGPUState.contextNew.DB_STENCILREFMASK.get_STENCILMASK_F();
	uint32 stencilWriteMaskFront = LatteGPUState.contextNew.DB_STENCILREFMASK.get_STENCILWRITEMASK_F();
	uint32 stencilRefFront = LatteGPUState.contextNew.DB_STENCILREFMASK.get_STENCILREF_F();
	uint32 stencilCompareMaskBack = LatteGPUState.contextNew.DB_STENCILREFMASK_BF.get_STENCILMASK_B();
	uint32 stencilWriteMaskBack = LatteGPUState.contextNew.DB_STENCILREFMASK_BF.get_STENCILWRITEMASK_B();
	uint32 stencilRefBack = LatteGPUState.contextNew.DB_STENCILREFMASK_BF.get_STENCILREF_B();

	static const VkStencilOp stencilOpTable[8] = {
		VK_STENCIL_OP_KEEP,
		VK_STENCIL_OP_ZERO,
		VK_STENCIL_OP_REPLACE,
		VK_STENCIL_OP_INCREMENT_AND_CLAMP,
		VK_STENCIL_OP_DECREMENT_AND_CLAMP,
		VK_STENCIL_OP_INVERT,
		VK_STENCIL_OP_INCREMENT_AND_WRAP,
		VK_STENCIL_OP_DECREMENT_AND_WRAP
	};

	depthStencilState.stencilTestEnable = stencilEnable ? VK_TRUE : VK_FALSE;

	depthStencilState.front.reference = stencilRefFront;
	depthStencilState.front.compareMask = stencilCompareMaskFront;
	depthStencilState.front.writeMask = stencilWriteMaskFront;
	depthStencilState.front.compareOp = vkDepthCompareTable[(size_t)frontStencilFunc];
	depthStencilState.front.depthFailOp = stencilOpTable[(size_t)frontStencilZFail];
	depthStencilState.front.failOp = stencilOpTable[(size_t)frontStencilFail];
	depthStencilState.front.passOp = stencilOpTable[(size_t)frontStencilZPass];

	if (backStencilEnable)
	{
		depthStencilState.back.reference = stencilRefBack;
		depthStencilState.back.compareMask = stencilCompareMaskBack;
		depthStencilState.back.writeMask = stencilWriteMaskBack;
		depthStencilState.back.compareOp = vkDepthCompareTable[(size_t)backStencilFunc];
		depthStencilState.back.depthFailOp = stencilOpTable[(size_t)backStencilZFail];
		depthStencilState.back.failOp = stencilOpTable[(size_t)backStencilFail];
		depthStencilState.back.passOp = stencilOpTable[(size_t)backStencilZPass];
	}
	else
	{
		depthStencilState.back.reference = stencilRefFront;
		depthStencilState.back.compareMask = stencilCompareMaskFront;
		depthStencilState.back.writeMask = stencilWriteMaskFront;
		depthStencilState.back.compareOp = vkDepthCompareTable[(size_t)frontStencilFunc];
		depthStencilState.back.depthFailOp = stencilOpTable[(size_t)frontStencilZFail];
		depthStencilState.back.failOp = stencilOpTable[(size_t)frontStencilFail];
		depthStencilState.back.passOp = stencilOpTable[(size_t)frontStencilZPass];
	}
}

void PipelineCompiler::InitDynamicState(PipelineInfo* pipelineInfo, bool usesBlendConstants, bool usesDepthBias)
{

	if (usesBlendConstants)
	{
		dynamicStates.emplace_back(VK_DYNAMIC_STATE_BLEND_CONSTANTS);
		pipelineInfo->usesBlendConstants = true;
	}
	if (usesDepthBias)
	{
		dynamicStates.emplace_back(VK_DYNAMIC_STATE_DEPTH_BIAS);
		pipelineInfo->usesDepthBias = true;
	}
	if (VulkanRenderer::GetInstance()->UseAttachmentFeedbackLoop())
	{
		dynamicStates.emplace_back(VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT);
	}

	dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamicState.dynamicStateCount = dynamicStates.size();
	dynamicState.pDynamicStates = dynamicStates.data();
}

bool PipelineCompiler::InitFromCurrentGPUState(PipelineInfo* pipelineInfo, const LatteContextRegister& latteRegister, VKRObjectRenderPass* renderPassObj, bool requireRobustBufferAccess)
{
	VulkanRenderer* vkRenderer = VulkanRenderer::GetInstance();

	// ##########################################################################################################################################
	bool isPrimitiveRect = false;
	const auto primitiveMode = latteRegister.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
	isPrimitiveRect = (primitiveMode == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::RECTS);

	m_fetchShader = pipelineInfo->fetchShader;
	m_vkVertexShader = pipelineInfo->vertexShaderVk;
	m_vkPixelShader = pipelineInfo->pixelShaderVk;
	m_vkGeometryShader = pipelineInfo->geometryShaderVk;
	m_vkrObjPipeline = pipelineInfo->m_vkrObjPipeline;
	m_renderPassObj = renderPassObj;
	m_requestRobustBufferAccess = requireRobustBufferAccess;

	// if required generate RECT emulation geometry shader
	if (!vkRenderer->m_featureControl.deviceExtensions.nv_fill_rectangle && isPrimitiveRect)
	{
		cemu_assert(m_vkGeometryShader == nullptr); // todo - handle cases where the game already provides a GS
		m_rectEmulationGS = rectsEmulationGS_generate(pipelineInfo->vertexShader, latteRegister);
		pipelineInfo->rectEmulationGS = m_rectEmulationGS;
	}

	// ##########################################################################################################################################

	pipelineInfo->primitiveMode = primitiveMode;
	InitVertexInputState(latteRegister, pipelineInfo->vertexShader, pipelineInfo->fetchShader);
	InitInputAssemblyState(primitiveMode);
	InitViewportState();
	bool usesDepthBias = false;
	InitRasterizerState(latteRegister, vkRenderer, isPrimitiveRect, usesDepthBias);
	bool usesBlendConstants = false;
	InitBlendState(latteRegister, pipelineInfo, usesBlendConstants, renderPassObj);
	InitDescriptorSetLayouts(vkRenderer, pipelineInfo, pipelineInfo->vertexShader, pipelineInfo->pixelShader, pipelineInfo->geometryShader);

	// ##########################################################################################################################################

	VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
	pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipelineLayoutInfo.setLayoutCount = descriptorSetLayoutCount;
	pipelineLayoutInfo.pSetLayouts = descriptorSetLayout;
	pipelineLayoutInfo.pPushConstantRanges = nullptr;
	pipelineLayoutInfo.pushConstantRangeCount = 0;

	VkResult result = vkCreatePipelineLayout(vkRenderer->m_logicalDevice, &pipelineLayoutInfo, nullptr, &m_pipelineLayout);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to create pipeline layout: {}", result);
		return false;
	}

	// ###################################################

	InitDepthStencilState();

	// ##########################################################################################################################################

	InitDynamicState(pipelineInfo, usesBlendConstants, usesDepthBias);

	// ##########################################################################################################################################

	pipelineInfo->m_vkrObjPipeline->m_pipelineLayout = m_pipelineLayout;

	// increment ref counter for vkrObjPipeline and renderpass object to make sure they dont get released while we are using them
	m_vkrObjPipeline->incRef();
	m_renderPassObj->incRef();
	return true;
}

VkPipeline PipelineCompiler::BuildWySubpassVariant(PipelineInfo* pipelineInfo, const LatteContextRegister& latteRegister, VKRObjectRenderPass* rp2, uint32 subpassIdx, VkPipelineLayout layoutOverride, VkShaderModule fragOverride, bool requireRobustBufferAccess)
{
	if (!pipelineInfo || !rp2 || rp2->m_renderPass == VK_NULL_HANDLE || layoutOverride == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;
	VulkanRenderer* vkRenderer = VulkanRenderer::GetInstance();
	const auto primitiveMode = latteRegister.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
	if (primitiveMode == Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE::RECTS || pipelineInfo->geometryShaderVk || pipelineInfo->rectEmulationGS)
		return VK_NULL_HANDLE;
	if (!pipelineInfo->vertexShaderVk || !pipelineInfo->pixelShaderVk ||
		!pipelineInfo->vertexShaderVk->IsCompiled() || !pipelineInfo->pixelShaderVk->IsCompiled())
		return VK_NULL_HANDLE;

	// Use temporary dummy flags so PipelineInfo is never mutated by variant compilation.
	const bool savedUsesBlend = pipelineInfo->usesBlendConstants;
	const bool savedUsesBias = pipelineInfo->usesDepthBias;
	const auto savedPrim = pipelineInfo->primitiveMode;

	m_fetchShader = pipelineInfo->fetchShader;
	m_vkVertexShader = pipelineInfo->vertexShaderVk;
	m_vkPixelShader = pipelineInfo->pixelShaderVk;
	m_vkGeometryShader = nullptr;
	m_vkrObjPipeline = nullptr; // do not incRef/decRef or overwrite main pipeline
	m_renderPassObj = nullptr;
	m_requestRobustBufferAccess = requireRobustBufferAccess;

	InitVertexInputState(latteRegister, pipelineInfo->vertexShader, pipelineInfo->fetchShader);
	InitInputAssemblyState(primitiveMode);
	InitViewportState();
	bool usesDepthBias = false;
	InitRasterizerState(latteRegister, vkRenderer, false, usesDepthBias);
	bool usesBlendConstants = false;
	InitBlendState(latteRegister, pipelineInfo, usesBlendConstants, rp2);
	colorBlending.attachmentCount = 1; // 2-subpass ping-pong RP has exactly 1 color attachment per subpass
	InitDepthStencilState();
	depthStencilState.depthTestEnable = VK_FALSE;
	depthStencilState.depthWriteEnable = VK_FALSE;
	depthStencilState.stencilTestEnable = VK_FALSE;
	InitDynamicState(pipelineInfo, usesBlendConstants, usesDepthBias);

	pipelineInfo->usesBlendConstants = savedUsesBlend;
	pipelineInfo->usesDepthBias = savedUsesBias;
	pipelineInfo->primitiveMode = savedPrim;

	if (usesBlendConstants != savedUsesBlend || usesDepthBias != savedUsesBias)
		return VK_NULL_HANDLE;

	shaderStages.clear();
	VkShaderModule vsMod = m_vkVertexShader->GetShaderModule();
	VkShaderModule psMod = (fragOverride != VK_NULL_HANDLE) ? fragOverride : m_vkPixelShader->GetShaderModule();
	if (vsMod == VK_NULL_HANDLE || psMod == VK_NULL_HANDLE)
		return VK_NULL_HANDLE;
	shaderStages.emplace_back(vkRenderer->CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, vsMod, "main"));
	shaderStages.emplace_back(vkRenderer->CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_FRAGMENT_BIT, psMod, "main"));

	VkGraphicsPipelineCreateInfo pci{};
	pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pci.stageCount = (uint32)shaderStages.size();
	pci.pStages = shaderStages.data();
	pci.pVertexInputState = &vertexInputInfo;
	pci.pInputAssemblyState = &inputAssembly;
	pci.pViewportState = &viewportState;
	pci.pDynamicState = &dynamicState;
	pci.pRasterizationState = &rasterizer;
	pci.pMultisampleState = &multisampling;
	pci.pColorBlendState = &colorBlending;
	pci.layout = layoutOverride;
	pci.renderPass = rp2->m_renderPass;
	pci.pDepthStencilState = &depthStencilState;
	pci.subpass = subpassIdx;

	VkPipelineRobustnessCreateInfoEXT robustness{};
	if (vkRenderer->m_featureControl.deviceExtensions.pipeline_robustness && m_requestRobustBufferAccess)
	{
		robustness.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT;
		robustness.storageBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustness.uniformBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		robustness.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT_EXT;
		robustness.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT;
		pci.pNext = &robustness;
	}

	VkPipeline outPipe = VK_NULL_HANDLE;
	std::shared_lock lock(vkRenderer->m_pipeline_cache_save_mutex);
	VkResult res = vkCreateGraphicsPipelines(vkRenderer->m_logicalDevice, vkRenderer->m_pipeline_cache, 1, &pci, nullptr, &outPipe);
	lock.unlock();
	if (res != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "WYSUBPASSPP: vkCreateGraphicsPipelines failed res={} subpass={}", (int)res, subpassIdx);
		return VK_NULL_HANDLE;
	}
	return outPipe;
}

bool PipelineCompiler::Compile(bool forceCompile, bool isRenderThread, bool showInOverlay)
{
	VulkanRenderer* vkRenderer = VulkanRenderer::GetInstance();

	if (!vkRenderer->m_featureControl.deviceExtensions.pipeline_creation_cache_control)
		forceCompile = true; // if VK_EXT_pipeline_creation_cache_control is not supported we always force synchronous compilation

	if (!forceCompile)
	{
		// fail early if some shader stages are not compiled
		if (m_vkVertexShader && m_vkVertexShader->IsCompiled() == false)
			return false;
		if (m_vkPixelShader && m_vkPixelShader->IsCompiled() == false)
			return false;
		if (m_vkGeometryShader && m_vkGeometryShader->IsCompiled() == false)
			return false;
	}
	else
	{
		// if some shader stages are not compiled yet, compile them now
		if (m_vkVertexShader && m_vkVertexShader->IsCompiled() == false)
			m_vkVertexShader->PreponeCompilation(isRenderThread);
		if (m_vkPixelShader && m_vkPixelShader->IsCompiled() == false)
			m_vkPixelShader->PreponeCompilation(isRenderThread);
		if (m_vkGeometryShader && m_vkGeometryShader->IsCompiled() == false)
			m_vkGeometryShader->PreponeCompilation(isRenderThread);
	}

	if (shaderStages.empty())
	{
		if (!InitShaderStages(vkRenderer, m_vkVertexShader, m_vkPixelShader, m_vkGeometryShader))
			return true; // invalid shaders, cannot compile
	}

	VkGraphicsPipelineCreateInfo pipelineInfo{};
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
	pipelineInfo.renderPass = m_renderPassObj->m_renderPass;
	pipelineInfo.pDepthStencilState = &depthStencilState;
	pipelineInfo.subpass = 0;
	pipelineInfo.basePipelineHandle = nullptr;
	pipelineInfo.flags = 0;
	if (!forceCompile)
		pipelineInfo.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;

	void* prevStruct = nullptr;

	VkPipelineCreationFeedbackCreateInfoEXT creationFeedbackInfo;
	VkPipelineCreationFeedbackEXT creationFeedback;
	container::static_vector<VkPipelineCreationFeedbackEXT, 3> creationStageFeedback;
	if (vkRenderer->m_featureControl.deviceExtensions.pipeline_feedback)
	{
		creationFeedback = {};
		creationFeedback.flags = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT;

		for (uint32_t i = 0; i < pipelineInfo.stageCount; ++i)
			creationStageFeedback.push_back({VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT, 0});

		creationFeedbackInfo = {};
		creationFeedbackInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO_EXT;
		creationFeedbackInfo.pPipelineCreationFeedback = &creationFeedback;
		creationFeedbackInfo.pPipelineStageCreationFeedbacks = creationStageFeedback.data();
		creationFeedbackInfo.pipelineStageCreationFeedbackCount = pipelineInfo.stageCount;
		creationFeedbackInfo.pNext = prevStruct;
		prevStruct = &creationFeedbackInfo;
	}

	VkPipelineRobustnessCreateInfoEXT pipelineRobustnessCreateInfo{};
	if (vkRenderer->m_featureControl.deviceExtensions.pipeline_robustness && m_requestRobustBufferAccess)
	{
		// per-pipeline handling of robust buffer access, if the extension is not available then we fall back to device feature robustBufferAccess
		pipelineRobustnessCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT;
		pipelineRobustnessCreateInfo.pNext = prevStruct;
		prevStruct = &pipelineRobustnessCreateInfo;
		pipelineRobustnessCreateInfo.storageBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		pipelineRobustnessCreateInfo.uniformBuffers = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_EXT;
		pipelineRobustnessCreateInfo.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT_EXT;
		pipelineRobustnessCreateInfo.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT;
	}

	pipelineInfo.pNext = prevStruct;

	VkPipeline pipeline = VK_NULL_HANDLE;
	VkResult result;
	uint8 retryCount = 0;
	while (retryCount < 3)
	{
		std::shared_lock lock(vkRenderer->m_pipeline_cache_save_mutex);
		result = vkCreateGraphicsPipelines(vkRenderer->m_logicalDevice, vkRenderer->m_pipeline_cache, 1, &pipelineInfo, nullptr, &pipeline);
		lock.unlock();
		if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY)
			break;
		retryCount++;
	}

	if (result == VK_ERROR_PIPELINE_COMPILE_REQUIRED_EXT)
	{
		return false;
	}
	else if (result == VK_SUCCESS)
	{
		m_compileSucceeded = true;
		m_vkrObjPipeline->SetPipeline(pipeline);
		// OE324: log the baked vertex input state per created pipeline (Adreno/Isaac investigation:
		// the compose draw must get a stride-36 pipeline; a menu stride-64 pipeline here means reuse)
		{
			static std::atomic<uint32> s_wyPipeLog{0};
			if (s_wyPipeLog.fetch_add(1) < 400)
			{
				std::string vi;
				for (auto& b : vertexInputBindingDescription)
				{
					char t[80];
					snprintf(t, sizeof(t), " bind%u stride=%u rate=%u", b.binding, b.stride, (uint32)b.inputRate);
					vi += t;
				}
				for (auto& a : vertexInputAttributeDescription)
				{
					char t[80];
					snprintf(t, sizeof(t), " | loc%u bind%u off=%u fmt=%d", a.location, a.binding, a.offset, (int)a.format);
					vi += t;
				}
				uint64 vsH = m_vkVertexShader ? m_vkVertexShader->GetBaseHash() : 0;
				uint64 psH = m_vkPixelShader ? m_vkPixelShader->GetBaseHash() : 0;
				cemuLog_log(LogType::Force, "VkPipe: vs={:016x} ps={:016x} rp={:016x}{}", vsH, psH, (uint64)m_renderPassObj->m_hashForPipeline, vi);
			}
		}
	}
	else
	{
		// OE324 R3: every failing pipeline instance logs its state face. The (vs,ps,rp) key is
		// NOT a full state identity - the async pre-compile queue and the on-demand path can
		// compile several distinct full-state instances of the same key (R2: 12 raw -13 retries
		// of one key within one second), so dedup would hide later instances. instN counts
		// instances per key. The instance compiled here is abandoned by the caller, but
		// sibling instances of the same key are still attempted afterwards.
		const uint64 vsH = m_vkVertexShader ? m_vkVertexShader->GetBaseHash() : 0;
		const uint64 psH = m_vkPixelShader ? m_vkPixelShader->GetBaseHash() : 0;
		const uint64 rpH = (uint64)m_renderPassObj->m_hashForPipeline;
		uint32 instN = 0;
		{
			static std::mutex s_failKeyMutex;
			static std::map<std::tuple<uint64, uint64, uint64>, uint32> s_failKeys;
			std::lock_guard<std::mutex> lk(s_failKeyMutex);
			instN = ++s_failKeys[std::make_tuple(vsH, psH, rpH)];
		}
		{
			// OE324: pipefaildump - append the state face of the failing pipeline so a -13
			// (VK_ERROR_UNKNOWN) can be attributed to a concrete state combination, e.g.
			// logicOpEnable=TRUE on devices whose driver reports logicOp=unsupported.
			// Pure observation, no file IO.
			std::string dump;
			char t[112];
			snprintf(t, sizeof(t), " logicOp=%d/%d", (int)colorBlending.logicOpEnable, (int)colorBlending.logicOp);
			dump += t;
			snprintf(t, sizeof(t), " blendAtt=%u", (uint32)colorBlending.attachmentCount);
			dump += t;
			for (uint32 i = 0; i < colorBlending.attachmentCount && i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
			{
				auto& att = colorBlending.pAttachments[i];
				snprintf(t, sizeof(t), " [c%u]b=%d scf=%d dcf=%d cbop=%d abop=%d wm=%02x", i,
					(int)att.blendEnable, (int)att.srcColorBlendFactor, (int)att.dstColorBlendFactor,
					(int)att.colorBlendOp, (int)att.alphaBlendOp, att.colorWriteMask & 0xF);
				dump += t;
			}
			snprintf(t, sizeof(t), " depthT=%d depthW=%d stenT=%d cmp=%d samples=%d",
				(int)depthStencilState.depthTestEnable, (int)depthStencilState.depthWriteEnable,
				(int)depthStencilState.stencilTestEnable, (int)depthStencilState.depthCompareOp,
				(int)multisampling.rasterizationSamples);
			dump += t;
			if (m_renderPassObj)
			{
				dump += " rpFmt=";
				for (size_t i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
				{
					const VkFormat cf = m_renderPassObj->GetColorFormat(i);
					if (cf == VK_FORMAT_UNDEFINED)
						break;
					snprintf(t, sizeof(t), "%d,", (int)cf);
					dump += t;
				}
				snprintf(t, sizeof(t), "d%d", (int)m_renderPassObj->GetDepthFormat());
				dump += t;
			}
			for (auto& a : vertexInputAttributeDescription)
			{
				snprintf(t, sizeof(t), " va%u=%d", a.location, (int)a.format);
				dump += t;
			}
			// OE340 R5: psh = fingerprint of the full state face (blend/depth/msaa/rpFmt/
			// vertex input as dumped above) - lets us tell "same key, different state instance"
			// apart from "same key, same state, driver race" across runs. thr = compile thread
			// identity, qd = pending async-compile queue depth.
			// OE340 R7 (Qoder): divN = divisor bindings attached via vertexInputInfo.pNext
			// (NOT cleared by cf=3, top-level-only). gs = geometry stage: 0 none,
			// 1 rect-emulation GS, 2 explicit GS - the rect-emulation GS is a live
			// variable not covered by any cf variant so far.
			const uint64 psh = (uint64)std::hash<std::string>{}(dump);
			const uint32 gsN = m_vkGeometryShader ? 2 : (m_rectEmulationGS ? 1 : 0);
			cemuLog_log(LogType::Force, "VkPipeFail: vs={:016x} ps={:016x} rp={:016x} result={} cache={} viBind={} viAttr={} inst={} psh={:016x} thr={:016x} qd={} divN={} gs={} descSets={}{}",
				vsH, psH, rpH, (sint32)result,
				vkRenderer->m_pipeline_cache != VK_NULL_HANDLE ? 1 : 0,
				(uint32)vertexInputBindingDescription.size(),
				(uint32)vertexInputAttributeDescription.size(),
				instN, psh, (uint64)std::hash<std::thread::id>{}(std::this_thread::get_id()),
				GetPipelineCompileQueueSize(),
				(uint32)m_vertexInputBindingDivisors.size(), gsN, (uint32)descriptorSetLayoutCount, dump);
		}
		cemuLog_log(LogType::Force, "Failed to create graphics pipeline. Error {}", (sint32)result);

		// OE340 R7 X2 dump (AG+Qoder design): with marker "pipefaildumpfile" (=1) each
		// failing key dumps its shader SPIR-V words once as <vs>_<ps>_<rp>_{vs,ps,gs}.spv;
		// the two representative keys (one per renderpass family) additionally write a
		// full create-info summary as _info.txt for offline replay. Requires the SPIR-V
		// retention enabled in RendererShaderVk (same marker). Diagnostic only.
		if (RendererShaderVk::IsSpirvDumpEnabled())
		{
			static std::mutex s_pfDumpMutex;
			static std::unordered_set<std::string> s_pfDumpedKeys;
			char keyBuf[128];
			snprintf(keyBuf, sizeof(keyBuf), "%016llx_%016llx_%016llx", (unsigned long long)vsH, (unsigned long long)psH, (unsigned long long)rpH);
			bool doDump = false;
			{
				std::lock_guard lock(s_pfDumpMutex);
				doDump = s_pfDumpedKeys.insert(keyBuf).second;
			}
			if (doDump)
			{
				try
				{
					auto dumpDir = ActiveSettings::GetUserDataPath("pipefaildump");
					fs::create_directories(dumpDir);
					auto writeWords = [&](const char* suffix, const std::vector<uint32>& words)
					{
						if (words.empty()) return;
						std::ofstream f(dumpDir / (std::string(keyBuf) + suffix), std::ios::binary);
						f.write((const char*)words.data(), (std::streamsize)words.size() * sizeof(uint32));
					};
					if (m_vkVertexShader) writeWords("_vs.spv", m_vkVertexShader->GetSpirvDump());
					if (m_vkPixelShader) writeWords("_ps.spv", m_vkPixelShader->GetSpirvDump());
					const RendererShaderVk* gsForDump = m_vkGeometryShader ? m_vkGeometryShader : m_rectEmulationGS;
					if (gsForDump) writeWords("_gs.spv", gsForDump->GetSpirvDump());
					// representative keys: one per renderpass family (R6c Qoder Q3)
					const bool repr = (vsH == 0xd2c479c98c47f7eaULL && psH == 0x4aa21a52b9d560cfULL && rpH == 0x00000084b0857f00ULL)
						|| (vsH == 0x346de9a2b98dbc2aULL && psH == 0x80d79cfed14622aeULL && rpH == 0x000000010960bf00ULL);
					if (repr)
					{
						std::ofstream f(dumpDir / (std::string(keyBuf) + "_info.txt"));
						f << "result=" << (sint32)result << " instN=" << instN << "\n";
						f << "stages=" << shaderStages.size() << " descSets=" << descriptorSetLayoutCount
							<< " divN=" << m_vertexInputBindingDivisors.size()
							<< " gs=" << (m_vkGeometryShader ? 2 : (m_rectEmulationGS ? 1 : 0))
							<< " robustReq=" << (m_requestRobustBufferAccess ? 1 : 0) << "\n";
						for (const auto& st : shaderStages)
							f << "stage sType=" << st.sType << " module=" << (void*)st.module << " name=" << (st.pName ? st.pName : "(null)") << "\n";
						f << "viBind=" << vertexInputBindingDescription.size() << " viAttr=" << vertexInputAttributeDescription.size() << "\n";
						for (const auto& b : vertexInputBindingDescription)
							f << "binding " << b.binding << " stride=" << b.stride << " rate=" << (uint32)b.inputRate << "\n";
						for (const auto& a : vertexInputAttributeDescription)
							f << "attr loc=" << a.location << " bind=" << a.binding << " fmt=" << (uint32)a.format << " off=" << a.offset << "\n";
						for (const auto& d : m_vertexInputBindingDivisors)
							f << "divisor bind=" << d.binding << " divisor=" << d.divisor << "\n";
						f << "ia topology=" << (uint32)inputAssembly.topology << " restart=" << inputAssembly.primitiveRestartEnable << "\n";
						f << "rast polygon=" << (uint32)rasterizer.polygonMode << " cull=" << (uint32)rasterizer.cullMode
							<< " front=" << (uint32)rasterizer.frontFace << " lineWidth=" << rasterizer.lineWidth << "\n";
						f << "msaa samples=" << (uint32)multisampling.rasterizationSamples << " shading=" << multisampling.sampleShadingEnable
							<< " a2c=" << multisampling.alphaToCoverageEnable << "\n";
						f << "ds test=" << depthStencilState.depthTestEnable << " write=" << depthStencilState.depthWriteEnable
							<< " cmp=" << (uint32)depthStencilState.depthCompareOp << "\n";
						f << "blend logicOp=" << (uint32)colorBlending.logicOp << " logicOpEn=" << colorBlending.logicOpEnable << "\n";
						for (uint32 i = 0; i < colorBlending.attachmentCount; ++i)
						{
							const auto& cba = colorBlendAttachments[i];
							f << "att" << i << " en=" << cba.blendEnable << " sc=" << (uint32)cba.srcColorBlendFactor
								<< " dc=" << (uint32)cba.dstColorBlendFactor << " sa=" << (uint32)cba.srcAlphaBlendFactor
								<< " da=" << (uint32)cba.dstAlphaBlendFactor << " opC=" << (uint32)cba.colorBlendOp
								<< " opA=" << (uint32)cba.alphaBlendOp << " mask=" << (uint32)cba.colorWriteMask << "\n";
						}
						f << "dyn=";
						for (const auto s : dynamicStates) f << (uint32)s << ",";
						f << "\n";
						if (m_renderPassObj)
						{
							f << "rp color:";
							for (size_t i = 0; i < Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS; ++i)
								f << " " << (uint32)m_renderPassObj->GetColorFormat(i);
							f << " depth=" << (uint32)m_renderPassObj->GetDepthFormat() << "\n";
						}
						// top-level pNext chain (first node's sType; chain walk)
						{
							const VkBaseInStructure* n = (const VkBaseInStructure*)pipelineInfo.pNext;
							f << "pNextChain:";
							while (n) { f << " " << n->sType; n = n->pNext; }
							f << "\n";
							const VkBaseInStructure* vn = (const VkBaseInStructure*)vertexInputInfo.pNext;
							f << "viNextChain:";
							while (vn) { f << " " << vn->sType; vn = vn->pNext; }
							f << "\n";
						}
					}
					cemuLog_log(LogType::Force, "VkPipeDump: key={} written", keyBuf);
				}
				catch (const std::exception&)
				{
				}
			}
		}

		// OE324 R3: pipefailcf - counterfactual single retry with one variable changed.
		// Enabled by a marker file "pipefailcf" in the user data dir (next to log.txt):
		//   1 = add VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT (standard workaround for
		//       driver-internal compiler failures)
		//   2 = create with pipelineCache = VK_NULL_HANDLE (bypass the app pipeline cache)
		//   3 = pNext chain removed (bypass robustness2 etc. extension structs)
		//   5 = vertexInputInfo.pNext removed (OE340 R7: clears the divisor state struct,
		//       which cf=3 cannot touch; div>0 + cf=5 success => divisor binding implicated)
		//   7 = trivial fragment stage (stage isolation, OE340 R7 X2)
		//   8 = trivial vertex+fragment stages (stage isolation)
		//   9 = PS rebuilt from semantics-preserving SPIRV-Tools transform (byte-shape probe,
		//       doubles as the skeleton for a generic -13 fallback recompile)
		// On success the counterfactual pipeline is installed and used (visual verdict:
		// does the missing load-overlay/HUD layer come back?); result logged per instance.
		// Diagnostic only, default off: no marker file -> zero behavior change.
		static sint32 s_cfMode = -1; // -1: not probed yet
		if (s_cfMode < 0)
		{
			s_cfMode = 0;
			try
			{
				std::ifstream cfFile(ActiveSettings::GetUserDataPath("pipefailcf"));
				int v = 0;
				if (cfFile >> v && v >= 1 && v <= 9)
					s_cfMode = v;
			}
			catch (const std::exception&)
			{
			}
			cemuLog_log(LogType::Force, "VkPipeCFMode: {}", s_cfMode);
		}
		if (s_cfMode > 0)
		{
			VkGraphicsPipelineCreateInfo cfInfo = pipelineInfo;
			VkPipelineCache cfCache = vkRenderer->m_pipeline_cache;
			VkShaderModule cfTempPsMod = VK_NULL_HANDLE;
			// block-scoped owner for cf=4 rewritten attributes; must outlive the
			// vkCreateGraphicsPipelines call below since cfInfo points into it
			std::vector<VkVertexInputAttributeDescription> cfAttribs;
			if (s_cfMode == 1)
				cfInfo.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
			else if (s_cfMode == 2)
				cfCache = VK_NULL_HANDLE;
			else if (s_cfMode == 3)
				cfInfo.pNext = nullptr;
			else if (s_cfMode == 5)
			{
				// OE340 R7 pipefailcf=5: drop vertexInputInfo.pNext (divisor state).
				// cf=3 only clears the top-level chain; the divisor struct hangs off the
				// vertex-input state and was a remaining live variable. Also verified via
				// divN= in the VkPipeFail row (divN=0 => divisor is not attached at all).
				vertexInputInfo.pNext = nullptr;
			}
			else if (s_cfMode == 9)
			{
				// OE340 R7 X2 byte-shape transform: rebuild the PS module from the same
				// semantics through a conservative SPIRV-Tools pass pipeline (strip debug,
				// CCP, DCE family, simplification, compact ids -- all semantics-preserving).
				// cf=7 proved the trigger is the PS bytes themselves; if cf=9 succeeds, the
				// Adreno rejection depends on the exact byte layout glslang emits (a legal
				// but driver-internal-rejected pattern), not on shader semantics. This is
				// also the implementation skeleton for a generic -13 fallback recompile.
				cemuLog_log(LogType::Force, "VkPipeCFCF9: enter ps={} dump={}", (uint32)(m_vkPixelShader != nullptr), m_vkPixelShader ? m_vkPixelShader->GetSpirvDump().size() : 0);
				if (m_vkPixelShader)
				{
					std::vector<uint32> words = m_vkPixelShader->GetSpirvDump();
					if (words.size() >= 5)
					{
						spvtools::Optimizer opt(SPV_ENV_VULKAN_1_1);
						opt.SetMessageConsumer([](spv_message_level_t lvl, const char* src, const spv_position_t& pos, const char* msg)
						{
							cemuLog_log(LogType::Force, "VkPipeCFOptMsg: L{} src={} line={} col={} msg={}", (int)lvl, src ? src : "-", pos.line, pos.column, msg ? msg : "-");
						});
						opt.RegisterPass(spvtools::CreateStripDebugInfoPass());
						opt.RegisterPass(spvtools::CreateCCPPass());
						opt.RegisterPass(spvtools::CreateAggressiveDCEPass());
						opt.RegisterPass(spvtools::CreateVectorDCEPass());
						opt.RegisterPass(spvtools::CreateDeadInsertElimPass());
						opt.RegisterPass(spvtools::CreateDeadBranchElimPass());
						opt.RegisterPass(spvtools::CreateSimplificationPass());
						opt.RegisterPass(spvtools::CreateCFGCleanupPass());
						opt.RegisterPass(spvtools::CreateCompactIdsPass());
						spvtools::OptimizerOptions oo;
						oo.set_run_validator(false);
						std::vector<uint32> outWords;
						if (opt.Run(words.data(), words.size(), &outWords, oo) && outWords.size() >= 5)
						{
							VkShaderModuleCreateInfo mi{};
							mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
							mi.codeSize = outWords.size() * sizeof(uint32);
							mi.pCode = outWords.data();
							if (vkCreateShaderModule(vkRenderer->GetLogicalDevice(), &mi, nullptr, &cfTempPsMod) == VK_SUCCESS)
							{
								for (auto& st : shaderStages)
									if (st.stage == VK_SHADER_STAGE_FRAGMENT_BIT)
										st.module = cfTempPsMod;
								cemuLog_log(LogType::Force, "VkPipeCFTransform: ps words {} -> {}", words.size(), outWords.size());
							}
							else
								cemuLog_log(LogType::Force, "VkPipeCFTransform: module create failed");
						}
						else
							cemuLog_log(LogType::Force, "VkPipeCFTransform: opt run failed magic={:08x} ver={:08x} gen={:08x} bound={} words={}",
								words[0], words[1], words[2], words[3], words.size());
					}
					else
						cemuLog_log(LogType::Force, "VkPipeCFTransform: no dumped PS words");
				}
			}
			else if (s_cfMode == 7 || s_cfMode == 8)
			{
				// OE340 R7 X2 stage isolation: replace shader stages with trivial ones
				// compiled at runtime through the app's own glslang runtime (same env as
				// game shaders: Vulkan 1.1 / SPIR-V 1.3).
				//   7 = trivial FS only (original VS kept)
				//   8 = trivial VS+FS pair (all stages replaced)
				// cf=7 success => original PS bytes are the trigger; cf=7 fail + cf=8
				// success => original VS bytes are the trigger; both fail => the trigger
				// is not the SPIR-V bytes themselves.
				static VkShaderModule s_trivVsMod = VK_NULL_HANDLE, s_trivPsMod = VK_NULL_HANDLE;
				static std::once_flag s_trivOnce;
				std::call_once(s_trivOnce, [&]()
				{
					static const char* kTrivVs = "#version 450\nvoid main(){gl_Position=vec4(0.0,0.0,0.0,1.0);}\n";
					static const char* kTrivPs = "#version 450\nlayout(location=0) out vec4 oC;\nvoid main(){oC=vec4(1.0,0.0,1.0,1.0);}\n";
					std::vector<uint32> vsWords, psWords;
					if (WyCompileGlslToSpirv(false, kTrivVs, vsWords) && WyCompileGlslToSpirv(true, kTrivPs, psWords))
					{
						VkShaderModuleCreateInfo mi{};
						mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
						VkDevice dev = vkRenderer->GetLogicalDevice();
						mi.codeSize = vsWords.size() * sizeof(uint32);
						mi.pCode = vsWords.data();
						if (vkCreateShaderModule(dev, &mi, nullptr, &s_trivVsMod) != VK_SUCCESS)
							s_trivVsMod = VK_NULL_HANDLE;
						mi.codeSize = psWords.size() * sizeof(uint32);
						mi.pCode = psWords.data();
						if (vkCreateShaderModule(dev, &mi, nullptr, &s_trivPsMod) != VK_SUCCESS)
							s_trivPsMod = VK_NULL_HANDLE;
					}
					cemuLog_log(LogType::Force, "VkPipeCFTrivial: vs={} ps={}", (uint32)(s_trivVsMod != VK_NULL_HANDLE), (uint32)(s_trivPsMod != VK_NULL_HANDLE));
				});
				if (s_trivVsMod != VK_NULL_HANDLE && s_trivPsMod != VK_NULL_HANDLE)
				{
					for (auto& st : shaderStages)
					{
						if (s_cfMode == 7 && st.stage == VK_SHADER_STAGE_FRAGMENT_BIT)
							st.module = s_trivPsMod;
						else if (s_cfMode == 8)
						{
							if (st.stage == VK_SHADER_STAGE_VERTEX_BIT)
								st.module = s_trivVsMod;
							else if (st.stage == VK_SHADER_STAGE_FRAGMENT_BIT)
								st.module = s_trivPsMod;
						}
					}
					cemuLog_log(LogType::Force, "VkPipeCFStages: mode={}", s_cfMode);
				}
			}
			else if (s_cfMode == 4)
			{
				// OE340 pipefailcf=4: rewrite integer vertex attribute formats to matching
				// unsigned-normalized / float ones. Tests the hypothesis that the driver
				// rejects the pipeline because an INT attribute format does not match the
				// vertex shader input type (two Adreno generations fail on the same keys).
				cfAttribs.assign(vertexInputAttributeDescription.begin(), vertexInputAttributeDescription.end());
				for (auto& a : cfAttribs)
				{
					switch (a.format)
					{
					case VK_FORMAT_R8G8B8A8_UINT:
						a.format = VK_FORMAT_R8G8B8A8_UNORM;
						break;
					case VK_FORMAT_R16G16_UINT:
						a.format = VK_FORMAT_R16G16_UNORM;
						break;
					case VK_FORMAT_R16G16B16A16_UINT:
						a.format = VK_FORMAT_R16G16B16A16_UNORM;
						break;
					case VK_FORMAT_R32_UINT:
						a.format = VK_FORMAT_R32_SFLOAT;
						break;
					default:
						break;
					}
				}
				vertexInputInfo.pVertexAttributeDescriptions = cfAttribs.data();
				vertexInputInfo.vertexAttributeDescriptionCount = (uint32)cfAttribs.size();
			}
			VkPipeline cfPipeline = VK_NULL_HANDLE;
			VkResult cfResult;
			{
				std::shared_lock lock(vkRenderer->m_pipeline_cache_save_mutex);
				cfResult = vkCreateGraphicsPipelines(vkRenderer->m_logicalDevice, cfCache, 1, &cfInfo, nullptr, &cfPipeline);
			}
			if (cfTempPsMod != VK_NULL_HANDLE)
			{
				vkDestroyShaderModule(vkRenderer->GetLogicalDevice(), cfTempPsMod, nullptr);
				cfTempPsMod = VK_NULL_HANDLE;
			}
			cemuLog_log(LogType::Force, "VkPipeCF: vs={:016x} ps={:016x} rp={:016x} cf={} inst={} result={}",
				vsH, psH, rpH, s_cfMode, instN, (sint32)cfResult);
			if (cfResult == VK_SUCCESS && cfPipeline != VK_NULL_HANDLE)
			{
				// treat as created: install the counterfactual pipeline and continue as success
				m_compileSucceeded = true;
				m_vkrObjPipeline->SetPipeline(cfPipeline);
				pipeline = cfPipeline;
				creationFeedback.flags = 0; // original attempt failed; skip feedback stats
				cemuLog_log(LogType::Force, "VkPipeCFInstalled: vs={:016x} ps={:016x} rp={:016x} cf={} inst={}",
					vsH, psH, rpH, s_cfMode, instN);
			}
			else
			{
				if (cfPipeline != VK_NULL_HANDLE)
					vkDestroyPipeline(vkRenderer->m_logicalDevice, cfPipeline, nullptr);
				cemu_assert_debug(false);
				return true; // true indicates that caller should no longer attempt to compile this pipeline instance again
			}
		}
		else
		{
			cemu_assert_debug(false);
			return true; // true indicates that caller should no longer attempt to compile this pipeline instance again
		}
	}
	vkRenderer->m_pipeline_cache_semaphore.notify();

	if (vkRenderer->m_featureControl.deviceExtensions.pipeline_feedback)
	{
		if (HAS_FLAG(creationFeedback.flags, VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT))
		{
			bool hasCacheHit = HAS_FLAG(creationFeedback.flags, VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT);
			if (!hasCacheHit)
			{
				if (showInOverlay)
				{
					if (isRenderThread)
						g_compiling_pipelines_syncTimeSum += creationFeedback.duration;
					else
						g_compiling_pipelines_async++;
					g_compiling_pipelines++;
				}
				static const bool s_compProf = []() -> bool {
#ifdef __ANDROID__
					char p[PROP_VALUE_MAX] = { 0 };
					return __system_property_get("debug.andwellu.compprof", p) > 0 && p[0] == '1';
#else
					return false;
#endif
				}();
				if (s_compProf)
				{
					if (isRenderThread)
						cemuLog_log(LogType::Force, "[COMPPROF] pl SYNC force={} durMs={:.2f} show={} fr={}",
							forceCompile ? 1 : 0, (double)creationFeedback.duration / 1000000.0,
							showInOverlay ? 1 : 0, LatteGPUState.frameCounter);
					else
						cemuLog_log(LogType::Force, "[COMPPROF] pl ASYNC force={} durMs={:.2f} show={}",
							forceCompile ? 1 : 0, (double)creationFeedback.duration / 1000000.0,
							showInOverlay ? 1 : 0);
				}
			}
		}
	}
	return true;
}

void PipelineCompiler::TrackAsCached(uint64 baseHash, uint64 pipelineStateHash)
{
	auto& pipelineCache = VulkanPipelineStableCache::GetInstance();
	if (pipelineCache.HasPipelineCached(baseHash, pipelineStateHash))
		return;
	pipelineCache.AddCurrentStateToCache(baseHash, pipelineStateHash);
}

// calculate whether the pipeline requires robust buffer access
// if there is a potential risk for a shader to do out-of-bounds reads or writes we need to enable robust buffer access
// this can happen when:
// - Streamout is used with too small of a buffer (probably? Could also be some issue with how the streamout array index is calculated -> We can maybe fix this in the future)
// - The shader uses dynamic indices for uniform access. This will trigger the uniform mode to be FULL_CBANK
bool PipelineCompiler::CalcRobustBufferAccessRequirement(LatteDecompilerShader* vertexShader, LatteDecompilerShader* pixelShader, LatteDecompilerShader* geometryShader)
{
	bool requiresRobustBufferAcces = false;
	if (vertexShader)
	{
		cemu_assert_debug(vertexShader->shaderType == LatteConst::ShaderType::Vertex);
		requiresRobustBufferAcces |= vertexShader->hasStreamoutBufferWrite;
		requiresRobustBufferAcces |= vertexShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK;
	}
	if (geometryShader)
	{
		cemu_assert_debug(geometryShader->shaderType == LatteConst::ShaderType::Geometry);
		requiresRobustBufferAcces |= geometryShader->hasStreamoutBufferWrite;
		requiresRobustBufferAcces |= geometryShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK;
	}
	if (pixelShader)
	{
		cemu_assert_debug(pixelShader->shaderType == LatteConst::ShaderType::Pixel);
		requiresRobustBufferAcces |= pixelShader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK;
	}
	return requiresRobustBufferAcces;
}

static std::vector<std::thread> s_compileThreads;
static std::atomic_bool s_compileThreadsShutdownSignal{};
static ConcurrentQueue<PipelineCompiler*> s_pipelineCompileRequests;

static size_t GetPipelineCompileQueueSize()
{
	return s_pipelineCompileRequests.size();
}

#if defined(__ANDROID__)
#include <cerrno>
#include <sys/resource.h>
#include "util/helpers/HostCpuAffinity.h"
#endif

static void compilePipeline_thread(sint32 threadIndex)
{
	SetThreadName("compilePl");
#ifdef _WIN32
	// to avoid starving the main cpu and render threads the pipeline compile threads run at lower priority
	// except for one thread which we always run at normal priority to prevent the opposite scenario where all compile threads are starved
	if(threadIndex != 0)
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__ANDROID__)
	// Match Windows policy: keep one compile thread at normal priority to avoid starvation,
	// and lower the remaining async pipeline compiler workers so compile bursts do not
	// preempt LatteThread, guest PPC threads, audio, or SurfaceFlinger.
	static const bool s_lowerPrio = []() -> bool {
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.compprio", p) > 0 && p[0] == '0')
			return false;
		return true;
	}();
	if (s_lowerPrio && setpriority(PRIO_PROCESS, 0, (threadIndex == 0) ? 5 : 10) != 0)
		cemuLog_log(LogType::Force, "Failed to lower compilePl priority: errno={}", errno);
	WyHostAffinity::PinCurrentThreadToLittleCores();
#endif
	while (!s_compileThreadsShutdownSignal)
	{
		PipelineCompiler* request = s_pipelineCompileRequests.pop();
		if (!request)
			continue;
		request->Compile(true, false, true);
		delete request;
	}
}

void PipelineCompiler::CompileThreadPool_Start()
{
	cemu_assert_debug(s_compileThreads.empty());
	s_compileThreadsShutdownSignal = false;
	uint32 numCompileThreads;

	uint32 cpuCoreCount = GetPhysicalCoreCount();
	if (cpuCoreCount <= 2)
		numCompileThreads = 1;
	else
		numCompileThreads = 2 + (cpuCoreCount - 3); // 2 plus one additionally for every extra core above 3

	numCompileThreads = std::min(numCompileThreads, 8u); // cap at 8
#if defined(__ANDROID__)
	// On mobile big.LITTLE SoCs, cap default async pipeline compiler workers at 2
	// (matching vkShaderComp) so compile bursts do not oversubscribe cores alongside
	// the 3 guest PPC threads, LatteThread, audio, and SurfaceFlinger.
	numCompileThreads = std::min(numCompileThreads, 2u);
	{
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.compthreads", p) > 0)
		{
			const int v = std::atoi(p);
			if (v >= 1 && v <= 8)
				numCompileThreads = (uint32)v;
		}
	}
#endif

	for (uint32_t i = 0; i < numCompileThreads; i++)
	{
		s_compileThreads.emplace_back(compilePipeline_thread, i);
	}
}

void PipelineCompiler::CompileThreadPool_Stop()
{
	s_compileThreadsShutdownSignal = true;
	{
		// push one empty workload for each thread
		// this way we can make sure that each waiting thread is woken up to see the shutdown signal
		for (auto& thread : s_compileThreads)
			s_pipelineCompileRequests.push(nullptr);
	}
	for (auto& thread : s_compileThreads)
		thread.join();
	while (!s_pipelineCompileRequests.empty())
	{
		PipelineCompiler* pipelineCompiler = s_pipelineCompileRequests.pop();
		if (pipelineCompiler)
			delete pipelineCompiler;
	}
	s_compileThreads.clear();
}

void PipelineCompiler::CompileThreadPool_QueueCompilation(PipelineCompiler* v)
{
	s_pipelineCompileRequests.push(v);
}
