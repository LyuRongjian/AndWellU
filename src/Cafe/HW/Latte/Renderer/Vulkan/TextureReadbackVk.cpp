#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanTextureReadback.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"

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
	if (wyReadbackUsesHostExtent(textureView))
	{
		auto* baseTexture = textureView->baseTexture;
		const uint32 l_bpp = std::max<uint32>(WyVkFormatBpp(static_cast<LatteTextureVk*>(baseTexture)->GetFormat()), 1);
		m_readbackWidth = wyReadbackHostMipDim(baseTexture->overwriteInfo.width, textureView->firstMip);
		m_readbackHeight = wyReadbackHostMipDim(baseTexture->overwriteInfo.height, textureView->firstMip);
		m_readbackBytesPerTexel = l_bpp;
		m_rowPitch = m_readbackWidth * l_bpp;
		m_image_size = m_rowPitch * m_readbackHeight;
	}
	else
	{
		m_image_size = GetImageSize(textureView);
		m_rowPitch = GetReadbackRowPitch(textureView);
	}
}

LatteTextureReadbackInfoVk::~LatteTextureReadbackInfoVk()
{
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

	const auto renderer = VulkanRenderer::GetInstance();
	renderer->wyG2BAnyPendingOverlapsTexture(baseTexture, "readback");
	renderer->wyFlushAttachClears(5, baseTexture);
	renderer->draw_endRenderPass(WyFboBrkReadback); // OE381v

	renderer->barrier_image<VulkanRenderer::ANY_TRANSFER | VulkanRenderer::IMAGE_WRITE, VulkanRenderer::TRANSFER_READ>(baseTexture, region.imageSubresource, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

	renderer->barrier_sequentializeTransfer();

	vkCmdCopyImageToBuffer(renderer->getCurrentCommandBuffer(), baseTexture->GetImageObj()->m_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_buffer, 1, &region);

	renderer->barrier_sequentializeTransfer();

	renderer->barrier_image<VulkanRenderer::TRANSFER_READ, VulkanRenderer::ANY_TRANSFER | VulkanRenderer::IMAGE_WRITE>(baseTexture, region.imageSubresource, baseTexture->GetDefaultLayout()); // make sure transfer is finished before image is modified
	renderer->barrier_bufferRange<VulkanRenderer::TRANSFER_WRITE, VulkanRenderer::HOST_READ>(m_buffer, m_buffer_offset, m_image_size); // make sure transfer is finished before result is read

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

