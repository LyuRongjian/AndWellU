#pragma once

#include <atomic>
#include <cstdint>
#include <vector>
#include "Cafe/HW/Latte/ISA/LatteReg.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"

class VulkanRenderer;
class LatteTextureVk;

// Stage 2 Tier 1: Asynchronous BC1/BC3 -> ASTC 4x4 LDR hardware texture transcoder.
// - Opt-in via debug.andwellu.bc2astc=1 (default 0 / OFF).
// - Tier 1 handles BC1_UNORM, BC1_SRGB, BC3_UNORM, BC3_SRGB only (no BC4/BC5).
// - Textures upload and sample immediately as RGBA8; background worker transcodes
//   RGBA8 4x4 blocks -> ASTC 4x4 LDR and stores them in a 512MB content-hashed LRU
//   cache (versioned, never keyed by physAddr). LatteThread time-slices GPU uploads
//   and atomically swaps views via flagForCurrentCommandBuffer() lifecycle tracking.
namespace WyBc2Astc
{
	static constexpr uint32_t kTranscoderVersion = 1;
	static constexpr uint64_t kCacheBudgetBytes = 64ULL * 1024ULL * 1024ULL;

	bool Enabled();
	bool IsEligibleFormat(Latte::E_GX2SURFFMT fmt);
	VkFormat GetAstcVkFormat(Latte::E_GX2SURFFMT fmt);

	// Lifecycle hooks called on LatteThread
	void NotifyTextureCreated(LatteTextureVk* tex);
	void NotifyTextureDestroyed(uint64_t textureId);
	void NotifyTextureInvalidated(uint64_t textureId);

	// Called from VulkanRenderer::texture_loadSlice() after RGBA8 upload succeeds
	void NotifySliceUploaded(VulkanRenderer* vkr, LatteTextureVk* tex,
		uint32_t sliceIndex, uint32_t mipIndex,
		uint32_t width, uint32_t height,
		const void* rgbaData, uint32_t rgbaSize);

	// Called from VulkanRenderer::SwapBuffers() (time-sliced GPU upload + atomic swap)
	void ProcessReadyUploads(VulkanRenderer* vkr, VkCommandBuffer cmdBuf);

	// Direct 4x4 RGBA8 -> ASTC 4x4 LDR block encoder (exposed for testing/reuse)
	void EncodeRgba8ToAstc4x4(const uint8_t* rgba, uint32_t width, uint32_t height, uint8_t* outBlocks);

	void LogStatsPeriodic(uint64_t frameCounter);
	void Shutdown();
}
