#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include <algorithm>
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureViewVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"

LatteTextureVk::LatteTextureVk(class VulkanRenderer* vkRenderer, Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle,
	Latte::E_HWTILEMODE tileMode, bool isDepth)
	: LatteTexture(dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth), m_vkr(vkRenderer)
{
	vkObjTex = new VKRObjectTexture();

	VkImageCreateInfo imageInfo{};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	
	sint32 effectiveBaseWidth = width;
	sint32 effectiveBaseHeight = height;
	sint32 effectiveBaseDepth = depth;
	if (overwriteInfo.hasResolutionOverwrite)
	{
		effectiveBaseWidth = overwriteInfo.width;
		effectiveBaseHeight = overwriteInfo.height;
		effectiveBaseDepth = overwriteInfo.depth;
	}
	effectiveBaseDepth = std::max(1, effectiveBaseDepth);

	imageInfo.extent.width = effectiveBaseWidth;
	imageInfo.extent.height = effectiveBaseHeight;
	imageInfo.mipLevels = mipLevels;
	imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;

	if (dim == Latte::E_DIM::DIM_3D)
	{
		imageInfo.extent.depth = effectiveBaseDepth;
		imageInfo.arrayLayers = 1;
		imageInfo.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
	}
	else
	{
		imageInfo.extent.depth = 1;
		imageInfo.arrayLayers = effectiveBaseDepth;
		if (dim != Latte::E_DIM::DIM_1D && (effectiveBaseDepth % 6) == 0 && effectiveBaseWidth == effectiveBaseHeight)
			imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	}
	
	VulkanRenderer::FormatInfoVK texFormatInfo;
	vkRenderer->GetTextureFormatInfoVK(format, isDepth, dim, effectiveBaseWidth, effectiveBaseHeight, &texFormatInfo);
	cemu_assert_debug(hasStencil == ((texFormatInfo.vkImageAspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0));
	imageInfo.format = texFormatInfo.vkImageFormat;
	vkObjTex->m_imageAspect = texFormatInfo.vkImageAspect;
	m_isAlternateFormat = texFormatInfo.isAlternateFormat;
	
	if (isDepth == false && texFormatInfo.isCompressed)
	{
		imageInfo.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
	}
	if (isDepth == false)
		imageInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

	if (isDepth)
	{
		imageInfo.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}
	else
	{
		if(Latte::IsCompressedFormat(format) == false && texFormatInfo.vkImageFormat != VK_FORMAT_R4G4_UNORM_PACK8) // Vulkan's R4G4 cant be used as a color attachment
			imageInfo.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	}

	if (m_vkr->UseAttachmentFeedbackLoop() && (imageInfo.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0)
	{
		imageInfo.usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
		m_defaultLayout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
	}

	if (dim == Latte::E_DIM::DIM_2D)
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
	else if (dim == Latte::E_DIM::DIM_1D)
		imageInfo.imageType = VK_IMAGE_TYPE_1D;
	else if (dim == Latte::E_DIM::DIM_3D)
		imageInfo.imageType = VK_IMAGE_TYPE_3D;
	else if (dim == Latte::E_DIM::DIM_2D_ARRAY)
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
	else if (dim == Latte::E_DIM::DIM_CUBEMAP)
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
	else if (dim == Latte::E_DIM::DIM_2D_MSAA)
		imageInfo.imageType = VK_IMAGE_TYPE_2D;
	else
	{
		cemu_assert_unimplemented();
	}

	if (vkCreateImage(m_vkr->GetLogicalDevice(), &imageInfo, nullptr, &vkObjTex->m_image) != VK_SUCCESS)
		m_vkr->UnrecoverableError("Failed to create texture image");
	
	if (m_vkr->IsDebugMarkersEnabled())
	{
		VkDebugUtilsObjectNameInfoEXT objName{};
		objName.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
		objName.objectType = VK_OBJECT_TYPE_IMAGE;
		objName.pNext = nullptr;
		objName.objectHandle = (uint64_t)vkObjTex->m_image;
		auto objNameStr = fmt::format("tex_{:08x}_fmt{:04x}_tm{:x}", physAddress, (uint32)format, (uint32)tileMode);
		objName.pObjectName = objNameStr.c_str();
		vkSetDebugUtilsObjectNameEXT(m_vkr->GetLogicalDevice(), &objName);
	}

	vkObjTex->m_flags = imageInfo.flags;
	vkObjTex->m_format = imageInfo.format;

	// init layout array
	m_layoutsMips = std::max(mipLevels, 1u); // todo - use effective mip count
	m_layoutsDepth = std::max(depth, 1u);
	if (Is3DTexture())
		m_layouts.resize(m_layoutsMips, VK_IMAGE_LAYOUT_UNDEFINED); // one per mip
	else
		m_layouts.resize(m_layoutsMips * m_layoutsDepth, VK_IMAGE_LAYOUT_UNDEFINED); // one per layer per mip
	if (isDepth && effectiveBaseWidth == 1280 && effectiveBaseHeight == 720)
		wyD720InitTracking();
}

void LatteTextureVk::wyD720InitTracking()
{
	if (wyD720Tracked)
		return;
	wyD720Tracked = true;
	const size_t count = (size_t)m_layoutsMips * (size_t)std::max(m_layoutsDepth, 1u);
	wyD720WriteGen.assign(count, 1); // initially dirty: contents were never observed
	wyD720CleanGen.assign(count, 0);
	wyD720ShadowCleanGen.assign(count, 0);
	wyD720SeenWriteCounter = lastContentWriteEventCounter;
	wyD720SeenUpdateCounter = lastUpdateEventCounter;
	wyD720ShadowSeenWriteCounter = lastContentWriteEventCounter;
	wyD720ShadowSeenUpdateCounter = lastUpdateEventCounter;
}

bool LatteTextureVk::wyD720ShadowAnyDirty(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount) const
{
	if (!wyD720Tracked || m_layoutsMips == 0 || m_layoutsDepth == 0 || wyD720ShadowCleanGen.size() != wyD720WriteGen.size())
		return true;
	const sint32 mipEnd = std::min<sint32>(m_layoutsMips, std::max<sint32>(firstMip, 0) + std::max<sint32>(mipCount, 1));
	const sint32 sliceEnd = std::min<sint32>(m_layoutsDepth, std::max<sint32>(firstSlice, 0) + std::max<sint32>(sliceCount, 1));
	for (sint32 m = std::max<sint32>(firstMip, 0); m < mipEnd; ++m)
		for (sint32 s = std::max<sint32>(firstSlice, 0); s < sliceEnd; ++s)
		{
			const size_t idx = (size_t)m * m_layoutsDepth + (size_t)s;
			if (wyD720ShadowCleanGen[idx] != wyD720WriteGen[idx])
				return true;
		}
	return false;
}

void LatteTextureVk::wyD720ShadowMarkClean(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
{
	if (!wyD720Tracked || m_layoutsMips == 0 || m_layoutsDepth == 0)
		return;
	if (wyD720ShadowCleanGen.size() != wyD720WriteGen.size())
		wyD720ShadowCleanGen.assign(wyD720WriteGen.size(), 0);
	const sint32 mipEnd = std::min<sint32>(m_layoutsMips, std::max<sint32>(firstMip, 0) + std::max<sint32>(mipCount, 1));
	const sint32 sliceEnd = std::min<sint32>(m_layoutsDepth, std::max<sint32>(firstSlice, 0) + std::max<sint32>(sliceCount, 1));
	for (sint32 m = std::max<sint32>(firstMip, 0); m < mipEnd; ++m)
		for (sint32 s = std::max<sint32>(firstSlice, 0); s < sliceEnd; ++s)
		{
			const size_t idx = (size_t)m * m_layoutsDepth + (size_t)s;
			wyD720ShadowCleanGen[idx] = wyD720WriteGen[idx];
		}
}

bool LatteTextureVk::wyD720ShadowCheckEvents()
{
	if (!wyD720Tracked)
		return false;
	const bool changed = (lastContentWriteEventCounter != wyD720ShadowSeenWriteCounter) || (lastUpdateEventCounter != wyD720ShadowSeenUpdateCounter);
	if (!changed)
		return false;
	wyD720ShadowSeenWriteCounter = lastContentWriteEventCounter;
	wyD720ShadowSeenUpdateCounter = lastUpdateEventCounter;
	if (m_layoutsMips != 0 && m_layoutsDepth != 0 && wyD720WriteGen.size() == (size_t)m_layoutsMips * (size_t)m_layoutsDepth)
		for (auto& gen : wyD720WriteGen)
			gen++; // untracked/content event: force a fresh copy
	return true;
}

void LatteTextureVk::wyD720MarkWrite(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
{
	if (!wyD720Tracked)
		return;
	wyD720WriteSeen = true;
	if (m_layoutsMips == 0 || m_layoutsDepth == 0)
		return;
	const sint32 mipEnd = std::min<sint32>(m_layoutsMips, std::max<sint32>(firstMip, 0) + std::max<sint32>(mipCount, 1));
	const sint32 sliceEnd = std::min<sint32>(m_layoutsDepth, std::max<sint32>(firstSlice, 0) + std::max<sint32>(sliceCount, 1));
	for (sint32 m = std::max<sint32>(firstMip, 0); m < mipEnd; ++m)
		for (sint32 s = std::max<sint32>(firstSlice, 0); s < sliceEnd; ++s)
			wyD720WriteGen[(size_t)m * m_layoutsDepth + (size_t)s]++;
}

bool LatteTextureVk::wyD720TakeRefresh(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
{
	if (!wyD720Tracked || m_layoutsMips == 0 || m_layoutsDepth == 0)
		return false;
	bool refreshed = false;
	const sint32 mipEnd = std::min<sint32>(m_layoutsMips, std::max<sint32>(firstMip, 0) + std::max<sint32>(mipCount, 1));
	const sint32 sliceEnd = std::min<sint32>(m_layoutsDepth, std::max<sint32>(firstSlice, 0) + std::max<sint32>(sliceCount, 1));
	for (sint32 m = std::max<sint32>(firstMip, 0); m < mipEnd; ++m)
	{
		for (sint32 s = std::max<sint32>(firstSlice, 0); s < sliceEnd; ++s)
		{
			const size_t idx = (size_t)m * m_layoutsDepth + (size_t)s;
			if (wyD720CleanGen[idx] != wyD720WriteGen[idx])
			{
				wyD720CleanGen[idx] = wyD720WriteGen[idx];
				refreshed = true;
			}
		}
	}
	return refreshed;
}

bool LatteTextureVk::wyD720AnyDirty(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount) const
{
	if (!wyD720Tracked || m_layoutsMips == 0 || m_layoutsDepth == 0)
		return false;
	const sint32 mipEnd = std::min<sint32>(m_layoutsMips, std::max<sint32>(firstMip, 0) + std::max<sint32>(mipCount, 1));
	const sint32 sliceEnd = std::min<sint32>(m_layoutsDepth, std::max<sint32>(firstSlice, 0) + std::max<sint32>(sliceCount, 1));
	for (sint32 m = std::max<sint32>(firstMip, 0); m < mipEnd; ++m)
		for (sint32 s = std::max<sint32>(firstSlice, 0); s < sliceEnd; ++s)
		{
			const size_t idx = (size_t)m * m_layoutsDepth + (size_t)s;
			if (wyD720CleanGen[idx] != wyD720WriteGen[idx])
				return true;
		}
	return false;
}

bool LatteTextureVk::wyD720NoteEvents()
{
	const bool changed = (lastContentWriteEventCounter != wyD720SeenWriteCounter) || (lastUpdateEventCounter != wyD720SeenUpdateCounter);
	if (changed)
	{
		wyD720SeenWriteCounter = lastContentWriteEventCounter;
		wyD720SeenUpdateCounter = lastUpdateEventCounter;
	}
	return changed;
}

LatteTextureVk::~LatteTextureVk()
{
	cemu_assert_debug(views.empty());

	m_vkr->surfaceCopy_notifyTextureRelease(this);

	VulkanRenderer::GetInstance()->ReleaseDestructibleObject(vkObjTex);
	vkObjTex = nullptr;
}

LatteTextureView* LatteTextureVk::CreateView(Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount)
{
	cemu_assert_debug(mipCount > 0);
	cemu_assert_debug(sliceCount > 0);
	cemu_assert_debug((firstMip + mipCount) <= this->mipLevels);
	cemu_assert_debug((firstSlice + sliceCount) <= this->depth);
	return new LatteTextureViewVk(m_vkr->GetLogicalDevice(), this, dim, format, firstMip, mipCount, firstSlice, sliceCount);
}

void LatteTextureVk::AllocateOnHost()
{
	auto allocationInfo = VulkanRenderer::GetInstance()->GetMemoryManager()->imageMemoryAllocate(GetImageObj()->m_image);
	vkObjTex->m_allocation = allocationInfo;
}
