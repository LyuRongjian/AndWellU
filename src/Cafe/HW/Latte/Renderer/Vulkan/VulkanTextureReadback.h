#pragma once
#include "Cafe/HW/Latte/Core/LatteTextureReadbackInfo.h"
#include <vector>

class LatteTextureReadbackInfoVk : public LatteTextureReadbackInfo
{
public:
	LatteTextureReadbackInfoVk(VkDevice device, LatteTextureView* textureView);
	~LatteTextureReadbackInfoVk();

	static uint32 GetImageSize(LatteTextureView* textureView);

	void StartTransfer() override;

	bool IsFinished() override;
	void ForceFinish() override;

	uint8* GetData() override;
	void ReleaseData() override;

	uint32 GetImageSize() const
	{
		return m_image_size;
	}

	uint32 GetTransferSize() const
	{
		return m_transfer_size;
	}

	void SetBuffer(VkBuffer buffer, uint8* buffer_ptr, const uint32 buffer_offset)
	{
		m_buffer = buffer;
		m_buffer_ptr = buffer_ptr;
		m_buffer_offset = buffer_offset;
		m_bufferOwned = true;
	}

private:
	void repackCombinedDepthStencil();

	VkDevice m_device = nullptr;

	VkBuffer m_buffer = nullptr;
	uint8* m_buffer_ptr = nullptr;
	uint32 m_buffer_offset = 0;
	uint64 m_associatedCommandBufferId = 0;
	uint32 m_transfer_size = 0;
	uint32 m_depth_plane_bytes = 0;
	uint32 m_stencil_plane_offset = 0;
	bool m_bufferOwned = false;
	bool m_combinedDepthStencil = false;
	bool m_combinedD24Guest = false;
	bool m_combinedD32Guest = false;
	bool m_combinedHostDepthFloat = false;
	bool m_repackedReady = false;
	std::vector<uint8> m_repacked;
};
