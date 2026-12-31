#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanTextureReadback.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/WyDeadStoreCensus.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include <algorithm>
#include <cmath>
#include <cstring>

static bool wyReadbackUsesHostExtent(LatteTextureView* textureView)
{
	auto* baseTexture = textureView->baseTexture;
	return baseTexture->overwriteInfo.hasResolutionOverwrite && !Latte::IsCompressedFormat(baseTexture->format);
}

static uint32 wyReadbackHostMipDim(sint32 baseDim, sint32 mipIndex)
{
	return (uint32)std::max<sint32>(1, baseDim >> std::min<sint32>(std::max<sint32>(mipIndex, 0), 30));
}

LatteTextureReadbackInfoVk::LatteTextureReadbackInfoVk(VkDevice device, LatteTextureView* textureView)
	: LatteTextureReadbackInfo(textureView, textureView->firstMip), m_device(device)
{
	auto* baseTextureVk = static_cast<LatteTextureVk*>(textureView->baseTexture);
	auto* baseTexture = textureView->baseTexture;
	const VkImageAspectFlags l_aspect = baseTextureVk->GetImageAspect();
	const bool l_combinedDepthStencil = (l_aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) ==
		(VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
	if (l_combinedDepthStencil)
	{
		if (wyReadbackUsesHostExtent(textureView))
		{
			cemuLog_logDebug(LogType::Force, "Vulkan does not support scaled combined depth/stencil readback: format=0x{:x}", (uint32)baseTexture->format);
			return;
		}
		if (baseTexture->format != Latte::E_GX2SURFFMT::D24_S8_UNORM &&
			baseTexture->format != Latte::E_GX2SURFFMT::D32_S8_FLOAT)
		{
			cemuLog_logDebug(LogType::Force, "Vulkan does not support combined depth/stencil readback for format 0x{:x}", (uint32)baseTexture->format);
			return;
		}
		const uint32 l_width = (uint32)std::max<sint32>(baseTexture->GetMipWidth(m_firstMip), 1);
		const uint32 l_height = (uint32)std::max<sint32>(baseTexture->GetMipHeight(m_firstMip), 1);
		const uint32 l_guestBpp = baseTexture->format == Latte::E_GX2SURFFMT::D32_S8_FLOAT ? 8u : 4u;
		const uint64 l_depthPlaneBytes = (uint64)l_width * (uint64)l_height * 4ull; // depth aspect is 32-bit per texel
		const uint64 l_stencilPlaneBytes = (uint64)l_width * (uint64)l_height; // stencil aspect is 8-bit per texel
		const uint64 l_guestRowPitch = (uint64)l_width * (uint64)l_guestBpp;
		const uint64 l_guestSize = l_guestRowPitch * (uint64)l_height;
		const uint64 l_transferSize = l_depthPlaneBytes + l_stencilPlaneBytes;
		if (l_guestRowPitch > 0x7FFFFFFFull || l_guestSize > 0x7FFFFFFFull ||
			l_depthPlaneBytes > 0x7FFFFFFFull || l_transferSize > 0x7FFFFFFFull)
		{
			cemuLog_logDebug(LogType::Force, "Vulkan combined depth/stencil readback size overflow: {}x{}x{} bytes", l_width, l_height, l_guestBpp);
			return;
		}
		m_combinedDepthStencil = true;
		m_combinedD24Guest = (baseTexture->format == Latte::E_GX2SURFFMT::D24_S8_UNORM);
		m_combinedD32Guest = (baseTexture->format == Latte::E_GX2SURFFMT::D32_S8_FLOAT);
		m_combinedHostDepthFloat = (baseTextureVk->GetFormat() == VK_FORMAT_D32_SFLOAT_S8_UINT);
		m_readbackWidth = l_width;
		m_readbackHeight = l_height;
		m_readbackBytesPerTexel = l_guestBpp;
		m_rowPitch = (uint32)l_guestRowPitch;
		m_image_size = (uint32)l_guestSize;
		m_depth_plane_bytes = (uint32)l_depthPlaneBytes;
		m_stencil_plane_offset = (uint32)l_depthPlaneBytes;
		m_transfer_size = (uint32)l_transferSize;
		return;
	}
	if (wyReadbackUsesHostExtent(textureView))
	{
		if (baseTextureVk->m_isAlternateFormat)
		{
			cemuLog_logDebug(LogType::Force, "Vulkan does not support scaled readback of alternate texture format 0x{:x}", (uint32)baseTexture->format);
			return;
		}
		const uint32 l_guestBpp = std::max<uint32>(Latte::GetFormatBits(baseTexture->format) / 8, 1);
		const uint32 l_bpp = std::max<uint32>(WyVkFormatBpp(baseTextureVk->GetFormat()), 1);
		if (l_bpp != l_guestBpp)
		{
			cemuLog_logDebug(LogType::Force, "Vulkan scaled readback format size mismatch: guest format 0x{:x} is {} bytes/texel, host format {} is {} bytes/texel",
				(uint32)baseTexture->format, l_guestBpp, (uint32)baseTextureVk->GetFormat(), l_bpp);
			return;
		}
		m_readbackWidth = wyReadbackHostMipDim(baseTexture->overwriteInfo.width, textureView->firstMip);
		m_readbackHeight = wyReadbackHostMipDim(baseTexture->overwriteInfo.height, textureView->firstMip);
		m_readbackBytesPerTexel = l_bpp;
		const uint64 l_rowPitch64 = (uint64)m_readbackWidth * l_bpp;
		const uint64 l_imageSize64 = l_rowPitch64 * m_readbackHeight;
		if (l_rowPitch64 > 0x7FFFFFFFull || l_imageSize64 > 0x7FFFFFFFull)
		{
			cemuLog_logDebug(LogType::Force, "Vulkan scaled readback size overflow: {}x{}x{} bytes", m_readbackWidth, m_readbackHeight, l_bpp);
			m_readbackWidth = 0;
			m_readbackHeight = 0;
			m_readbackBytesPerTexel = 0;
			return;
		}
		m_rowPitch = (uint32)l_rowPitch64;
		m_image_size = (uint32)l_imageSize64;
		m_transfer_size = m_image_size;
	}
	else
	{
		m_image_size = GetImageSize(textureView);
		m_rowPitch = GetReadbackRowPitch(textureView);
		m_transfer_size = m_image_size;
	}
}

LatteTextureReadbackInfoVk::~LatteTextureReadbackInfoVk()
{
	ReleaseData();
}

uint32 LatteTextureReadbackInfoVk::GetImageSize(LatteTextureView* textureView)
{
	auto* baseTexture = (LatteTextureVk*)textureView->baseTexture;
	if (baseTexture->m_isAlternateFormat ||
		(baseTexture->IsCompressedFormat() && Latte::GetHWFormat(baseTexture->format) != Latte::E_HWFMT::HWFMT_BC1))
	{
		cemuLog_logDebug(LogType::Force, "Vulkan does not support readback of texture format 0x{:x}", (uint32)baseTexture->format);
		return 0;
	}
	return LatteTextureReadbackInfo::GetReadbackImageSize(textureView, GetReadbackRowPitch(textureView));
}

void LatteTextureReadbackInfoVk::StartTransfer()
{
	cemu_assert(m_textureView);

	auto* baseTexture = (LatteTextureVk*)m_textureView->baseTexture;
	baseTexture->GetImageObj()->flagForCurrentCommandBuffer();

	cemu_assert_debug(m_textureView->baseTexture->dim != Latte::E_DIM::DIM_3D);

	VkBufferImageCopy region{};
	region.bufferOffset = m_buffer_offset;
	VkBufferImageCopy stencilRegion{};
	if (m_combinedDepthStencil)
	{
		region.bufferRowLength = m_readbackWidth;
		region.bufferImageHeight = m_readbackHeight;
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		region.imageSubresource.baseArrayLayer = m_firstSlice;
		region.imageSubresource.layerCount = 1;
		region.imageSubresource.mipLevel = m_firstMip;
		region.imageOffset = {0, 0, 0};
		region.imageExtent = {m_readbackWidth, m_readbackHeight, 1};
		stencilRegion = region;
		stencilRegion.bufferOffset = m_buffer_offset + m_stencil_plane_offset;
		stencilRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
	}
	else
	{
		if (wyReadbackUsesHostExtent(m_textureView))
		{
			region.bufferRowLength = m_readbackWidth;
			region.bufferImageHeight = m_readbackHeight;
		}
		else
		{
			region.bufferRowLength = baseTexture->GetMipWidth(m_firstMip);
			region.bufferImageHeight = baseTexture->GetMipHeight(m_firstMip);
		}

		region.imageSubresource.aspectMask = baseTexture->GetImageAspect();
		region.imageSubresource.baseArrayLayer = m_firstSlice;
		region.imageSubresource.layerCount = 1;
		region.imageSubresource.mipLevel = m_firstMip;

		region.imageOffset = {0,0,0};
		region.imageExtent = {region.bufferRowLength, region.bufferImageHeight, 1};
		if (baseTexture->IsCompressedFormat())
		{
			region.bufferRowLength = (region.bufferRowLength + 3) & ~3u;
			region.bufferImageHeight = (region.bufferImageHeight + 3) & ~3u;
		}
	}
	VkImageSubresourceLayers l_imageSubresource = region.imageSubresource;
	l_imageSubresource.aspectMask = baseTexture->GetImageAspect();

	const auto renderer = VulkanRenderer::GetInstance();
	renderer->wyG2BAnyPendingOverlapsTexture(baseTexture, "readback");
	renderer->wyFlushAttachClears(5, baseTexture);
	renderer->draw_endRenderPass(WyFboBrkReadback); // OE381v
	if (WyDeadStoreCensus::Enabled())
		WyDeadStoreCensus::OnRead(baseTexture, (uint32)m_firstMip, 1, (uint32)m_firstSlice, 1, LatteGPUState.frameCounter);

	renderer->barrier_image<VulkanRenderer::ANY_TRANSFER | VulkanRenderer::IMAGE_WRITE, VulkanRenderer::TRANSFER_READ>(baseTexture, l_imageSubresource, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

	renderer->barrier_sequentializeTransfer();

	vkCmdCopyImageToBuffer(renderer->getCurrentCommandBuffer(), baseTexture->GetImageObj()->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_buffer, 1, &region);
	if (m_combinedDepthStencil)
		vkCmdCopyImageToBuffer(renderer->getCurrentCommandBuffer(), baseTexture->GetImageObj()->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_buffer, 1, &stencilRegion);

	renderer->barrier_sequentializeTransfer();

	renderer->barrier_image<VulkanRenderer::TRANSFER_READ, VulkanRenderer::ANY_TRANSFER | VulkanRenderer::IMAGE_WRITE>(baseTexture, l_imageSubresource, baseTexture->GetDefaultLayout()); // make sure transfer is finished before image is modified
	renderer->barrier_bufferRange<VulkanRenderer::TRANSFER_WRITE, VulkanRenderer::HOST_READ>(m_buffer, m_buffer_offset, m_transfer_size); // make sure transfer is finished before result is read

	m_associatedCommandBufferId = renderer->GetCurrentCommandBufferId();
	m_textureView = nullptr;

	// to decrease latency of readbacks make sure that the current command buffer is submitted soon
	renderer->RequestSubmitSoon();
	renderer->RequestSubmitOnIdle();
}

bool LatteTextureReadbackInfoVk::IsFinished()
{
	const auto renderer = VulkanRenderer::GetInstance();
	return renderer->HasCommandBufferFinished(m_associatedCommandBufferId);
}

void LatteTextureReadbackInfoVk::ForceFinish()
{
	const auto renderer = VulkanRenderer::GetInstance();
	renderer->WaitCommandBufferFinished(m_associatedCommandBufferId);
}

void LatteTextureReadbackInfoVk::repackCombinedDepthStencil()
{
	if (m_repackedReady || !m_buffer_ptr)
		return;
	m_repacked.resize(m_image_size);
	const uint8* depthPlane = m_buffer_ptr + m_buffer_offset;
	const uint8* stencilPlane = depthPlane + m_depth_plane_bytes;
	const uint32 width = m_readbackWidth;
	const uint32 height = m_readbackHeight;
	const uint32 pixelCount = width * height;
	if (m_combinedD24Guest)
	{
		uint32* dst = reinterpret_cast<uint32*>(m_repacked.data());
		for (uint32 i = 0; i < pixelCount; ++i)
		{
			uint32 depthWord = 0;
			std::memcpy(&depthWord, depthPlane + (size_t)i * 4, 4);
			uint32 depth24 = depthWord & 0xFFFFFFu;
			if (m_combinedHostDepthFloat)
			{
				float f = 0.0f;
				std::memcpy(&f, &depthWord, 4);
				if (!std::isfinite(f))
					f = 0.0f;
				f = std::clamp(f, 0.0f, 1.0f);
				// Compute in double and saturate: doing this in float made f == 1.0 round to
				// 16777216.0f after +0.5f, masking back to 0 and turning the far plane into zero.
				const double scaled = std::clamp((double)f * 16777215.0, 0.0, 16777215.0);
				depth24 = std::min<uint32>((uint32)(scaled + 0.5), 0xFFFFFFu);
			}
			dst[i] = depth24 | ((uint32)stencilPlane[i] << 24);
		}
	}
	else if (m_combinedD32Guest)
	{
		uint64* dst = reinterpret_cast<uint64*>(m_repacked.data());
		for (uint32 i = 0; i < pixelCount; ++i)
		{
			uint32 depthWord = 0;
			std::memcpy(&depthWord, depthPlane + (size_t)i * 4, 4);
			dst[i] = (uint64)depthWord | ((uint64)stencilPlane[i] << 32);
		}
	}
	m_repackedReady = true;
}

uint8* LatteTextureReadbackInfoVk::GetData()
{
	if (!m_combinedDepthStencil)
		return m_buffer_ptr + m_buffer_offset;
	if (!m_repackedReady)
		repackCombinedDepthStencil();
	return m_repacked.empty() ? nullptr : m_repacked.data();
}

void LatteTextureReadbackInfoVk::ReleaseData()
{
	if (m_bufferOwned)
	{
		m_bufferOwned = false;
		if (auto* renderer = VulkanRenderer::GetInstance())
			renderer->texture_releaseReadbackBuffer(m_buffer_offset);
	}
	m_repacked.clear();
	m_repackedReady = false;
}