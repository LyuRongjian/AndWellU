#pragma once
#include <algorithm>
#include <cstdint>
#include <cstddef>
#include "util/helpers/ClassWrapper.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "util/ImageWriter/tga.h"
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__ANDROID__)
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <sys/system_properties.h>
#include "util/helpers/HostCpuAffinity.h"
#endif

struct WyDiagUploadOut
{
	// fix15k-diag: observation-only per-slice upload/read evidence. Never used for behavior decisions.
	bool wantMipLog{ false };
	bool trackReadsRequested{ false };
	bool hashPayloadEligible{ false };
	bool readAttempted{ false };
	bool readTracked{ false };
	uint8 readPathMask{ 0 }; // bit0 generic, bit1 bcfast, bit2 untracked
	uint8 uploadResult{ 0 }; // 0 unknown, 1 Uploaded, 2 Cleared, 3 Skipped, 4 Error
	uint32 srcSkipMask{ 0 }; // 1 single>4MB, 2 cumulative>4MB, 4 unbacked/skipped
	uint32 payloadSkipMask{ 0 }; // 1 single>4MB, 2 cumulative>4MB, 4 not-uploaded/cleared/overwrite/error
	uint64 payloadHash{ 14695981039346656037ULL };
	uint32 payloadBytes{ 0 };
	uint32 readOps{ 0 };
	uint32 readMin{ 0xFFFFFFFFu };
	uint32 readMaxExclusive{ 0 };
	uint32 readSpan{ 0 };
	uint32 readOverrunOps{ 0 };
	uint32 readMaxOverrun{ 0 };
	uint32 firstOverrunStart{ 0xFFFFFFFFu };
	uint32 firstOverrunEnd{ 0 };
	const char* decoderName{ "unknown" };
};

struct LatteTextureLoaderCtx
{
	uint32 physAddress;
	uint32 physMipAddress;
	sint32 width;
	sint32 height;
	sint32 pitch; // stored elements per row
	uint32 mipLevels;
	uint32 sliceIndex;
	sint32 stepX;
	sint32 stepY;
	uint32 pipeSwizzle;
	uint32 bankSwizzle;
	Latte::E_HWTILEMODE tileMode;
	uint32 bpp;
	uint8* inputData;
	sint32 minOffsetOutdated;
	sint32 maxOffsetOutdated;
	// calculated info
	uint32 surfaceInfoHeight;
	uint32 surfaceInfoDepth;
	// mip
	uint32 levelOffset; // relative to physMipAddress
	// info for decoded texture
	sint32 decodedTexelCountX;
	sint32 decodedTexelCountY;
	// decoder
	LatteAddrLib::CachedSurfaceAddrInfo computeAddrInfo;
	// debug dump texture
	bool dump;
	uint8* dumpRGBA;
	// AndWellU fix15k-diag: observation-only source read-range tracking for a single mip/slice decode
	bool wyDiagTrackReads{ false };
	bool wyDiagReadUntracked{ false };
	bool wyDiagReadHasAny{ false };
	uint32 wyDiagSourceSize{ 0 };
	uint32 wyDiagGenericReadBytes{ 0 };
	uint8 wyDiagReadPathMask{ 0 };
	uint64 wyDiagReadOps{ 0 };
	uint32 wyDiagReadMin{ 0xFFFFFFFFu };
	uint32 wyDiagReadMaxExclusive{ 0 };
	uint64 wyDiagReadOverrunOps{ 0 };
	uint32 wyDiagFirstOverrunStart{ 0xFFFFFFFFu };
	uint32 wyDiagFirstOverrunEnd{ 0 };
};

inline void LatteTextureLoader_WyDiagTrackRead(LatteTextureLoaderCtx* ctx, const uint8* ptr, uint32 bytes, uint8 pathBit)
{
	if (!ctx || !ctx->wyDiagTrackReads)
		return;
	ctx->wyDiagReadPathMask |= pathBit;
	ctx->wyDiagReadHasAny = true;
	ctx->wyDiagReadOps++;
	if (!ptr || !ctx->inputData || bytes == 0)
	{
		ctx->wyDiagReadUntracked = true;
		ctx->wyDiagReadPathMask |= 4;
		return;
	}
	const std::int64_t diff = (std::int64_t)(std::intptr_t)ptr - (std::int64_t)(std::intptr_t)ctx->inputData;
	if (diff < 0 || diff > 0xFFFFFFFFll || (uint64)diff + (uint64)bytes > 0xFFFFFFFFull)
	{
		ctx->wyDiagReadUntracked = true;
		ctx->wyDiagReadPathMask |= 4;
		return;
	}
	const uint32 start = (uint32)diff;
	const uint64 end64 = (uint64)start + (uint64)bytes;
	const uint32 end = (uint32)std::min<uint64>(end64, 0xFFFFFFFFull);
	if (start < ctx->wyDiagReadMin)
		ctx->wyDiagReadMin = start;
	if (end > ctx->wyDiagReadMaxExclusive)
		ctx->wyDiagReadMaxExclusive = end;
	if (end64 > (uint64)ctx->wyDiagSourceSize)
	{
		ctx->wyDiagReadOverrunOps++;
		if (ctx->wyDiagFirstOverrunStart == 0xFFFFFFFFu)
		{
			ctx->wyDiagFirstOverrunStart = start;
			ctx->wyDiagFirstOverrunEnd = end;
		}
	}
}

inline const char* LatteTextureLoader_WyDiagPathName(uint8 mask)
{
	if (mask == 0)
		return "none";
	if (mask & 4)
		return "untracked";
	if ((mask & 1) && (mask & 2))
		return "generic+bcfast";
	if (mask & 1)
		return "generic";
	if (mask & 2)
		return "bcfast";
	return "none";
}

uint8* LatteTextureLoader_GetInput(LatteTextureLoaderCtx* textureLoader, sint32 x, sint32 y);

#include "Cafe/HW/Latte/LatteAddrLib/AddrLibFastDecode.h"

void decodeBC1Block(uint8* inputData, float* output4x4RGBA);
void decodeBC2Block_UNORM(uint8* inputData, float* imageRGBA);
void decodeBC3Block_UNORM(uint8* inputData, float* imageRGBA);
void decodeBC4Block_UNORM(uint8* blockStorage, float* rOutput);
void decodeBC4Block_SNORM(uint8* blockStorage, float* rOutput);
void decodeBC5Block_UNORM(uint8* blockStorage, float* rgOutput);
void decodeBC5Block_SNORM(uint8* blockStorage, float* rgOutput);
using decodingFn = void (uint8 *, float *);

inline void BC1_GetPixel(uint8* inputData, sint32 x, sint32 y, uint8 rgba[4])
{
	// read colors
	uint16 c0 = *(uint16*)(inputData + 0);
	uint16 c1 = *(uint16*)(inputData + 2);
	// decode colors (RGB565 -> RGB888)
	float r[4];
	float g[4];
	float b[4];
	float a[4];
	b[0] = (float)((c0 >> 0) & 0x1F) / 31.0f;
	b[1] = (float)((c1 >> 0) & 0x1F) / 31.0f;
	g[0] = (float)((c0 >> 5) & 0x3F) / 63.0f;
	g[1] = (float)((c1 >> 5) & 0x3F) / 63.0f;
	r[0] = (float)((c0 >> 11) & 0x1F) / 31.0f;
	r[1] = (float)((c1 >> 11) & 0x1F) / 31.0f;
	a[0] = 1.0f;
	a[1] = 1.0f;
	a[2] = 1.0f;

	if (c0 > c1)
	{
		r[2] = (r[0] * 2.0f + r[1]) / 3.0f;
		r[3] = (r[0] * 1.0f + r[1] * 2.0f) / 3.0f;
		g[2] = (g[0] * 2.0f + g[1]) / 3.0f;
		g[3] = (g[0] * 1.0f + g[1] * 2.0f) / 3.0f;
		b[2] = (b[0] * 2.0f + b[1]) / 3.0f;
		b[3] = (b[0] * 1.0f + b[1] * 2.0f) / 3.0f;
		a[3] = 1.0f;
	}
	else
	{
		r[2] = (r[0] + r[1]) / 2.0f;
		r[3] = 0.0f;
		g[2] = (g[0] + g[1]) / 2.0f;
		g[3] = 0.0f;
		b[2] = (b[0] + b[1]) / 2.0f;
		b[3] = 0.0f;
		a[3] = 0.0f;
	}

	uint8* indexData = inputData + 4;

	uint8 i = (indexData[y] >> (x * 2)) & 3;
	rgba[0] = (uint8)(r[i] * 255.0f);
	rgba[1] = (uint8)(g[i] * 255.0f);
	rgba[2] = (uint8)(b[i] * 255.0f);
	rgba[3] = (uint8)(a[i] * 255.0f);
}

// decodes a specific GPU7 texture format into a native linear format that can be used by the render API
class TextureDecoder
{
public:
	// properties
	virtual sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) = 0;
	virtual sint32 getTexelCountX(LatteTextureLoaderCtx* textureLoader)
	{
		return textureLoader->width;
	}

	virtual sint32 getTexelCountY(LatteTextureLoaderCtx* textureLoader)
	{
		return textureLoader->height;
	}

	// image size
	virtual sint32 calculateImageSize(LatteTextureLoaderCtx* textureLoader)
	{
		return getTexelCountX(textureLoader) * getTexelCountY(textureLoader) * getBytesPerTexel(textureLoader);
	}

	// AndWellU fix15k-diag: number of source bytes read from one GetInput pointer (defaults to output bytes per texel)
	virtual sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader)
	{
		return getBytesPerTexel(textureLoader);
	}

	// AndWellU fix15k-diag: stable diagnostic decoder name
	virtual const char* getDiagnosticName() const
	{
		return "TextureDecoder";
	}

	// decode loop
	virtual void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) = 0;

	virtual void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) = 0;
};

class TextureDecoder_R16_G16_B16_A16_FLOAT : public TextureDecoder, public SingletonClass<TextureDecoder_R16_G16_B16_A16_FLOAT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		// todo: dump 16 bit float formats properly
		float r16f = (float)(*((uint16*)blockData + 0));
		float g16f = (float)(*((uint16*)blockData + 1));
		float b16f = (float)(*((uint16*)blockData + 2));
		float a16f = (float)(*((uint16*)blockData + 3));
		*(outputPixel + 0) = (uint8)(r16f * 255.0f);
		*(outputPixel + 1) = (uint8)(g16f * 255.0f);
		*(outputPixel + 2) = (uint8)(b16f * 255.0f);
		*(outputPixel + 3) = (uint8)(a16f * 255.0f);
	}
};

class TextureDecoder_R16_G16_FLOAT : public TextureDecoder, public SingletonClass<TextureDecoder_R16_G16_FLOAT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		// todo: dump 16 bit float formats properly
		float r16f = (float)(*((uint16*)blockData + 0));
		float g16f = (float)(*((uint16*)blockData + 1));
		*(outputPixel + 0) = (uint8)(r16f * 255.0f);
		*(outputPixel + 1) = (uint8)(g16f * 255.0f);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R16_SNORM : public TextureDecoder, public SingletonClass<TextureDecoder_R16_SNORM>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint16*)blockData) + 0) >> 8) / 2 + 128;
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R16_FLOAT : public TextureDecoder, public SingletonClass<TextureDecoder_R16_FLOAT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		// todo: dump 16 bit float formats properly
		float r16f = (float)(*((uint16*)blockData + 0));
		*(outputPixel + 0) = (uint8)(r16f * 255.0f);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R32_FLOAT : public TextureDecoder, public SingletonClass<TextureDecoder_R32_FLOAT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float r32f = *((float*)blockData + 0);
		*(outputPixel + 0) = (uint8)(r32f * 255.0f);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R32_G32_FLOAT : public TextureDecoder, public SingletonClass<TextureDecoder_R32_G32_FLOAT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float r32f = *((float*)blockData + 0);
		float g32f = *((float*)blockData + 1);
		*(outputPixel + 0) = (uint8)(r32f * 255.0f);
		*(outputPixel + 1) = (uint8)(g32f * 255.0f);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R32_G32_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_R32_G32_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint32*)blockData) + 0) >> 24);
		*(outputPixel + 1) = (uint8)(*(((uint32*)blockData) + 1) >> 24);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};


class TextureDecoder_R32_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_R32_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint32*)blockData) + 0) >> 24);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R16_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_R16_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint16*)blockData) + 0) >> 8);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R8_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_R8_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint8, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = *(blockData + 0);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R32_G32_B32_A32_FLOAT : public TextureDecoder, public SingletonClass<TextureDecoder_R32_G32_B32_A32_FLOAT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 2, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float r32f = *((float*)blockData + 0);
		float g32f = *((float*)blockData + 1);
		float b32f = *((float*)blockData + 2);
		float a32f = *((float*)blockData + 3);
		*(outputPixel + 0) = (uint8)(r32f * 255.0f);
		*(outputPixel + 1) = (uint8)(g32f * 255.0f);
		*(outputPixel + 2) = (uint8)(b32f * 255.0f);
		*(outputPixel + 3) = (uint8)(a32f * 255.0f);
	}
};

class TextureDecoder_R32_G32_B32_A32_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_R32_G32_B32_A32_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 2, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint32*)blockData) + 0) >> 24);
		*(outputPixel + 1) = (uint8)(*(((uint32*)blockData) + 1) >> 24);
		*(outputPixel + 2) = (uint8)(*(((uint32*)blockData) + 2) >> 24);
		*(outputPixel + 3) = (uint8)(*(((uint32*)blockData) + 3) >> 24);
	}
};

class TextureDecoder_R16_G16_B16_A16_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_R16_G16_B16_A16_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint16*)blockData) + 0) >> 8);
		*(outputPixel + 1) = (uint8)(*(((uint16*)blockData) + 1) >> 8);
		*(outputPixel + 2) = (uint8)(*(((uint16*)blockData) + 2) >> 8);
		*(outputPixel + 3) = (uint8)(*(((uint16*)blockData) + 3) >> 8);
	}
};


class TextureDecoder_R8_G8_B8_A8_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_R8_G8_B8_A8_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 1;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = *(blockData + 0);
		*(outputPixel + 1) = *(blockData + 1);
		*(outputPixel + 2) = *(blockData + 2);
		*(outputPixel + 3) = *(blockData + 3);
	}
};

class TextureDecoder_R24_X8 : public TextureDecoder, public SingletonClass<TextureDecoder_R24_X8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 1 * sizeof(uint32);
				*(uint32*)(outputData + pixelOffset + 0) = 0;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
	}
};

class TextureDecoder_X24_G8_UINT : public TextureDecoder, public SingletonClass<TextureDecoder_X24_G8_UINT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 1 * sizeof(uint32);
				*(uint32*)(outputData + pixelOffset + 0) = 0;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
	}
};

class TextureDecoder_D32_S8_UINT_X24 : public TextureDecoder, public SingletonClass<TextureDecoder_D32_S8_UINT_X24>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 8;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
	}
};

class TextureDecoder_R4_G4_UNORM_To_RGBA4 : public TextureDecoder, public SingletonClass<TextureDecoder_R4_G4_UNORM_To_RGBA4>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 2;
				uint8 v = (*(uint8*)(blockData + 0));
				*(uint8*)(outputData + pixelOffset + 0) = 0; // OpenGL has no RG4 format so we use RGBA4 instead and these two values (blue + alpha) are always set to zero
				*(uint8*)(outputData + pixelOffset + 1) = ((v >> 4) & 0xF) | ((v << 4) & 0xF0); // todo: Is this nibble swap correct?
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 v0 = *(blockData + 0);
		uint8 c0 = (v0 & 0xF);
		uint8 c1 = (v0 >> 4) & 0xF;
		c0 = (c0 << 4) | c0;
		c1 = (c1 << 4) | c1;
		*(outputPixel + 0) = c0;
		*(outputPixel + 1) = c1;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R4_G4_UNORM_To_ABGR4 : public TextureDecoder, public SingletonClass<TextureDecoder_R4_G4_UNORM_To_ABGR4>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 2;
				uint8 v = (*(uint8*)(blockData + 0));
				*(uint8*)(outputData + pixelOffset + 0) = 0;
				*(uint8*)(outputData + pixelOffset + 1) = v;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 v0 = *(blockData + 0);
		uint8 c0 = (v0 & 0xF);
		uint8 c1 = (v0 >> 4) & 0xF;
		c0 = (c0 << 4) | c0;
		c1 = (c1 << 4) | c1;
		*(outputPixel + 0) = c0;
		*(outputPixel + 1) = c1;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R4G4_UNORM_To_RGBA8 : public TextureDecoder, public SingletonClass<TextureDecoder_R4G4_UNORM_To_RGBA8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 4;
				uint8 v0 = (*(uint8*)(blockData + 0));

				uint8 red4 = (v0 >> 4) & 0xF;
				uint8 green4 = (v0 & 0xF);

				red4 = (red4 << 4) | red4;
				green4 = (green4 << 4) | green4;

				*(uint8*)(outputData + pixelOffset + 0) = red4;
				*(uint8*)(outputData + pixelOffset + 1) = green4;
				*(uint8*)(outputData + pixelOffset + 2) = 0;
				*(uint8*)(outputData + pixelOffset + 3) = 255;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 v0 = *(blockData + 0);
		uint8 red4 = (v0 >> 4) & 0xF;
		uint8 green4 = (v0 & 0xF);
		red4 = (red4 << 4) | red4;
		green4 = (green4 << 4) | green4;
		*(outputPixel + 0) = red4;
		*(outputPixel + 1) = green4;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R4G4_UNORM_To_RG8 : public TextureDecoder, public SingletonClass<TextureDecoder_R4G4_UNORM_To_RG8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 2;
				uint8 v0 = (*(uint8*)(blockData + 0));

				uint8 red4 = (v0 >> 4) & 0xF;
				uint8 green4 = (v0 & 0xF);

				red4 = (red4 << 4) | red4;
				green4 = (green4 << 4) | green4;

				*(uint8*)(outputData + pixelOffset + 0) = red4;
				*(uint8*)(outputData + pixelOffset + 1) = green4;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 v0 = *(blockData + 0);
		uint8 red4 = (v0 >> 4) & 0xF;
		uint8 green4 = (v0 & 0xF);
		red4 = (red4 << 4) | red4;
		green4 = (green4 << 4) | green4;
		*(outputPixel + 0) = red4;
		*(outputPixel + 1) = green4;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R4_G4_B4_A4_UNORM : public TextureDecoder, public SingletonClass<TextureDecoder_R4_G4_B4_A4_UNORM>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 2;
				uint8 v0 = (*(uint8*)(blockData + 0));
				uint8 v1 = (*(uint8*)(blockData + 1));
				*(uint8*)(outputData + pixelOffset + 0) = ((v1 >> 4) & 0xF) | ((v1 << 4) & 0xF0); // todo: Verify
				*(uint8*)(outputData + pixelOffset + 1) = ((v0 >> 4) & 0xF) | ((v0 << 4) & 0xF0); // todo: Verify
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 v0 = *(blockData + 0);
		uint8 v1 = *(blockData + 1);
		uint8 c0 = (v0 & 0xF);
		uint8 c1 = (v0 >> 4) & 0xF;
		uint8 c2 = (v1 & 0xF);
		uint8 c3 = (v1 >> 4) & 0xF;
		c0 = (c0 << 4) | c0;
		c1 = (c1 << 4) | c1;
		c2 = (c2 << 4) | c2;
		c3 = (c3 << 4) | c3;
		*(outputPixel + 0) = c0;
		*(outputPixel + 1) = c1;
		*(outputPixel + 2) = c2;
		*(outputPixel + 3) = c3;
	}
};

class TextureDecoder_R4G4B4A4_UNORM_To_RGBA8 : public TextureDecoder, public SingletonClass<TextureDecoder_R4G4B4A4_UNORM_To_RGBA8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 4;
				uint8 v0 = (*(uint8*)(blockData + 0));
				uint8 v1 = (*(uint8*)(blockData + 1));

				uint8 red4 = (v0 & 0xF);
				uint8 green4 = (v0 >> 4) & 0xF;
				uint8 blue4 = (v1) & 0xF;
				uint8 alpha4 = (v1 >> 4) & 0xF;

				red4 = (red4 << 4) | red4;
				green4 = (green4 << 4) | green4;
				blue4 = (blue4 << 4) | blue4;
				alpha4 = (alpha4 << 4) | alpha4;

				*(uint8*)(outputData + pixelOffset + 0) = red4;
				*(uint8*)(outputData + pixelOffset + 1) = green4;
				*(uint8*)(outputData + pixelOffset + 2) = blue4;
				*(uint8*)(outputData + pixelOffset + 3) = alpha4;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 v0 = *(blockData + 0);
		uint8 v1 = *(blockData + 1);

		uint8 red4 = (v0 & 0xF);
		uint8 green4 = (v0 >> 4) & 0xF;
		uint8 blue4 = (v1) & 0xF;
		uint8 alpha4 = (v1 >> 4) & 0xF;

		red4 = (red4 << 4) | red4;
		green4 = (green4 << 4) | green4;
		blue4 = (blue4 << 4) | blue4;
		alpha4 = (alpha4 << 4) | alpha4;

		*(outputPixel + 0) = red4;
		*(outputPixel + 1) = green4;
		*(outputPixel + 2) = blue4;
		*(outputPixel + 3) = alpha4;
	}
};

class TextureDecoder_R8_G8_B8_A8 : public TextureDecoder, public SingletonClass<TextureDecoder_R8_G8_B8_A8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = *(blockData + 0);
		*(outputPixel + 1) = *(blockData + 1);
		*(outputPixel + 2) = *(blockData + 2);
		*(outputPixel + 3) = *(blockData + 3);
	}
};

class TextureDecoder_D24_S8 : public TextureDecoder, public SingletonClass<TextureDecoder_D24_S8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint32 d24 = (*(uint32*)blockData) & 0xFFFFFF;
		uint8 s8 = (*(uint32*)blockData >> 24) & 0xFF;
		*(outputPixel + 0) = (uint8)(d24 >> 16);
		*(outputPixel + 1) = (uint8)(d24 >> 16);
		*(outputPixel + 2) = (uint8)(d24 >> 16);
		*(outputPixel + 3) = s8;
	}
};

class TextureDecoder_NullData32 : public TextureDecoder, public SingletonClass<TextureDecoder_NullData32>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		memset(outputData, 0, sizeof(uint32) * getTexelCountX(textureLoader) * getTexelCountY(textureLoader));
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
	}
};

class TextureDecoder_NullData64 : public TextureDecoder, public SingletonClass<TextureDecoder_NullData64>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 8;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		memset(outputData, 0, sizeof(uint64) * getTexelCountX(textureLoader) * getTexelCountY(textureLoader));
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
	}
};

class TextureDecoder_R8 : public TextureDecoder, public SingletonClass<TextureDecoder_R8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint8, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = *(blockData + 0);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R8_G8 : public TextureDecoder, public SingletonClass<TextureDecoder_R8_G8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = *(blockData + 0);
		*(outputPixel + 1) = *(blockData + 1);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R4_G4 : public TextureDecoder, public SingletonClass<TextureDecoder_R4_G4>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint8, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 v0 = (*(uint8*)(blockData + 0));
		uint8 c0 = (v0 & 0xF);
		uint8 c1 = (v0 >> 4) & 0xF;
		c0 = (c0 << 4) | c0;
		c1 = (c1 << 4) | c1;
		*(outputPixel + 0) = c0;
		*(outputPixel + 1) = c1;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R16_UNORM : public TextureDecoder, public SingletonClass<TextureDecoder_R16_UNORM>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint16*)blockData) + 0) >> 8);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R16_G16_B16_A16 : public TextureDecoder, public SingletonClass<TextureDecoder_R16_G16_B16_A16>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint16*)blockData) + 0) >> 8);
		*(outputPixel + 1) = (uint8)(*(((uint16*)blockData) + 1) >> 8);
		*(outputPixel + 2) = (uint8)(*(((uint16*)blockData) + 2) >> 8);
		*(outputPixel + 3) = (uint8)(*(((uint16*)blockData) + 3) >> 8);
	}
};

class TextureDecoder_R16_G16 : public TextureDecoder, public SingletonClass<TextureDecoder_R16_G16>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		*(outputPixel + 0) = (uint8)(*(((uint16*)blockData) + 0) >> 8);
		*(outputPixel + 1) = (uint8)(*(((uint16*)blockData) + 1) >> 8);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R5_G6_B5 : public TextureDecoder, public SingletonClass<TextureDecoder_R5_G6_B5>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 colorData = (*(uint16*)blockData);
		uint8 red5 = (colorData >> 0) & 0x1F;
		uint8 green6 = (colorData >> 5) & 0x3F;
		uint8 blue5 = (colorData >> 11) & 0x1F;
		*(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
		*(outputPixel + 1) = (green6 << 2) | (green6 >> 4);
		*(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R5_G6_B5_swappedRB : public TextureDecoder, public SingletonClass<TextureDecoder_R5_G6_B5_swappedRB>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 2;
				uint16 colorData = (*(uint16*)(blockData + 0));

				// colorData >> 0 -> red
				// colorData >> 5 -> green
				// colorData >> 11 -> blue

				colorData = ((colorData >> 11) & 0x1F) | (colorData & (0x3F << 5)) | ((colorData << 11) & (0x1F << 11));

				//// swap order of components
				////uint8 red5 = (colorData>>0)&0x1F;
				////uint8 green5 = (colorData>>5)&0x1F;
				////uint8 blue5 = (colorData>>10)&0x1F;
				////uint8 alpha1 = (colorData>>15)&0x1;
				////colorData = blue5|(green5<<5)|(red5<<10)|(alpha1<<15);
				////*(uint16*)(outputData+pixelOffset+0) = colorData;
				//uint8 red5 = (colorData >> 11) & 0x1F;
				//uint8 green5 = (colorData >> 6) & 0x1F;
				//uint8 blue5 = (colorData >> 1) & 0x1F;
				//uint8 alpha1 = (colorData >> 0) & 0x1;
				////colorData = blue5|(green5<<5)|(red5<<10)|(alpha1<<15);
				////colorData = (blue5<<11)|(green5<<6)|(red5<<1)|(alpha1<<0);
				* (uint16*)(outputData + pixelOffset + 0) = colorData;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 colorData = (*(uint16*)blockData);
		uint8 red5 = (colorData >> 0) & 0x1F;
		uint8 green6 = (colorData >> 5) & 0x3F;
		uint8 blue5 = (colorData >> 11) & 0x1F;
		*(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
		*(outputPixel + 1) = (green6 << 2) | (green6 >> 4);
		*(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_R5G6B5_UNORM_To_RGBA8 : public TextureDecoder, public SingletonClass<TextureDecoder_R5G6B5_UNORM_To_RGBA8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 4;
				uint16 v0 = (*(uint16*)(blockData + 0));

				uint8 c0 = (v0 & 0x1F);
				uint8 c1 = (v0 >> 5) & 0x3F;
				uint8 c2 = (v0 >> 11) & 0x1F;

				c0 = (c0 << 3) | c0 >> 3;// blue
				c1 = (c1 << 2) | c1 >> 4;// green
				c2 = (c2 << 3) | c2 >> 3;// red

				*(uint8*)(outputData + pixelOffset + 0) = c0;// blue
				*(uint8*)(outputData + pixelOffset + 1) = c1;// green
				*(uint8*)(outputData + pixelOffset + 2) = c2;// red
				*(uint8*)(outputData + pixelOffset + 3) = 255;//alpha
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 v0 = *(uint16*)(blockData + 0);
		uint8 c0 = (v0 & 0x1F);// red
		uint8 c1 = (v0 >> 5) & 0x3F;// green
		uint8 c2 = (v0 >> 11) & 0x1F; // blue
		c0 = (c0 << 3) | c0 >> 3;
		c1 = (c1 << 2) | c1 >> 4;
		c2 = (c2 << 3) | c2 >> 3;
		*(outputPixel + 0) = c0;// red
		*(outputPixel + 1) = c1;// green
		*(outputPixel + 2) = c2;// blue
		*(outputPixel + 3) = 255;// alpha
	}
};

class TextureDecoder_R5_G5_B5_A1_UNORM : public TextureDecoder, public SingletonClass<TextureDecoder_R5_G5_B5_A1_UNORM>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 colorData = (*(uint16*)blockData);
		uint8 red5 = (colorData >> 0) & 0x1F;
		uint8 green5 = (colorData >> 5) & 0x1F;
		uint8 blue5 = (colorData >> 10) & 0x1F;
		uint8 alpha1 = (colorData >> 11) & 0x1;
		*(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
		*(outputPixel + 1) = (green5 << 3) | (green5 >> 2);
		*(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
		*(outputPixel + 3) = (alpha1 << 3);
	}
};

class uint16_R5_G5_B5_A1_swapRB
{
public:
	void operator=(const uint16_R5_G5_B5_A1_swapRB& v)
	{
		internalVal = ((v.internalVal >> 10) & (0x1F << 0)) | ((v.internalVal << 10) & (0x1F << 10)) | (v.internalVal & ((0x1F << 5) | 0x8000));
	}

	uint16 internalVal;
};

static_assert(sizeof(uint16_R5_G5_B5_A1_swapRB) == 2);

class TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB : public TextureDecoder, public SingletonClass<TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16_R5_G5_B5_A1_swapRB, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 colorData = (*(uint16*)blockData);
		uint8 red5 = (colorData >> 0) & 0x1F;
		uint8 green5 = (colorData >> 5) & 0x1F;
		uint8 blue5 = (colorData >> 10) & 0x1F;
		uint8 alpha1 = (colorData >> 11) & 0x1;
		*(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
		*(outputPixel + 1) = (green5 << 3) | (green5 >> 2);
		*(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
		*(outputPixel + 3) = (alpha1 << 3);
	}
};

class TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB_To_RGBA8 : public TextureDecoder, public SingletonClass<TextureDecoder_R5_G5_B5_A1_UNORM_swappedRB_To_RGBA8>
{
public:
//2656
    sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
    {
        return 4;
    }

    void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
    {
        for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
        {
            sint32 yc = y;
            for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
            {
                uint16* blockData = (uint16*)LatteTextureLoader_GetInput(textureLoader, x, y);
                sint32 pixelOffset = (x + yc * textureLoader->width) * 4;
                uint32 colorData = (*(uint16*)(blockData + 0));
                // swap order of components
                uint8 red = (colorData >> 0) & 0x1F;
                uint8 green = (colorData >> 5) & 0x1F;
                uint8 blue = (colorData >> 10) & 0x1F;
                uint8 alpha = (colorData >> 15) & 0x1;

                red = red << 3 | red >> 2;
                green = green << 3 | green >> 2;
                blue = blue << 3 | blue >> 2;
                alpha = alpha * 0xff;

                // MSB...LSB : ABGR
                colorData = (alpha << 24) | (blue << 16) | (green << 8) | red;
                *(uint32*)(outputData + pixelOffset + 0) = colorData;
            }
        }
    }

    void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
    {
        uint16 colorData = (*(uint16*)blockData);
        uint8 red = (colorData >> 0) & 0x1F;
        uint8 green = (colorData >> 5) & 0x1F;
        uint8 blue = (colorData >> 10) & 0x1F;
        uint8 alpha = (colorData >> 15) & 0x1;
        *(outputPixel + 0) = (red << 3) | (red >> 2);
        *(outputPixel + 1) = (green << 3) | (green >> 2);
        *(outputPixel + 2) = (blue << 3) | (blue >> 2);
        *(outputPixel + 3) = alpha * 0xff;
    }

};

class uint16_R5_G5_B5_A1_swapOpenGL
{
public:
	void operator=(const uint16_R5_G5_B5_A1_swapOpenGL& v)
	{
		uint16 red = (v.internalVal >> 0) & 0x1F;
		uint16 green = (v.internalVal >> 5) & 0x1F;
		uint16 blue = (v.internalVal >> 10) & 0x1F;
		uint16 alpha = (v.internalVal >> 15) & 0x1;
		internalVal = (red << 11) | (green << 6) | (blue << 1) | alpha;
	}
	uint16 internalVal;
};

static_assert(sizeof(uint16_R5_G5_B5_A1_swapOpenGL) == 2);

class TextureDecoder_R5_G5_B5_A1_UNORM_swappedOpenGL : public TextureDecoder, public SingletonClass<TextureDecoder_R5_G5_B5_A1_UNORM_swappedOpenGL>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16_R5_G5_B5_A1_swapOpenGL, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 colorData = (*(uint16*)blockData);
		uint8 red5 = (colorData >> 0) & 0x1F;
		uint8 green5 = (colorData >> 5) & 0x1F;
		uint8 blue5 = (colorData >> 10) & 0x1F;
		uint8 alpha1 = (colorData >> 11) & 0x1;
		*(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
		*(outputPixel + 1) = (green5 << 3) | (green5 >> 2);
		*(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
		*(outputPixel + 3) = (alpha1 << 3);
	}
};

class TextureDecoder_A1_B5_G5_R5_UNORM : public TextureDecoder, public SingletonClass<TextureDecoder_A1_B5_G5_R5_UNORM>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint16, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 colorData = (*(uint16*)blockData);
		uint8 red5 = (colorData >> 11) & 0x1F;
		uint8 green5 = (colorData >> 6) & 0x1F;
		uint8 blue5 = (colorData >> 1) & 0x1F;
		uint8 alpha1 = (colorData >> 0) & 0x1;
		*(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
		*(outputPixel + 1) = (green5 << 3) | (green5 >> 2);
		*(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
		*(outputPixel + 3) = (alpha1 << 3);
	}
};

class TextureDecoder_A1_B5_G5_R5_UNORM_vulkan : public TextureDecoder, public SingletonClass<TextureDecoder_A1_B5_G5_R5_UNORM_vulkan>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 pixelOffset = (x + yc * textureLoader->width) * 2;
				uint16 colorData = (*(uint16*)(blockData + 0));
				// swap order of components
				uint8 red5 = (colorData >> 11) & 0x1F;
				uint8 green5 = (colorData >> 6) & 0x1F;
				uint8 blue5 = (colorData >> 1) & 0x1F;
				uint8 alpha1 = (colorData >> 0) & 0x1;
				colorData = blue5 | (green5 << 5) | (red5 << 10) | (alpha1 << 15);
				*(uint16*)(outputData + pixelOffset + 0) = colorData;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 colorData = (*(uint16*)blockData);
		uint8 red5 = (colorData >> 11) & 0x1F;
		uint8 green5 = (colorData >> 6) & 0x1F;
		uint8 blue5 = (colorData >> 1) & 0x1F;
		uint8 alpha1 = (colorData >> 0) & 0x1;
		*(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
		*(outputPixel + 1) = (green5 << 3) | (green5 >> 2);
		*(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
		*(outputPixel + 3) = (alpha1 << 3);
	}
};

class TextureDecoder_A1_B5_G5_R5_UNORM_vulkan_To_RGBA8 : public TextureDecoder, public SingletonClass<TextureDecoder_A1_B5_G5_R5_UNORM_vulkan_To_RGBA8>
{
public:
    sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
    {
        return 4;
    }

    void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
    {
        for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
        {
            sint32 yc = y;
            for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
            {
                uint16* blockData = (uint16*)LatteTextureLoader_GetInput(textureLoader, x, y);
                sint32 pixelOffset = (x + yc * textureLoader->width) * 4;
                uint32 colorData = (*(uint16*)(blockData + 0));
                // swap order of components
                uint8 red = (colorData >> 11) & 0x1F;
                uint8 green = (colorData >> 6) & 0x1F;
                uint8 blue = (colorData >> 1) & 0x1F;
                uint8 alpha = (colorData >> 0) & 0x1;

                red = red << 3 | red >> 2;
                green = green << 3 | green >> 2;
                blue = blue << 3 | blue >> 2;
                alpha = alpha * 0xff;

                // MSB...LSB ABGR
                colorData = red | (green << 8) | (blue << 16) | (alpha << 24);
                *(uint32*)(outputData + pixelOffset + 0) = colorData;
            }
        }
    }

    void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
    {
        uint16 colorData = (*(uint16*)blockData);
        uint8 red5 = (colorData >> 11) & 0x1F;
        uint8 green5 = (colorData >> 6) & 0x1F;
        uint8 blue5 = (colorData >> 1) & 0x1F;
        uint8 alpha1 = (colorData >> 0) & 0x1;
        *(outputPixel + 0) = (red5 << 3) | (red5 >> 2);
        *(outputPixel + 1) = (green5 << 3) | (green5 >> 2);
        *(outputPixel + 2) = (blue5 << 3) | (blue5 >> 2);
        *(outputPixel + 3) = (alpha1 << 3);
    }
};


class TextureDecoder_R10_G10_B10_A2_UNORM : public TextureDecoder, public SingletonClass<TextureDecoder_R10_G10_B10_A2_UNORM>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 r10 = ((*(uint32*)blockData) >> 0) & 0x3FF;
		uint16 g10 = ((*(uint32*)blockData) >> 10) & 0x3FF;
		uint16 b10 = ((*(uint32*)blockData) >> 20) & 0x3FF;
		uint8 a2 = ((*(uint32*)blockData) >> 30) & 0x3;
		*(outputPixel + 0) = (uint8)(r10 >> 6);
		*(outputPixel + 1) = (uint8)(g10 >> 6);
		*(outputPixel + 2) = (uint8)(b10 >> 6);
		*(outputPixel + 3) = a2;
	}
};

class TextureDecoder_R10_G10_B10_A2_SNORM_To_RGBA16 : public TextureDecoder, public SingletonClass<TextureDecoder_R10_G10_B10_A2_SNORM_To_RGBA16>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		// todo - implement
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			sint32 pixelOffset = (yc * textureLoader->width) * (2 * 4);
			sint16* pixelOutput = (sint16*)(outputData + pixelOffset);
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				uint32 v = (*(uint32*)(blockData + 0));
				*pixelOutput = 0;
				pixelOffset++;
				*pixelOutput = 0;
				pixelOffset++;
				*pixelOutput = 0;
				pixelOffset++;
				*pixelOutput = 0;
				pixelOffset++;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint16 r10 = ((*(uint32*)blockData) >> 0) & 0x3FF;
		uint16 g10 = ((*(uint32*)blockData) >> 10) & 0x3FF;
		uint16 b10 = ((*(uint32*)blockData) >> 20) & 0x3FF;
		uint8 a2 = ((*(uint32*)blockData) >> 30) & 0x3;
		*(outputPixel + 0) = (uint8)(r10 >> 6) / 2 + 128;
		*(outputPixel + 1) = (uint8)(g10 >> 6) / 2 + 128;
		*(outputPixel + 2) = (uint8)(b10 >> 6) / 2 + 128;
		*(outputPixel + 3) = a2 / 2 + 128;
	}
};

class TextureDecoder_A2_B10_G10_R10_UNORM_To_RGBA16 : public TextureDecoder, public SingletonClass<TextureDecoder_A2_B10_G10_R10_UNORM_To_RGBA16>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		// todo - implement
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			sint32 yc = y;
			sint32 pixelOffset = (yc * textureLoader->width) * (2 * 4);
			sint16* pixelOutput = (sint16*)(outputData + pixelOffset);
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				uint32 v = (*(uint32*)(blockData + 0));
				*pixelOutput = 0;
				pixelOffset++;
				*pixelOutput = 0;
				pixelOffset++;
				*pixelOutput = 0;
				pixelOffset++;
				*pixelOutput = 0;
				pixelOffset++;
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		uint8 a2 = ((*(uint32*)blockData) >> 0) & 0x3;
		uint16 r10 = ((*(uint32*)blockData) >> 2) & 0x3FF;
		uint16 g10 = ((*(uint32*)blockData) >> 12) & 0x3FF;
		uint16 b10 = ((*(uint32*)blockData) >> 22) & 0x3FF;
		*(outputPixel + 0) = (uint8)(r10 >> 6);
		*(outputPixel + 1) = (uint8)(g10 >> 6);
		*(outputPixel + 2) = (uint8)(b10 >> 6);
		*(outputPixel + 3) = a2;
	}
};

class TextureDecoder_R11_G11_B10_FLOAT : public TextureDecoder, public SingletonClass<TextureDecoder_R11_G11_B10_FLOAT>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint32, 1, false, false>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		// todo: add dumping support
	}
};

class TextureDecoder_BC1_UNORM_uncompress_generic : public TextureDecoder
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 8; }
	const char* getDiagnosticName() const override { return "BC1_uncompress"; }
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 blockSizeX = (std::min)(4, textureLoader->width - x);
				sint32 blockSizeY = (std::min)(4, textureLoader->height - y);
				// decode 4x4 pixels at once
				float rgbaBlock[4 * 4 * 4];
				decodeBC1Block(blockData, rgbaBlock);
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					sint32 yc = y + py;
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						sint32 pixelOffset = (x + px + yc * textureLoader->width) * 16; // write to target buffer
						float red = rgbaBlock[(px + py * 4) * 4 + 0];
						float green = rgbaBlock[(px + py * 4) * 4 + 1];
						float blue = rgbaBlock[(px + py * 4) * 4 + 2];
						float alpha = rgbaBlock[(px + py * 4) * 4 + 3];
						*(float*)(outputData + pixelOffset + 0) = red;
						*(float*)(outputData + pixelOffset + 4) = green;
						*(float*)(outputData + pixelOffset + 8) = blue;
						*(float*)(outputData + pixelOffset + 12) = alpha;
					}
				}
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		BC1_GetPixel(blockData, blockOffsetX, blockOffsetY, outputPixel);
	}
};

class TextureDecoder_BC1_UNORM_uncompress : public TextureDecoder_BC1_UNORM_uncompress_generic, public SingletonClass<TextureDecoder_BC1_UNORM_uncompress>
{
	// reuse TextureDecoder_BC1_UNORM_uncompress_generic
};

class TextureDecoder_BC1_SRGB_uncompress : public TextureDecoder_BC1_UNORM_uncompress_generic, public SingletonClass<TextureDecoder_BC1_SRGB_uncompress>
{
	// reuse TextureDecoder_BC1_UNORM_uncompress_generic
};

class TextureDecoder_BC1 : public TextureDecoder, public SingletonClass<TextureDecoder_BC1>
{
public:
	const char* getDiagnosticName() const override { return "BC1"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 8;
	}

	sint32 getTexelCountX(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->width + 3) / 4;
	}

	sint32 getTexelCountY(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->height + 3) / 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, true>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		BC1_GetPixel(blockData, blockOffsetX, blockOffsetY, outputPixel);
	}
};

// Integer RGB565 -> RGB888 bit replication for zero-float BC1/BC2/BC3 decoding.
static inline void wyDecodeBCColorPal(uint16 c0, uint16 c1, uint32 pal[4], bool bc1Alpha)
{
	const uint32 r5_0 = (c0 >> 11) & 0x1Fu;
	const uint32 g6_0 = (c0 >> 5) & 0x3Fu;
	const uint32 b5_0 = c0 & 0x1Fu;
	const uint32 r5_1 = (c1 >> 11) & 0x1Fu;
	const uint32 g6_1 = (c1 >> 5) & 0x3Fu;
	const uint32 b5_1 = c1 & 0x1Fu;
	const uint32 r0 = (r5_0 << 3) | (r5_0 >> 2);
	const uint32 g0 = (g6_0 << 2) | (g6_0 >> 4);
	const uint32 b0 = (b5_0 << 3) | (b5_0 >> 2);
	const uint32 r1 = (r5_1 << 3) | (r5_1 >> 2);
	const uint32 g1 = (g6_1 << 2) | (g6_1 >> 4);
	const uint32 b1 = (b5_1 << 3) | (b5_1 >> 2);
	const uint32 aMask = bc1Alpha ? 0xFF000000u : 0u;
	pal[0] = r0 | (g0 << 8) | (b0 << 16) | aMask;
	pal[1] = r1 | (g1 << 8) | (b1 << 16) | aMask;
	if (!bc1Alpha || c0 > c1)
	{
		// Exact /3 for [0..765]: (x * 21846) >> 16
		const uint32 r2 = ((2u * r0 + r1 + 1u) * 21846u) >> 16;
		const uint32 g2 = ((2u * g0 + g1 + 1u) * 21846u) >> 16;
		const uint32 b2 = ((2u * b0 + b1 + 1u) * 21846u) >> 16;
		const uint32 r3 = ((r0 + 2u * r1 + 1u) * 21846u) >> 16;
		const uint32 g3 = ((g0 + 2u * g1 + 1u) * 21846u) >> 16;
		const uint32 b3 = ((b0 + 2u * b1 + 1u) * 21846u) >> 16;
		pal[2] = r2 | (g2 << 8) | (b2 << 16) | aMask;
		pal[3] = r3 | (g3 << 8) | (b3 << 16) | aMask;
	}
	else
	{
		const uint32 r2 = (r0 + r1) >> 1;
		const uint32 g2 = (g0 + g1) >> 1;
		const uint32 b2 = (b0 + b1) >> 1;
		pal[2] = r2 | (g2 << 8) | (b2 << 16) | aMask;
		pal[3] = 0u;
	}
}

static inline void wyDecodeBCAlphaPalUnorm(uint8 a0, uint8 a1, uint8 a[8])
{
	a[0] = a0;
	a[1] = a1;
	if (a0 > a1)
	{
		a[2] = (uint8)((6u * a0 + 1u * a1 + 3u) / 7u);
		a[3] = (uint8)((5u * a0 + 2u * a1 + 3u) / 7u);
		a[4] = (uint8)((4u * a0 + 3u * a1 + 3u) / 7u);
		a[5] = (uint8)((3u * a0 + 4u * a1 + 3u) / 7u);
		a[6] = (uint8)((2u * a0 + 5u * a1 + 3u) / 7u);
		a[7] = (uint8)((1u * a0 + 6u * a1 + 3u) / 7u);
	}
	else
	{
		a[2] = (uint8)((4u * a0 + 1u * a1 + 2u) / 5u);
		a[3] = (uint8)((3u * a0 + 2u * a1 + 2u) / 5u);
		a[4] = (uint8)((2u * a0 + 3u * a1 + 2u) / 5u);
		a[5] = (uint8)((1u * a0 + 4u * a1 + 2u) / 5u);
		a[6] = 0u;
		a[7] = 255u;
	}
}

static inline void wyDecodeBCAlphaPalSnorm(sint8 r0Raw, sint8 r1Raw, uint8 out[8])
{
	const sint32 r0 = (r0Raw == -128) ? -127 : (sint32)r0Raw;
	const sint32 r1 = (r1Raw == -128) ? -127 : (sint32)r1Raw;
	auto divRound = [](sint32 num, sint32 den) -> sint8 {
		return (sint8)((num >= 0 ? (num + den / 2) : (num - den / 2)) / den);
	};
	out[0] = (uint8)(sint8)r0;
	out[1] = (uint8)(sint8)r1;
	if (r0 > r1)
	{
		out[2] = (uint8)divRound(6 * r0 + 1 * r1, 7);
		out[3] = (uint8)divRound(5 * r0 + 2 * r1, 7);
		out[4] = (uint8)divRound(4 * r0 + 3 * r1, 7);
		out[5] = (uint8)divRound(3 * r0 + 4 * r1, 7);
		out[6] = (uint8)divRound(2 * r0 + 5 * r1, 7);
		out[7] = (uint8)divRound(1 * r0 + 6 * r1, 7);
	}
	else
	{
		out[2] = (uint8)divRound(4 * r0 + 1 * r1, 5);
		out[3] = (uint8)divRound(3 * r0 + 2 * r1, 5);
		out[4] = (uint8)divRound(2 * r0 + 3 * r1, 5);
		out[5] = (uint8)divRound(1 * r0 + 4 * r1, 5);
		out[6] = (uint8)(sint8)-127;
		out[7] = (uint8)(sint8)127;
	}
}

#if defined(__aarch64__) && defined(__ARM_NEON)
static inline uint8x16_t wyDecodeBCAlpha16_NEON(uint64 bits, const uint8 pal[8])
{
	const uint32 lo = (uint32)bits;
	const uint32 hi = (uint32)(bits >> 24);
	const uint32 rArr[4] = { lo, lo >> 12, hi, hi >> 12 };
	const uint32x4_t rows = vld1q_u32(rArr);
	const uint32x4_t mask7 = vdupq_n_u32(7u);
	const uint32x4_t c0 = vandq_u32(rows, mask7);
	const uint32x4_t c1 = vandq_u32(vshrq_n_u32(rows, 3), mask7);
	const uint32x4_t c2 = vandq_u32(vshrq_n_u32(rows, 6), mask7);
	const uint32x4_t c3 = vandq_u32(vshrq_n_u32(rows, 9), mask7);
	uint32x4_t idx4x4 = vorrq_u32(c0, vshlq_n_u32(c1, 8));
	idx4x4 = vorrq_u32(idx4x4, vshlq_n_u32(c2, 16));
	idx4x4 = vorrq_u32(idx4x4, vshlq_n_u32(c3, 24));
	const uint8x16_t pal16 = vcombine_u8(vld1_u8(pal), vdup_n_u8(0));
	return vqtbl1q_u8(pal16, vreinterpretq_u8_u32(idx4x4));
}

static inline uint32x4_t wyDecodeBCColorRow_NEON(uint32 rowBits, uint8x16_t palBytes)
{
	static const uint32 kByteOffArr[4] = { 0x03020100u, 0x03020100u, 0x03020100u, 0x03020100u };
	static const sint32 kColShiftArr[4] = { 0, -2, -4, -6 };
	const uint32x4_t kByteOff = vld1q_u32(kByteOffArr);
	const int32x4_t kColShift = vld1q_s32(kColShiftArr);
	const uint32x4_t idx = vandq_u32(vshlq_u32(vdupq_n_u32(rowBits), kColShift), vdupq_n_u32(3u));
	const uint8x16_t tblIdx = vreinterpretq_u8_u32(vmlaq_n_u32(kByteOff, idx, 0x04040404u));
	return vreinterpretq_u32_u8(vqtbl1q_u8(palBytes, tblIdx));
}
#endif

#if defined(__ANDROID__)
struct WyBcParPool
{
	static constexpr int kMaxWorkers = 3;
	static int ActiveWorkers()
	{
		static const int s_w = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.bcparw", p) > 0 && p[0] >= '1' && p[0] <= '3')
				return p[0] - '0';
			return kMaxWorkers;
		}();
		return s_w;
	}
	std::mutex mtx;
	std::condition_variable cvStart;
	std::condition_variable cvDone;
	std::thread workers[kMaxWorkers];
	std::atomic<bool> stop{ false };
	std::atomic<uint64> jobGen{ 0 };
	std::atomic<int> workersDone{ 0 };
	std::atomic<int> sleepingWorkers{ 0 };
	std::atomic<bool> callerSleeping{ false };
	std::atomic<const std::function<void()>*> currentTaskPtr{ nullptr };
	int activeWorkers{ kMaxWorkers };
	static constexpr int kSpinIters = 20000;

	static bool IsEnabled()
	{
		static const bool s_on = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.bcpar", p) > 0 && p[0] == '0')
				return false;
			return true;
		}();
		return s_on;
	}

	static bool PinLittle()
	{
		static const bool s_pin = []() {
			char p[PROP_VALUE_MAX] = { 0 };
			if (__system_property_get("debug.andwellu.bcparpin", p) > 0 && p[0] == '0')
				return false;
			return true;
		}();
		return s_pin;
	}

	WyBcParPool()
	{
		activeWorkers = ActiveWorkers();
		const bool l_pin = PinLittle();
		__android_log_print(ANDROID_LOG_INFO, "AndWellU",
			"bcpar enabled=1 workers=%d minBlks=16384 minBlkH=64 pinLittle=%d spin=%d",
			activeWorkers, l_pin ? 1 : 0, kSpinIters);
		cemuLog_log(LogType::Force,
			"AndWellU: bcpar enabled=1 workers={} minBlks=16384 minBlkH=64 pinLittle={} spin={}",
			activeWorkers, l_pin ? 1 : 0, kSpinIters);
		for (int i = 0; i < activeWorkers; ++i)
		{
			workers[i] = std::thread([this, l_pin]() {
				if (l_pin)
					WyHostAffinity::PinCurrentThreadToLittleCores();
				uint64 myGen = 0;
				while (true)
				{
					bool gotJob = false;
					for (int s = 0; s < kSpinIters; ++s)
					{
						if (stop.load(std::memory_order_relaxed))
							return;
						if (jobGen.load(std::memory_order_acquire) != myGen)
						{
							gotJob = true;
							break;
						}
#if defined(__aarch64__)
						__asm__ __volatile__("yield" ::: "memory");
#endif
					}
					if (!gotJob)
					{
						sleepingWorkers.fetch_add(1, std::memory_order_seq_cst);
						std::unique_lock<std::mutex> lk(mtx);
						cvStart.wait(lk, [&]() { return stop.load(std::memory_order_relaxed) || jobGen.load(std::memory_order_acquire) != myGen; });
						sleepingWorkers.fetch_sub(1, std::memory_order_relaxed);
						if (stop.load(std::memory_order_relaxed))
							return;
					}
					myGen = jobGen.load(std::memory_order_acquire);
					const auto* taskPtr = currentTaskPtr.load(std::memory_order_acquire);
					if (taskPtr && *taskPtr)
						(*taskPtr)();
					if (workersDone.fetch_add(1, std::memory_order_acq_rel) + 1 == activeWorkers)
					{
						if (callerSleeping.load(std::memory_order_seq_cst))
						{
							std::lock_guard<std::mutex> lk(mtx);
							cvDone.notify_one();
						}
					}
				}
			});
		}
	}

	~WyBcParPool()
	{
		{
			std::lock_guard<std::mutex> lk(mtx);
			stop.store(true, std::memory_order_relaxed);
		}
		cvStart.notify_all();
		for (int i = 0; i < activeWorkers; ++i)
			if (workers[i].joinable())
				workers[i].join();
	}

	void Run(const std::function<void()>& task)
	{
		workersDone.store(0, std::memory_order_relaxed);
		callerSleeping.store(false, std::memory_order_relaxed);
		currentTaskPtr.store(&task, std::memory_order_release);
		jobGen.fetch_add(1, std::memory_order_seq_cst);
		if (sleepingWorkers.load(std::memory_order_seq_cst) > 0)
		{
			std::lock_guard<std::mutex> lk(mtx);
			cvStart.notify_all();
		}
		task();
		bool allDone = false;
		for (int s = 0; s < kSpinIters; ++s)
		{
			if (workersDone.load(std::memory_order_acquire) == activeWorkers)
			{
				allDone = true;
				break;
			}
#if defined(__aarch64__)
			__asm__ __volatile__("yield" ::: "memory");
#endif
		}
		if (!allDone)
		{
			callerSleeping.store(true, std::memory_order_seq_cst);
			if (workersDone.load(std::memory_order_acquire) != activeWorkers)
			{
				std::unique_lock<std::mutex> lk(mtx);
				cvDone.wait(lk, [&]() { return workersDone.load(std::memory_order_acquire) == activeWorkers; });
			}
			callerSleeping.store(false, std::memory_order_relaxed);
		}
		currentTaskPtr.store(nullptr, std::memory_order_release);
	}
};

inline WyBcParPool& GetWyBcParPool()
{
	static WyBcParPool s_pool;
	return s_pool;
}
#endif

template<uint32 BlockBytes, typename BlockFn, bool UseParPool = true>
static inline void wyForEachBCBlock(LatteTextureLoaderCtx* tl, BlockFn&& fn)
{
	const sint32 w = tl->width;
	const sint32 h = tl->height;
	const sint32 blkW = (w + 3) >> 2;
	const sint32 blkH = (h + 3) >> 2;
	if (!tl->wyDiagTrackReads &&
		tl->tileMode == Latte::E_HWTILEMODE::TM_2D_TILED_THIN1 &&
		tl->computeAddrInfo.numSamples == 1 &&
		tl->stepX == 4 && tl->stepY == 4 &&
		tl->bpp == BlockBytes * 8u &&
		((w & 3) == 0) && ((h & 3) == 0))
	{
		const uint16* tableBase = tl->computeAddrInfo.microTilePixelIndexTable + ((tl->computeAddrInfo.slice & 7) << 6);
		if (tableBase[0] == 0)
		{
			uint32 elemOffTbl[64];
			for (uint32 i = 0; i < 64; ++i)
			{
				const uint32 raw = (uint32)tableBase[i] * BlockBytes;
				elemOffTbl[i] = (raw & 0xFFu) | ((raw & ~0xFFu) << 3);
			}
			auto processTileRow = [tl, blkW, blkH, &elemOffTbl, &fn](sint32 yt) {
				const sint32 ryEnd = (std::min)(8, blkH - yt);
				for (sint32 xt = 0; xt < blkW; xt += 8)
				{
					const sint32 rxEnd = (std::min)(8, blkW - xt);
					const uint8* tileBase = tl->inputData + LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached_tm04_sample1(xt, yt, &tl->computeAddrInfo);
					for (sint32 ry = 0; ry < ryEnd; ++ry)
					{
						const sint32 y = (yt + ry) << 2;
						const uint32* rowOff = elemOffTbl + (ry << 3);
						for (sint32 rx = 0; rx < rxEnd; ++rx)
						{
							const sint32 x = (xt + rx) << 2;
							fn(tileBase + rowOff[rx], x, y, 4, 4);
						}
					}
				}
			};
#if defined(__ANDROID__)
			if constexpr (UseParPool)
			{
				if (WyBcParPool::IsEnabled() && (sint64)blkW * (sint64)blkH >= 16384 && blkH >= 64)
				{
					std::atomic<sint32> nextYt{ 0 };
					GetWyBcParPool().Run([&]() {
						while (true)
						{
							const sint32 yt = nextYt.fetch_add(8, std::memory_order_relaxed);
							if (yt >= blkH)
								break;
							processTileRow(yt);
						}
					});
					return;
				}
			}
#endif
			for (sint32 yt = 0; yt < blkH; yt += 8)
				processTileRow(yt);
			return;
		}
	}
	for (sint32 y = 0; y < h; y += tl->stepY)
	{
		const sint32 blockSizeY = (std::min)(4, h - y);
		for (sint32 x = 0; x < w; x += tl->stepX)
		{
			const uint8* blockData = LatteTextureLoader_GetInput(tl, x, y);
			const sint32 blockSizeX = (std::min)(4, w - x);
			fn(blockData, x, y, blockSizeX, blockSizeY);
		}
	}
}

template <uint32 BlockBytes>
static inline void wyDetileBCBlocksToLinear(LatteTextureLoaderCtx* tl, uint8* dstLinear, uint32 blkW)
{
	auto l_copyFn = [dstLinear, blkW](const uint8* blockData, sint32 x, sint32 y, sint32 /*blockSizeX*/, sint32 /*blockSizeY*/) {
		const uint32 bx = (uint32)x >> 2;
		const uint32 by = (uint32)y >> 2;
		uint8* dst = dstLinear + ((size_t)by * blkW + bx) * BlockBytes;
		memcpy(dst, blockData, BlockBytes);
	};
	// Lightweight 8/16B block copy runs faster single-threaded on the BIG/PRIME core
	// than waking LITTLE WyBcParPool workers (eliminates off-CPU waits & cuts det= 25%).
	wyForEachBCBlock<BlockBytes, decltype(l_copyFn), false>(tl, std::move(l_copyFn));
}

class TextureDecoder_BC1_To_R8G8B8A8 : public TextureDecoder, public SingletonClass<TextureDecoder_BC1_To_R8G8B8A8>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 8; }
	const char* getDiagnosticName() const override { return "BC1_To_RGBA8"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		const sint32 w = textureLoader->width;
		uint32* dstBase = (uint32*)outputData;
		wyForEachBCBlock<8>(textureLoader, [dstBase, w](const uint8* blockData, sint32 x, sint32 y, sint32 blockSizeX, sint32 blockSizeY) {
			uint16 c0, c1;
			uint32 indices;
			memcpy(&c0, blockData + 0, 2);
			memcpy(&c1, blockData + 2, 2);
			memcpy(&indices, blockData + 4, 4);
			uint32 pal[4];
			wyDecodeBCColorPal(c0, c1, pal, true);
			if (blockSizeX == 4 && blockSizeY == 4 && ((w & 1) == 0))
			{
				uint32* dstRow = dstBase + y * w + x;
#if defined(__aarch64__) && defined(__ARM_NEON)
				const uint8x16_t palBytes = vld1q_u8((const uint8*)pal);
				vst1q_u32(dstRow + 0 * w, wyDecodeBCColorRow_NEON(indices, palBytes));
				vst1q_u32(dstRow + 1 * w, wyDecodeBCColorRow_NEON(indices >> 8, palBytes));
				vst1q_u32(dstRow + 2 * w, wyDecodeBCColorRow_NEON(indices >> 16, palBytes));
				vst1q_u32(dstRow + 3 * w, wyDecodeBCColorRow_NEON(indices >> 24, palBytes));
#else
				for (sint32 py = 0; py < 4; py++)
				{
					const uint64 pair0 = (uint64)pal[(indices >> 0) & 3] | ((uint64)pal[(indices >> 2) & 3] << 32);
					const uint64 pair1 = (uint64)pal[(indices >> 4) & 3] | ((uint64)pal[(indices >> 6) & 3] << 32);
					memcpy(dstRow + 0, &pair0, sizeof(pair0));
					memcpy(dstRow + 2, &pair1, sizeof(pair1));
					indices >>= 8;
					dstRow += w;
				}
#endif
			}
			else
			{
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					uint32* dst = dstBase + (y + py) * w + x;
					uint32 rowBits = (indices >> (py * 8)) & 0xFFu;
					for (sint32 px = 0; px < blockSizeX; px++)
						dst[px] = pal[(rowBits >> (px * 2)) & 3];
				}
			}
		});
	}
	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		return;
	}
};

class TextureDecoder_BC2_To_R8G8B8A8 : public TextureDecoder, public SingletonClass<TextureDecoder_BC2_To_R8G8B8A8>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 16; }
	const char* getDiagnosticName() const override { return "BC2_To_RGBA8"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		const sint32 w = textureLoader->width;
		uint32* dstBase = (uint32*)outputData;
		wyForEachBCBlock<16>(textureLoader, [dstBase, w](const uint8* blockData, sint32 x, sint32 y, sint32 blockSizeX, sint32 blockSizeY) {
			uint64 alphaBits;
			uint16 c0, c1;
			uint32 indices;
			memcpy(&alphaBits, blockData + 0, 8);
			memcpy(&c0, blockData + 8, 2);
			memcpy(&c1, blockData + 10, 2);
			memcpy(&indices, blockData + 12, 4);
			uint32 pal[4];
			wyDecodeBCColorPal(c0, c1, pal, false);
			if (blockSizeX == 4 && blockSizeY == 4)
			{
				uint32* dst = dstBase + y * w + x;
				for (sint32 py = 0; py < 4; py++)
				{
					dst[0] = pal[(indices >> 0) & 3] | (((uint32)(alphaBits & 0xFu) * 17u) << 24);
					dst[1] = pal[(indices >> 2) & 3] | (((uint32)((alphaBits >> 4) & 0xFu) * 17u) << 24);
					dst[2] = pal[(indices >> 4) & 3] | (((uint32)((alphaBits >> 8) & 0xFu) * 17u) << 24);
					dst[3] = pal[(indices >> 6) & 3] | (((uint32)((alphaBits >> 12) & 0xFu) * 17u) << 24);
					indices >>= 8;
					alphaBits >>= 16;
					dst += w;
				}
			}
			else
			{
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					uint32* dst = dstBase + (y + py) * w + x;
					const uint32 rowC = (indices >> (py * 8)) & 0xFFu;
					const uint32 rowA = (uint32)((alphaBits >> (py * 16)) & 0xFFFFu);
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						const uint32 a = ((rowA >> (px * 4)) & 0xFu) * 17u;
						dst[px] = pal[(rowC >> (px * 2)) & 3] | (a << 24);
					}
				}
			}
		});
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		return;
	}
};

class TextureDecoder_BC2 : public TextureDecoder, public SingletonClass<TextureDecoder_BC2>
{
public:
	const char* getDiagnosticName() const override { return "BC2"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 4;
	}

	sint32 getTexelCountX(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->width + 3) / 4;
	}

	sint32 getTexelCountY(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->height + 3) / 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 2, false, true>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rgbaBlock[4 * 4 * 4];
		decodeBC2Block_UNORM(blockData, rgbaBlock);
		float red = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 0];
		float green = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 1];
		float blue = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 2];
		float alpha = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 3];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = (uint8)(green * 255.0f);
		*(outputPixel + 2) = (uint8)(blue * 255.0f);
		*(outputPixel + 3) = (uint8)(alpha * 255.0f);
	}
};

class TextureDecoder_BC2_UNORM_uncompress : public TextureDecoder, public SingletonClass<TextureDecoder_BC2_UNORM_uncompress>
{
public:
	const char* getDiagnosticName() const override { return "BC2_uncompress"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 blockSizeX = (std::min)(4, textureLoader->width - x);
				sint32 blockSizeY = (std::min)(4, textureLoader->height - y);
				// decode 4x4 pixels at once
				float rgbaBlock[4 * 4 * 4];
				decodeBC2Block_UNORM(blockData, rgbaBlock);
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					sint32 yc = y + py;
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						sint32 pixelOffset = (x + px + yc * textureLoader->width) * 16; // write to target buffer
						float red = rgbaBlock[(px + py * 4) * 4 + 0];
						float green = rgbaBlock[(px + py * 4) * 4 + 1];
						float blue = rgbaBlock[(px + py * 4) * 4 + 2];
						float alpha = rgbaBlock[(px + py * 4) * 4 + 3];
						*(float*)(outputData + pixelOffset + 0) = red;
						*(float*)(outputData + pixelOffset + 4) = green;
						*(float*)(outputData + pixelOffset + 8) = blue;
						*(float*)(outputData + pixelOffset + 12) = alpha;
					}
				}
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rgbaBlock[4 * 4 * 4];
		decodeBC2Block_UNORM(blockData, rgbaBlock);
		float red = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 0];
		float green = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 1];
		float blue = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 2];
		float alpha = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 3];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = (uint8)(green * 255.0f);
		*(outputPixel + 2) = (uint8)(blue * 255.0f);
		*(outputPixel + 3) = (uint8)(alpha * 255.0f);
	}
};

class TextureDecoder_BC2_SRGB_uncompress : public TextureDecoder, public SingletonClass<TextureDecoder_BC2_SRGB_uncompress>
{
public:
	const char* getDiagnosticName() const override { return "BC2_sRGB_uncompress"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		// todo - apply srgb conversion
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 blockSizeX = (std::min)(4, textureLoader->width - x);
				sint32 blockSizeY = (std::min)(4, textureLoader->height - y);
				// decode 4x4 pixels at once
				float rgbaBlock[4 * 4 * 4];
				decodeBC2Block_UNORM(blockData, rgbaBlock);
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					sint32 yc = y + py;
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						sint32 pixelOffset = (x + px + yc * textureLoader->width) * 16; // write to target buffer
						float red = rgbaBlock[(px + py * 4) * 4 + 0];
						float green = rgbaBlock[(px + py * 4) * 4 + 1];
						float blue = rgbaBlock[(px + py * 4) * 4 + 2];
						float alpha = rgbaBlock[(px + py * 4) * 4 + 3];
						*(float*)(outputData + pixelOffset + 0) = red;
						*(float*)(outputData + pixelOffset + 4) = green;
						*(float*)(outputData + pixelOffset + 8) = blue;
						*(float*)(outputData + pixelOffset + 12) = alpha;
					}
				}
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		// todo - apply srgb conversion
		float rgbaBlock[4 * 4 * 4];
		decodeBC2Block_UNORM(blockData, rgbaBlock);
		float red = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 0];
		float green = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 1];
		float blue = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 2];
		float alpha = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 3];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = (uint8)(green * 255.0f);
		*(outputPixel + 2) = (uint8)(blue * 255.0f);
		*(outputPixel + 3) = (uint8)(alpha * 255.0f);
	}
};

class TextureDecoder_BC3_uncompress_generic : public TextureDecoder
{
public:
	const char* getDiagnosticName() const override { return "BC3_uncompress"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 blockSizeX = (std::min)(4, textureLoader->width - x);
				sint32 blockSizeY = (std::min)(4, textureLoader->height - y);
				// decode 4x4 pixels at once
				float rgbaBlock[4 * 4 * 4];
				decodeBC3Block_UNORM(blockData, rgbaBlock);
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					sint32 yc = y + py;
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						sint32 pixelOffset = (x + px + yc * textureLoader->width) * 16; // write to target buffer
						float red = rgbaBlock[(px + py * 4) * 4 + 0];
						float green = rgbaBlock[(px + py * 4) * 4 + 1];
						float blue = rgbaBlock[(px + py * 4) * 4 + 2];
						float alpha = rgbaBlock[(px + py * 4) * 4 + 3];
						*(float*)(outputData + pixelOffset + 0) = red;
						*(float*)(outputData + pixelOffset + 4) = green;
						*(float*)(outputData + pixelOffset + 8) = blue;
						*(float*)(outputData + pixelOffset + 12) = alpha;
					}
				}
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rgbaBlock[4 * 4 * 4];
		decodeBC3Block_UNORM(blockData, rgbaBlock);
		float red = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 0];
		float green = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 1];
		float blue = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 2];
		float alpha = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 3];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = (uint8)(green * 255.0f);
		*(outputPixel + 2) = (uint8)(blue * 255.0f);
		*(outputPixel + 3) = (uint8)(alpha * 255.0f);
	}
};

class TextureDecoder_BC3_To_R8G8B8A8 : public TextureDecoder, public SingletonClass<TextureDecoder_BC3_To_R8G8B8A8>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 16; }
	const char* getDiagnosticName() const override { return "BC3_To_RGBA8"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		const sint32 w = textureLoader->width;
		uint32* dstBase = (uint32*)outputData;
		wyForEachBCBlock<16>(textureLoader, [dstBase, w](const uint8* blockData, sint32 x, sint32 y, sint32 blockSizeX, sint32 blockSizeY) {
			uint8 aPal[8];
			wyDecodeBCAlphaPalUnorm(blockData[0], blockData[1], aPal);
			uint64 aBits = 0;
			memcpy(&aBits, blockData + 2, 6);
			uint16 c0, c1;
			uint32 indices;
			memcpy(&c0, blockData + 8, 2);
			memcpy(&c1, blockData + 10, 2);
			memcpy(&indices, blockData + 12, 4);
			uint32 pal[4];
			wyDecodeBCColorPal(c0, c1, pal, false);
			if (blockSizeX == 4 && blockSizeY == 4 && ((w & 1) == 0))
			{
				uint32* dstRow = dstBase + y * w + x;
#if defined(__aarch64__) && defined(__ARM_NEON)
				const uint8x16_t palBytes = vld1q_u8((const uint8*)pal);
				const uint8x16_t a16 = wyDecodeBCAlpha16_NEON(aBits, aPal);
				const uint16x8_t aLo16 = vmovl_u8(vget_low_u8(a16));
				const uint16x8_t aHi16 = vmovl_u8(vget_high_u8(a16));
				const uint32x4_t aR0 = vshlq_n_u32(vmovl_u16(vget_low_u16(aLo16)), 24);
				const uint32x4_t aR1 = vshlq_n_u32(vmovl_u16(vget_high_u16(aLo16)), 24);
				const uint32x4_t aR2 = vshlq_n_u32(vmovl_u16(vget_low_u16(aHi16)), 24);
				const uint32x4_t aR3 = vshlq_n_u32(vmovl_u16(vget_high_u16(aHi16)), 24);
				vst1q_u32(dstRow + 0 * w, vorrq_u32(wyDecodeBCColorRow_NEON(indices, palBytes), aR0));
				vst1q_u32(dstRow + 1 * w, vorrq_u32(wyDecodeBCColorRow_NEON(indices >> 8, palBytes), aR1));
				vst1q_u32(dstRow + 2 * w, vorrq_u32(wyDecodeBCColorRow_NEON(indices >> 16, palBytes), aR2));
				vst1q_u32(dstRow + 3 * w, vorrq_u32(wyDecodeBCColorRow_NEON(indices >> 24, palBytes), aR3));
#else
				for (sint32 py = 0; py < 4; py++)
				{
					const uint32 p0 = pal[(indices >> 0) & 3] | ((uint32)aPal[(aBits >> 0) & 7] << 24);
					const uint32 p1 = pal[(indices >> 2) & 3] | ((uint32)aPal[(aBits >> 3) & 7] << 24);
					const uint32 p2 = pal[(indices >> 4) & 3] | ((uint32)aPal[(aBits >> 6) & 7] << 24);
					const uint32 p3 = pal[(indices >> 6) & 3] | ((uint32)aPal[(aBits >> 9) & 7] << 24);
					const uint64 pair0 = (uint64)p0 | ((uint64)p1 << 32);
					const uint64 pair1 = (uint64)p2 | ((uint64)p3 << 32);
					memcpy(dstRow + 0, &pair0, sizeof(pair0));
					memcpy(dstRow + 2, &pair1, sizeof(pair1));
					indices >>= 8;
					aBits >>= 12;
					dstRow += w;
				}
#endif
			}
			else
			{
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					uint32* dst = dstBase + (y + py) * w + x;
					const uint32 rowC = (indices >> (py * 8)) & 0xFFu;
					const uint32 rowA = (uint32)((aBits >> (py * 12)) & 0xFFFu);
					for (sint32 px = 0; px < blockSizeX; px++)
						dst[px] = pal[(rowC >> (px * 2)) & 3] | ((uint32)aPal[(rowA >> (px * 3)) & 7] << 24);
				}
			}
		});
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		return;
	}
};

class TextureDecoder_BC3_UNORM_uncompress : public TextureDecoder_BC3_uncompress_generic, public SingletonClass<TextureDecoder_BC3_UNORM_uncompress>
{
	// reuse TextureDecoder_BC3_uncompress_generic
};

class TextureDecoder_BC3_SRGB_uncompress : public TextureDecoder_BC3_uncompress_generic, public SingletonClass<TextureDecoder_BC3_SRGB_uncompress>
{
	// reuse TextureDecoder_BC3_uncompress_generic
};

class TextureDecoder_BC3 : public TextureDecoder, public SingletonClass<TextureDecoder_BC3>
{
public:
	const char* getDiagnosticName() const override { return "BC3"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 16;
	}

	sint32 getTexelCountX(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->width + 3) / 4;
	}

	sint32 getTexelCountY(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->height + 3) / 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 2, false, true>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rgbaBlock[4 * 4 * 4];
		decodeBC3Block_UNORM(blockData, rgbaBlock);
		float red = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 0];
		float green = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 1];
		float blue = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 2];
		float alpha = rgbaBlock[(blockOffsetX + blockOffsetY * 4) * 4 + 3];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = (uint8)(green * 255.0f);
		*(outputPixel + 2) = (uint8)(blue * 255.0f);
		*(outputPixel + 3) = (uint8)(alpha * 255.0f);
	}
};

class TextureDecoder_BC4_UNORM_uncompress : public TextureDecoder, public SingletonClass<TextureDecoder_BC4_UNORM_uncompress>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 8; }
	const char* getDiagnosticName() const override { return "BC4_uncompress"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 blockSizeX = (std::min)(4, textureLoader->width - x);
				sint32 blockSizeY = (std::min)(4, textureLoader->height - y);
				// decode 4x4 pixels at once
				float rBlock[4 * 4 * 1];
				decodeBC4Block_UNORM(blockData, rBlock);

				for (sint32 py = 0; py < blockSizeY; py++)
				{
					sint32 yc = y + py;
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						sint32 pixelOffset = (x + px + yc * textureLoader->width) * 8; // write to target buffer
						float red = rBlock[(px + py * 4) * 1 + 0];
						*(float*)(outputData + pixelOffset + 0) = red;
						*(float*)(outputData + pixelOffset + 4) = 0.0f;
					}
				}
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rBlock[4 * 4 * 1];
		decodeBC4Block_UNORM(blockData, rBlock);
		float red = rBlock[(blockOffsetX + blockOffsetY * 4) * 1 + 0];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};


class TextureDecoder_BC4_To_R8 : public TextureDecoder, public SingletonClass<TextureDecoder_BC4_To_R8>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 8; }
	const char* getDiagnosticName() const override { return "BC4_To_R8"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		const sint32 w = textureLoader->width;
		wyForEachBCBlock<8>(textureLoader, [outputData, w](const uint8* blockData, sint32 x, sint32 y, sint32 blockSizeX, sint32 blockSizeY) {
			uint8 rPal[8];
			wyDecodeBCAlphaPalUnorm(blockData[0], blockData[1], rPal);
			uint64 rBits = 0;
			memcpy(&rBits, blockData + 2, 6);
#if defined(__aarch64__) && defined(__ARM_NEON)
			if (blockSizeX == 4 && blockSizeY == 4)
			{
				const uint32x4_t r32 = vreinterpretq_u32_u8(wyDecodeBCAlpha16_NEON(rBits, rPal));
				vst1q_lane_u32((uint32*)(outputData + (y + 0) * w + x), r32, 0);
				vst1q_lane_u32((uint32*)(outputData + (y + 1) * w + x), r32, 1);
				vst1q_lane_u32((uint32*)(outputData + (y + 2) * w + x), r32, 2);
				vst1q_lane_u32((uint32*)(outputData + (y + 3) * w + x), r32, 3);
				return;
			}
#endif
			for (sint32 py = 0; py < blockSizeY; py++)
			{
				uint8* dst = outputData + (y + py) * w + x;
				const uint32 rowR = (uint32)((rBits >> (py * 12)) & 0xFFFu);
				for (sint32 px = 0; px < blockSizeX; px++)
					dst[px] = rPal[(rowR >> (px * 3)) & 7];
			}
		});
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rBlock[4 * 4 * 1];
		decodeBC4Block_UNORM(blockData, rBlock);
		float red = rBlock[(blockOffsetX + blockOffsetY * 4) * 1 + 0];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

static inline uint8 wyQuantizeSnorm8(float value)
{
	float q = value * 127.0f;
	sint32 qi = (sint32)(q >= 0.0f ? q + 0.5f : q - 0.5f);
	if (qi > 127)
		qi = 127;
	if (qi < -127)
		qi = -127;
	return (uint8)(sint8)qi;
}

class TextureDecoder_BC4_SNORM_To_R8 : public TextureDecoder, public SingletonClass<TextureDecoder_BC4_SNORM_To_R8>
{
public:
	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 1;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		const sint32 w = textureLoader->width;
		wyForEachBCBlock<8>(textureLoader, [outputData, w](const uint8* blockData, sint32 x, sint32 y, sint32 blockSizeX, sint32 blockSizeY) {
			uint8 rPal[8];
			wyDecodeBCAlphaPalSnorm((sint8)blockData[0], (sint8)blockData[1], rPal);
			uint64 rBits = 0;
			memcpy(&rBits, blockData + 2, 6);
#if defined(__aarch64__) && defined(__ARM_NEON)
			if (blockSizeX == 4 && blockSizeY == 4)
			{
				const uint32x4_t r32 = vreinterpretq_u32_u8(wyDecodeBCAlpha16_NEON(rBits, rPal));
				vst1q_lane_u32((uint32*)(outputData + (y + 0) * w + x), r32, 0);
				vst1q_lane_u32((uint32*)(outputData + (y + 1) * w + x), r32, 1);
				vst1q_lane_u32((uint32*)(outputData + (y + 2) * w + x), r32, 2);
				vst1q_lane_u32((uint32*)(outputData + (y + 3) * w + x), r32, 3);
				return;
			}
#endif
			for (sint32 py = 0; py < blockSizeY; py++)
			{
				uint8* dst = outputData + (y + py) * w + x;
				const uint32 rowR = (uint32)((rBits >> (py * 12)) & 0xFFFu);
				for (sint32 px = 0; px < blockSizeX; px++)
					dst[px] = rPal[(rowR >> (px * 3)) & 7];
			}
		});
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rBlock[4 * 4 * 1];
		decodeBC4Block_SNORM(blockData, rBlock);
		float red = rBlock[(blockOffsetX + blockOffsetY * 4) * 1 + 0];
		*(outputPixel + 0) = (uint8)((0.5f + red * 0.5f) * 255.0f);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_BC4 : public TextureDecoder, public SingletonClass<TextureDecoder_BC4>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 8; }
	const char* getDiagnosticName() const override { return "BC4"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 8;
	}

	sint32 getTexelCountX(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->width + 3) / 4;
	}

	sint32 getTexelCountY(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->height + 3) / 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 1, false, true>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rBlock[4 * 4 * 1];
		decodeBC4Block_UNORM(blockData, rBlock);
		float red = rBlock[(blockOffsetX + blockOffsetY * 4) * 1 + 0];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = 0;
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};
template<decodingFn fn, bool isSnorm = false>
class TextureDecoder_BC5_To_R8G8 : public TextureDecoder, public SingletonClass<TextureDecoder_BC5_To_R8G8<fn, isSnorm>>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 16; }
	const char* getDiagnosticName() const override { return isSnorm ? "BC5_SNORM_To_RG8" : "BC5_UNORM_To_RG8"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		const sint32 w = textureLoader->width;
		uint16* dstBase = (uint16*)outputData;
		wyForEachBCBlock<16>(textureLoader, [dstBase, w](const uint8* blockData, sint32 x, sint32 y, sint32 blockSizeX, sint32 blockSizeY) {
			uint8 rPal[8], gPal[8];
			if constexpr (isSnorm)
			{
				wyDecodeBCAlphaPalSnorm((sint8)blockData[0], (sint8)blockData[1], rPal);
				wyDecodeBCAlphaPalSnorm((sint8)blockData[8], (sint8)blockData[9], gPal);
			}
			else
			{
				wyDecodeBCAlphaPalUnorm(blockData[0], blockData[1], rPal);
				wyDecodeBCAlphaPalUnorm(blockData[8], blockData[9], gPal);
			}
			uint64 rBits = 0, gBits = 0;
			memcpy(&rBits, blockData + 2, 6);
			memcpy(&gBits, blockData + 10, 6);
			if (blockSizeX == 4 && blockSizeY == 4)
			{
				uint16* dst = dstBase + y * w + x;
#if defined(__aarch64__) && defined(__ARM_NEON)
				const uint8x16_t r16 = wyDecodeBCAlpha16_NEON(rBits, rPal);
				const uint8x16_t g16 = wyDecodeBCAlpha16_NEON(gBits, gPal);
				const uint64x2_t rgLo = vreinterpretq_u64_u8(vzip1q_u8(r16, g16));
				const uint64x2_t rgHi = vreinterpretq_u64_u8(vzip2q_u8(r16, g16));
				vst1q_lane_u64((uint64*)(dst + 0 * w), rgLo, 0);
				vst1q_lane_u64((uint64*)(dst + 1 * w), rgLo, 1);
				vst1q_lane_u64((uint64*)(dst + 2 * w), rgHi, 0);
				vst1q_lane_u64((uint64*)(dst + 3 * w), rgHi, 1);
#else
				for (sint32 py = 0; py < 4; py++)
				{
					dst[0] = (uint16)rPal[(rBits >> 0) & 7] | ((uint16)gPal[(gBits >> 0) & 7] << 8);
					dst[1] = (uint16)rPal[(rBits >> 3) & 7] | ((uint16)gPal[(gBits >> 3) & 7] << 8);
					dst[2] = (uint16)rPal[(rBits >> 6) & 7] | ((uint16)gPal[(gBits >> 6) & 7] << 8);
					dst[3] = (uint16)rPal[(rBits >> 9) & 7] | ((uint16)gPal[(gBits >> 9) & 7] << 8);
					rBits >>= 12;
					gBits >>= 12;
					dst += w;
				}
#endif
			}
			else
			{
				for (sint32 py = 0; py < blockSizeY; py++)
				{
					uint16* dst = dstBase + (y + py) * w + x;
					const uint32 rowR = (uint32)((rBits >> (py * 12)) & 0xFFFu);
					const uint32 rowG = (uint32)((gBits >> (py * 12)) & 0xFFFu);
					for (sint32 px = 0; px < blockSizeX; px++)
						dst[px] = (uint16)rPal[(rowR >> (px * 3)) & 7] | ((uint16)gPal[(rowG >> (px * 3)) & 7] << 8);
				}
			}
		});
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rgBlock[4 * 4 * 2];
		fn(blockData, rgBlock);
		float red = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 0];
		float green = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 1];
		if constexpr (isSnorm)
		{
			*(outputPixel + 0) = (uint8)((0.5f + red * 0.5f) * 255.0f);
			*(outputPixel + 1) = (uint8)((0.5f + green * 0.5f) * 255.0f);
		}
		else
		{
			*(outputPixel + 0) = (uint8)(red * 255.0f);
			*(outputPixel + 1) = (uint8)(green * 255.0f);
		}
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_BC5_UNORM_uncompress : public TextureDecoder, public SingletonClass<TextureDecoder_BC5_UNORM_uncompress>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 16; }
	const char* getDiagnosticName() const override { return "BC5_UNORM_uncompress"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 blockSizeX = (std::min)(4, textureLoader->width - x);
				sint32 blockSizeY = (std::min)(4, textureLoader->height - y);
				// decode 4x4 pixels at once
				float rgBlock[4 * 4 * 2];
				decodeBC5Block_UNORM(blockData, rgBlock);

				for (sint32 py = 0; py < blockSizeY; py++)
				{
					sint32 yc = y + py;
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						sint32 pixelOffset = (x + px + yc * textureLoader->width) * 8; // write to target buffer
						float red = rgBlock[(px + py * 4) * 2 + 0];
						float green = rgBlock[(px + py * 4) * 2 + 1];
						*(float*)(outputData + pixelOffset + 0) = red;
						*(float*)(outputData + pixelOffset + 4) = green;
					}
				}
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rgBlock[4 * 4 * 2];
		decodeBC5Block_UNORM(blockData, rgBlock);
		float red = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 0];
		float green = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 1];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = (uint8)(green * 255.0f);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_BC5_SNORM_uncompress : public TextureDecoder, public SingletonClass<TextureDecoder_BC5_SNORM_uncompress>
{
public:
	sint32 getSourceReadBytes(LatteTextureLoaderCtx* textureLoader) override { return 16; }
	const char* getDiagnosticName() const override { return "BC5_SNORM_uncompress"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 2 * 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		for (sint32 y = 0; y < textureLoader->height; y += textureLoader->stepY)
		{
			for (sint32 x = 0; x < textureLoader->width; x += textureLoader->stepX)
			{
				uint8* blockData = LatteTextureLoader_GetInput(textureLoader, x, y);
				sint32 blockSizeX = (std::min)(4, textureLoader->width - x);
				sint32 blockSizeY = (std::min)(4, textureLoader->height - y);
				// decode 4x4 pixels at once
				float rgBlock[4 * 4 * 2];
				decodeBC5Block_SNORM(blockData, rgBlock);

				for (sint32 py = 0; py < blockSizeY; py++)
				{
					sint32 yc = y + py;
					for (sint32 px = 0; px < blockSizeX; px++)
					{
						sint32 pixelOffset = (x + px + yc * textureLoader->width) * 8; // write to target buffer
						float red = rgBlock[(px + py * 4) * 2 + 0];
						float green = rgBlock[(px + py * 4) * 2 + 1];
						*(float*)(outputData + pixelOffset + 0) = red;
						*(float*)(outputData + pixelOffset + 4) = green;
					}
				}
			}
		}
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		// todo: fix BC5 SNORM dumping
		float rgBlock[4 * 4 * 2];
		decodeBC5Block_SNORM(blockData, rgBlock);
		float red = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 0];
		float green = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 1];
		*(outputPixel + 0) = (uint8)((0.5f + red * 0.5f) * 255.0f);
		*(outputPixel + 1) = (uint8)((0.5f + green * 0.5f) * 255.0f);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};

class TextureDecoder_BC5 : public TextureDecoder, public SingletonClass<TextureDecoder_BC5>
{
public:
	const char* getDiagnosticName() const override { return "BC5"; }

	sint32 getBytesPerTexel(LatteTextureLoaderCtx* textureLoader) override
	{
		return 16;
	}

	sint32 getTexelCountX(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->width + 3) / 4;
	}

	sint32 getTexelCountY(LatteTextureLoaderCtx* textureLoader) override
	{
		return (textureLoader->height + 3) / 4;
	}

	void decode(LatteTextureLoaderCtx* textureLoader, uint8* outputData) override
	{
		optimizedDecodeLoops<uint64, 2, false, true>(textureLoader, outputData);
	}

	void decodePixelToRGBA(uint8* blockData, uint8* outputPixel, uint8 blockOffsetX, uint8 blockOffsetY) override
	{
		float rgBlock[4 * 4 * 2];
		decodeBC5Block_UNORM(blockData, rgBlock);
		float red = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 0];
		float green = rgBlock[(blockOffsetX + blockOffsetY * 4) * 2 + 1];
		*(outputPixel + 0) = (uint8)(red * 255.0f);
		*(outputPixel + 1) = (uint8)(green * 255.0f);
		*(outputPixel + 2) = 0;
		*(outputPixel + 3) = 255;
	}
};
