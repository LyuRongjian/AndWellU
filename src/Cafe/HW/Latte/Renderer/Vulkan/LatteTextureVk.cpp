#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include <algorithm>
#include <atomic>
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureViewVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyBc2Astc.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyBcGpu.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WySubpassPp.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"

LatteTextureVk::LatteTextureVk(class VulkanRenderer* vkRenderer, Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels, uint32 swizzle,
	Latte::E_HWTILEMODE tileMode, bool isDepth)
	: LatteTexture(dim, physAddress, physMipAddress, format, width, height, depth, pitch, mipLevels, swizzle, tileMode, isDepth), m_vkr(vkRenderer)
{
	static std::atomic<uint64_t> s_wyD720TextureIdNext{ 1 };
	wyD720TextureId = s_wyD720TextureIdNext.fetch_add(1, std::memory_order_relaxed);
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
	
	const bool l_colorAttachmentCapable = (isDepth == false && !texFormatInfo.isCompressed && texFormatInfo.vkImageFormat != VK_FORMAT_R4G4_UNORM_PACK8);
	if (isDepth == false && texFormatInfo.isCompressed)
	{
		imageInfo.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
	}
	// OE403 optmutable: drop MUTABLE_FORMAT only on single-layer, single-mip 2D standard color
	// render target formats so mobile TBDR GPUs (Mali AFBC / Adreno UBWC) can enable lossless
	// compression on high-bandwidth RTs without corrupting multi-layer arrays (e.g. terrain
	// heightmap DIM_2D_ARRAY), multi-mip textures, single/two-channel height/data formats, or
	// integer/raw-copy textures.
	const bool l_wySingle2DRtResource =
		(dim == Latte::E_DIM::DIM_2D) &&
		(mipLevels == 1) &&
		(effectiveBaseDepth == 1) &&
		!m_isAlternateFormat &&
		(imageInfo.format == VK_FORMAT_R8G8B8A8_UNORM ||
		 imageInfo.format == VK_FORMAT_R8G8B8A8_SRGB ||
		 imageInfo.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
		 imageInfo.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
		 imageInfo.format == VK_FORMAT_R16G16B16A16_SFLOAT);
	// OE403 optmutable: GX2 texture views in this renderer keep the base GX2 format
	// (LatteTexture_CanTextureBeRepresentedAsView rejects format-changing aliases) and
	// GetTextureFormatInfoVK maps that GX2 format to one VkFormat independent of dimension,
	// so a cross-VkFormat view cannot be created through the normal texture tracking paths.
	// Keep MUTABLE_FORMAT on compressed images and non-attachment targets to stay conservative.
	if (isDepth == false)
	{
		if (WyOptMutableEnabled() && l_colorAttachmentCapable && l_wySingle2DRtResource)
		{
			m_wyOptMutableDropped = true;
			performanceMonitor.wyOptMutableDropped++;
		}
		else
			imageInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
	}

	if (isDepth)
	{
		imageInfo.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	}
	else
	{
		if (l_colorAttachmentCapable)
		{
			imageInfo.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
			if (WySubpassPp::Enabled() && dim == Latte::E_DIM::DIM_2D && mipLevels == 1 && depth == 1)
				imageInfo.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
		}
		if (WyBcGpu::IsEnabled() &&
			!m_wyOptMutableDropped &&
			(imageInfo.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0 &&
			(imageInfo.format == VK_FORMAT_R8G8B8A8_UNORM || imageInfo.format == VK_FORMAT_R8G8B8A8_SRGB) &&
			WyBcGpu::IsEligibleTexture(dim, format, (uint32)effectiveBaseWidth, (uint32)effectiveBaseHeight, (uint32)effectiveBaseDepth, mipLevels, isDepth, m_isAlternateFormat))
		{
			imageInfo.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
			m_wyBcGpuEligible = true;
		}
	}

	if (m_vkr->UseAttachmentFeedbackLoop() && (imageInfo.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0)
	{
		imageInfo.usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
		m_defaultLayout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
	}
	else if (m_vkr->UseG2BOptLayout())
	{
		m_defaultLayout = isDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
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

	m_wyImageExtentW = (uint32)imageInfo.extent.width;
	m_wyImageExtentH = (uint32)imageInfo.extent.height;
	m_wyImageSamples = (uint32)imageInfo.samples;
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
	G2B::ImageCreate((uint64_t)(uintptr_t)vkObjTex->m_image, (uint32_t)dim, (uint32_t)format, (uint32_t)imageInfo.format,
		(uint32_t)imageInfo.extent.width, (uint32_t)imageInfo.extent.height, (uint32_t)imageInfo.extent.depth,
		imageInfo.mipLevels, imageInfo.arrayLayers, (uint32_t)imageInfo.samples, (uint32_t)imageInfo.tiling,
		imageInfo.usage, imageInfo.flags, isDepth ? 1u : 0u, texFormatInfo.isCompressed ? 1u : 0u, (uint32_t)physAddress, (uint32_t)pitch);

	// init layout array
	m_layoutsMips = std::max(mipLevels, 1u); // todo - use effective mip count
	m_layoutsDepth = std::max(depth, 1u);
	if (Is3DTexture())
		m_layouts.resize(m_layoutsMips, VK_IMAGE_LAYOUT_UNDEFINED); // one per mip
	else
		m_layouts.resize(m_layoutsMips * m_layoutsDepth, VK_IMAGE_LAYOUT_UNDEFINED); // one per layer per mip
	m_wyUndefinedSubresourceCount = (uint32)m_layouts.size();
	if (isDepth && effectiveBaseWidth == 1280 && effectiveBaseHeight == 720)
		wyD720InitTracking();
	WyBc2Astc::NotifyTextureCreated(this);
}

void LatteTextureVk::wyD720InitTracking()
{
	if (wyD720Tracked)
		return;
	wyD720Tracked = true;
	const size_t count = (size_t)m_layoutsMips * (size_t)std::max(m_layoutsDepth, 1u);
	wyD720WriteGen.assign(count, 1); // initially dirty: contents were never observed
	wyD720CleanGen.assign(count, 0);
	wyD720SeenWriteCounter = lastContentWriteEventCounter;
	wyD720SeenUpdateCounter = lastUpdateEventCounter;
	wyD720ShadowSeenWriteCounter = lastContentWriteEventCounter;
	wyD720ShadowSeenUpdateCounter = lastUpdateEventCounter;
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
			gen++; // untracked/content event: force a fresh copy for every snapshot of this texture
	return true;
}

bool LatteTextureVk::wyD720CheckAliases(const LatteTextureSliceMipInfo* sliceEntry)
{
	std::vector<WyD720AliasWatch> current;
	if (sliceEntry)
	{
		current.reserve(sliceEntry->list_dataOverlap.size());
		for (const auto& overlap : sliceEntry->list_dataOverlap)
		{
			const LatteTexture* alias = overlap.destTexture;
			if (!alias)
				continue;
			WyD720AliasWatch watch{};
			watch.texture = alias;
			watch.contentWriteCounter = alias->lastContentWriteEventCounter;
			watch.writeCounter = alias->lastWriteEventCounter;
			watch.updateCounter = alias->lastUpdateEventCounter;
			current.push_back(watch);
		}
		std::sort(current.begin(), current.end());
		current.erase(std::unique(current.begin(), current.end()), current.end());
	}
	const bool changed = !(current == wyD720Aliases);
	if (changed)
	{
		wyD720Aliases = std::move(current);
		if (wyD720Tracked)
			wyD720MarkWrite(0, m_layoutsMips, 0, m_layoutsDepth); // alias write/list change: force fresh snapshots
	}
	return changed;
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

void LatteTextureVk::WySetPpAltActive(bool active)
{
	if (m_wyPpAltActive == active)
		return;
	m_wyPpAltActive = active;
	m_wyPpFlipGen++;
	if (active)
		s_wyAnyPpAltActiveCount.fetch_add(1, std::memory_order_relaxed);
	else
		s_wyAnyPpAltActiveCount.fetch_sub(1, std::memory_order_relaxed);
}

static std::atomic<uint64> s_wyPpMirrorBytes{ 0 };
void WyPpMirrorBudgetRelease(uint64 bytes)
{
	if (bytes != 0)
		s_wyPpMirrorBytes.fetch_sub(bytes, std::memory_order_relaxed);
}
static constexpr uint64 kWyPpMirrorBudgetBytes = 256ULL << 20;

bool LatteTextureVk::WyEnsurePpImage()
{
	if (m_wyPpTexObj && m_wyPpViewObj)
		return true;
	if (isDepth || dim != Latte::E_DIM::DIM_2D || mipLevels != 1 || depth != 1 || !vkObjTex || vkObjTex->m_image == VK_NULL_HANDLE)
		return false;
	VkImageCreateInfo imageInfo{};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = vkObjTex->m_format;
	imageInfo.extent = { m_wyImageExtentW, m_wyImageExtentH, 1 };
	imageInfo.mipLevels = 1;
	imageInfo.arrayLayers = 1;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	if (WySubpassPp::Enabled())
		imageInfo.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	imageInfo.flags = m_wyOptMutableDropped ? 0u : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
	const uint64 mirrorBytes = (uint64)m_wyImageExtentW * (uint64)m_wyImageExtentH * (uint64)std::max<uint32>(WyVkFormatBpp(imageInfo.format), 1);
	if (s_wyPpMirrorBytes.fetch_add(mirrorBytes, std::memory_order_relaxed) + mirrorBytes > kWyPpMirrorBudgetBytes)
	{
		s_wyPpMirrorBytes.fetch_sub(mirrorBytes, std::memory_order_relaxed);
		static std::atomic<uint32> s_budgetLog{ 0 };
		const uint32 n = s_budgetLog.fetch_add(1, std::memory_order_relaxed);
		if (n < 8 || (n % 500) == 0)
			cemuLog_log(LogType::Force, "WYSUBPASSPP pp mirror budget exceeded #{}: {}x{} bytes={} cap={}", n, m_wyImageExtentW, m_wyImageExtentH, mirrorBytes, kWyPpMirrorBudgetBytes);
		return false;
	}

	auto* ppTex = new VKRObjectTexture();
	ppTex->m_format = imageInfo.format;
	ppTex->m_imageAspect = vkObjTex->m_imageAspect;
	ppTex->m_flags = imageInfo.flags;
	if (vkCreateImage(m_vkr->GetLogicalDevice(), &imageInfo, nullptr, &ppTex->m_image) != VK_SUCCESS)
	{
		s_wyPpMirrorBytes.fetch_sub(mirrorBytes, std::memory_order_relaxed);
		delete ppTex;
		return false;
	}
	if (!m_vkr->GetMemoryManager()->imageMemoryAllocateDedicated(ppTex->m_image, ppTex->m_wyDedicatedMem, &ppTex->m_wyDedicatedAllocSize))
	{
		s_wyPpMirrorBytes.fetch_sub(mirrorBytes, std::memory_order_relaxed);
		// VKRObjectTexture::~VKRObjectTexture destroys the image; do not destroy it twice here.
		delete ppTex;
		return false;
	}
	VkImageViewCreateInfo viewInfo{};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.image = ppTex->m_image;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = ppTex->m_format;
	viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	viewInfo.subresourceRange.baseMipLevel = 0;
	viewInfo.subresourceRange.levelCount = 1;
	viewInfo.subresourceRange.baseArrayLayer = 0;
	viewInfo.subresourceRange.layerCount = 1;
	VkImageView idView = VK_NULL_HANDLE;
	if (vkCreateImageView(m_vkr->GetLogicalDevice(), &viewInfo, nullptr, &idView) != VK_SUCCESS)
	{
		s_wyPpMirrorBytes.fetch_sub(mirrorBytes, std::memory_order_relaxed);
		m_vkr->ReleaseDestructibleObject(ppTex);
		return false;
	}
	m_wyPpTexObj = ppTex;
	ppTex->m_wyPpMirrorBudgetBytes = mirrorBytes;
	m_wyPpViewObj = new VKRObjectTextureView(ppTex, idView);
	m_wyPpAltLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	m_wyPpMirrorBytes = mirrorBytes;
	return true;
}

VKRObjectTextureView* LatteTextureVk::WyGetPpSamplerView(uint32 samplerSwizzle)
{
	if (!m_wyPpTexObj || !baseView)
		return nullptr;
	const uint32 key = samplerSwizzle & 0x0FFF0000u;
	for (const auto& kv : m_wyPpSamplerViews)
	{
		if (kv.first == key)
			return kv.second;
	}
	VkImageViewCreateInfo viewInfo{};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.image = m_wyPpTexObj->m_image;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = m_wyPpTexObj->m_format;
	viewInfo.components = static_cast<LatteTextureViewVk*>(baseView)->wyGetSamplerComponentMapping(key);
	viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	viewInfo.subresourceRange.baseMipLevel = 0;
	viewInfo.subresourceRange.levelCount = 1;
	viewInfo.subresourceRange.baseArrayLayer = 0;
	viewInfo.subresourceRange.layerCount = 1;
	VkImageView sView = VK_NULL_HANDLE;
	if (vkCreateImageView(m_vkr->GetLogicalDevice(), &viewInfo, nullptr, &sView) != VK_SUCCESS)
		return nullptr;
	auto* obj = new VKRObjectTextureView(m_wyPpTexObj, sView);
	m_wyPpSamplerViews.emplace_back(key, obj);
	return obj;
}

LatteTextureVk::~LatteTextureVk()
{
	cemu_assert_debug(views.empty());
	WyBc2Astc::NotifyTextureDestroyed(wyD720TextureId);

	if (m_wyPpAltActive)
		WySetPpAltActive(false);
	VulkanRenderer::GetInstance()->wySubpassPpOnTextureDestroyed(this);
	for (auto& kv : m_wyPpSamplerViews)
		VulkanRenderer::GetInstance()->ReleaseDestructibleObject(kv.second);
	m_wyPpSamplerViews.clear();
	if (m_wyPpViewObj)
	{
		VulkanRenderer::GetInstance()->ReleaseDestructibleObject(m_wyPpViewObj);
		m_wyPpViewObj = nullptr;
	}
	if (m_wyPpTexObj)
	{
		// Mirror budget is released in VKRObjectTexture::~VKRObjectTexture when the image is
		// actually destroyed (ReleaseDestructibleObject may defer it until GPU completion).
		m_wyPpMirrorBytes = 0;
		VulkanRenderer::GetInstance()->ReleaseDestructibleObject(m_wyPpTexObj);
		m_wyPpTexObj = nullptr;
	}
	if (WyPerf_CopyShadowEnabled())
		WyPerf_CopyShadowOnTextureDestroyed(this, 0);
	m_vkr->surfaceCopy_notifyTextureRelease(this);
	m_vkr->wyD720OnTextureDestroyed(this); // OE382: retire per-texture depth shadow snapshots (deferred if in flight)
	m_vkr->wyG2BGuardBeforeDestroy(this);
	m_vkr->wyDiscardPendingClears(this);
	if (vkObjTex)
		G2B::ImageDestroy((uint64_t)(uintptr_t)vkObjTex->m_image);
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

bool LatteTextureVk::WySwapToAstc(VkCommandBuffer cmdBuf, VkFormat astcFormat, const void* astcData, uint32 astcBytes, const std::vector<WyAstcSubresourceUpload>& regions)
{
	if (!m_vkr || !vkObjTex || cmdBuf == VK_NULL_HANDLE || !astcData || astcBytes == 0 || regions.empty())
		return false;
	if (m_wyAstcSwapped || isDepth || isUpdatedOnGPU || enableReadback || m_wyPpAltActive)
		return false;

	const uint32 totalMips = (uint32)std::max<sint32>(mipLevels, 1);
	const uint32 totalLayers = (uint32)std::max<sint32>(depth, 1);

	VkImageCreateInfo imageInfo{};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = astcFormat;
	imageInfo.extent.width = m_wyImageExtentW;
	imageInfo.extent.height = m_wyImageExtentH;
	imageInfo.extent.depth = 1;
	imageInfo.mipLevels = totalMips;
	imageInfo.arrayLayers = totalLayers;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (dim == Latte::E_DIM::DIM_CUBEMAP && (totalLayers % 6) == 0 && m_wyImageExtentW == m_wyImageExtentH)
		imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

	VKRObjectTexture* newTex = new VKRObjectTexture();
	newTex->m_imageAspect = VK_IMAGE_ASPECT_COLOR_BIT;
	newTex->m_flags = imageInfo.flags;
	newTex->m_format = astcFormat;
	if (vkCreateImage(m_vkr->GetLogicalDevice(), &imageInfo, nullptr, &newTex->m_image) != VK_SUCCESS)
	{
		delete newTex;
		return false;
	}
	newTex->m_allocation = m_vkr->GetMemoryManager()->imageMemoryAllocate(newTex->m_image);
	if (!newTex->m_allocation)
	{
		delete newTex;
		return false;
	}

	// Stage ASTC blocks into the staging ring buffer (caller ensures render pass is closed)
	VKRSynchronizedRingAllocator& stagAlloc = m_vkr->GetMemoryManager()->getStagingAllocator();
	auto resv = stagAlloc.AllocateBufferMemory(astcBytes, 256);
	if (!resv.memPtr)
	{
		delete newTex;
		return false;
	}
	std::memcpy(resv.memPtr, astcData, astcBytes);
	stagAlloc.FlushReservation(resv);

	newTex->flagForCurrentCommandBuffer();

	VkImageMemoryBarrier preBar{};
	preBar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	preBar.srcAccessMask = 0;
	preBar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	preBar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	preBar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	preBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	preBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	preBar.image = newTex->m_image;
	preBar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	preBar.subresourceRange.baseMipLevel = 0;
	preBar.subresourceRange.levelCount = totalMips;
	preBar.subresourceRange.baseArrayLayer = 0;
	preBar.subresourceRange.layerCount = totalLayers;
	vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &preBar);

	std::vector<VkBufferImageCopy> copies;
	copies.reserve(regions.size());
	for (const auto& r : regions)
	{
		VkBufferImageCopy c{};
		c.bufferOffset = resv.bufferOffset + r.offset;
		c.bufferRowLength = 0;
		c.bufferImageHeight = 0;
		c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		c.imageSubresource.mipLevel = r.mip;
		c.imageSubresource.baseArrayLayer = r.layer;
		c.imageSubresource.layerCount = 1;
		c.imageExtent.width = std::max(r.width, 1u);
		c.imageExtent.height = std::max(r.height, 1u);
		c.imageExtent.depth = 1;
		copies.push_back(c);
	}
	vkCmdCopyBufferToImage(cmdBuf, resv.vkBuffer, newTex->m_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		(uint32)copies.size(), copies.data());

	VkImageMemoryBarrier postBar = preBar;
	postBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	postBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	postBar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	postBar.newLayout = m_defaultLayout;
	vkCmdPipelineBarrier(cmdBuf, VK_PIPELINE_STAGE_TRANSFER_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &postBar);

	// Atomic swap: flag old RGBA8 image & views for current CB before deferred destruction
	VKRObjectTexture* oldTex = vkObjTex;
	oldTex->flagForCurrentCommandBuffer();
	vkObjTex = newTex;
	m_wyAstcSwapped = true;
	std::fill(m_layouts.begin(), m_layouts.end(), m_defaultLayout);
	m_wyUndefinedSubresourceCount = 0;

	for (LatteTextureView* v : views)
	{
		if (auto* vVk = static_cast<LatteTextureViewVk*>(v))
			vVk->WyResetViewsForFormatChange(astcFormat);
	}
	m_vkr->ReleaseDestructibleObject(oldTex);
	return true;
}

bool LatteTextureVk::WyRevertFromAstcToRgba8()
{
	if (!m_wyAstcSwapped || !m_vkr || !vkObjTex)
		return false;

	VulkanRenderer::FormatInfoVK fmtInfo;
	m_vkr->GetTextureFormatInfoVK(format, isDepth, dim, m_wyImageExtentW, m_wyImageExtentH, &fmtInfo);
	const uint32 totalMips = (uint32)std::max<sint32>(mipLevels, 1);
	const uint32 totalLayers = (uint32)std::max<sint32>(depth, 1);

	VkImageCreateInfo imageInfo{};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = fmtInfo.vkImageFormat;
	imageInfo.extent.width = m_wyImageExtentW;
	imageInfo.extent.height = m_wyImageExtentH;
	imageInfo.extent.depth = 1;
	imageInfo.mipLevels = totalMips;
	imageInfo.arrayLayers = totalLayers;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (!m_wyOptMutableDropped)
		imageInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
	if (dim == Latte::E_DIM::DIM_CUBEMAP && (totalLayers % 6) == 0 && m_wyImageExtentW == m_wyImageExtentH)
		imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

	VKRObjectTexture* newTex = new VKRObjectTexture();
	newTex->m_imageAspect = fmtInfo.vkImageAspect;
	newTex->m_flags = imageInfo.flags;
	newTex->m_format = fmtInfo.vkImageFormat;
	if (vkCreateImage(m_vkr->GetLogicalDevice(), &imageInfo, nullptr, &newTex->m_image) != VK_SUCCESS)
	{
		delete newTex;
		return false;
	}
	newTex->m_allocation = m_vkr->GetMemoryManager()->imageMemoryAllocate(newTex->m_image);
	if (!newTex->m_allocation)
	{
		delete newTex;
		return false;
	}

	VKRObjectTexture* oldTex = vkObjTex;
	oldTex->flagForCurrentCommandBuffer();
	vkObjTex = newTex;
	m_wyAstcSwapped = false;
	std::fill(m_layouts.begin(), m_layouts.end(), VK_IMAGE_LAYOUT_UNDEFINED);
	m_wyUndefinedSubresourceCount = (uint32)m_layouts.size();

	for (LatteTextureView* v : views)
	{
		if (auto* vVk = static_cast<LatteTextureViewVk*>(v))
			vVk->WyResetViewsForFormatChange(fmtInfo.vkImageFormat);
	}
	m_vkr->ReleaseDestructibleObject(oldTex);
	return true;
}
