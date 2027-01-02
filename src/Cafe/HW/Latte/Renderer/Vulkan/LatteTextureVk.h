#pragma once

#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "util/ChunkedHeap/ChunkedHeap.h"

#include "Cafe/HW/Latte/Renderer/Vulkan/VKRBase.h"

class LatteTextureVk : public LatteTexture
{
public:
	LatteTextureVk(class VulkanRenderer* vkRenderer, Latte::E_DIM dim, MPTR physAddress, MPTR physMipAddress, Latte::E_GX2SURFFMT format, uint32 width, uint32 height, uint32 depth, uint32 pitch, uint32 mipLevels,
		uint32 swizzle, Latte::E_HWTILEMODE tileMode, bool isDepth);

	~LatteTextureVk();

	void AllocateOnHost() override;

	VKRObjectTexture* GetImageObj() const { return vkObjTex; };
	
	VkFormat GetFormat() const { return vkObjTex->m_format; }
	VkImageAspectFlags GetImageAspect() const { return vkObjTex->m_imageAspect; }
	VkImageLayout GetDefaultLayout() const { return m_defaultLayout; }
	// Legacy aliases retained for existing call sites; both resolve to the default layout.
	VkImageLayout GetAttachmentLayout() const { return m_defaultLayout; }
	VkImageLayout GetSampledLayout() const { return m_defaultLayout; }
	bool WyOptMutableDropped() const { return m_wyOptMutableDropped; }
	bool WyBcGpuEligible() const { return m_wyBcGpuEligible; }

	VkImageLayout GetImageLayout(VkImageSubresource& subresource)
	{
		cemu_assert_debug(subresource.mipLevel < m_layoutsMips);
		cemu_assert_debug(subresource.arrayLayer < m_layoutsDepth);
		if (Is3DTexture())
			return m_layouts[subresource.mipLevel];
		return m_layouts[subresource.mipLevel * m_layoutsDepth + subresource.arrayLayer];
	}

	VkImageLayout GetImageLayout(VkImageSubresourceRange& subresource)
	{
		cemu_assert_debug(subresource.baseMipLevel < m_layoutsMips);
		cemu_assert_debug(subresource.baseArrayLayer < m_layoutsDepth);
		cemu_assert_debug(subresource.levelCount == 1);
		if (Is3DTexture())
			return m_layouts[subresource.baseMipLevel];
		cemu_assert_debug(subresource.layerCount > 0);
		if (subresource.layerCount > 1)
		{
			VkImageLayout imgLayout = m_layouts[subresource.baseMipLevel * m_layoutsDepth + subresource.baseArrayLayer];
			for (uint32 i = 1; i < subresource.layerCount; i++)
			{
				cemu_assert_debug(m_layouts[subresource.baseMipLevel * m_layoutsDepth + subresource.baseArrayLayer + i] == imgLayout);
			}
			return imgLayout;
		}
		return m_layouts[subresource.baseMipLevel * m_layoutsDepth + subresource.baseArrayLayer];
	}

	void SetImageLayout(VkImageSubresource& subresource, VkImageLayout newLayout)
	{
		cemu_assert_debug(subresource.mipLevel < m_layoutsMips);
		cemu_assert_debug(subresource.arrayLayer < m_layoutsDepth);
		VkImageLayout& slot = Is3DTexture() ? m_layouts[subresource.mipLevel] : m_layouts[subresource.mipLevel * m_layoutsDepth + subresource.arrayLayer];
		if (slot == VK_IMAGE_LAYOUT_UNDEFINED && newLayout != VK_IMAGE_LAYOUT_UNDEFINED && m_wyUndefinedSubresourceCount > 0)
			--m_wyUndefinedSubresourceCount;
		else if (slot != VK_IMAGE_LAYOUT_UNDEFINED && newLayout == VK_IMAGE_LAYOUT_UNDEFINED)
			++m_wyUndefinedSubresourceCount;
		slot = newLayout;
	}

	void SetImageLayout(VkImageSubresourceRange& subresource, VkImageLayout newLayout)
	{
		cemu_assert_debug(subresource.baseMipLevel < m_layoutsMips);
		cemu_assert_debug(subresource.baseArrayLayer < m_layoutsDepth);
		cemu_assert_debug(subresource.levelCount == 1);
		if (Is3DTexture())
		{
			VkImageLayout& slot = m_layouts[subresource.baseMipLevel];
			if (slot == VK_IMAGE_LAYOUT_UNDEFINED && newLayout != VK_IMAGE_LAYOUT_UNDEFINED && m_wyUndefinedSubresourceCount > 0)
				--m_wyUndefinedSubresourceCount;
			else if (slot != VK_IMAGE_LAYOUT_UNDEFINED && newLayout == VK_IMAGE_LAYOUT_UNDEFINED)
				++m_wyUndefinedSubresourceCount;
			slot = newLayout;
		}
		else
		{
			const uint32 baseIdx = subresource.baseMipLevel * m_layoutsDepth + subresource.baseArrayLayer;
			for (uint32 i = 0; i < subresource.layerCount; i++)
			{
				VkImageLayout& slot = m_layouts[baseIdx + i];
				if (slot == VK_IMAGE_LAYOUT_UNDEFINED && newLayout != VK_IMAGE_LAYOUT_UNDEFINED && m_wyUndefinedSubresourceCount > 0)
					--m_wyUndefinedSubresourceCount;
				else if (slot != VK_IMAGE_LAYOUT_UNDEFINED && newLayout == VK_IMAGE_LAYOUT_UNDEFINED)
					++m_wyUndefinedSubresourceCount;
				slot = newLayout;
			}
		}
	}

	bool HasAnyUndefinedLayout() const { return m_wyUndefinedSubresourceCount != 0; }

	// Stage 2 Tier 1: async BC1/BC3 -> ASTC 4x4 LDR atomic image/view swap
	struct WyAstcSubresourceUpload
	{
		uint32 mip{};
		uint32 layer{};
		uint32 width{};
		uint32 height{};
		uint32 offset{};
		uint32 size{};
	};
	bool WyIsAstcSwapped() const { return m_wyAstcSwapped; }
	bool WySwapToAstc(VkCommandBuffer cmdBuf, VkFormat astcFormat, const void* astcData, uint32 astcBytes, const std::vector<WyAstcSubresourceUpload>& regions);
	bool WyRevertFromAstcToRgba8();

	// Generic standard-Vulkan 1.0 double-buffered ping-pong for proven fsovw self-overwrite color passes.
	bool WyIsPpAltActive() const { return m_wyPpAltActive; }
	void WySetPpAltActive(bool active);
	bool WyEnsurePpImage();
	VKRObjectTexture* WyGetPpTexObj() const { return m_wyPpTexObj; }
	VKRObjectTextureView* WyGetPpViewObj() const { return m_wyPpViewObj; }
	VKRObjectTextureView* WyGetPpSamplerView(uint32 samplerSwizzle);
	VkImageLayout WyGetPpAltLayout() const { return m_wyPpAltLayout; }
	void WySetPpAltLayout(VkImageLayout layout) { m_wyPpAltLayout = layout; }
	uint64 WyGetPpFlipGen() const { return m_wyPpFlipGen; }
	static inline std::atomic<uint32> s_wyAnyPpAltActiveCount{ 0 };

protected:
	LatteTextureView* CreateView(Latte::E_DIM dim, Latte::E_GX2SURFFMT format, sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount) override;

public:
	// G-2C.3: actual VkImage creation extent/sample count, used to prove whole-mip clear consumption.
	uint32 m_wyImageExtentW{};
	uint32 m_wyImageExtentH{};
	uint32 m_wyImageSamples{};
	uint64 m_vkFlushIndex{}; // used to track read-write dependencies within the same renderpass

	uint64 m_vkFlushIndex_read{};
	uint64 m_vkFlushIndex_write{};

	uint32 m_selfDependencyCheckIndex{}; // used to track if texture is being both sampled and output to during drawcall
	VkImageAspectFlags m_selfDependencyCheckAspectMask{};

	bool m_isAlternateFormat{}; // true if host pixel format does not 1:1 match the emulated guest texture pixel format

	// OE382: opt-in per-texture/subresource content-change tracking for the 720p depth feasibility
	// diagnostic. Each subresource carries a write generation and the generation last observed by a
	// sampler; read-only sampling only needs a refresh when they differ. Allocated only for 720p depth.
	bool wyD720Tracked{};
	bool wyD720WriteSeen{};
	uint64_t wyD720TextureId{}; // unique per texture object; prevents pointer-reuse snapshot key aliasing
	std::vector<uint64_t> wyD720WriteGen;
	std::vector<uint64_t> wyD720CleanGen;
	void wyD720InitTracking();
	void wyD720MarkWrite(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount);
	bool wyD720TakeRefresh(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount);
	bool wyD720AnyDirty(sint32 firstMip, sint32 mipCount, sint32 firstSlice, sint32 sliceCount) const;
	bool wyD720NoteEvents(); // returns true if engine texture write/update counters advanced since last call
	uint64 wyD720SeenWriteCounter{};
	uint64 wyD720SeenUpdateCounter{};
	// OE382 prototype: the depth shadow clean generation lives in each snapshot entry
	// (AndWellUD720::SnapshotEntry) rather than on the texture, so snapshot A cannot be
	// mistaken for clean after snapshot B copies. This helper only advances the shared write
	// generation on unknown engine content events, which dirties every snapshot of this texture.
	uint64 wyD720ShadowSeenWriteCounter{};
	uint64 wyD720ShadowSeenUpdateCounter{};
	bool wyD720ShadowCheckEvents(); // conservative: unknown content event bumps write generation
	// OE382: overlapping textures can write the same backing memory. Watch their write counters so
	// any alias write invalidates this texture's depth snapshots instead of silently serving stale data.
	struct WyD720AliasWatch
	{
		const LatteTexture* texture{};
		uint64 contentWriteCounter{};
		uint64 writeCounter{};
		uint64 updateCounter{};
		bool operator<(const WyD720AliasWatch& o) const
		{
			if (texture != o.texture) return texture < o.texture;
			if (contentWriteCounter != o.contentWriteCounter) return contentWriteCounter < o.contentWriteCounter;
			if (writeCounter != o.writeCounter) return writeCounter < o.writeCounter;
			return updateCounter < o.updateCounter;
		}
		bool operator==(const WyD720AliasWatch& o) const
		{
			return texture == o.texture && contentWriteCounter == o.contentWriteCounter &&
				writeCounter == o.writeCounter && updateCounter == o.updateCounter;
		}
	};
	std::vector<WyD720AliasWatch> wyD720Aliases;
	bool wyD720CheckAliases(const LatteTextureSliceMipInfo* sliceEntry);
	uint64 m_wyTransferWriteSeq{ 0 }; // last wyTransferWriteSeq when this image was written by transfer/clear
	uint64 m_wyColorWriteGen{ 0 }; // monotonic draw-write generation when bound as color attachment with non-zero CB_TARGET_MASK
	bool m_wyAstcSwapped{ false };
private:
	class VulkanRenderer* m_vkr{};

	VKRObjectTexture* vkObjTex{};
	VkImageLayout m_defaultLayout{ VK_IMAGE_LAYOUT_GENERAL }; // the targetted long term layout of the texture. Can be either VK_IMAGE_LAYOUT_GENERAL or VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT for potential rendertargets if supported
	bool m_wyOptMutableDropped{}; // OE403 V3: created without MUTABLE_FORMAT (debug.andwellu.optmutable=1)
	bool m_wyBcGpuEligible{}; // debug.andwellu.bcgpu=1: created with STORAGE_BIT + MUTABLE_FORMAT for GPU BC1/BC3 decode
	std::vector<VkImageLayout> m_layouts;
	uint32 m_layoutsMips;
	uint32 m_layoutsDepth;
	uint32 m_wyUndefinedSubresourceCount{ 0 };
	VKRObjectTexture* m_wyPpTexObj{};
	VKRObjectTextureView* m_wyPpViewObj{};
	uint64 m_wyPpMirrorBytes{ 0 };
	VkImageLayout m_wyPpAltLayout{ VK_IMAGE_LAYOUT_UNDEFINED };
	bool m_wyPpAltActive{ false };
	uint64 m_wyPpFlipGen{ 0 };
	std::vector<std::pair<uint32, VKRObjectTextureView*>> m_wyPpSamplerViews;
};
