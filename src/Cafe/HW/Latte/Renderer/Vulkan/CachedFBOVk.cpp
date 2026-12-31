#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/CachedFBOVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyS1bProbe.h"

std::atomic<uint64> CachedFBOVk::s_wyNextInstanceId{ 1 };

void CachedFBOVk::CreateRenderPass()
{
	VKRObjectRenderPass::AttachmentInfo_t attachmentInfo;

	for (int i = 0; i < 8; ++i)
	{
		auto& buffer = colorBuffer[i];
		auto textureViewVk = (LatteTextureViewVk*)buffer.texture;
		if (!textureViewVk)
		{
			attachmentInfo.colorAttachment[i].viewObj = nullptr;
			continue;
		}
		// setup color attachment
		auto viewObj = textureViewVk->GetIdentityView();
		attachmentInfo.colorAttachment[i].viewObj = viewObj;
		attachmentInfo.colorAttachment[i].format = textureViewVk->GetFormat();
	}

	// setup depth attachment
	if (depthBuffer.texture)
	{
		LatteTextureViewVk* depthTexVk = static_cast<LatteTextureViewVk*>(depthBuffer.texture);
		auto depthBufferViewObj = depthTexVk->GetIdentityView();
		attachmentInfo.depthAttachment.viewObj = depthBufferViewObj;
		attachmentInfo.depthAttachment.format = depthTexVk->GetFormat();
		attachmentInfo.depthAttachment.hasStencil = depthTexVk->baseTexture->hasStencil;
	}
	else
	{
		// no depth attachment
		attachmentInfo.depthAttachment.viewObj = nullptr;
	}

	m_vkrObjRenderPass = new VKRObjectRenderPass(attachmentInfo);
}

CachedFBOVk::~CachedFBOVk()
{
	while (!m_usedByPipelines.empty())
		delete m_usedByPipelines[0];
	auto vkr = VulkanRenderer::GetInstance();
	for (auto& it : m_wyRenderPassVariants)
	{
		vkr->ReleaseDestructibleObject(it.second.framebuffer);
		vkr->ReleaseDestructibleObject(it.second.renderPass);
	}
	m_wyRenderPassVariants.clear();
	for (int p = 0; p < 2; ++p)
	{
		if (m_wySubpassPp[p].framebuffer) vkr->ReleaseDestructibleObject(m_wySubpassPp[p].framebuffer);
		if (m_wySubpassPp[p].renderPass) vkr->ReleaseDestructibleObject(m_wySubpassPp[p].renderPass);
		m_wySubpassPp[p] = {};
	}
	vkr->ReleaseDestructibleObject(m_vkrObjFramebuffer);
	m_vkrObjFramebuffer = nullptr;
	vkr->ReleaseDestructibleObject(m_vkrObjRenderPass);
	m_vkrObjRenderPass = nullptr;
}

CachedFBOVk::WyRenderPassVariant* CachedFBOVk::GetWyRenderPassVariant(uint32 clearMask)
{
	for (uint32 i = 0; i < m_wyInlineVariantCount; ++i)
	{
		if (m_wyInlineVariants[i].mask == clearMask)
			return m_wyInlineVariants[i].variant;
	}
	auto it = m_wyRenderPassVariants.find(clearMask);
	if (it != m_wyRenderPassVariants.end())
		return &it->second;
	VKRObjectRenderPass::AttachmentInfo_t attachmentInfo{};
	for (int i = 0; i < 8; ++i)
	{
		auto textureViewVk = (LatteTextureViewVk*)colorBuffer[i].texture;
		if (!textureViewVk)
			continue;
		attachmentInfo.colorAttachment[i].viewObj = textureViewVk->GetIdentityView();
		attachmentInfo.colorAttachment[i].format = textureViewVk->GetFormat();
	}
	if (depthBuffer.texture)
	{
		LatteTextureViewVk* depthTexVk = static_cast<LatteTextureViewVk*>(depthBuffer.texture);
		attachmentInfo.depthAttachment.viewObj = depthTexVk->GetIdentityView();
		attachmentInfo.depthAttachment.format = depthTexVk->GetFormat();
		attachmentInfo.depthAttachment.hasStencil = depthTexVk->baseTexture->hasStencil;
	}
	auto* rp = new VKRObjectRenderPass(attachmentInfo, Latte::GPU_LIMITS::NUM_COLOR_ATTACHMENTS, clearMask);
	std::array<VKRObjectTextureView*, 9> imageViews{};
	int imageViewIndex = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		VKRObjectTextureView* cbView = GetColorBufferImageView(i);
		if (i == 0 && cbView && (clearMask & kWyRpMaskPpAlt) != 0 && colorBuffer[0].texture && colorBuffer[0].texture->baseTexture)
		{
			auto* ppView = static_cast<LatteTextureVk*>(colorBuffer[0].texture->baseTexture)->WyGetPpViewObj();
			if (ppView)
				cbView = ppView;
		}
		if (cbView)
			imageViews[imageViewIndex++] = cbView;
	}
	bool hasStencil = false;
	VKRObjectTextureView* depthView = GetDepthStencilBufferImageView(hasStencil);
	if (depthView)
		imageViews[imageViewIndex++] = depthView;
	auto* fb = new VKRObjectFramebuffer(rp, std::span<VKRObjectTextureView*>(imageViews.data(), imageViewIndex), m_size);
	auto result = m_wyRenderPassVariants.emplace(clearMask, WyRenderPassVariant{ rp, fb });
	WyRenderPassVariant* ptr = &result.first->second;
	if (m_wyInlineVariantCount < kWyInlineVariantCount)
	{
		m_wyInlineVariants[m_wyInlineVariantCount++] = { clearMask, ptr };
	}
	return ptr;
}

CachedFBOVk::WyRenderPassVariant* CachedFBOVk::GetWySubpassPpPair(int srcParity)
{
	if (srcParity != 0 && srcParity != 1)
		return nullptr;
	if (m_wySubpassPp[srcParity].renderPass && m_wySubpassPp[srcParity].framebuffer)
		return &m_wySubpassPp[srcParity];
	if (depthBuffer.texture != nullptr || !colorBuffer[0].texture || !colorBuffer[0].texture->baseTexture)
		return nullptr;
	for (uint32 i = 1; i < 8; ++i)
		if (colorBuffer[i].texture != nullptr)
			return nullptr;
	auto* baseTex = static_cast<LatteTextureVk*>(colorBuffer[0].texture->baseTexture);
	if (baseTex->isDepth || baseTex->IsCompressedFormat() || baseTex->dim != Latte::E_DIM::DIM_2D ||
		baseTex->mipLevels != 1 || baseTex->depth != 1)
		return nullptr;
	if (!baseTex->WyEnsurePpImage())
		return nullptr;
	VKRObjectTextureView* baseView = GetColorBufferImageView(0);
	VKRObjectTextureView* ppView = baseTex->WyGetPpViewObj();
	if (!baseView || !ppView)
		return nullptr;
	const VkFormat colorFmt = static_cast<LatteTextureViewVk*>(colorBuffer[0].texture)->GetFormat();
	// Both parities share one renderPass (created once on slot 0 or slot 1).
	VKRObjectRenderPass* rp = m_wySubpassPp[0].renderPass ? m_wySubpassPp[0].renderPass : m_wySubpassPp[1].renderPass;
	if (!rp)
	{
		rp = new VKRObjectRenderPass(VKRObjectRenderPass::WySubpassPpTag{}, colorFmt);
		if (rp->m_renderPass == VK_NULL_HANDLE)
		{
			delete rp;
			return nullptr;
		}
	}
	else
	{
		rp->incRef();
	}
	std::array<VKRObjectTextureView*, 2> views{};
	views[0] = (srcParity == 0) ? baseView : ppView;
	views[1] = (srcParity == 0) ? ppView : baseView;
	auto* fb = new VKRObjectFramebuffer(rp, std::span<VKRObjectTextureView*>(views.data(), 2), m_size);
	m_wySubpassPp[srcParity] = { rp, fb };
	return &m_wySubpassPp[srcParity];
}

VKRObjectTextureView* CachedFBOVk::GetColorBufferImageView(uint32 index)
{
	cemu_assert(index < 8);
	auto& cb = colorBuffer[index];
	auto textureViewVk = (LatteTextureViewVk*)cb.texture;
	if (!textureViewVk)
		return nullptr;
	auto viewDim = textureViewVk->dim;
	if (viewDim == Latte::E_DIM::DIM_3D)
		viewDim = Latte::E_DIM::DIM_2D; // bind 3D texture slices as 2D images
	return textureViewVk->GetIdentityView();
}

VKRObjectTextureView* CachedFBOVk::GetDepthStencilBufferImageView(bool& hasStencil)
{
	hasStencil = false;
	auto textureViewVk = (LatteTextureViewVk*)depthBuffer.texture;
	if (!textureViewVk)
		return nullptr;
	cemu_assert_debug(textureViewVk->numMip == 1);
	hasStencil = textureViewVk->baseTexture->hasStencil;
	return textureViewVk->GetIdentityView();
}

void CachedFBOVk::CreateFramebuffer()
{
	std::array<VKRObjectTextureView*, 9> imageViews{};
	int imageViewIndex = 0;
	for (uint32 i = 0; i < 8; ++i)
	{
		VKRObjectTextureView* cbView = GetColorBufferImageView(i);
		if (!cbView)
			continue;
		imageViews[imageViewIndex++] = cbView;
	}

	bool hasStencil = false;
	VKRObjectTextureView* depthStencilView = GetDepthStencilBufferImageView(hasStencil);
	if (depthStencilView)
		imageViews[imageViewIndex++] = depthStencilView;

	cemu_assert_debug(imageViewIndex < 9);

	m_vkrObjFramebuffer = new VKRObjectFramebuffer(m_vkrObjRenderPass, std::span<VKRObjectTextureView*>(imageViews.data(), imageViewIndex), m_size);

	m_extend = { (uint32)m_size.x, (uint32)m_size.y };
}


void CachedFBOVk::InitDynamicRenderingData()
{
	// init struct for KHR_dynamic_rendering
	for (int i = 0; i < 8; ++i)
	{
		m_vkColorAttachments[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
		m_vkColorAttachments[i].pNext = nullptr;
		m_vkColorAttachments[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;

		m_vkColorAttachments[i].resolveMode = VK_RESOLVE_MODE_NONE;
		m_vkColorAttachments[i].resolveImageView = VK_NULL_HANDLE;
		m_vkColorAttachments[i].resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		m_vkColorAttachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		m_vkColorAttachments[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;

		// ignore clearValue

		VKRObjectTextureView* cbView = GetColorBufferImageView(i);

		auto& buffer = colorBuffer[i];
		if (!cbView)
		{
			m_vkColorAttachments[i].imageView = VK_NULL_HANDLE;
			continue;
		}
		else
		{
			m_vkColorAttachments[i].imageLayout = static_cast<LatteTextureVk*>(buffer.texture->baseTexture)->GetAttachmentLayout();
			m_vkColorAttachments[i].imageView = cbView->m_textureImageView;
		}
	}

	m_vkRenderingInfo.pColorAttachments = m_vkColorAttachments;
	m_vkRenderingInfo.colorAttachmentCount = 8;
	// trim the color attachment list if tail entries are not set
	while (m_vkRenderingInfo.colorAttachmentCount > 0)
	{
		if (m_vkColorAttachments[m_vkRenderingInfo.colorAttachmentCount - 1].imageView)
			break;
		m_vkRenderingInfo.colorAttachmentCount--;
	}

	// initially set both stencil and depth attachment to an empty default
	m_vkDepthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
	m_vkDepthAttachment.pNext = nullptr;
	m_vkDepthAttachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
	m_vkDepthAttachment.resolveMode = VK_RESOLVE_MODE_NONE;
	m_vkDepthAttachment.resolveImageView = VK_NULL_HANDLE;
	m_vkDepthAttachment.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	m_vkDepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	m_vkDepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

	m_vkStencilAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
	m_vkStencilAttachment.pNext = nullptr;
	m_vkStencilAttachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
	m_vkStencilAttachment.resolveMode = VK_RESOLVE_MODE_NONE;
	m_vkStencilAttachment.resolveImageView = VK_NULL_HANDLE;
	m_vkStencilAttachment.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	m_vkStencilAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	m_vkStencilAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

	m_vkRenderingInfo.pDepthAttachment = nullptr;
	m_vkRenderingInfo.pStencilAttachment = nullptr;

	bool hasStencil = false;
	VKRObjectTextureView* depthStencilView = GetDepthStencilBufferImageView(hasStencil);

	// setup depth and stencil attachment
	if (depthStencilView)
	{
		auto depthTexVk = static_cast<LatteTextureVk*>(depthBuffer.texture->baseTexture);
		m_vkDepthAttachment.imageLayout = depthTexVk->GetAttachmentLayout();
		m_vkStencilAttachment.imageLayout = depthTexVk->GetAttachmentLayout();
		m_vkDepthAttachment.imageView = depthStencilView->m_textureImageView;
		m_vkDepthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		m_vkDepthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		m_vkRenderingInfo.pDepthAttachment = &m_vkDepthAttachment;
		if (hasStencil)
		{
			m_vkStencilAttachment.imageView = depthStencilView->m_textureImageView;
			m_vkStencilAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			m_vkStencilAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			m_vkRenderingInfo.pStencilAttachment = &m_vkStencilAttachment;
		}
	}

	m_vkRenderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR;
	m_vkRenderingInfo.pNext = nullptr;
	m_vkRenderingInfo.flags = 0;
	m_vkRenderingInfo.renderArea.offset = { 0, 0 };
	m_vkRenderingInfo.renderArea.extent = m_extend;
	m_vkRenderingInfo.viewMask = 0; // multiview disabled
	m_vkRenderingInfo.layerCount = 1;
}

static uint32 s_selfDependencyCheckIndex = 1;

CachedFBOVk::RendertargetSelfDependencyMask CachedFBOVk::CheckForSelfDependency(VkDescriptorSetInfo* vsDS, VkDescriptorSetInfo* gsDS, VkDescriptorSetInfo* psDS) const
{
	// G-2B Round 6: fast-exit before touching FBO attachment cache lines when no stage samples any FBO candidate
	const bool vsHasCand = (vsDS != nullptr && !vsDS->list_fboCandidates.empty());
	const bool gsHasCand = (gsDS != nullptr && !gsDS->list_fboCandidates.empty());
	const bool psHasCand = (psDS != nullptr && !psDS->list_fboCandidates.empty());
	if (!vsHasCand && !gsHasCand && !psHasCand)
		return {};

	s_selfDependencyCheckIndex++;
	const uint32 curColIndex = s_selfDependencyCheckIndex;
	for (auto& colorAttachment : colorBuffer)
	{
		if (colorAttachment.texture)
		{
			LatteTextureVk* vkTex = static_cast<LatteTextureVk*>(colorAttachment.texture->baseTexture);
			vkTex->m_selfDependencyCheckIndex = curColIndex;
			vkTex->m_selfDependencyCheckAspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		}
	}
	if (depthBuffer.texture)
	{
		LatteTextureVk* vkTex = static_cast<LatteTextureVk*>(depthBuffer.texture->baseTexture);
		vkTex->m_selfDependencyCheckIndex = curColIndex;
		vkTex->m_selfDependencyCheckAspectMask = depthBuffer.hasStencil ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT): VK_IMAGE_ASPECT_DEPTH_BIT;
	}

	// OE365: 只有实际 texel 子资源（mip/slice 范围）与附件 view 重叠才算 self-dependency。
	// 之前只比较 baseTexture 指针：渲染 depth array 第 N 层同时采样第 0..N-1 层（阴影/级联）会被误判，
	// 导致每帧 ~32 次 same-FBO render pass 切分。
	static auto wyViewOverlaps = [](const LatteTextureView* sampled, const LatteTextureView* attachment) -> bool
	{
		if (!sampled || !attachment)
			return true;
		if (sampled->firstMip >= attachment->firstMip + attachment->numMip ||
			attachment->firstMip >= sampled->firstMip + sampled->numMip)
			return false;
		if (sampled->firstSlice >= attachment->firstSlice + attachment->numSlice ||
			attachment->firstSlice >= sampled->firstSlice + sampled->numSlice)
			return false;
		return true;
	};

	auto getSelfDependencyMask = [curColIndex, this](VkDescriptorSetInfo* ds) -> VkImageAspectFlags
	{
		VkImageAspectFlags aspectMask = 0;
		if (!ds || ds->list_fboCandidates.empty())
			return aspectMask;
		for (auto* sampledView : ds->list_referencedViews)
		{
			if (!sampledView || !sampledView->baseTexture)
				continue;
			LatteTextureVk* vkTex = static_cast<LatteTextureVk*>(sampledView->baseTexture);
			if (vkTex->m_selfDependencyCheckIndex != curColIndex)
				continue;
			bool overlap = false;
			for (auto& ca : colorBuffer)
			{
				if (!ca.texture || ca.texture->baseTexture != sampledView->baseTexture)
					continue;
				if (wyViewOverlaps(sampledView, ca.texture))
				{
					aspectMask |= VK_IMAGE_ASPECT_COLOR_BIT;
					overlap = true;
					break;
				}
			}
			if (!overlap && depthBuffer.texture && depthBuffer.texture->baseTexture == sampledView->baseTexture)
			{
				if (wyViewOverlaps(sampledView, depthBuffer.texture))
					aspectMask |= vkTex->m_selfDependencyCheckAspectMask;
			}
		}
		return aspectMask;
	};

	RendertargetSelfDependencyMask selfDepInfo{};
	VkImageAspectFlags vertexAspectFlags = vsHasCand ? getSelfDependencyMask(vsDS) : 0;
	VkImageAspectFlags geometryAspectFlags = gsHasCand ? getSelfDependencyMask(gsDS) : 0;
	VkImageAspectFlags pixelAspectFlags = psHasCand ? getSelfDependencyMask(psDS) : 0;
	selfDepInfo.aspectMaskFlags = vertexAspectFlags | geometryAspectFlags | pixelAspectFlags;
	selfDepInfo.hasNonPixelSelfDependency = (vertexAspectFlags | geometryAspectFlags) != 0;
	if (selfDepInfo.aspectMaskFlags != 0 && WyS1bProbe::Enabled())
	{
		bool anyNonIdent = false, anyIdent = false, aspectMix = false;
		auto wyS1bClassify = [&](VkDescriptorSetInfo* ds)
		{
			if (!ds || ds->list_fboCandidates.empty())
				return;
			for (auto* sv : ds->list_referencedViews)
			{
				if (!sv || !sv->baseTexture)
					continue;
				LatteTextureVk* vkTex = static_cast<LatteTextureVk*>(sv->baseTexture);
				if (vkTex->m_selfDependencyCheckIndex != curColIndex)
					continue;
				for (auto& ca : colorBuffer)
				{
					if (ca.texture && ca.texture->baseTexture == sv->baseTexture && wyViewOverlaps(sv, ca.texture))
					{
						if (ca.texture == sv)
							anyIdent = true;
						else
							anyNonIdent = true;
					}
				}
				if (depthBuffer.texture && depthBuffer.texture->baseTexture == sv->baseTexture && wyViewOverlaps(sv, depthBuffer.texture))
				{
					if (depthBuffer.texture == sv)
						anyIdent = true;
					else
						anyNonIdent = true;
					if (depthBuffer.hasStencil)
						aspectMix = true;
				}
			}
		};
		wyS1bClassify(vsDS);
		wyS1bClassify(gsDS);
		wyS1bClassify(psDS);
		uint32_t flags = 0;
		if (selfDepInfo.aspectMaskFlags & VK_IMAGE_ASPECT_COLOR_BIT)
			flags |= 1u;
		if (selfDepInfo.aspectMaskFlags & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
			flags |= 2u;
		if (anyNonIdent)
			flags |= 4u;
		if (anyIdent)
			flags |= 8u;
		if (aspectMix)
			flags |= 16u;
		uint32_t fmt = 0;
		if (colorBuffer[0].texture && colorBuffer[0].texture->baseTexture)
			fmt = (uint32_t)colorBuffer[0].texture->baseTexture->format;
		else if (depthBuffer.texture && depthBuffer.texture->baseTexture)
			fmt = (uint32_t)depthBuffer.texture->baseTexture->format;
		WyS1bProbe::OnSelfDep((uintptr_t)this, m_extend.width, m_extend.height, fmt, flags);
	}
	return selfDepInfo;
}
