#pragma once

#include "Cafe/HW/Latte/Core/LatteTexture.h"
#include "util/highresolutiontimer/HighResolutionTimer.h"

class LatteTextureReadbackInfo
{
public:
	LatteTextureReadbackInfo(LatteTextureView* textureView, sint32 mipIndex = 0)
		: hostTextureCopy(textureView->baseTexture), m_firstSlice(textureView->firstSlice), m_firstMip(mipIndex), m_textureView(textureView)
	{
		m_readbackWidth = (uint32)std::max<sint32>(textureView->baseTexture->GetMipWidth(mipIndex), 1);
		m_readbackHeight = (uint32)std::max<sint32>(textureView->baseTexture->GetMipHeight(mipIndex), 1);
		m_readbackBytesPerTexel = std::max<uint32>(Latte::GetFormatBits(textureView->format) / 8, 1);
	}

	virtual ~LatteTextureReadbackInfo() = default;

	virtual void StartTransfer() = 0;
	virtual bool IsFinished() = 0;
	virtual void ForceFinish() {};

	virtual uint8* GetData() = 0;
	virtual void ReleaseData() {};

	HRTick transferStartTime;
	HRTick waitStartTime;
	bool forceFinish{ false }; // set to true if not finished in time for dependent operation
	uint64 wyFrameCounter{ 0 }; // LatteGPUState.frameCounter when transfer was started
	// texture info
	LatteTextureDefinition hostTextureCopy{};
	sint32 m_firstSlice{};
	sint32 m_firstMip{}; // mip level transferred by the backend
	uint32 m_rowPitch = 0; // bytes between rows in GetData(). Set by the backend
	// Backend readback image extent (for resolution-overwritten textures this is the host extent,
	// which may differ from hostTextureCopy's guest resolution).
	uint32 m_readbackWidth = 0;
	uint32 m_readbackHeight = 0;
	uint32 m_readbackBytesPerTexel = 0;

protected:
	static uint32 GetReadbackRowPitch(LatteTextureView* textureView, uint32 rowAlignment = 1);
	static uint32 GetReadbackImageSize(LatteTextureView* textureView, uint32 rowPitch);

	LatteTextureView* m_textureView;
	uint32 m_image_size = 0;
};
