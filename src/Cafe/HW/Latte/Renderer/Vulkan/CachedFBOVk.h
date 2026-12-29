#pragma once

#include <atomic>
#include "Cafe/HW/Latte/Core/LatteCachedFBO.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VKRBase.h"

class CachedFBOVk : public LatteCachedFBO
{
public:
	CachedFBOVk(uint64 key, VkDevice device)
		: LatteCachedFBO(key), m_device(device)
	{
		m_wyInstanceId = s_wyNextInstanceId.fetch_add(1, std::memory_order_relaxed);
		CreateRenderPass();
		CreateFramebuffer();
		InitDynamicRenderingData();
	}

	~CachedFBOVk();

	static inline FSpinlock s_spinlockDependency;

	// Unique, never reused id so pointer-address reuse cannot alias cached subpass plans.
	uint64 WyGetInstanceId() const { return m_wyInstanceId; }

	VKRObjectFramebuffer* GetFramebufferObj() const
	{
		return m_vkrObjFramebuffer;
	}

	VKRObjectRenderPass* GetRenderPassObj() const
	{
		return m_vkrObjRenderPass;
	}

	// OE400: lazily cached render-pass/framebuffer pair with loadOp=CLEAR for the attachments
	// selected by clearMask (bits 0..7 colour slots, bit 8 depth, bit 9 stencil) and optional
	// bit 10 (kWyRpMaskDepthReadOnly) for read-only depth/stencil layout (DEPTH_STENCIL_READ_ONLY_OPTIMAL).
	static constexpr uint32 kWyRpMaskDepthReadOnly = (1u << 10);
	static constexpr uint32 kWyRpMaskPpAlt = (1u << 24);
	static constexpr uint32 kWyRpMaskKeepInitLayout = (1u << 25);
	static constexpr uint32 kWyRpMaskDepthDontCare = (1u << 26);
	struct WyRenderPassVariant
	{
		VKRObjectRenderPass* renderPass{};
		VKRObjectFramebuffer* framebuffer{};
	};
	WyRenderPassVariant* GetWyRenderPassVariant(uint32 clearMask);
	WyRenderPassVariant* GetWySubpassPpPair(int srcParity);

	// for KHR_dynamic_rendering
	VkRenderingInfoKHR* GetRenderingInfo()
	{
		return &m_vkRenderingInfo;
	}


	void TrackDependency(class PipelineInfo* pipelineInfo)
	{
		s_spinlockDependency.lock();
		m_usedByPipelines.emplace_back(pipelineInfo);
		s_spinlockDependency.unlock();
	}

	void RemoveDependency(class PipelineInfo* pipelineInfo)
	{
		s_spinlockDependency.lock();
		vectorRemoveByValue(m_usedByPipelines, pipelineInfo);
		s_spinlockDependency.unlock();
	}

	[[nodiscard]] const VkExtent2D& GetExtend() const { return m_extend;}

	VKRObjectTextureView* GetWyColorBufferImageView(uint32 index) { return GetColorBufferImageView(index); }
	VKRObjectTextureView* GetWyDepthStencilBufferImageView(bool& hasStencil) { return GetDepthStencilBufferImageView(hasStencil); }

	struct RendertargetSelfDependencyMask
	{
		VkImageAspectFlags aspectMaskFlags{}; // aspect flags which are simultaneously sampled and written
		bool hasNonPixelSelfDependency{false};

		VkImageAspectFlags GetAspectMask() const
		{
			return aspectMaskFlags;
		}

		bool HasSelfDependency() const
		{
			return GetAspectMask() != 0;
		}

		bool HasVertexOrGeometrySelfDependency() const
		{
			return hasNonPixelSelfDependency; // vertex or geometry shader samples texture which is written to
		}
	};

	// checks if any of the sampled textures are output by the FBO
	RendertargetSelfDependencyMask CheckForSelfDependency(VkDescriptorSetInfo* vsDS, VkDescriptorSetInfo* gsDS, VkDescriptorSetInfo* psDS) const;

private:

	void CreateRenderPass();
	void CreateFramebuffer();

	void InitDynamicRenderingData();

	VKRObjectTextureView* GetColorBufferImageView(uint32 index);
	VKRObjectTextureView* GetDepthStencilBufferImageView(bool& hasStencil);

	VkDevice m_device{};
	uint64 m_wyInstanceId{ 0 };
	static std::atomic<uint64> s_wyNextInstanceId;
	VKRObjectRenderPass* m_vkrObjRenderPass{};
	VKRObjectFramebuffer* m_vkrObjFramebuffer{};
	static constexpr uint32 kWyInlineVariantCount = 4;
	struct WyInlineVariantEntry
	{
		uint32 mask{ 0 };
		WyRenderPassVariant* variant{ nullptr };
	};
	WyInlineVariantEntry m_wyInlineVariants[kWyInlineVariantCount]{};
	uint32 m_wyInlineVariantCount{ 0 };
	std::unordered_map<uint32, WyRenderPassVariant> m_wyRenderPassVariants;
	WyRenderPassVariant m_wySubpassPp[2]{};

	VkExtent2D m_extend;

	// for KHR_dynamic_rendering
	VkRenderingInfoKHR m_vkRenderingInfo;
	VkRenderingAttachmentInfoKHR m_vkColorAttachments[8];
	VkRenderingAttachmentInfoKHR m_vkDepthAttachment;
	VkRenderingAttachmentInfoKHR m_vkStencilAttachment;

	std::vector<class PipelineInfo*> m_usedByPipelines; // PipelineInfo objects which use this renderpass/framebuffer
};
