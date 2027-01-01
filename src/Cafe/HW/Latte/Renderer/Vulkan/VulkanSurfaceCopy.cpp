#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h" // OE349o56
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyDrcSkip.h"
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

static uint64 s_wyCopyShadowRawPassKey = 0; // OE383i: diagnostic key for raw surface-copy render pass

struct CopyShaderPushConstantData_t
{
	float vertexOffsets[4 * 2];
	sint32 srcTexelOffset[2];
};

struct CopySurfacePipelineInfo
{
	template<typename T>
	struct TexSliceMipMapping
	{
		TexSliceMipMapping(LatteTextureVk* texture) : m_texture(texture) {};
		~TexSliceMipMapping()
		{
			//delete vkObjPipeline;
			//delete vkObjRenderPass;
			for (auto itr : m_array)
			{
				if (itr != nullptr)
					delete itr;
			}
		}

		T* create(sint32 sliceIndex, sint32 mipIndex)
		{
			sint32 idx = m_texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			if (idx >= m_array.size())
				m_array.resize(idx + 1);
			T* v = new T();
			m_array[idx] = v;
			return v;
		}

		T* get(sint32 sliceIndex, sint32 mipIndex) const
		{
			sint32 idx = m_texture->GetSliceMipArrayIndex(sliceIndex, mipIndex);
			if (idx >= m_array.size())
				return nullptr;
			return m_array[idx];
		}

		TexSliceMipMapping(const TexSliceMipMapping&) = delete;
		TexSliceMipMapping& operator=(const TexSliceMipMapping&) = delete;
		TexSliceMipMapping(TexSliceMipMapping&& rhs)
		{
			m_texture = rhs.m_texture;
			m_array = std::move(rhs.m_array);
		}

		TexSliceMipMapping& operator=(TexSliceMipMapping&& rhs)
		{
			m_texture = rhs.m_texture;
			m_array = std::move(rhs.m_array);
		}

		LatteTextureVk* m_texture;
		std::vector<T*> m_array;
	};

	struct FramebufferValue
	{
		VKRObjectFramebuffer* vkObjFramebuffer;
	};

	struct DescriptorValue
	{
		VKRObjectDescriptorSet* vkObjDescriptorSet;
		VKRObjectTextureView* vkObjImageView;
		//VKRObjectSampler* vkObjSampler;
	};

	CopySurfacePipelineInfo() = default;
	CopySurfacePipelineInfo(VkDevice device) : m_device(device) {}
	CopySurfacePipelineInfo(const CopySurfacePipelineInfo& info) = delete;
	~CopySurfacePipelineInfo()
	{
		auto renderer = VulkanRenderer::GetInstance();
		renderer->ReleaseDestructibleObject(vkObjRenderPass);
		renderer->ReleaseDestructibleObject(vkObjPipeline);

		for(auto& i : map_framebuffers)
		{
			for(auto& fb : i.second.m_array)
			{
				renderer->ReleaseDestructibleObject(fb->vkObjFramebuffer);
			}
		}

		for(auto& i : map_descriptors)
		{
			for(auto& descriptor : i.second.m_array)
			{
				renderer->ReleaseDestructibleObject(descriptor->vkObjImageView);
				renderer->ReleaseDestructibleObject(descriptor->vkObjDescriptorSet);
			}
		}
	}

	VkDevice m_device = nullptr;

	VKRObjectPipeline* vkObjPipeline{};
	VKRObjectRenderPass* vkObjRenderPass{};

	// map of framebuffers used with this pipeline
	std::unordered_map<LatteTextureVk*, TexSliceMipMapping<FramebufferValue>> map_framebuffers;

	// map of descriptor sets used with this pipeline
	std::unordered_map<LatteTextureVk*, TexSliceMipMapping<DescriptorValue>> map_descriptors;
};

struct VkCopySurfaceState_t
{
	LatteTextureVk* sourceTexture;
	sint32 srcMip;
	sint32 srcSlice;
	LatteTextureVk* destinationTexture;
	sint32 dstMip;
	sint32 dstSlice;
	sint32 width;
	sint32 height;
};

extern std::atomic_int g_compiling_pipelines;

uint64 VulkanRenderer::copySurface_getPipelineStateHash(VkCopySurfaceState_t& state)
{
	uint64 h = 0;

	h += (uintptr_t)state.destinationTexture->GetFormat();
	h = std::rotr<uint64>(h, 7);

	h += state.sourceTexture->isDepth ? 0x1111ull : 0;
	h = std::rotr<uint64>(h, 7);
	h += state.destinationTexture->isDepth ? 0x1112ull : 0;
	h = std::rotr<uint64>(h, 7);

	return h;
}

CopySurfacePipelineInfo* VulkanRenderer::copySurface_getCachedPipeline(VkCopySurfaceState_t& state)
{
	const uint64 stateHash = copySurface_getPipelineStateHash(state);

	const auto it = m_copySurfacePipelineCache.find(stateHash);
	if (it == m_copySurfacePipelineCache.cend())
		return nullptr;
	return it->second;
}

RendererShaderVk* _vkGenSurfaceCopyShader_vs()
{
	const char* vsShaderSrc = 
		"#version 450\r\n"
		"layout(location = 0) out ivec2 passSrcTexelOffset;\r\n"
		"layout(push_constant) uniform pushConstants {\r\n"
		"vec2 vertexOffsets[4];\r\n"
		"ivec2 srcTexelOffset;\r\n"
		"}uf_pushConstants;\r\n"
		"\r\n"
		"void main(){\r\n"
		//"ivec2 tUV;\r\n"
		"vec2 tPOS;\r\n"
		"switch(gl_VertexIndex)"
		"{\r\n"
		// AMD driver has issues with indexed push constant access, therefore use this workaround
		"case 0: tPOS = uf_pushConstants.vertexOffsets[0].xy; break;\r\n"
		"case 1: tPOS = uf_pushConstants.vertexOffsets[1].xy; break;\r\n"
		"case 2: tPOS = uf_pushConstants.vertexOffsets[3].xy; break;\r\n"
		"case 3: tPOS = uf_pushConstants.vertexOffsets[0].xy; break;\r\n"
		"case 4: tPOS = uf_pushConstants.vertexOffsets[2].xy; break;\r\n"
		"case 5: tPOS = uf_pushConstants.vertexOffsets[3].xy; break;\r\n"
		"}"
		"passSrcTexelOffset = uf_pushConstants.srcTexelOffset;\r\n"
		"gl_Position = vec4(tPOS, 0, 1.0);\r\n"
		"}\r\n";

	std::string shaderStr(vsShaderSrc);
	auto vkShader = new RendererShaderVk(RendererShader::ShaderType::kVertex, 0, 0, false, false, shaderStr);
	vkShader->PreponeCompilation(true);
	return vkShader;
}

RendererShaderVk* _vkGenSurfaceCopyShader_ps_colorToDepth()
{
	const char* psShaderSrc = ""
		"#version 450\r\n"
		"layout(location = 0) in flat ivec2 passSrcTexelOffset;\r\n"
		"layout(binding = 0) uniform sampler2D textureSrc;\r\n"
		"in vec4 gl_FragCoord;\r\n"
		"\r\n"
		"void main(){\r\n"
		"gl_FragDepth = texelFetch(textureSrc, passSrcTexelOffset + ivec2(gl_FragCoord.xy), 0).r;\r\n"
		"}\r\n";

	std::string shaderStr(psShaderSrc);
	auto vkShader = new RendererShaderVk(RendererShader::ShaderType::kFragment, 0, 0, false, false, shaderStr);
	vkShader->PreponeCompilation(true);
	return vkShader;
}

RendererShaderVk* _vkGenSurfaceCopyShader_ps_depthToColor()
{
	const char* psShaderSrc = ""
		"#version 450\r\n"
		"layout(location = 0) in flat ivec2 passSrcTexelOffset;\r\n"
		"layout(binding = 0) uniform sampler2D textureSrc;\r\n"
		"layout(location = 0) out vec4 colorOut0;\r\n"
		"in vec4 gl_FragCoord;\r\n"
		"\r\n"
		"void main(){\r\n"
		"colorOut0.r = texelFetch(textureSrc, passSrcTexelOffset + ivec2(gl_FragCoord.xy), 0).r;\r\n"
		"}\r\n";

	std::string shaderStr(psShaderSrc);
	auto vkShader = new RendererShaderVk(RendererShader::ShaderType::kFragment, 0, 0, false, false, shaderStr);
	vkShader->PreponeCompilation(true);
	return vkShader;
}

void VulkanRenderer::copySurface_initShaders()
{
	if (defaultShaders.copySurface_vs != nullptr)
		return;
	defaultShaders.copySurface_vs = _vkGenSurfaceCopyShader_vs();
	defaultShaders.copySurface_psColor2Depth = _vkGenSurfaceCopyShader_ps_colorToDepth();
	defaultShaders.copySurface_psDepth2Color = _vkGenSurfaceCopyShader_ps_depthToColor();
}

VKRObjectRenderPass* VulkanRenderer::copySurface_createRenderpass(VkCopySurfaceState_t& state)
{
	VKRObjectRenderPass::AttachmentInfo_t attachmentInfo{};

	if (state.destinationTexture->isDepth)
	{
		attachmentInfo.depthAttachment.viewObj = ((LatteTextureViewVk*)state.destinationTexture->baseView)->GetIdentityView();
		attachmentInfo.depthAttachment.format = state.destinationTexture->GetFormat();
		attachmentInfo.depthAttachment.hasStencil = state.destinationTexture->hasStencil;
	}
	else
	{
		attachmentInfo.colorAttachment[0].viewObj = ((LatteTextureViewVk*)state.destinationTexture->baseView)->GetIdentityView();
		attachmentInfo.colorAttachment[0].format = state.destinationTexture->GetFormat();
	}

	// OE372: 恢复 LOAD；无条件的 DONT_CARE 会丢弃 stencil 和未写通道
	VKRObjectRenderPass* vkObjRenderPass = new VKRObjectRenderPass(attachmentInfo, 1);

	return vkObjRenderPass;
}

CopySurfacePipelineInfo* VulkanRenderer::copySurface_getOrCreateGraphicsPipeline(VkCopySurfaceState_t& state)
{
	auto cache_object = copySurface_getCachedPipeline(state);
	if (cache_object != nullptr)
		return cache_object;

	copySurface_initShaders();

	RendererShaderVk* vertexShader = defaultShaders.copySurface_vs;
	RendererShaderVk* pixelShader = nullptr;
	if (state.sourceTexture->isDepth && !state.destinationTexture->isDepth)
		pixelShader = defaultShaders.copySurface_psDepth2Color;
	else if (!state.sourceTexture->isDepth && state.destinationTexture->isDepth)
		pixelShader = defaultShaders.copySurface_psColor2Depth;
	else
	{
		cemu_assert(false);
	}

	std::vector<VkPipelineShaderStageCreateInfo> shaderStages;

	shaderStages.emplace_back(CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_VERTEX_BIT, vertexShader->GetShaderModule(), "main"));
	shaderStages.emplace_back(CreatePipelineShaderStageCreateInfo(VK_SHADER_STAGE_FRAGMENT_BIT, pixelShader->GetShaderModule(), "main"));

	// ##########################################################################################################################################

	const uint64 stateHash = copySurface_getPipelineStateHash(state);

	CopySurfacePipelineInfo* copyPipeline = new CopySurfacePipelineInfo();

	m_copySurfacePipelineCache.try_emplace(stateHash, copyPipeline);

	VKRObjectPipeline* vkObjPipeline = new VKRObjectPipeline();

	// ##########################################################################################################################################

	VkPipelineVertexInputStateCreateInfo vertexInputInfo{};
	vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vertexInputInfo.vertexBindingDescriptionCount = 0;
	vertexInputInfo.pVertexBindingDescriptions = nullptr;
	vertexInputInfo.vertexAttributeDescriptionCount = 0;
	vertexInputInfo.pVertexAttributeDescriptions = nullptr;

	// ##########################################################################################################################################

	VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
	inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	inputAssembly.primitiveRestartEnable = VK_FALSE;
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	// ##########################################################################################################################################

	VkPipelineViewportStateCreateInfo viewportState{};
	viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;

	// ##########################################################################################################################################

	VkPipelineRasterizationStateCreateInfo rasterizer{};
	rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterizer.depthClampEnable = VK_FALSE;
	rasterizer.rasterizerDiscardEnable = VK_FALSE;
	rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
	rasterizer.lineWidth = 1.0f;
	rasterizer.cullMode = VK_CULL_MODE_NONE;
	rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;

	// ##########################################################################################################################################

	VkPipelineMultisampleStateCreateInfo multisampling{};
	multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisampling.sampleShadingEnable = VK_FALSE;
	multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	// ##########################################################################################################################################

	VkPipelineColorBlendStateCreateInfo colorBlending{};
	VkPipelineColorBlendAttachmentState blendAttachment{};

	if (!state.destinationTexture->isDepth)
	{
		blendAttachment.blendEnable = VK_FALSE;
		blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
		colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		colorBlending.attachmentCount = 1;
		colorBlending.pAttachments = &blendAttachment;
		colorBlending.logicOpEnable = VK_FALSE;
	}


	// ##########################################################################################################################################

	std::vector<VkDescriptorSetLayoutBinding> descriptorSetLayoutBindings;

	VkDescriptorSetLayoutBinding entry{};
	entry.binding = 0;
	entry.descriptorCount = 1;
	entry.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	entry.pImmutableSamplers = nullptr;
	entry.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	descriptorSetLayoutBindings.emplace_back(entry);

	VkDescriptorSetLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = (uint32_t)descriptorSetLayoutBindings.size();
	layoutInfo.pBindings = descriptorSetLayoutBindings.data();

	if (vkCreateDescriptorSetLayout(m_logicalDevice, &layoutInfo, nullptr, &vkObjPipeline->m_pixelDSL) != VK_SUCCESS)
		UnrecoverableError(fmt::format("Failed to create descriptor set layout for surface copy shader").c_str());

	// ##########################################################################################################################################

	VkPushConstantRange pushConstantRange{};
	pushConstantRange.offset = 0;
	pushConstantRange.size = sizeof(CopyShaderPushConstantData_t);
	pushConstantRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;

	VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
	pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipelineLayoutInfo.setLayoutCount = 1;
	pipelineLayoutInfo.pSetLayouts = &vkObjPipeline->m_pixelDSL;
	pipelineLayoutInfo.pPushConstantRanges = &pushConstantRange;
	pipelineLayoutInfo.pushConstantRangeCount = 1;

	VkResult result = vkCreatePipelineLayout(m_logicalDevice, &pipelineLayoutInfo, nullptr, &vkObjPipeline->m_pipelineLayout);
	if (result != VK_SUCCESS)
	{
		cemuLog_log(LogType::Force, "Failed to create pipeline layout: {}", result);
		vkObjPipeline->SetPipeline(VK_NULL_HANDLE);
		return copyPipeline;
	}

	// ###################################################

	bool writeDepth = state.destinationTexture->isDepth;

	VkPipelineDepthStencilStateCreateInfo depthStencilState{};
	depthStencilState.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	depthStencilState.depthTestEnable = writeDepth ? VK_TRUE : VK_FALSE;
	depthStencilState.depthWriteEnable = writeDepth ? VK_TRUE : VK_FALSE;
	depthStencilState.depthCompareOp = VK_COMPARE_OP_ALWAYS;

	depthStencilState.depthBoundsTestEnable = false;
	depthStencilState.minDepthBounds = 0.0f;
	depthStencilState.maxDepthBounds = 1.0f;

	depthStencilState.stencilTestEnable = VK_FALSE;

	// ##########################################################################################################################################

	std::vector<VkDynamicState> dynamicStates = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };

	VkPipelineDynamicStateCreateInfo dynamicState = {};
	dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamicState.dynamicStateCount = (uint32_t)dynamicStates.size();
	dynamicState.pDynamicStates = dynamicStates.data();

	// ##########################################################################################################################################

	copyPipeline->vkObjRenderPass = copySurface_createRenderpass(state);
	vkObjPipeline->addRef(copyPipeline->vkObjRenderPass);

	// ###########################################################

	VkGraphicsPipelineCreateInfo pipelineInfo{};
	pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipelineInfo.stageCount = (uint32_t)shaderStages.size();
	pipelineInfo.pStages = shaderStages.data();
	pipelineInfo.pVertexInputState = &vertexInputInfo;
	pipelineInfo.pInputAssemblyState = &inputAssembly;
	pipelineInfo.pViewportState = &viewportState;
	pipelineInfo.pDynamicState = &dynamicState;
	pipelineInfo.pRasterizationState = &rasterizer;
	pipelineInfo.pMultisampleState = &multisampling;
	pipelineInfo.pColorBlendState = state.destinationTexture->isDepth?nullptr:&colorBlending;
	pipelineInfo.layout = vkObjPipeline->m_pipelineLayout;
	pipelineInfo.renderPass = copyPipeline->vkObjRenderPass->m_renderPass;
	pipelineInfo.pDepthStencilState = &depthStencilState;
	pipelineInfo.subpass = 0;
	pipelineInfo.basePipelineHandle = nullptr;
	pipelineInfo.flags = 0;

	copyPipeline->vkObjPipeline = vkObjPipeline;

	VkPipeline pipeline = VK_NULL_HANDLE;
	result = vkCreateGraphicsPipelines(m_logicalDevice, m_pipeline_cache, 1, &pipelineInfo, nullptr, &pipeline);
	if (result != VK_SUCCESS)
	{
		copyPipeline->vkObjPipeline->SetPipeline(nullptr);
		cemuLog_log(LogType::Force, "Failed to create graphics pipeline for surface copy. Error {} Info:", (sint32)result);
		cemu_assert_suspicious();
	}
	else
		copyPipeline->vkObjPipeline->SetPipeline(pipeline);
	return copyPipeline;
}

VKRObjectTextureView* VulkanRenderer::surfaceCopy_createImageView(LatteTextureVk* textureVk, uint32 sliceIndex, uint32 mipIndex)
{

	VkImageViewCreateInfo viewCreateInfo = {};
	viewCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewCreateInfo.image = textureVk->GetImageObj()->m_image;
	viewCreateInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewCreateInfo.format = textureVk->GetFormat();
	viewCreateInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
	viewCreateInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
	viewCreateInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
	viewCreateInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
	if (textureVk->isDepth)
		viewCreateInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	else
		viewCreateInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	viewCreateInfo.subresourceRange.baseMipLevel = mipIndex;
	viewCreateInfo.subresourceRange.levelCount = 1;
	viewCreateInfo.subresourceRange.baseArrayLayer = sliceIndex;
	viewCreateInfo.subresourceRange.layerCount = 1;
	VkImageView imageView;
	if (vkCreateImageView(m_logicalDevice, &viewCreateInfo, nullptr, &imageView) != VK_SUCCESS)
		UnrecoverableError("Failed to create framebuffer image view for copy surface operation");
	return new VKRObjectTextureView(textureVk->GetImageObj(), imageView);
}

VKRObjectFramebuffer* VulkanRenderer::surfaceCopy_getOrCreateFramebuffer(VkCopySurfaceState_t& state, CopySurfacePipelineInfo* pipelineInfo)
{
	auto itr = pipelineInfo->map_framebuffers.find(state.destinationTexture);
	if (itr != pipelineInfo->map_framebuffers.end())
	{
		auto p = itr->second.get(state.dstSlice, state.dstMip);
		if (p != nullptr)
			return p->vkObjFramebuffer;
	}

	// create view
	auto* textureView = static_cast<LatteTextureViewVk*>(state.destinationTexture->GetOrCreateView(Latte::E_DIM::DIM_2D, state.destinationTexture->format, state.dstMip, 1, state.dstSlice, 1));
	VKRObjectTextureView* vkObjTextureView = textureView->GetIdentityView();

	// create new framebuffer
	sint32 effectiveWidth, effectiveHeight;
	state.destinationTexture->GetEffectiveSize(effectiveWidth, effectiveHeight, state.dstMip);

	std::array<VKRObjectTextureView*, 1> fbAttachments;
	fbAttachments[0] = vkObjTextureView;

	VKRObjectFramebuffer* vkObjFramebuffer = new VKRObjectFramebuffer(pipelineInfo->vkObjRenderPass, fbAttachments, Vector2i(effectiveWidth, effectiveHeight));

	// register
	auto insertResult = pipelineInfo->map_framebuffers.try_emplace(state.destinationTexture, state.destinationTexture);
	CopySurfacePipelineInfo::FramebufferValue* framebufferVal = insertResult.first->second.create(state.dstSlice, state.dstMip);
	framebufferVal->vkObjFramebuffer = vkObjFramebuffer;

	return vkObjFramebuffer;
}

VKRObjectDescriptorSet* VulkanRenderer::surfaceCopy_getOrCreateDescriptorSet(VkCopySurfaceState_t& state, CopySurfacePipelineInfo* pipelineInfo)
{
	auto itr = pipelineInfo->map_descriptors.find(state.sourceTexture);
	if (itr != pipelineInfo->map_descriptors.end())
	{
		auto p = itr->second.get(state.srcSlice, state.srcMip);
		if (p != nullptr)
			return p->vkObjDescriptorSet;
	}

	VKRObjectDescriptorSet* vkObjDescriptorSet = new VKRObjectDescriptorSet();

	// allocate new descriptor set
	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &pipelineInfo->vkObjPipeline->m_pixelDSL;

	if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &vkObjDescriptorSet->descriptorSet) != VK_SUCCESS)
	{
		UnrecoverableError("failed to allocate descriptor set for surface copy operation");
	}

	// create view
	VKRObjectTextureView* vkObjImageView = surfaceCopy_createImageView(state.sourceTexture, state.srcSlice, state.srcMip);
	vkObjDescriptorSet->addRef(vkObjImageView);

	// create sampler
	VkSamplerCreateInfo samplerInfo{};
	samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	samplerInfo.minLod = 0;
	samplerInfo.maxLod = 0;
	samplerInfo.minFilter = VK_FILTER_NEAREST;
	samplerInfo.magFilter = VK_FILTER_NEAREST;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.anisotropyEnable = VK_FALSE;
	samplerInfo.maxAnisotropy = 1.0f;
	samplerInfo.mipLodBias = 0;
	samplerInfo.compareEnable = VK_FALSE;
	samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;

	if (vkCreateSampler(m_logicalDevice, &samplerInfo, nullptr, &vkObjImageView->m_textureDefaultSampler[0]) != VK_SUCCESS)
		UnrecoverableError("Failed to create texture sampler for surface copy operation");

	// create descriptor image info
	VkDescriptorImageInfo descriptorImageInfo{};

	descriptorImageInfo.sampler = vkObjImageView->m_textureDefaultSampler[0];
	descriptorImageInfo.imageView = vkObjImageView->m_textureImageView;
	descriptorImageInfo.imageLayout = state.sourceTexture->GetSampledLayout();

	VkWriteDescriptorSet write_descriptor{};
	write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	write_descriptor.dstSet = vkObjDescriptorSet->descriptorSet;
	write_descriptor.dstBinding = 0;
	write_descriptor.dstArrayElement = 0;
	write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	write_descriptor.descriptorCount = 1;
	write_descriptor.pImageInfo = &descriptorImageInfo;

	vkUpdateDescriptorSets(m_logicalDevice, 1, &write_descriptor, 0, nullptr);

	// register
	auto insertResult = pipelineInfo->map_descriptors.try_emplace(state.sourceTexture, state.sourceTexture);
	CopySurfacePipelineInfo::DescriptorValue* descriptorValue = insertResult.first->second.create(state.srcSlice, state.srcMip);
	descriptorValue->vkObjDescriptorSet = vkObjDescriptorSet;
	descriptorValue->vkObjImageView = vkObjImageView;
	
	return vkObjDescriptorSet;
}

void VulkanRenderer::surfaceCopy_viaDrawcall(LatteTextureVk* srcTextureVk, sint32 texSrcMip, sint32 texSrcSlice, LatteTextureVk* dstTextureVk, sint32 texDstMip, sint32 texDstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight)
{
	if (LatteTexture_HasAnyDeferredRtSync())
		LatteTexture_FlushAllDeferredRtSyncs(nullptr);
	if (WyPerf_ClrBreakProfEnabled())
	{
		const uint64 l_cmdId = GetCurrentCommandBufferId();
		WyPerf_ClrProfTouchTexture(srcTextureVk, texSrcSlice, texSrcMip, WYCLR_EV_COPY_SRC, l_cmdId);
		WyPerf_ClrProfTouchTexture(dstTextureVk, texDstSlice, texDstMip, WYCLR_EV_COPY_DST, l_cmdId);
	}
#ifdef __ANDROID__
	// OE381L: bounded per-frame copy sampling for both surface copy paths (debug.andwellu.copysample=1)
	if (WyPerf_CopySampleEnabled())
	{
		static uint32 s_frame = 0xFFFFFFFFu;
		static uint32 s_cnt = 0;
		const uint32 l_frame = LatteGPUState.frameCounter;
		if (l_frame != s_frame) { s_frame = l_frame; s_cnt = 0; }
		if (l_frame >= 4500u && (l_frame % 16u) == 0u && s_cnt < 6u)
		{
			s_cnt++;
			const LatteTextureSliceMipInfo* l_srcI = srcTextureVk->GetSliceMipArrayEntry(texSrcSlice, texSrcMip);
			const LatteTextureSliceMipInfo* l_dstI = dstTextureVk->GetSliceMipArrayEntry(texDstSlice, texDstMip);
			uint32 l_fw = 0, l_fh = 0, l_act = 0;
			if (m_state.activeRenderpassFBO)
			{
				const VkExtent2D l_e = m_state.activeRenderpassFBO->GetExtend();
				l_fw = l_e.width; l_fh = l_e.height;
				for (int l_i = 0; l_i < 8; ++l_i)
				{
					LatteTextureView* l_v = m_state.activeRenderpassFBO->colorBuffer[l_i].texture;
					if (!l_v) continue;
					if (l_v->baseTexture == srcTextureVk) l_act |= 1u;
					if (l_v->baseTexture == dstTextureVk) l_act |= 2u;
				}
				if (m_state.activeRenderpassFBO->depthBuffer.texture)
				{
					if (m_state.activeRenderpassFBO->depthBuffer.texture->baseTexture == srcTextureVk) l_act |= 1u;
					if (m_state.activeRenderpassFBO->depthBuffer.texture->baseTexture == dstTextureVk) l_act |= 2u;
				}
			}
			cemuLog_log(LogType::Force, "OE381L origin=SurfDraw f={} dc={} fbo={}x{} act={} src={:08x}/{:p} fmt={} dep={} {}x{} m{}s{} ev={}/{}/{} gpu={} -> dst={:08x}/{:p} fmt={} dep={} {}x{} m{}s{} ev={}/{}/{} gpu={} wh={}x{}",
				l_frame, LatteGPUState.drawCallCounter, l_fw, l_fh, l_act,
				srcTextureVk->physAddress, (void*)srcTextureVk, (uint32)srcTextureVk->format, (int)srcTextureVk->isDepth,
				srcTextureVk->width, srcTextureVk->height, texSrcMip, texSrcSlice,
				(unsigned long long)l_srcI->lastDynamicUpdate, (unsigned long long)srcTextureVk->lastWriteEventCounter, (unsigned long long)srcTextureVk->lastUpdateEventCounter,
				(int)srcTextureVk->isUpdatedOnGPU,
				dstTextureVk->physAddress, (void*)dstTextureVk, (uint32)dstTextureVk->format, (int)dstTextureVk->isDepth,
				dstTextureVk->width, dstTextureVk->height, texDstMip, texDstSlice,
				(unsigned long long)l_dstI->lastDynamicUpdate, (unsigned long long)dstTextureVk->lastWriteEventCounter, (unsigned long long)dstTextureVk->lastUpdateEventCounter,
				(int)dstTextureVk->isUpdatedOnGPU, effectiveCopyWidth, effectiveCopyHeight);
		}
	}
	// OE376c: depth<->color conversion attribution (debug.andwellu.copylog=1, bounded log, zero cost when off)
	static const bool s_wyScDiag = []() {
		char l_p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.copylog", l_p) > 0 && l_p[0] == '1';
	}();
	if (s_wyScDiag)
	{
		static std::atomic<uint32> s_wyScLog{0};
		const uint32 l_n = s_wyScLog.fetch_add(1);
		if ((l_n & 255u) == 0u && l_n < 16384u)
		{
			const LatteTextureSliceMipInfo* l_srcI = srcTextureVk->GetSliceMipArrayEntry(texSrcSlice, texSrcMip);
			const LatteTextureSliceMipInfo* l_dstI = dstTextureVk->GetSliceMipArrayEntry(texDstSlice, texDstMip);
			uint32 l_fw = 0, l_fh = 0;
			uint32 l_srcAct = 0, l_dstAct = 0;
			if (m_state.activeRenderpassFBO)
			{
				const VkExtent2D l_e = m_state.activeRenderpassFBO->GetExtend();
				l_fw = l_e.width; l_fh = l_e.height;
				for (int l_i = 0; l_i < 8; ++l_i)
				{
					LatteTextureView* l_v = m_state.activeRenderpassFBO->colorBuffer[l_i].texture;
					if (!l_v) continue;
					if (l_v->baseTexture == srcTextureVk) l_srcAct |= 1u;
					if (l_v->baseTexture == dstTextureVk) l_dstAct |= 2u;
				}
				if (m_state.activeRenderpassFBO->depthBuffer.texture)
				{
					if (m_state.activeRenderpassFBO->depthBuffer.texture->baseTexture == srcTextureVk) l_srcAct |= 1u;
					if (m_state.activeRenderpassFBO->depthBuffer.texture->baseTexture == dstTextureVk) l_dstAct |= 2u;
				}
			}
			cemuLog_log(LogType::Force, "OE376c copy#{} f={} dc={} pass={} ext={}x{} act={}/{} src={:08x}/{:p} fmt={} dep={} {}x{} m{}s{} ev={}/{}/{} gpu={} acc={} rel={} -> dst={:08x}/{:p} fmt={} dep={} {}x{} m{}s{} ev={}/{}/{} gpu={} acc={} rel={} wh={}x{}",
				l_n, LatteGPUState.frameCounter, LatteGPUState.drawCallCounter, (int)(m_state.activeRenderpassFBO != nullptr), l_fw, l_fh, l_srcAct, l_dstAct,
				srcTextureVk->physAddress, (void*)srcTextureVk, (uint32)srcTextureVk->format, (int)srcTextureVk->isDepth,
				srcTextureVk->width, srcTextureVk->height, texSrcMip, texSrcSlice,
				(unsigned long long)l_srcI->lastDynamicUpdate, (unsigned long long)srcTextureVk->lastWriteEventCounter, (unsigned long long)srcTextureVk->lastUpdateEventCounter,
				(int)srcTextureVk->isUpdatedOnGPU, srcTextureVk->lastAccessFrameCount, (int)srcTextureVk->reloadFromDynamicTextures,
				dstTextureVk->physAddress, (void*)dstTextureVk, (uint32)dstTextureVk->format, (int)dstTextureVk->isDepth,
				dstTextureVk->width, dstTextureVk->height, texDstMip, texDstSlice,
				(unsigned long long)l_dstI->lastDynamicUpdate, (unsigned long long)dstTextureVk->lastWriteEventCounter, (unsigned long long)dstTextureVk->lastUpdateEventCounter,
				(int)dstTextureVk->isUpdatedOnGPU, dstTextureVk->lastAccessFrameCount, (int)dstTextureVk->reloadFromDynamicTextures,
				effectiveCopyWidth, effectiveCopyHeight);
		}
	}
#endif
	{
		const WyCopyBreakAttr* l_wyCopyAttr = nullptr;
		WyCopyBreakAttr l_wyCopyAttrStorage;
		if (WyPerf_CopyAttrEnabled())
		{
			WyFillCopyBreakImageAttr(WyCopyEntrySurfDraw, l_wyCopyAttrStorage, m_state.activeRenderpassFBO,
				srcTextureVk, texSrcMip, texSrcSlice, 0, 0,
				dstTextureVk, texDstMip, texDstSlice, 0, 0,
				effectiveCopyWidth, effectiveCopyHeight, 1);
			l_wyCopyAttr = &l_wyCopyAttrStorage;
		}
		draw_endRenderPass(WyFboBrkCopy, l_wyCopyAttr); // OE381v
	}
	// OE382: the full-screen copy draw writes the destination texture directly, bypassing
	// draw_setRenderPass; track it as a depth-surface write for the 720p feasibility counters.
	if (WyPerf_Depth720TrackEnabled() && dstTextureVk && dstTextureVk->isDepth && dstTextureVk->width == 1280 && dstTextureVk->height == 720)
	{
		if (!dstTextureVk->wyD720Tracked)
			dstTextureVk->wyD720InitTracking();
		dstTextureVk->wyD720MarkWrite(texDstMip, 1, texDstSlice, 1);
		performanceMonitor.wyD720WrSurfDraw++;
	}

	//debug_printf("surfaceCopy_viaDrawcall Src %04d %04d Dst %04d %04d CopySize %04d %04d\n", srcTextureVk->width, srcTextureVk->height, dstTextureVk->width, dstTextureVk->height, effectiveCopyWidth, effectiveCopyHeight);


	VkImageSubresourceLayers srcImageSubresource;
	srcImageSubresource.aspectMask = srcTextureVk->GetImageAspect();
	srcImageSubresource.baseArrayLayer = texSrcSlice;
	srcImageSubresource.mipLevel = texSrcMip;
	srcImageSubresource.layerCount = 1;

	VkImageSubresourceLayers dstImageSubresource;
	dstImageSubresource.aspectMask = dstTextureVk->GetImageAspect();
	dstImageSubresource.baseArrayLayer = texDstSlice;
	dstImageSubresource.mipLevel = texDstMip;
	dstImageSubresource.layerCount = 1;

	VkCopySurfaceState_t copySurfaceState;
	copySurfaceState.sourceTexture = srcTextureVk;
	copySurfaceState.srcSlice = texSrcSlice;
	copySurfaceState.srcMip = texSrcMip;
	copySurfaceState.destinationTexture = dstTextureVk;
	copySurfaceState.dstSlice = texDstSlice;
	copySurfaceState.dstMip = texDstMip;
	copySurfaceState.width = effectiveCopyWidth;
	copySurfaceState.height = effectiveCopyHeight;

	CopySurfacePipelineInfo* copySurfacePipelineInfo = copySurface_getOrCreateGraphicsPipeline(copySurfaceState);

	// get framebuffer
	VKRObjectFramebuffer* vkObjFramebuffer = surfaceCopy_getOrCreateFramebuffer(copySurfaceState, copySurfacePipelineInfo);
	vkObjFramebuffer->flagForCurrentCommandBuffer();

	// get descriptor set
	VKRObjectDescriptorSet* vkObjDescriptorSet = surfaceCopy_getOrCreateDescriptorSet(copySurfaceState, copySurfacePipelineInfo);
	
	sint32 dstEffectiveWidth, dstEffectiveHeight;
	dstTextureVk->GetEffectiveSize(dstEffectiveWidth, dstEffectiveHeight, texDstMip);

	sint32 srcEffectiveWidth, srcEffectiveHeight;
	srcTextureVk->GetEffectiveSize(srcEffectiveWidth, srcEffectiveHeight, texSrcMip);

	// OE349o56: the copy pass LOADs the destination attachment even though the
	// 6-vertex quad overwrites the whole renderArea -> that load is pure waste on a tiler.
	{
		uint64 area = (uint64)dstEffectiveWidth * (uint64)dstEffectiveHeight;
		performanceMonitor.wyCopyCnt++;
		performanceMonitor.wyCopyAttLoadBytes += area * WyVkFormatBpp(dstTextureVk->GetFormat());
	}


	CopyShaderPushConstantData_t pushConstantData;

	float srcCopyWidth = (float)1.0f;
	float srcCopyHeight = (float)1.0f;
	// q0 vertex
	pushConstantData.vertexOffsets[0] = -1.0f;
	pushConstantData.vertexOffsets[1] = 1.0f;
	// q1
	pushConstantData.vertexOffsets[2] = 1.0f;
	pushConstantData.vertexOffsets[3] = 1.0f;
	// q2
	pushConstantData.vertexOffsets[4] = -1.0f;
	pushConstantData.vertexOffsets[5] = -1.0f;
	// q3
	pushConstantData.vertexOffsets[6] = 1.0f;
	pushConstantData.vertexOffsets[7] = -1.0f;

	pushConstantData.srcTexelOffset[0] = 0;
	pushConstantData.srcTexelOffset[1] = 0;

	vkCmdPushConstants(m_state.currentCommandBuffer, copySurfacePipelineInfo->vkObjPipeline->m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pushConstantData), &pushConstantData);

	// draw
	VkRenderPassBeginInfo renderPassInfo{};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	renderPassInfo.renderPass = copySurfacePipelineInfo->vkObjRenderPass->m_renderPass;
	renderPassInfo.framebuffer = vkObjFramebuffer->m_frameBuffer;
	renderPassInfo.renderArea.offset = { 0, 0 };
	renderPassInfo.renderArea.extent = { (uint32_t)effectiveCopyWidth, (uint32_t)effectiveCopyHeight };
	renderPassInfo.clearValueCount = 0;

	VkViewport viewport{};
	viewport.x = 0;
	viewport.y = (float)effectiveCopyHeight;
	viewport.width = (float)effectiveCopyWidth;
	viewport.height = (float)-effectiveCopyHeight;
	viewport.minDepth = 0.0f;
	viewport.maxDepth = 1.0f;

	VkRect2D scissor;
	scissor.offset.x = 0;
	scissor.offset.y = 0;
	scissor.extent.width = effectiveCopyWidth;
	scissor.extent.height = effectiveCopyHeight;

	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &viewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &scissor);

	cemu_assert_debug(srcTextureVk->GetImageObj()->m_image != dstTextureVk->GetImageObj()->m_image);

	barrier_image<SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_READ>(srcTextureVk, srcImageSubresource, srcTextureVk->GetSampledLayout()); // wait for any modifying operations on source image to complete
	barrier_image<SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER, SYNC_OP::IMAGE_WRITE>(dstTextureVk, dstImageSubresource, dstTextureVk->GetAttachmentLayout()); // wait for any operations on destination image to complete

	
	if (WyPerf_CopyShadowEnabled())
	{
		s_wyCopyShadowRawPassKey = 0x8000000000000000ULL | (uint64)(uintptr_t)vkObjFramebuffer;
		WyPerf_CopyShadowOnActualPassBegin(s_wyCopyShadowRawPassKey, GetCurrentCommandBufferId());
	}
	vkCmdBeginRenderPass(m_state.currentCommandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);

	vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, copySurfacePipelineInfo->vkObjPipeline->GetPipeline());
	copySurfacePipelineInfo->vkObjPipeline->flagForCurrentCommandBuffer();

	m_state.currentPipeline = copySurfacePipelineInfo->vkObjPipeline->GetPipeline();

	vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
		copySurfacePipelineInfo->vkObjPipeline->m_pipelineLayout, 0, 1, &vkObjDescriptorSet->descriptorSet, 0, nullptr);
	m_state.invalidateDescriptorSetCache();
	vkObjDescriptorSet->flagForCurrentCommandBuffer();

	vkCmdDraw(m_state.currentCommandBuffer, 6, 1, 0, 0);

	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnPassEnd(s_wyCopyShadowRawPassKey, WyFboBrkSetSwitch, nullptr, false, GetCurrentCommandBufferId());
	vkCmdEndRenderPass(m_state.currentCommandBuffer);

	barrier_image<SYNC_OP::IMAGE_READ, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(srcTextureVk, srcImageSubresource, srcTextureVk->GetSampledLayout()); // wait for drawcall to complete before any other operations on the source image
	barrier_image<SYNC_OP::IMAGE_WRITE, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(dstTextureVk, dstImageSubresource, dstTextureVk->GetSampledLayout()); // wait for drawcall to complete before any other operations on the destination image

	// restore viewport and scissor box
	vkCmdSetViewport(m_state.currentCommandBuffer, 0, 1, &m_state.currentViewport);
	vkCmdSetScissor(m_state.currentCommandBuffer, 0, 1, &m_state.currentScissorRect);

	LatteTexture_TrackTextureGPUWrite(dstTextureVk, texDstSlice, texDstMip, LatteTexture_getNextUpdateEventCounter());
}

struct vkComponentDesc_t
{
	enum class TYPE : uint8
	{
		NONE,
		UNORM,
		SNORM,
		FLOAT
	};
	uint8 bits;
	TYPE type;

	vkComponentDesc_t(uint8 b, TYPE t) : bits(b), type(t) {};
	friend bool operator==(const vkComponentDesc_t& lhs, const vkComponentDesc_t& rhs)
	{
		return lhs.bits == rhs.bits && lhs.type == rhs.type;
	}
};

bool vkIsDepthFormat(VkFormat imageFormat)
{
	switch (imageFormat)
	{
	case VK_FORMAT_D32_SFLOAT_S8_UINT:
	case VK_FORMAT_D24_UNORM_S8_UINT:
	case VK_FORMAT_D32_SFLOAT:
	case VK_FORMAT_D16_UNORM:
		return true;
	default:
		break;
	}
	return false;
}

vkComponentDesc_t vkGetFormatDepthBits(VkFormat imageFormat)
{
	switch (imageFormat)
	{
	case VK_FORMAT_D32_SFLOAT_S8_UINT:
		return vkComponentDesc_t(32, vkComponentDesc_t::TYPE::FLOAT);
	case VK_FORMAT_D24_UNORM_S8_UINT:
		return vkComponentDesc_t(24, vkComponentDesc_t::TYPE::UNORM);
	case VK_FORMAT_D32_SFLOAT:
		return vkComponentDesc_t(32, vkComponentDesc_t::TYPE::FLOAT);
	case VK_FORMAT_D16_UNORM:
		return vkComponentDesc_t(16, vkComponentDesc_t::TYPE::UNORM);
	default:
		break;
	}
	return vkComponentDesc_t(0, vkComponentDesc_t::TYPE::NONE);
}

void VulkanRenderer::wyDcTransferShutdown()
{
	for (auto& it : m_wyDcTransferSlots)
	{
		if (it.buffer != VK_NULL_HANDLE || it.memory != VK_NULL_HANDLE)
			memoryManager->DeleteBuffer(it.buffer, it.memory);
		it.everUsed = false;
		it.lastCommandBufferId = 0;
	}
}

bool VulkanRenderer::surfaceCopy_viaDcTransfer(LatteTextureVk* srcTextureVk, sint32 texSrcMip, sint32 texSrcSlice, LatteTextureVk* dstTextureVk, sint32 texDstMip, sint32 texDstSlice, sint32 effectiveCopyWidth, sint32 effectiveCopyHeight)
{
	if (!srcTextureVk || !dstTextureVk || effectiveCopyWidth <= 0 || effectiveCopyHeight <= 0)
		return false;
	if (WyPerf_ClrBreakProfEnabled())
	{
		const uint64 l_cmdId = GetCurrentCommandBufferId();
		WyPerf_ClrProfTouchTexture(srcTextureVk, texSrcSlice, texSrcMip, WYCLR_EV_COPY_SRC, l_cmdId);
		WyPerf_ClrProfTouchTexture(dstTextureVk, texDstSlice, texDstMip, WYCLR_EV_COPY_DST, l_cmdId);
	}
	if (!srcTextureVk->isDepth || dstTextureVk->isDepth)
		return false;
	if (srcTextureVk->GetFormat() != VK_FORMAT_D16_UNORM || dstTextureVk->GetFormat() != VK_FORMAT_R16_UNORM)
		return false;
	if (srcTextureVk->Is3DTexture() || dstTextureVk->Is3DTexture())
		return false;

	sint32 srcW, srcH, dstW, dstH;
	srcTextureVk->GetEffectiveSize(srcW, srcH, texSrcMip);
	dstTextureVk->GetEffectiveSize(dstW, dstH, texDstMip);
	if (effectiveCopyWidth > srcW || effectiveCopyHeight > srcH || effectiveCopyWidth > dstW || effectiveCopyHeight > dstH)
		return false;
	// Keep the experiment narrow: overwrite the full destination (same as the copy-shader pass).
	if (effectiveCopyWidth < dstW || effectiveCopyHeight < dstH)
		return false;

	const uint64 l_bytes64 = (uint64)effectiveCopyWidth * (uint64)effectiveCopyHeight * 2ull;
	if (l_bytes64 == 0 || l_bytes64 > (uint64)kWyDcTransferSlotSize)
		return false;
	const uint32 l_bytes = (uint32)l_bytes64;

	static bool s_wyFmtChecked = false;
	static bool s_wyFmtOk = false;
	if (!s_wyFmtChecked)
	{
		s_wyFmtChecked = true;
		VkFormatProperties srcProps{}, dstProps{};
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_D16_UNORM, &srcProps);
		vkGetPhysicalDeviceFormatProperties(m_physicalDevice, VK_FORMAT_R16_UNORM, &dstProps);
		s_wyFmtOk = (srcProps.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) != 0 &&
			(dstProps.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) != 0;
		cemuLog_log(LogType::Force, "OE377 dctransfer fmtSupport={} d16Optimal=0x{:x} r16Optimal=0x{:x}",
			s_wyFmtOk ? 1 : 0, (uint32)srcProps.optimalTilingFeatures, (uint32)dstProps.optimalTilingFeatures);
	}
	if (!s_wyFmtOk)
		return false;

	const uint64 l_curCmdId = GetCurrentCommandBufferId();
	WyDcTransferSlot* l_slot = nullptr;
	for (auto& it : m_wyDcTransferSlots)
	{
		if (it.everUsed && it.lastCommandBufferId == l_curCmdId)
		{
			l_slot = &it;
			break;
		}
	}
	if (!l_slot)
	{
		for (auto& it : m_wyDcTransferSlots)
		{
			if (!it.everUsed)
			{
				l_slot = &it;
				break;
			}
		}
	}
	if (!l_slot)
	{
		for (auto& it : m_wyDcTransferSlots)
		{
			if (HasCommandBufferFinished(it.lastCommandBufferId))
			{
				l_slot = &it;
				break;
			}
		}
	}
	if (!l_slot)
	{
		performanceMonitor.wyDcFallCnt++;
		return false;
	}
	if (l_slot->buffer == VK_NULL_HANDLE)
	{
		VkBuffer l_buf = VK_NULL_HANDLE;
		VkDeviceMemory l_mem = VK_NULL_HANDLE;
		if (!memoryManager->CreateBuffer(kWyDcTransferSlotSize,
				VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, l_buf, l_mem))
		{
			if (!memoryManager->CreateBuffer(kWyDcTransferSlotSize,
					VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
					0, l_buf, l_mem))
			{
				performanceMonitor.wyDcFallCnt++;
				return false;
			}
		}
		l_slot->buffer = l_buf;
		l_slot->memory = l_mem;
	}
	l_slot->everUsed = true;
	l_slot->lastCommandBufferId = l_curCmdId;

	{
		const WyCopyBreakAttr* l_wyCopyAttr = nullptr;
		WyCopyBreakAttr l_wyCopyAttrStorage;
		if (WyPerf_CopyAttrEnabled())
		{
			WyFillCopyBreakImageAttr(WyCopyEntryDcTransfer, l_wyCopyAttrStorage, m_state.activeRenderpassFBO,
				srcTextureVk, texSrcMip, texSrcSlice, 0, 0,
				dstTextureVk, texDstMip, texDstSlice, 0, 0,
				effectiveCopyWidth, effectiveCopyHeight, 1);
			l_wyCopyAttr = &l_wyCopyAttrStorage;
		}
		draw_endRenderPass(WyFboBrkCopy, l_wyCopyAttr); // OE381v
	}

	VKRObjectTexture* srcVkObj = srcTextureVk->GetImageObj();
	VKRObjectTexture* dstVkObj = dstTextureVk->GetImageObj();
	srcVkObj->flagForCurrentCommandBuffer();
	dstVkObj->flagForCurrentCommandBuffer();

	VkImageSubresourceLayers srcSub{};
	srcSub.aspectMask = srcTextureVk->GetImageAspect();
	srcSub.mipLevel = (uint32)texSrcMip;
	srcSub.baseArrayLayer = (uint32)texSrcSlice;
	srcSub.layerCount = 1;
	VkImageSubresourceLayers dstSub{};
	dstSub.aspectMask = dstTextureVk->GetImageAspect();
	dstSub.mipLevel = (uint32)texDstMip;
	dstSub.baseArrayLayer = (uint32)texDstSlice;
	dstSub.layerCount = 1;

	VkBufferImageCopy region{};
	region.bufferOffset = 0;
	region.bufferRowLength = (uint32)effectiveCopyWidth;
	region.bufferImageHeight = (uint32)effectiveCopyHeight;
	region.imageSubresource = srcSub;
	region.imageOffset = { 0, 0, 0 };
	region.imageExtent = { (uint32)effectiveCopyWidth, (uint32)effectiveCopyHeight, 1 };
	VkBufferImageCopy dstRegion = region;
	dstRegion.imageSubresource = dstSub;

	// Order prior attachment/shader/transfer accesses before the transfer read/write.
	barrier_image<SYNC_OP::IMAGE_WRITE | SYNC_OP::IMAGE_READ | SYNC_OP::ANY_TRANSFER, SYNC_OP::TRANSFER_READ>(srcTextureVk, srcSub, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	barrier_image<SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER, SYNC_OP::TRANSFER_WRITE>(dstTextureVk, dstSub, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	// Reused slot: previous buffer->image read (or a prior image->buffer write) must precede the new write.
	VkBufferMemoryBarrier bufBar{};
	bufBar.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	bufBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	bufBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	bufBar.buffer = l_slot->buffer;
	bufBar.offset = 0;
	bufBar.size = l_bytes;
	bufBar.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	bufBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &bufBar, 0, nullptr);

	const sint32 l_probe = wyGpuProbeBegin(0xFE000003u);
	vkCmdCopyImageToBuffer(m_state.currentCommandBuffer, srcVkObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l_slot->buffer, 1, &region);

	bufBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	bufBar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	vkCmdPipelineBarrier(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &bufBar, 0, nullptr);

	vkCmdCopyBufferToImage(m_state.currentCommandBuffer, l_slot->buffer, dstVkObj->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dstRegion);
	wyGpuProbeEnd(l_probe);

	// Restore the textures to their default layouts so normal sampling/rendering can resume.
	barrier_image<SYNC_OP::TRANSFER_READ, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(srcTextureVk, srcSub, srcTextureVk->GetSampledLayout());
	barrier_image<SYNC_OP::TRANSFER_WRITE, SYNC_OP::IMAGE_READ | SYNC_OP::IMAGE_WRITE | SYNC_OP::ANY_TRANSFER>(dstTextureVk, dstSub, dstTextureVk->GetSampledLayout());

	performanceMonitor.wyDcCopyCnt++;
	LatteTexture_TrackTextureGPUWrite(dstTextureVk, texDstSlice, texDstMip, LatteTexture_getNextUpdateEventCounter());
	return true;
}

bool vkIsBitCompatibleColorDepthFormat(VkFormat format1, VkFormat format2)
{
	cemu_assert_debug(vkIsDepthFormat(format1) != vkIsDepthFormat(format2));

	VkFormat depthFormat, colorFormat;
	if (vkIsDepthFormat(format1))
	{
		depthFormat = format1;
		colorFormat = format2;
	}
	else
	{
		depthFormat = format2;
		colorFormat = format1;
	}

	switch (depthFormat)
	{
	case VK_FORMAT_D32_SFLOAT_S8_UINT:
		return colorFormat == VK_FORMAT_R32_SFLOAT;
	case VK_FORMAT_D24_UNORM_S8_UINT:
		return false; // there is no 24-bit color format
	case VK_FORMAT_D32_SFLOAT:
		return colorFormat == VK_FORMAT_R32_SFLOAT;
	case VK_FORMAT_D16_UNORM:
		return colorFormat == VK_FORMAT_R16_UNORM;
	default:
		break;
	}
	return false;
}

void VulkanRenderer::surfaceCopy_copySurfaceWithFormatConversion(LatteTexture* sourceTexture, sint32 srcMip, sint32 srcSlice, LatteTexture* destinationTexture, sint32 dstMip, sint32 dstSlice, sint32 width, sint32 height)
{
	if (sourceTexture)
	{
		LatteTC_MarkTextureStillInUse(sourceTexture);
		LatteTexture_WyDiagOnDrawTexture(sourceTexture, true);
	}
	if (destinationTexture)
	{
		LatteTC_MarkTextureStillInUse(destinationTexture);
		LatteTexture_WyDiagOnDrawTexture(destinationTexture, true);
	}
	if (sourceTexture && destinationTexture && WyDrcSkip_GetState().activeTrackedCount.load(std::memory_order_relaxed) > 0)
	{
		const uint32 l_drcFc = LatteGPUState.frameCounter;
		uint32 l_dstStart = 0, l_dstSize = 0, l_srcStart = 0, l_srcSize = 0;
		LatteTexture_GetPhysicalRange(destinationTexture, l_dstStart, l_dstSize);
		LatteTexture_GetPhysicalRange(sourceTexture, l_srcStart, l_srcSize);
		const bool l_dstCanSkip = !destinationTexture->enableReadback && LatteTexture_IsDrcTrackable(destinationTexture) &&
			WyDrcSkip_CanSkipPhys(l_dstStart, l_dstSize, l_drcFc);
		const bool l_srcCovered = (l_srcStart == l_dstStart && l_srcSize == l_dstSize) ||
			(!sourceTexture->enableReadback && LatteTexture_IsDrcTrackable(sourceTexture) &&
				WyDrcSkip_CanSkipPhys(l_srcStart, l_srcSize, l_drcFc));
		if (l_dstCanSkip && l_srcCovered)
		{
			WyDrcSkip_GetState().skipCopies.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		if (l_srcStart != l_dstStart || l_srcSize != l_dstSize)
			WyDrcSkip_NoteNonDrcRead(l_srcStart, l_srcSize, l_drcFc);
	}
	if (WyPerf_ClrBreakProfEnabled())
	{
		const uint64 l_cmdId = GetCurrentCommandBufferId();
		WyPerf_ClrProfTouchTexture(sourceTexture, srcSlice, srcMip, WYCLR_EV_COPY_SRC, l_cmdId);
		WyPerf_ClrProfTouchTexture(destinationTexture, dstSlice, dstMip, WYCLR_EV_COPY_DST, l_cmdId);
	}
	// scale copy size to effective size
	sint32 effectiveCopyWidth = width;
	sint32 effectiveCopyHeight = height;
	LatteTexture_scaleToEffectiveSize(sourceTexture, &effectiveCopyWidth, &effectiveCopyHeight, srcMip);
	sint32 sourceEffectiveWidth, sourceEffectiveHeight;
	sourceTexture->GetEffectiveSize(sourceEffectiveWidth, sourceEffectiveHeight, srcMip);
	sint32 destEffectiveWidth, destEffectiveHeight;
	destinationTexture->GetEffectiveSize(destEffectiveWidth, destEffectiveHeight, dstMip);
	if (sourceTexture->overwriteInfo.hasResolutionOverwrite || destinationTexture->overwriteInfo.hasResolutionOverwrite)
	{
		effectiveCopyWidth = std::min(effectiveCopyWidth, std::min(sourceEffectiveWidth, destEffectiveWidth));
		effectiveCopyHeight = std::min(effectiveCopyHeight, std::min(sourceEffectiveHeight, destEffectiveHeight));
		if (effectiveCopyWidth <= 0 || effectiveCopyHeight <= 0)
			return;
	}

	sint32 texSrcMip = srcMip;
	sint32 texSrcSlice = srcSlice;
	sint32 texDstMip = dstMip;
	sint32 texDstSlice = dstSlice;

	LatteTextureVk* srcTextureVk = (LatteTextureVk*)sourceTexture;
	LatteTextureVk* dstTextureVk = (LatteTextureVk*)destinationTexture;
	if (srcTextureVk && srcTextureVk->WyIsPpAltActive())
		wyPpMaterialize(srcTextureVk);
	if (dstTextureVk && dstTextureVk->WyIsPpAltActive())
		wyPpMaterialize(dstTextureVk);

	// check if texture rescale ratios match
	// todo - if not, we have to use drawcall based copying
	if (!LatteTexture_doesEffectiveRescaleRatioMatch(srcTextureVk, texSrcMip, dstTextureVk, texDstMip))
	{
		cemuLog_logDebug(LogType::Force, "surfaceCopy_copySurfaceViaDrawcall(): Mismatching dimensions");
		return;
	}

	// check if bpp size matches
	if (srcTextureVk->GetBPP() != dstTextureVk->GetBPP())
	{
		cemuLog_logDebug(LogType::Force, "surfaceCopy_copySurfaceViaDrawcall(): Mismatching BPP");
		return;
	}

	// OE366: 位布局完全兼容的 depth<->color 拷贝（如 D16_UNORM -> R16_UNORM）直接走 vkCmdCopyImage，
	// 跳过每次的全屏 drawcall + render pass 打断/重载。debug.andwellu.rawdc=0 可回退到旧 drawcall 路径。
	{
#ifdef __ANDROID__
		// OE372: 默认关闭，需 debug.andwellu.rawdc=1 显式启用（stencil/格式/别名合法性尚未验证）
		static const bool s_wyRawDC = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.rawdc", p) > 0 && p[0] == '1';
		}();
#else
		static const bool s_wyRawDC = false;
#endif
		if (s_wyRawDC && vkIsBitCompatibleColorDepthFormat(srcTextureVk->GetFormat(), dstTextureVk->GetFormat()))
		{
			texture_copyImageSubData(sourceTexture, texSrcMip, 0, 0, texSrcSlice, destinationTexture, texDstMip, 0, 0, texDstSlice, effectiveCopyWidth, effectiveCopyHeight, 1);
			return;
		}
	}

	// OE377: opt-in (debug.andwellu.dctransfer=1) narrow D16_UNORM depth -> R16_UNORM color
	// transfer path: depth -> staging buffer -> color instead of a copy-shader render pass.
	// Keeps real data synchronization and barriers; falls back to the drawcall path on any mismatch.
	{
#ifdef __ANDROID__
		static const bool s_wyDcTransfer = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			return __system_property_get("debug.andwellu.dctransfer", p) > 0 && p[0] == '1';
		}();
#else
		static const bool s_wyDcTransfer = false;
#endif
		if (s_wyDcTransfer && srcTextureVk->isDepth && !dstTextureVk->isDepth &&
			srcTextureVk->GetFormat() == VK_FORMAT_D16_UNORM && dstTextureVk->GetFormat() == VK_FORMAT_R16_UNORM)
		{
			if (surfaceCopy_viaDcTransfer(srcTextureVk, texSrcMip, texSrcSlice, dstTextureVk, texDstMip, texDstSlice, effectiveCopyWidth, effectiveCopyHeight))
				return;
		}
	}

	surfaceCopy_viaDrawcall(srcTextureVk, texSrcMip, texSrcSlice, dstTextureVk, texDstMip, texDstSlice, effectiveCopyWidth, effectiveCopyHeight);
}

// called whenever a texture is destroyed
// it is guaranteed that the texture is not in use and all associated resources (descriptor sets, framebuffers) can be destroyed safely
void VulkanRenderer::surfaceCopy_notifyTextureRelease(LatteTextureVk* hostTexture)
{
	for (auto& itr : m_copySurfacePipelineCache)
	{
		auto& pipelineInfo = itr.second;
		
		auto itrDescriptors = pipelineInfo->map_descriptors.find(hostTexture);
		if (itrDescriptors != pipelineInfo->map_descriptors.end())
		{
			for (auto p : itrDescriptors->second.m_array)
			{
				if (p)
				{
					VulkanRenderer::GetInstance()->ReleaseDestructibleObject(p->vkObjDescriptorSet);
					p->vkObjDescriptorSet = nullptr;
					VulkanRenderer::GetInstance()->ReleaseDestructibleObject(p->vkObjImageView);
					p->vkObjImageView = nullptr;
				}
			}
			pipelineInfo->map_descriptors.erase(itrDescriptors);
		}

		auto itrFramebuffers = pipelineInfo->map_framebuffers.find(hostTexture);
		if (itrFramebuffers != pipelineInfo->map_framebuffers.end())
		{
			for (auto p : itrFramebuffers->second.m_array)
			{
				if (p)
					VulkanRenderer::GetInstance()->ReleaseDestructibleObject(p->vkObjFramebuffer);
			}
			pipelineInfo->map_framebuffers.erase(itrFramebuffers);
		}
	}
}

void VulkanRenderer::surfaceCopy_cleanup()
{
	for(auto& i : m_copySurfacePipelineCache)
	{
		delete i.second;
	}
	m_copySurfacePipelineCache = {};
}
