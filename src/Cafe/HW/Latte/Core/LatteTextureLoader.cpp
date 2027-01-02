#include "Cafe/HW/Latte/Core/LatteTextureLoader.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/HW/Espresso/PPCState.h"
#include "config/ActiveSettings.h"
#include "Cafe/CafeSystem.h"
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

//#define BENCHMARK_TEXTURE_DECODING		// if defined, time it takes to decode textures will be measured and logged to log.txt

#ifdef BENCHMARK_TEXTURE_DECODING
uint64 textureDecodeBenchmark_perFormatSum[0x40] = { 0 }; // duration sum per texture format (hw format) - in microseconds
uint64 textureDecodeBenchmark_totalSum = 0;
#endif

void LatteTextureLoader_begin(LatteTextureLoaderCtx* textureLoader, uint32 sliceIndex, uint32 mipIndex, MPTR physImagePtr, MPTR physMipPtr, Latte::E_GX2SURFFMT format, Latte::E_DIM dim, uint32 width, uint32 height, uint32 depth, uint32 mipLevels, uint32 pitch, Latte::E_HWTILEMODE tileMode, uint32 swizzle)
{
	textureLoader->physAddress = physImagePtr;
	textureLoader->physMipAddress = physMipPtr;
	textureLoader->sliceIndex = sliceIndex;
	cemu_assert_debug(mipLevels != 0);
	textureLoader->mipLevels = std::max<uint32>(1, mipLevels);
	textureLoader->tileMode = tileMode;
	textureLoader->bpp = Latte::GetFormatBits(format);
	textureLoader->stepX = 1;
	textureLoader->stepY = 1;
	if (Latte::IsCompressedFormat(format))
	{
		textureLoader->stepX = 4;
		textureLoader->stepY = 4;
	}

	textureLoader->pipeSwizzle = (swizzle >> 8) & 1;
	textureLoader->bankSwizzle = ((swizzle >> 9) & 3);

	uint32 surfaceAA = 0; // todo

	if (mipIndex > 0 && Latte::TM_IsMacroTiled(tileMode))
	{
		// separate swizzle from mip pointer if mip chain is not macro-tiled (and thus not swizzled)
		LatteAddrLib::AddrSurfaceInfo_OUT surfaceInfo;
		LatteAddrLib::GX2CalculateSurfaceInfo(format, width, height, depth, dim, Latte::MakeGX2TileMode(tileMode), surfaceAA, 1, &surfaceInfo);
		if (Latte::TM_IsMacroTiled(surfaceInfo.hwTileMode))
		{
			uint32 mipSwizzle = physMipPtr&0x700;
			physMipPtr &= ~0x700;
			textureLoader->physMipAddress = physMipPtr;
			textureLoader->pipeSwizzle = (mipSwizzle >> 8) & 1;
			textureLoader->bankSwizzle = ((mipSwizzle >> 9) & 3);
		}
	}

	// calculate surface info
	uint32 level = mipIndex;
	LatteAddrLib::AddrSurfaceInfo_OUT surfaceInfo;
	LatteAddrLib::GX2CalculateSurfaceInfo(format, width, height, depth, dim, Latte::MakeGX2TileMode(tileMode), surfaceAA, level, &surfaceInfo);
	textureLoader->levelOffset = LatteAddrLib::CalculateMipOffset(format, width, height, depth, dim, (Latte::E_HWTILEMODE)tileMode, swizzle, surfaceAA, level);
	textureLoader->tileMode = surfaceInfo.hwTileMode;

	textureLoader->minOffsetOutdated = 0;
	textureLoader->maxOffsetOutdated = (sint32)surfaceInfo.surfSize;

	textureLoader->surfaceInfoHeight = surfaceInfo.height;
	textureLoader->surfaceInfoDepth = surfaceInfo.depth;

	// correct handling for LINEAR_ALIGNED pitch alignment is still not fully understood:
	//seems like sometimes there is a conditional pitch alignment to 0x40 OR there is no pitch alignment at all and we have a bug somewhere else

	uint64 titleId = CafeSystem::GetForegroundTitleId();
	titleId &= ~0x300ULL;

	if (tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED && titleId == (0x000500301001200aULL))
	{
		// examples of titles that use linear textures:
		// Minecraft - Uses sprite atlases with mips and linear tilemode. Expects padding of pitch for smaller mips to be 0x40
		// Browser - Linear pitch must be used as-is, padding/alignment will break textures (uses a weird way to calculate pitch by using GX2CalcSurface on a texture with tileMode 0/4)
		// BotW - uses linear textures as render targets. With the smallest resolution being 3x3 with no pitch alignment expected at all (pitch = 3)? -> Not possible because both textures and rendertargets require a minimum alignment of 8 for pitch?
		surfaceInfo.pitch = std::max<uint32>(1, pitch >> mipIndex);
	}


	textureLoader->width = width >> (mipIndex);
	textureLoader->width = std::max(textureLoader->width, 1);
	textureLoader->height = height >> (mipIndex);
	textureLoader->height = std::max(textureLoader->height, 1);

	textureLoader->pitch = surfaceInfo.pitch;
	// calculate start address
	if (level == 0)
		textureLoader->inputData = (uint8*)memory_getPointerFromPhysicalOffset(physImagePtr);
	else
		textureLoader->inputData = (uint8*)memory_getPointerFromPhysicalOffset(physMipPtr) + textureLoader->levelOffset;

	SetupCachedSurfaceAddrInfo(&textureLoader->computeAddrInfo, textureLoader->sliceIndex, 0, textureLoader->bpp, textureLoader->pitch, surfaceInfo.height, depth, 1 * 1, textureLoader->tileMode, false, textureLoader->pipeSwizzle, textureLoader->bankSwizzle);
}

uint8* LatteTextureLoader_GetInput(LatteTextureLoaderCtx* textureLoader, sint32 x, sint32 y)
{
	// calculate address of input tile
	uint32 offset = 0;
	if (textureLoader->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_GENERAL || textureLoader->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED)
		offset = LatteAddrLib::ComputeSurfaceAddrFromCoordLinear(x / textureLoader->stepX, y / textureLoader->stepY, textureLoader->sliceIndex, 0, textureLoader->bpp, textureLoader->pitch, textureLoader->surfaceInfoHeight, textureLoader->surfaceInfoDepth);
	else if (textureLoader->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 || textureLoader->tileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THICK)
		offset = LatteAddrLib::ComputeSurfaceAddrFromCoordMicroTiled(x / textureLoader->stepX, y / textureLoader->stepY, textureLoader->sliceIndex, textureLoader->bpp, textureLoader->pitch, textureLoader->surfaceInfoHeight, (Latte::E_HWTILEMODE)textureLoader->tileMode, false);
	else
		offset = LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x / textureLoader->stepX, y / textureLoader->stepY, &textureLoader->computeAddrInfo);
	uint8* blockData = textureLoader->inputData + offset;
	if (textureLoader->wyDiagTrackReads)
		LatteTextureLoader_WyDiagTrackRead(textureLoader, blockData, textureLoader->wyDiagGenericReadBytes, 1);
	return blockData;
}

/*
 * Optimized version which assumes tileMode == 1
 * Also does not do any min/max offset tracking
 */
uint8* LatteTextureLoader_getInputLinearOptimized(LatteTextureLoaderCtx* textureLoader, sint32 x, sint32 y)
{
	// calculate address of input tile
	uint32 bitPos = 0;
	uint32 offset = 0;
	offset = LatteAddrLib::ComputeSurfaceAddrFromCoordLinear(x / textureLoader->stepX, y / textureLoader->stepY, textureLoader->sliceIndex, 0, textureLoader->bpp, textureLoader->pitch, textureLoader->surfaceInfoHeight, textureLoader->surfaceInfoDepth);
	return textureLoader->inputData + offset;
}

#define LatteTextureLoader_getInputLinearOptimized_(__textureLoader,__x,__y,__stepX,__stepY,__bpp,__sliceIndex,__numSlices,__sample,__pitch,__height) (textureLoader->inputData+((__x/__stepX) + __pitch * (__y/__stepY) + (__sliceIndex + __numSlices * __sample) * __height * __pitch)*(__bpp/8))

void decodeBC1Block(uint8* inputData, float* output4x4RGBA)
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
	float* colorOutputRGBA = output4x4RGBA;
	for (sint32 row = 0; row < 4; row++)
	{
		uint8 i0 = ((*indexData) >> 0) & 3;
		uint8 i1 = ((*indexData) >> 2) & 3;
		uint8 i2 = ((*indexData) >> 4) & 3;
		uint8 i3 = ((*indexData) >> 6) & 3;
		colorOutputRGBA[0] = r[i0];
		colorOutputRGBA[1] = g[i0];
		colorOutputRGBA[2] = b[i0];
		colorOutputRGBA[3] = a[i0];
		colorOutputRGBA += 4;
		colorOutputRGBA[0] = r[i1];
		colorOutputRGBA[1] = g[i1];
		colorOutputRGBA[2] = b[i1];
		colorOutputRGBA[3] = a[i1];
		colorOutputRGBA += 4;
		colorOutputRGBA[0] = r[i2];
		colorOutputRGBA[1] = g[i2];
		colorOutputRGBA[2] = b[i2];
		colorOutputRGBA[3] = a[i2];
		colorOutputRGBA += 4;
		colorOutputRGBA[0] = r[i3];
		colorOutputRGBA[1] = g[i3];
		colorOutputRGBA[2] = b[i3];
		colorOutputRGBA[3] = a[i3];
		colorOutputRGBA += 4;
		indexData++;
	}
}

void decodeBC2Block_UNORM(uint8* inputData, float* imageRGBA)
{
	uint32 color0 = *(uint16*)(inputData + 8);
	uint32 color1 = *(uint16*)(inputData + 10);
	uint32 colorIndices = *(uint32*)(inputData + 12);

	uint8 r0 = (color0 >> 11) & 0x1F;
	uint8 g0 = (color0 >> 5) & 0x3F;
	uint8 b0 = (color0 >> 0) & 0x1F;

	uint8 r1 = (color1 >> 11) & 0x1F;
	uint8 g1 = (color1 >> 5) & 0x3F;
	uint8 b1 = (color1 >> 0) & 0x1F;

	float r[4];
	float g[4];
	float b[4];
	r[0] = (float)r0 / 31.0f;
	r[1] = (float)r1 / 31.0f;
	r[2] = (r[0] * 2.0f + r[1]) / 3.0f;
	r[3] = (r[0] + r[1] * 2.0f) / 3.0f;
	g[0] = (float)g0 / 63.0f;
	g[1] = (float)g1 / 63.0f;
	g[2] = (g[0] * 2.0f + g[1]) / 3.0f;
	g[3] = (g[0] + g[1] * 2.0f) / 3.0f;
	b[0] = (float)b0 / 31.0f;
	b[1] = (float)b1 / 31.0f;
	b[2] = (b[0] * 2.0f + b[1]) / 3.0f;
	b[3] = (b[0] + b[1] * 2.0f) / 3.0f;

	for (sint32 py = 0; py < 4; py++)
	{
		for (sint32 px = 0; px < 4; px++)
		{
			uint8 colorIndex = (colorIndices >> (2 * (px + 4 * py))) & 0x03;
			sint32 pixelOffset = (px + py * 4) * 4;
			imageRGBA[pixelOffset + 0] = r[colorIndex];
			imageRGBA[pixelOffset + 1] = g[colorIndex];
			imageRGBA[pixelOffset + 2] = b[colorIndex];
		}
	}

	// decode alpha
	uint8* alphaData = (uint8*)(inputData + 0);
	for (sint32 py = 0; py < 4; py++)
	{
		for (sint32 px = 0; px < 4; px++)
		{
			uint32 alphaIndex = (px + py * 4);
			uint8 alphaCode = (alphaData[alphaIndex / 2] >> ((alphaIndex & 1) * 4)) & 0xF;
			alphaCode |= (alphaCode << 4);
			sint32 pixelOffset = (px + py * 4) * 4;
			imageRGBA[pixelOffset + 3] = (float)alphaCode / 255.0f; // alpha
		}
	}
}

void decodeBC3Block_UNORM(uint8* inputData, float* imageRGBA)
{
	uint32 color0 = *(uint16*)(inputData + 8);
	uint32 color1 = *(uint16*)(inputData + 10);
	uint32 colorIndices = *(uint32*)(inputData + 12);

	uint8 r0 = (color0 >> 11) & 0x1F;
	uint8 g0 = (color0 >> 5) & 0x3F;
	uint8 b0 = (color0 >> 0) & 0x1F;

	uint8 r1 = (color1 >> 11) & 0x1F;
	uint8 g1 = (color1 >> 5) & 0x3F;
	uint8 b1 = (color1 >> 0) & 0x1F;

	float r[4];
	float g[4];
	float b[4];
	r[0] = (float)r0 / 31.0f;
	r[1] = (float)r1 / 31.0f;
	r[2] = (r[0] * 2.0f + r[1]) / 3.0f;
	r[3] = (r[0] + r[1] * 2.0f) / 3.0f;
	g[0] = (float)g0 / 63.0f;
	g[1] = (float)g1 / 63.0f;
	g[2] = (g[0] * 2.0f + g[1]) / 3.0f;
	g[3] = (g[0] + g[1] * 2.0f) / 3.0f;
	b[0] = (float)b0 / 31.0f;
	b[1] = (float)b1 / 31.0f;
	b[2] = (b[0] * 2.0f + b[1]) / 3.0f;
	b[3] = (b[0] + b[1] * 2.0f) / 3.0f;

	for (sint32 py = 0; py < 4; py++)
	{
		for (sint32 px = 0; px < 4; px++)
		{
			uint8 colorIndex = (colorIndices >> (2 * (px + 4 * py))) & 0x03;
			sint32 pixelOffset = (px + py * 4) * 4;
			imageRGBA[pixelOffset + 0] = r[colorIndex];
			imageRGBA[pixelOffset + 1] = g[colorIndex];
			imageRGBA[pixelOffset + 2] = b[colorIndex];
			//imageRGBA[pixelOffset+3] = 1.0f; // alpha
		}
	}

	// decode alpha
	uint8 alpha0 = *(uint8*)(inputData + 0);
	uint8 alpha1 = *(uint8*)(inputData + 1);
	uint32 alphaCodeRow[2] = { 0 };
	alphaCodeRow[0] |= ((*(uint8*)(inputData + 2)) << 0);
	alphaCodeRow[0] |= ((*(uint8*)(inputData + 3)) << 8);
	alphaCodeRow[0] |= ((*(uint8*)(inputData + 4)) << 16);
	alphaCodeRow[1] |= ((*(uint8*)(inputData + 5)) << 0);
	alphaCodeRow[1] |= ((*(uint8*)(inputData + 6)) << 8);
	alphaCodeRow[1] |= ((*(uint8*)(inputData + 7)) << 16);

	float a[8];
	a[0] = (float)alpha0 / 255.0f;
	a[1] = (float)alpha1 / 255.0f;

	if (alpha0 > alpha1)
	{
		// 6 interpolated alpha values.
		a[2] = (a[0] * 6.0f + a[1] * 1.0f) / 7.0f;
		a[3] = (a[0] * 5.0f + a[1] * 2.0f) / 7.0f;
		a[4] = (a[0] * 4.0f + a[1] * 3.0f) / 7.0f;
		a[5] = (a[0] * 3.0f + a[1] * 4.0f) / 7.0f;
		a[6] = (a[0] * 2.0f + a[1] * 5.0f) / 7.0f;
		a[7] = (a[0] * 1.0f + a[1] * 6.0f) / 7.0f;
	}
	else
	{
		// 4 interpolated alpha values.
		a[2] = (a[0] * 4.0f + a[1] * 1.0f) / 5.0f;
		a[3] = (a[0] * 3.0f + a[1] * 2.0f) / 5.0f;
		a[4] = (a[0] * 2.0f + a[1] * 3.0f) / 5.0f;
		a[5] = (a[0] * 1.0f + a[1] * 4.0f) / 5.0f;
		a[6] = 0.0f;
		a[7] = 1.0f;
	}

	for (sint32 py = 0; py < 4; py++)
	{
		for (sint32 px = 0; px < 4; px++)
		{
			uint8 alphaCode = (alphaCodeRow[py / 2] >> 3 * (px + 4 * (py & 1))) & 0x07;
			sint32 pixelOffset = (px + py * 4) * 4;
			imageRGBA[pixelOffset + 3] = a[alphaCode]; // alpha
		}
	}
}

void decodeBC4Block_UNORM(uint8* blockStorage, float* rOutput)
{
	uint8* blockInput = (uint8*)blockStorage;
	float red[8];

	red[0] = ((float)(*(uint8*)(blockInput + 0))) / 255.0f;
	red[1] = ((float)(*(uint8*)(blockInput + 1))) / 255.0f;

	if (blockInput[0] > blockInput[1])
	{
		// 6 interpolated color values
		red[2] = (6 * red[0] + 1 * red[1]) / 7.0f; // bit code 010
		red[3] = (5 * red[0] + 2 * red[1]) / 7.0f; // bit code 011
		red[4] = (4 * red[0] + 3 * red[1]) / 7.0f; // bit code 100
		red[5] = (3 * red[0] + 4 * red[1]) / 7.0f; // bit code 101
		red[6] = (2 * red[0] + 5 * red[1]) / 7.0f; // bit code 110
		red[7] = (1 * red[0] + 6 * red[1]) / 7.0f; // bit code 111
	}
	else
	{
		// 4 interpolated color values
		red[2] = (4 * red[0] + 1 * red[1]) / 5.0f; // bit code 010
		red[3] = (3 * red[0] + 2 * red[1]) / 5.0f; // bit code 011
		red[4] = (2 * red[0] + 3 * red[1]) / 5.0f; // bit code 100
		red[5] = (1 * red[0] + 4 * red[1]) / 5.0f; // bit code 101
		red[6] = 0.0f;                       // bit code 110
		red[7] = 1.0f;                       // bit code 111
	}

	uint8* bitIndices = blockInput + 2;
	uint32 redRow0 = (((uint32)bitIndices[2]) << 16) | (((uint32)bitIndices[1]) << 8) | (((uint32)bitIndices[0]) << 0);
	uint32 redRow1 = (((uint32)bitIndices[5]) << 16) | (((uint32)bitIndices[4]) << 8) | (((uint32)bitIndices[3]) << 0);

	uint8 pRed[16];
	for (sint32 i = 0; i < 8; i++)
	{
		pRed[i] = (redRow0 >> (i * 3)) & 7;
		pRed[i + 8] = (redRow1 >> (i * 3)) & 7;
	}

	float* pixelOutput = rOutput;
	for (sint32 py = 0; py < 4; py++)
	{
		for (sint32 px = 0; px < 4; px++)
		{
			float c = red[pRed[px + py * 4]];
			*pixelOutput = c;
			pixelOutput++;
		}
	}
}

static inline float decodeSnorm8(uint8 value)
{
	sint32 v = (sint32)(sint8)value;
	if (v < -127)
		v = -127;
	return (float)v / 127.0f;
}

void decodeBC4Block_SNORM(uint8* blockStorage, float* rOutput)
{
	uint8* blockInput = (uint8*)blockStorage;
	float red[8];

	red[0] = decodeSnorm8(blockInput[0]);
	red[1] = decodeSnorm8(blockInput[1]);

	if (red[0] > red[1])
	{
		red[2] = (6 * red[0] + 1 * red[1]) / 7.0f;
		red[3] = (5 * red[0] + 2 * red[1]) / 7.0f;
		red[4] = (4 * red[0] + 3 * red[1]) / 7.0f;
		red[5] = (3 * red[0] + 4 * red[1]) / 7.0f;
		red[6] = (2 * red[0] + 5 * red[1]) / 7.0f;
		red[7] = (1 * red[0] + 6 * red[1]) / 7.0f;
	}
	else
	{
		red[2] = (4 * red[0] + 1 * red[1]) / 5.0f;
		red[3] = (3 * red[0] + 2 * red[1]) / 5.0f;
		red[4] = (2 * red[0] + 3 * red[1]) / 5.0f;
		red[5] = (1 * red[0] + 4 * red[1]) / 5.0f;
		red[6] = -1.0f;
		red[7] = 1.0f;
	}

	uint8* bitIndices = blockInput + 2;
	uint32 redRow0 = (((uint32)bitIndices[2]) << 16) | (((uint32)bitIndices[1]) << 8) | (((uint32)bitIndices[0]) << 0);
	uint32 redRow1 = (((uint32)bitIndices[5]) << 16) | (((uint32)bitIndices[4]) << 8) | (((uint32)bitIndices[3]) << 0);

	uint8 pRed[16];
	for (sint32 i = 0; i < 8; i++)
	{
		pRed[i] = (redRow0 >> (i * 3)) & 7;
		pRed[i + 8] = (redRow1 >> (i * 3)) & 7;
	}

	float* pixelOutput = rOutput;
	for (sint32 py = 0; py < 4; py++)
	{
		for (sint32 px = 0; px < 4; px++)
		{
			*pixelOutput++ = red[pRed[px + py * 4]];
		}
	}
}

void decodeBC5Block_UNORM(uint8* blockStorage, float* rgOutput)
{
	uint8* blockInput = (uint8*)blockStorage;
	float red[8];
	float green[8];

	red[0] = ((float)(*(uint8*)(blockInput + 0))) / 255.0f;
	red[1] = ((float)(*(uint8*)(blockInput + 1))) / 255.0f;

	if (red[0] > red[1])
	{
		// 6 interpolated color values
		red[2] = (6 * red[0] + 1 * red[1]) / 7.0f; // bit code 010
		red[3] = (5 * red[0] + 2 * red[1]) / 7.0f; // bit code 011
		red[4] = (4 * red[0] + 3 * red[1]) / 7.0f; // bit code 100
		red[5] = (3 * red[0] + 4 * red[1]) / 7.0f; // bit code 101
		red[6] = (2 * red[0] + 5 * red[1]) / 7.0f; // bit code 110
		red[7] = (1 * red[0] + 6 * red[1]) / 7.0f; // bit code 111
	}
	else
	{
		// 4 interpolated color values
		red[2] = (4 * red[0] + 1 * red[1]) / 5.0f; // bit code 010
		red[3] = (3 * red[0] + 2 * red[1]) / 5.0f; // bit code 011
		red[4] = (2 * red[0] + 3 * red[1]) / 5.0f; // bit code 100
		red[5] = (1 * red[0] + 4 * red[1]) / 5.0f; // bit code 101
		red[6] = 0.0f;                       // bit code 110
		red[7] = 1.0f;                       // bit code 111
	}

	green[0] = ((float)(*(uint8*)(blockInput + 8))) / 255.0f;
	green[1] = ((float)(*(uint8*)(blockInput + 9))) / 255.0f;

	if (green[0] > green[1])
	{
		// 6 interpolated color values
		green[2] = (6 * green[0] + 1 * green[1]) / 7.0f; // bit code 010
		green[3] = (5 * green[0] + 2 * green[1]) / 7.0f; // bit code 011
		green[4] = (4 * green[0] + 3 * green[1]) / 7.0f; // bit code 100
		green[5] = (3 * green[0] + 4 * green[1]) / 7.0f; // bit code 101
		green[6] = (2 * green[0] + 5 * green[1]) / 7.0f; // bit code 110
		green[7] = (1 * green[0] + 6 * green[1]) / 7.0f; // bit code 111
	}
	else
	{
		// 4 interpolated color values
		green[2] = (4 * green[0] + 1 * green[1]) / 5.0f; // bit code 010
		green[3] = (3 * green[0] + 2 * green[1]) / 5.0f; // bit code 011
		green[4] = (2 * green[0] + 3 * green[1]) / 5.0f; // bit code 100
		green[5] = (1 * green[0] + 4 * green[1]) / 5.0f; // bit code 101
		green[6] = 0.0f;						   // bit code 110
		green[7] = 1.0f;                           // bit code 111
	}


	uint8* bitIndices = blockInput + 2;
	uint32 redRow0 = (((uint32)bitIndices[2]) << 16) | (((uint32)bitIndices[1]) << 8) | (((uint32)bitIndices[0]) << 0);
	uint32 redRow1 = (((uint32)bitIndices[5]) << 16) | (((uint32)bitIndices[4]) << 8) | (((uint32)bitIndices[3]) << 0);
	bitIndices = blockInput + 8 + 2;
	uint32 greenRow0 = (((uint32)bitIndices[2]) << 16) | (((uint32)bitIndices[1]) << 8) | (((uint32)bitIndices[0]) << 0);
	uint32 greenRow1 = (((uint32)bitIndices[5]) << 16) | (((uint32)bitIndices[4]) << 8) | (((uint32)bitIndices[3]) << 0);

	uint8 pRed[16];
	uint8 pGreen[16];
	for (sint32 i = 0; i < 8; i++)
	{
		pRed[i] = (redRow0 >> (i * 3)) & 7;
		pRed[i + 8] = (redRow1 >> (i * 3)) & 7;
		pGreen[i] = (greenRow0 >> (i * 3)) & 7;
		pGreen[i + 8] = (greenRow1 >> (i * 3)) & 7;
	}

	float* pixelOutput = rgOutput;
	for (sint32 py = 0; py < 4; py++)
	{
		for (sint32 px = 0; px < 4; px++)
		{
			float c = red[pRed[px + py * 4]];
			*pixelOutput = c;
			pixelOutput++;
			c = green[pGreen[px + py * 4]];
			*pixelOutput = c;
			pixelOutput++;
		}
	}
}

void decodeBC5Block_SNORM(uint8* blockStorage, float* rgOutput) // todo - can merge this with the UNORM implementation by using a template?
{
	uint8* blockInput = (uint8*)blockStorage;
	float red[8];
	float green[8];

	red[0] = decodeSnorm8(blockInput[0]);
	red[1] = decodeSnorm8(blockInput[1]);

	if (red[0] > red[1])
	{
		// 6 interpolated color values
		red[2] = (6 * red[0] + 1 * red[1]) / 7.0f; // bit code 010
		red[3] = (5 * red[0] + 2 * red[1]) / 7.0f; // bit code 011
		red[4] = (4 * red[0] + 3 * red[1]) / 7.0f; // bit code 100
		red[5] = (3 * red[0] + 4 * red[1]) / 7.0f; // bit code 101
		red[6] = (2 * red[0] + 5 * red[1]) / 7.0f; // bit code 110
		red[7] = (1 * red[0] + 6 * red[1]) / 7.0f; // bit code 111
	}
	else
	{
		// 4 interpolated color values
		red[2] = (4 * red[0] + 1 * red[1]) / 5.0f; // bit code 010
		red[3] = (3 * red[0] + 2 * red[1]) / 5.0f; // bit code 011
		red[4] = (2 * red[0] + 3 * red[1]) / 5.0f; // bit code 100
		red[5] = (1 * red[0] + 4 * red[1]) / 5.0f; // bit code 101
		red[6] = -1.0f;                       // bit code 110
		red[7] = 1.0f;                       // bit code 111
	}

	green[0] = decodeSnorm8(blockInput[8]);
	green[1] = decodeSnorm8(blockInput[9]);

	if (green[0] > green[1])
	{
		// 6 interpolated color values
		green[2] = (6 * green[0] + 1 * green[1]) / 7.0f; // bit code 010
		green[3] = (5 * green[0] + 2 * green[1]) / 7.0f; // bit code 011
		green[4] = (4 * green[0] + 3 * green[1]) / 7.0f; // bit code 100
		green[5] = (3 * green[0] + 4 * green[1]) / 7.0f; // bit code 101
		green[6] = (2 * green[0] + 5 * green[1]) / 7.0f; // bit code 110
		green[7] = (1 * green[0] + 6 * green[1]) / 7.0f; // bit code 111
	}
	else
	{
		// 4 interpolated color values
		green[2] = (4 * green[0] + 1 * green[1]) / 5.0f; // bit code 010
		green[3] = (3 * green[0] + 2 * green[1]) / 5.0f; // bit code 011
		green[4] = (2 * green[0] + 3 * green[1]) / 5.0f; // bit code 100
		green[5] = (1 * green[0] + 4 * green[1]) / 5.0f; // bit code 101
		green[6] = -1.0f;                       // bit code 110
		green[7] = 1.0f;                       // bit code 111
	}


	uint8* bitIndices = blockInput + 2;
	uint32 redRow0 = (((uint32)bitIndices[2]) << 16) | (((uint32)bitIndices[1]) << 8) | (((uint32)bitIndices[0]) << 0);
	uint32 redRow1 = (((uint32)bitIndices[5]) << 16) | (((uint32)bitIndices[4]) << 8) | (((uint32)bitIndices[3]) << 0);
	bitIndices = blockInput + 8 + 2;
	uint32 greenRow0 = (((uint32)bitIndices[2]) << 16) | (((uint32)bitIndices[1]) << 8) | (((uint32)bitIndices[0]) << 0);
	uint32 greenRow1 = (((uint32)bitIndices[5]) << 16) | (((uint32)bitIndices[4]) << 8) | (((uint32)bitIndices[3]) << 0);

	uint8 pRed[16];
	uint8 pGreen[16];
	for (sint32 i = 0; i < 8; i++)
	{
		pRed[i] = (redRow0 >> (i * 3)) & 7;
		pRed[i + 8] = (redRow1 >> (i * 3)) & 7;
		pGreen[i] = (greenRow0 >> (i * 3)) & 7;
		pGreen[i + 8] = (greenRow1 >> (i * 3)) & 7;
	}

	for (sint32 py = 0; py < 4; py++)
	{
		float* pixelOutput = rgOutput + (py * 4) * 2;
		for (sint32 px = 0; px < 4; px++)
		{
			float c = red[pRed[px + py * 4]];
			pixelOutput[0] = c;
			c = green[pGreen[px + py * 4]];
			pixelOutput[1] = c;
			pixelOutput += 2;
		}
	}
}

static inline uint64 WyDiagFnvU32(uint64 h, uint32 v)
{
	h ^= (uint64)(v & 0xFFu); h *= 1099511628211ULL;
	h ^= (uint64)((v >> 8) & 0xFFu); h *= 1099511628211ULL;
	h ^= (uint64)((v >> 16) & 0xFFu); h *= 1099511628211ULL;
	h ^= (uint64)((v >> 24) & 0xFFu); h *= 1099511628211ULL;
	return h;
}

static inline uint64 WyDiagFnvBytes(uint64 h, const uint8* data, uint32 size)
{
	for (uint32 i = 0; i < size; i++)
	{
		h ^= (uint64)data[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static void WyDiagHashUploadPayload(WyDiagUploadOut* out, const void* data, uint32 size, uint32 sliceIndex, uint32 mipIndex, const char* pathTag)
{
	if (!out)
		return;
	out->payloadHash = 14695981039346656037ULL;
	out->payloadBytes = 0;
	out->payloadSkipMask &= ~1u;
	if (size == 0 || !data)
	{
		out->payloadSkipMask |= 4u;
		return;
	}
	if (size > 4u * 1024u * 1024u)
	{
		out->payloadSkipMask |= 1u;
		return;
	}
	uint64 h = 14695981039346656037ULL;
	h = WyDiagFnvU32(h, sliceIndex);
	h = WyDiagFnvU32(h, mipIndex);
	h = WyDiagFnvU32(h, size);
	h = WyDiagFnvBytes(h, (const uint8*)data, size);
	out->payloadHash = h;
	out->payloadBytes = size;
	out->payloadSkipMask &= ~4u;
}

LatteTextureUploadResult LatteTextureLoader_loadTextureDataIntoSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, sint32 mipLevels, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedImageSize, sint32 decodedBytesPerTexel, WyDiagUploadOut* wyDiagOut)
{
	if (mipIndex == 0)
	{
		cemu_assert_debug(width == hostTexture->width);
		cemu_assert_debug(height == hostTexture->height);
		cemu_assert_debug(depth == hostTexture->depth);
	}
	cemu_assert_debug(mipLevels == hostTexture->mipLevels);
	if (hostTexture->overwriteInfo.hasFormatOverwrite)
	{
		static std::atomic<uint32> s_wyOvClrLog{ 0 };
		const uint32 li = s_wyOvClrLog.fetch_add(1, std::memory_order_relaxed);
		if (li < 24 || (li % 500) == 0)
			cemuLog_log(LogType::Force, "WyRenderScale: CPU upload cleared due to format overwrite #{}: phys={:08x} {}x{} -> {}x{} fmt={:04x} dep={} tm={}",
				li, hostTexture->physAddress, hostTexture->width, hostTexture->height,
				hostTexture->overwriteInfo.width, hostTexture->overwriteInfo.height,
				(uint32)hostTexture->format, hostTexture->isDepth ? 1 : 0, (int)hostTexture->tileMode);
		// Format conversion/replacement still falls back to clear; resolution-only overwrite is scaled below.
		if (wyDiagOut)
			wyDiagOut->payloadSkipMask |= 4u;
		g_renderer->texture_clearSlice(hostTexture, sliceIndex, mipIndex);
		return LatteTextureUploadResult::Cleared;
	}
	if (hostTexture->overwriteInfo.hasResolutionOverwrite && !Latte::IsCompressedFormat(hostTexture->format) &&
		decodedBytesPerTexel > 0 && width > 0 && height > 0)
	{
		const sint32 l_mipShift = std::min<sint32>(std::max<sint32>(mipIndex, 0), 30);
		const sint32 dstW = std::max<sint32>(1, hostTexture->overwriteInfo.width >> l_mipShift);
		const sint32 dstH = std::max<sint32>(1, hostTexture->overwriteInfo.height >> l_mipShift);
		if (dstW == width && dstH == height)
		{
			const bool ok = g_renderer->texture_loadSlice(hostTexture, width, height, depth, pixelData, sliceIndex, mipIndex, compressedImageSize);
			if (ok)
			{
				if (wyDiagOut && wyDiagOut->hashPayloadEligible)
					WyDiagHashUploadPayload(wyDiagOut, pixelData, compressedImageSize, sliceIndex, mipIndex, "normal");
			}
			else if (wyDiagOut)
				wyDiagOut->payloadSkipMask |= 4u;
			return ok ? LatteTextureUploadResult::Uploaded : LatteTextureUploadResult::Error;
		}
		const uint64 srcRowBytes = (uint64)width * (uint64)decodedBytesPerTexel;
		const uint64 srcBytes = srcRowBytes * (uint64)height;
		if (srcBytes == compressedImageSize)
		{
			// CPU upload into a render-scaled texture: nearest-neighbor resample into the host extent
			// so textured content is preserved instead of being discarded.
			const uint64 dstRowBytes = (uint64)dstW * (uint64)decodedBytesPerTexel;
			thread_local std::vector<uint8> scaled;
			scaled.resize((size_t)(dstRowBytes * (uint64)dstH));
			for (sint32 y = 0; y < dstH; ++y)
			{
				const uint32 sy = std::min<uint32>((uint32)height - 1, (uint32)((((uint64)y * 2ull + 1ull) * (uint64)height) / ((uint64)dstH * 2ull)));
				const uint8* srcRow = (const uint8*)pixelData + (size_t)sy * (size_t)srcRowBytes;
				uint8* dstRow = scaled.data() + (size_t)y * (size_t)dstRowBytes;
				for (sint32 x = 0; x < dstW; ++x)
				{
					const uint32 sx = std::min<uint32>((uint32)width - 1, (uint32)((((uint64)x * 2ull + 1ull) * (uint64)width) / ((uint64)dstW * 2ull)));
					memcpy(dstRow + (size_t)x * (size_t)decodedBytesPerTexel, srcRow + (size_t)sx * (size_t)decodedBytesPerTexel, (size_t)decodedBytesPerTexel);
				}
			}
			const bool ok = g_renderer->texture_loadSlice(hostTexture, dstW, dstH, depth, scaled.data(), sliceIndex, mipIndex, (uint32)scaled.size());
			if (ok)
			{
				if (wyDiagOut && wyDiagOut->hashPayloadEligible)
					WyDiagHashUploadPayload(wyDiagOut, scaled.data(), (uint32)scaled.size(), sliceIndex, mipIndex, "scaled");
			}
			else if (wyDiagOut)
				wyDiagOut->payloadSkipMask |= 4u;
			return ok ? LatteTextureUploadResult::Uploaded : LatteTextureUploadResult::Error;
		}
	}
	if (hostTexture->overwriteInfo.hasResolutionOverwrite)
	{
		// Resolution overwrite could not be represented safely at guest dimensions (compressed or
		// unexpected decoder layout): clear instead of issuing an out-of-bounds image upload.
		if (wyDiagOut)
			wyDiagOut->payloadSkipMask |= 4u;
		g_renderer->texture_clearSlice(hostTexture, sliceIndex, mipIndex);
		return LatteTextureUploadResult::Cleared;
	}
	const bool ok = g_renderer->texture_loadSlice(hostTexture, width, height, depth, pixelData, sliceIndex, mipIndex, compressedImageSize);
	if (ok)
	{
		if (wyDiagOut && wyDiagOut->hashPayloadEligible)
			WyDiagHashUploadPayload(wyDiagOut, pixelData, compressedImageSize, sliceIndex, mipIndex, "normal");
	}
	else if (wyDiagOut)
		wyDiagOut->payloadSkipMask |= 4u;
	return ok ? LatteTextureUploadResult::Uploaded : LatteTextureUploadResult::Error;
}

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
thread_local double g_wyTbDetMs = 0.0, g_wyTbZcMs = 0.0, g_wyTbGpuMs = 0.0, g_wyTbAccMs = 0.0, g_wyTbRstMs = 0.0, g_wyTbBegMs = 0.0, g_wyTbSupMs = 0.0;
thread_local uint32 g_wyTbGpuCnt = 0, g_wyTbCpuCnt = 0;

static inline bool WyBcGpu_VerifyRequested()
{
#if defined(__ANDROID__)
	static const bool s_v = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.bcgpu_verify", p) > 0 && p[0] == '1';
	}();
	return s_v;
#else
	return false;
#endif
}

static inline bool WyTbSubEnabled()
{
#if defined(__ANDROID__)
	static const bool s_en = []() {
		char p[PROP_VALUE_MAX] = { 0 };
		return __system_property_get("debug.andwellu.texbig", p) > 0 && p[0] == '1';
	}();
	return s_en;
#else
	return false;
#endif
}

static bool LatteTextureLoader_IsSourceInRam(uint32 offset, uint32 size, uint32& regionEnd)
{
	// Texture data may live in MEM2, MEM1, the GPU-visible bucket/aperture
	// aliases or the optional OVERLAY arena. Anything else (low code caves,
	// module text, the MEM1/MEM2 hole) is not backed texture storage even if
	// the MMU has a mapping for it.
	if (offset == 0)
	{
		regionEnd = 0x02000000;
		return false; // MPTR_NULL: no backing storage, keep the host texture untouched
	}
	// MEM2 is 0x10000000..0x50000000 (1 GiB), not just its first 256 MiB
	if (offset >= 0x10000000 && offset < 0x50000000) { regionEnd = 0x50000000; return true; }
	if (offset >= 0xF4000000 && offset < 0xF6000000) { regionEnd = 0xF6000000; return true; }
	if (offset >= 0xE0000000 && offset < 0xEA000000) { regionEnd = 0xEA000000; return true; }
	// OVERLAY arena is only mapped after OSEnableOverlayArena; callers still
	// validate sourceRangeOverflows and memory_isAddressRangeAccessible().
	const uint32 overlayEnd = MEMORY_OVERLAY_AREA_OFFSET + MEMORY_OVERLAY_AREA_SIZE;
	if (offset >= MEMORY_OVERLAY_AREA_OFFSET && offset < overlayEnd) { regionEnd = overlayEnd; return true; }
	return false;
}

LatteTextureUploadResult LatteTextureLoader_UpdateTextureSliceData(LatteTexture* tex, uint32 sliceIndex, uint32 mipIndex, MPTR physImagePtr, MPTR physMipPtr, Latte::E_DIM dim, uint32 width, uint32 height, uint32 depth, uint32 mipLevels, uint32 pitch, Latte::E_HWTILEMODE tileMode, uint32 swizzle, bool dumpTex, uint64* wyDiagOutHash, uint32* wyDiagOutHashBytes, WyDiagUploadOut* wyDiagOut)
{
	LatteTextureLoaderCtx textureLoader = { 0 };
	WyDiagUploadOut* out = wyDiagOut;
	const bool wyEnabled = LatteTexture_WyDiagEnabled();
	const bool wyWantMipLog = wyEnabled && out && out->wantMipLog;
	const bool wyTrackReads = wyEnabled && out && out->trackReadsRequested;
	const bool wyHashPayloadEligible = wyEnabled && out && out->hashPayloadEligible;
	if (out)
	{
		*out = WyDiagUploadOut{};
		out->wantMipLog = wyWantMipLog;
		out->trackReadsRequested = wyTrackReads;
		out->hashPayloadEligible = wyHashPayloadEligible;
	}

	Latte::E_GX2SURFFMT format = tex->format;
	const bool l_tbSubOuter = WyTbSubEnabled() && tex->depth >= 16 && std::max(width, height) >= 512;
	const auto l_tbBegT0 = l_tbSubOuter ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	LatteTextureLoader_begin(&textureLoader, sliceIndex, mipIndex, physImagePtr, physMipPtr, format, dim, width, height, depth, mipLevels, pitch, tileMode, swizzle);
	if (l_tbSubOuter) g_wyTbBegMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbBegT0).count();
	bool l_firstLayout = false;
	if (wyEnabled && out && mipIndex == 0 && sliceIndex == 0)
	{
		static std::unordered_set<uint64> s_wyDiagSeenLayoutKeys;
		uint64 l_layoutKey = 14695981039346656037ULL;
		l_layoutKey = WyDiagFnvU32(l_layoutKey, (uint32)dim);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, (uint32)format);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, width);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, height);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, depth);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, mipLevels);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, pitch);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, swizzle);
		l_layoutKey = WyDiagFnvU32(l_layoutKey, (uint32)tileMode);
		l_firstLayout = s_wyDiagSeenLayoutKeys.insert(l_layoutKey).second;
	}
	const bool wyLogMip = wyEnabled && out && (wyWantMipLog || l_firstLayout);

	// enable texture dumping
	textureLoader.dump = ActiveSettings::DumpTexturesEnabled();
	if (textureLoader.dump)
	{
		uint32 dumpSize = (((textureLoader.width + 4)&~4) * ((textureLoader.height + 4)&~4)) * 4;
		textureLoader.dumpRGBA = (uint8*)malloc(dumpSize);
		memset(textureLoader.dumpRGBA, 0x00, dumpSize);
	}

	// query texture decoder from renderer
	TextureDecoder* texDecoder = nullptr;
	texDecoder = g_renderer->texture_chooseDecodedFormat(format, tex->isDepth, dim, width, height);

	extern bool WyB1ProfEnabled();
	extern void WyB1ProfAddRelSub(uint64 alcTsc, uint64 zcTsc);
	const bool l_b1pOuter = WyB1ProfEnabled();
	uint64 l_b1AlcTsc = 0;
	if (tex->isDataDefined == false)
	{
		const uint64 l_a0 = l_b1pOuter ? PPCTimer_getRawTsc() : 0;
		tex->AllocateOnHost();
		if (l_b1pOuter) l_b1AlcTsc = PPCTimer_getRawTsc() - l_a0;
		tex->isDataDefined = true;
		// if decoder is not set then clear texture
		// on Vulkan this is used to make sure the texture is no longer in UNDEFINED layout
		if (!texDecoder)
		{
			if(tex->isDepth)
				g_renderer->texture_clearDepthSlice(tex, 0, 0, true, tex->hasStencil, 0.0f, 0);
			else
				g_renderer->texture_clearColorSlice(tex, 0, 0, 0.0f, 0.0f, 0.0f, 0.0f);
		}
	}

	if (texDecoder == nullptr)
	{
		if (out) { out->uploadResult = 4; out->srcSkipMask |= 4u; out->payloadSkipMask |= 4u; }
		return LatteTextureUploadResult::Error;
	}

	textureLoader.decodedTexelCountX = texDecoder->getTexelCountX(&textureLoader);
	textureLoader.decodedTexelCountY = texDecoder->getTexelCountY(&textureLoader);
	if (out)
		out->decoderName = texDecoder->getDiagnosticName();

	// allocate memory for decoded texture
	uint32 imageSize = texDecoder->calculateImageSize(&textureLoader);
	// Reject textures whose source range is not backed by guest RAM. Some games
	// (and some uninitialised GX2 state) hand us addresses in the reserved hole
	// between MEM1 and MEM2; reading them would take down the Latte thread.
	uint32 sourceOffset = memory_getVirtualOffsetFromPointer(textureLoader.inputData);
	uint32 sourceSize = (uint32)std::max<sint32>(0, textureLoader.maxOffsetOutdated);
	// Rate limited upload log (per texture address): first 4 uploads, then every 300th
	if (cemuLog_spam())
	{
		static std::unordered_map<uint32, uint32> s_uploadCount;
		static std::mutex s_uploadCountMtx;
		uint32 idx;
		{
			std::lock_guard<std::mutex> lock(s_uploadCountMtx);
			idx = s_uploadCount[physImagePtr]++;
		}
		if (idx < 4 || (idx % 300) == 0)
			cemuLog_log(LogType::Force, "TexUpload #{}: f={} {}x{} fmt={:04x} tile={:02x} pitch={} phys={:08x} mip={} slice={} srcOff={:08x} srcSize={} imgSize={} gpuUpdated={} obj={:p}",
				idx, LatteGPUState.frameCounter, width, height, (uint32)format, (uint32)tileMode, textureLoader.pitch, physImagePtr, mipIndex, sliceIndex, sourceOffset, sourceSize, imageSize, (int)tex->isUpdatedOnGPU, (void*)tex);
	}
	// A physical address of zero is a valid "texture not yet written" case in
	// several games; only reject non-zero ranges that are outside backed RAM.
	// Module text, low code caves and the MEM1/MEM2 hole can be MMU-mapped but
	// are not texture storage; a stale pointer there must not reach the decoder.
	uint32 sourceRegionEnd = 0;
	const bool l_tbSub = WyTbSubEnabled() && tex->depth >= 16 && std::max(width, height) >= 512;
	const auto l_tbAccT0 = l_tbSub ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	bool inTextureRam = LatteTextureLoader_IsSourceInRam(sourceOffset, sourceSize, sourceRegionEnd);
	bool sourceRangeOverflows = sourceOffset != 0 && sourceSize > sourceRegionEnd - std::min(sourceOffset, sourceRegionEnd);
	const bool l_memOk = !inTextureRam || sourceRangeOverflows || !memory_isAddressRangeAccessible(sourceOffset, sourceSize);
	if (l_tbSub) g_wyTbAccMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbAccT0).count();
	if (l_memOk)
	{
		static std::atomic<uint32> s_invalidTextureCount{0};
		uint32 invalidIndex = s_invalidTextureCount.fetch_add(1);
		if (cemuLog_spam()) cemuLog_log(LogType::Force, "TexUpload: skipping unbacked source #{} {}x{} fmt={:04x} tile={:02x} phys={:08x} srcOff={:08x} size={} ({} bytes)", invalidIndex, width, height, (uint32)format, (uint32)tileMode, physImagePtr, sourceOffset, sourceSize, imageSize);
		if (sourceOffset >= MEMORY_OVERLAY_AREA_OFFSET && sourceOffset < MEMORY_OVERLAY_AREA_OFFSET + MEMORY_OVERLAY_AREA_SIZE)
		{
			static std::atomic<uint32> s_overlayRejectCount{0};
			uint32 rejectIndex = s_overlayRejectCount.fetch_add(1);
			if (rejectIndex < 8 || (rejectIndex % 100) == 0)
				cemuLog_log(LogType::Force, "AndWellU overlay reject #{}: srcOff={:08x} size={} overflow={} mapped={} accessible={}",
					rejectIndex, sourceOffset, sourceSize, (int)sourceRangeOverflows, (int)mmuRange_OVERLAY_AREA.isMapped(), (int)memory_isAddressRangeAccessible(sourceOffset, sourceSize));
		}
		if (out) { out->uploadResult = 3; out->srcSkipMask |= 4u; out->payloadSkipMask |= 4u; }
		// Keep whatever the host texture already contains.
		return LatteTextureUploadResult::Skipped;
	}

	// AndWellU fix15j-diag: fingerprint the validated source bytes consumed by this slice/mip upload.
	// Only enabled for the small mipmapped texture class (negligible load-time overhead); never used by eviction predicates.
	if (wyDiagOutHash && wyDiagOutHashBytes && sourceSize > 0)
	{
		// fix15j-diag safety cap: never hash/scan huge ranges (some legacy loader surfSize values can be far larger than the texture)
		if (sourceSize > 4u * 1024u * 1024u)
		{
			*wyDiagOutHashBytes = 0xFFFFFFFFu;
			if (out) out->srcSkipMask |= 1u;
		}
		else if (*wyDiagOutHashBytes != 0xFFFFFFFFu)
		{
			if (*wyDiagOutHashBytes > 4u * 1024u * 1024u - sourceSize)
			{
				*wyDiagOutHashBytes = 0xFFFFFFFFu;
				if (out) out->srcSkipMask |= 2u;
			}
			else
			{
				uint64 h = *wyDiagOutHash;
				h = WyDiagFnvU32(h, sliceIndex);
				h = WyDiagFnvU32(h, mipIndex);
				h = WyDiagFnvU32(h, (uint32)dim);
				h = WyDiagFnvU32(h, (uint32)format);
				h = WyDiagFnvU32(h, width);
				h = WyDiagFnvU32(h, height);
				h = WyDiagFnvU32(h, depth);
				h = WyDiagFnvU32(h, mipLevels);
				h = WyDiagFnvU32(h, pitch);
				h = WyDiagFnvU32(h, swizzle);
				h = WyDiagFnvU32(h, (uint32)tileMode);
				h = WyDiagFnvU32(h, sourceSize);
				h = WyDiagFnvBytes(h, (const uint8*)textureLoader.inputData, sourceSize);
				*wyDiagOutHash = h;
				*wyDiagOutHashBytes += sourceSize;
			}
		}
		else if (out)
		{
			out->srcSkipMask |= 2u;
		}
	}
	else if (sourceSize == 0 && out)
	{
		out->srcSkipMask |= 4u;
	}

	if (wyTrackReads)
	{
		textureLoader.wyDiagTrackReads = true;
		textureLoader.wyDiagSourceSize = sourceSize;
		const sint32 l_srcReadBytes = texDecoder->getSourceReadBytes(&textureLoader);
		textureLoader.wyDiagGenericReadBytes = (uint32)std::max<sint32>(0, l_srcReadBytes);
	}

	const auto l_tbSupT0 = l_tbSub ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	const bool l_tbSup = !tex->overwriteInfo.hasFormatOverwrite && !tex->overwriteInfo.hasResolutionOverwrite && !textureLoader.dump &&
		(format == Latte::E_GX2SURFFMT::BC1_UNORM || format == Latte::E_GX2SURFFMT::BC1_SRGB ||
		 format == Latte::E_GX2SURFFMT::BC3_UNORM || format == Latte::E_GX2SURFFMT::BC3_SRGB) &&
		g_renderer->texture_supportsBcGpuDecode(tex, textureLoader.width, textureLoader.height);
	if (l_tbSub) g_wyTbSupMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbSupT0).count();
	if (l_tbSup)
	{
		const bool l_isBc3 = (format == Latte::E_GX2SURFFMT::BC3_UNORM || format == Latte::E_GX2SURFFMT::BC3_SRGB);
		const uint32 l_blkW = ((uint32)textureLoader.width + 3u) >> 2;
		const uint32 l_blkH = ((uint32)textureLoader.height + 3u) >> 2;
		const uint32 l_cmpBytes = l_blkW * l_blkH * (l_isBc3 ? 16u : 8u);
		const auto l_tbZcT0 = l_tbSub ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
		uint8* l_dst = (uint8*)g_renderer->texture_beginZeroCopyUpload(tex, l_cmpBytes);
		if (l_tbSub) g_wyTbZcMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbZcT0).count();
		if (l_dst)
		{
			const uint64 l_d0 = l_b1pOuter ? PPCTimer_getRawTsc() : 0;
			const auto l_tbDetT0 = l_tbSub ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
			if (l_isBc3)
				wyDetileBCBlocksToLinear<16>(&textureLoader, l_dst, l_blkW);
			else
				wyDetileBCBlocksToLinear<8>(&textureLoader, l_dst, l_blkW);
			if (l_tbSub) g_wyTbDetMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbDetT0).count();
			const uint64 l_d1 = l_b1pOuter ? PPCTimer_getRawTsc() : 0;
			if ((mipIndex == 0 && sliceIndex == 0) || (tex->texDataPtrLow == 0 && tex->texDataPtrHigh == 0))
			{
				const auto l_tbRstT0 = l_tbSub ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
				tex->texDataPtrLow = physImagePtr + textureLoader.minOffsetOutdated;
				tex->texDataPtrHigh = physImagePtr + textureLoader.maxOffsetOutdated;
				LatteTC_ResetTextureChangeTracker(tex, true);
				if (l_tbSub) g_wyTbRstMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbRstT0).count();
			}
			const auto l_tbGpuT0 = l_tbSub ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
			const bool l_gpuOk = g_renderer->texture_loadSliceBcGpu(tex, textureLoader.width, textureLoader.height, depth, l_dst, sliceIndex, mipIndex, l_cmpBytes, l_isBc3);
			if (l_tbSub) g_wyTbGpuMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - l_tbGpuT0).count();
			if (l_gpuOk && WyBcGpu_VerifyRequested())
			{
				static std::mutex s_verMtx;
				static uint64 s_verMask = 0;
				const uint32 l_dimBit = (dim == Latte::E_DIM::DIM_2D) ? 0u : ((dim == Latte::E_DIM::DIM_2D_ARRAY) ? 1u : 2u);
				const uint32 l_fmtBit = (format == Latte::E_GX2SURFFMT::BC1_UNORM) ? 0u :
					((format == Latte::E_GX2SURFFMT::BC1_SRGB) ? 1u :
					((format == Latte::E_GX2SURFFMT::BC3_UNORM) ? 2u : 3u));
				const uint64 l_key = 1ull << (l_dimBit * 4u + l_fmtBit);
				bool l_doVerify = false;
				if (mipIndex == 0 && sliceIndex == 0 && textureLoader.width >= 4 && textureLoader.height >= 4)
				{
					std::lock_guard<std::mutex> lk(s_verMtx);
					if ((s_verMask & l_key) == 0)
					{
						s_verMask |= l_key;
						l_doVerify = true;
					}
				}
				if (l_doVerify)
				{
					std::vector<uint8> l_cpuGold(imageSize);
					texDecoder->decode(&textureLoader, l_cpuGold.data());
					g_renderer->texture_verifyBcGpuSlice(tex, textureLoader.width, textureLoader.height, sliceIndex, mipIndex, l_cpuGold.data(), imageSize);
				}
			}
			if (l_b1pOuter)
			{
				extern void WyB1ProfAddDecodeUpload(uint64 decTsc, uint64 upTsc);
				WyB1ProfAddDecodeUpload(l_d1 - l_d0, PPCTimer_getRawTsc() - l_d1);
			}
			if (l_gpuOk)
			{
				if (l_tbSub) g_wyTbGpuCnt++;
				return LatteTextureUploadResult::Uploaded;
			}
		}
	}
	if (l_tbSub) g_wyTbCpuCnt++;

	uint8* pixelData = nullptr;
	uint64 l_b1ZcTsc = 0;
	if (!tex->overwriteInfo.hasFormatOverwrite && !tex->overwriteInfo.hasResolutionOverwrite && !textureLoader.dump)
	{
		const uint64 l_z0 = l_b1pOuter ? PPCTimer_getRawTsc() : 0;
		pixelData = (uint8*)g_renderer->texture_beginZeroCopyUpload(tex, imageSize);
		if (l_b1pOuter) l_b1ZcTsc = PPCTimer_getRawTsc() - l_z0;
	}
	if (!pixelData)
		pixelData = (uint8*)g_renderer->texture_acquireTextureUploadBuffer(imageSize);
	if (l_b1pOuter) WyB1ProfAddRelSub(l_b1AlcTsc, l_b1ZcTsc);
	// decode texture (if data is required)
#ifdef BENCHMARK_TEXTURE_DECODING
	LARGE_INTEGER benchmark_begin;
	LARGE_INTEGER benchmark_end;
	LARGE_INTEGER benchmark_freq;
	QueryPerformanceCounter(&benchmark_begin);
#endif
	extern bool WyB1ProfEnabled();
	extern void WyB1ProfAddDecodeUpload(uint64 decTsc, uint64 upTsc);
	const bool l_b1p = WyB1ProfEnabled();
	uint64 l_b1DecTsc = 0;
	if (tex->overwriteInfo.hasFormatOverwrite == false)
	{
		const uint64 l_d0 = l_b1p ? PPCTimer_getRawTsc() : 0;
		texDecoder->decode(&textureLoader, pixelData);
		if (l_b1p) l_b1DecTsc = PPCTimer_getRawTsc() - l_d0;
	}
	textureLoader.wyDiagTrackReads = false;
	if (out)
	{
		out->readAttempted = wyTrackReads;
		out->readTracked = wyTrackReads && textureLoader.wyDiagReadHasAny && !textureLoader.wyDiagReadUntracked && (textureLoader.wyDiagReadPathMask & 4) == 0;
		out->readPathMask = textureLoader.wyDiagReadPathMask;
		out->readOps = (uint32)std::min<uint64>(textureLoader.wyDiagReadOps, 0xFFFFFFFFull);
		out->readMin = textureLoader.wyDiagReadMin;
		out->readMaxExclusive = textureLoader.wyDiagReadMaxExclusive;
		out->readOverrunOps = (uint32)std::min<uint64>(textureLoader.wyDiagReadOverrunOps, 0xFFFFFFFFull);
		out->readMaxOverrun = textureLoader.wyDiagReadMaxExclusive > sourceSize ? (textureLoader.wyDiagReadMaxExclusive - sourceSize) : 0;
		out->firstOverrunStart = textureLoader.wyDiagFirstOverrunStart;
		out->firstOverrunEnd = textureLoader.wyDiagFirstOverrunEnd;
		out->readSpan = (textureLoader.wyDiagReadMaxExclusive >= textureLoader.wyDiagReadMin && textureLoader.wyDiagReadMin != 0xFFFFFFFFu)
			? (textureLoader.wyDiagReadMaxExclusive - textureLoader.wyDiagReadMin) : 0;
	}
#ifdef BENCHMARK_TEXTURE_DECODING
	QueryPerformanceCounter(&benchmark_end);
	QueryPerformanceFrequency(&benchmark_freq);
	uint64 benchmarkResultMicroSeconds = (benchmark_end.QuadPart - benchmark_begin.QuadPart) * 1000000ULL / benchmark_freq.QuadPart;
	textureDecodeBenchmark_perFormatSum[(int)tex->format & 0x3F] += benchmarkResultMicroSeconds;
	textureDecodeBenchmark_totalSum += benchmarkResultMicroSeconds;
	cemuLog_log(LogType::Force, "TexDecode {:04}x{:04}x{:04} Fmt {:04x} Dim {} TileMode {:02x} Took {:03}.{:03}ms Sum(format) {:06}ms Sum(total) {:06}ms", textureLoader.width, textureLoader.height, textureLoader.surfaceInfoDepth, (int)tex->format, (int)tex->dim, textureLoader.tileMode, (uint32)(benchmarkResultMicroSeconds / 1000ULL), (uint32)(benchmarkResultMicroSeconds % 1000ULL), (uint32)(textureDecodeBenchmark_perFormatSum[tex->gx2Format & 0x3F] / 1000ULL), (uint32)(textureDecodeBenchmark_totalSum / 1000ULL));
#endif

	// convert texture to RGBA when dumping is enabled
	if (textureLoader.dump)
	{
		for (sint32 y = 0; y < textureLoader.height; y++)
		{
			sint32 pixelOffset = (y * textureLoader.width) * 4;
			uint8* pixelOutput = textureLoader.dumpRGBA + pixelOffset;
			for (sint32 x = 0; x < textureLoader.width; x++)
			{
				uint8* blockData = LatteTextureLoader_GetInput(&textureLoader, x, y);
				texDecoder->decodePixelToRGBA(blockData, pixelOutput, x % textureLoader.stepX, y % textureLoader.stepY);
				pixelOutput += 4;
			}
		}
	}

	// update texture data offsets and hashes
	// this has to be done before the texture data is decoded & uploaded to prevent a race condition where updates during upload are missed
	if ((mipIndex == 0 && sliceIndex == 0) || (tex->texDataPtrLow == 0 && tex->texDataPtrHigh == 0))
	{
		tex->texDataPtrLow = physImagePtr + textureLoader.minOffsetOutdated; // always zero
		tex->texDataPtrHigh = physImagePtr + textureLoader.maxOffsetOutdated; // currently set to surface size
		LatteTC_ResetTextureChangeTracker(tex, true);
	}
	// load slice
	//debug_printf("[Load Slice] Addr: %08x MIP: %02d Slice: %02d Res %04x/%04x Texel Res %04x/%04x Fmt %04x Tm %d\n", textureLoader.physAddress, mipIndex, sliceIndex, textureLoader.width, textureLoader.height, textureLoader.texelCountX, textureLoader.texelCountY, (int)format, tileMode);
	const uint64 l_u0 = l_b1p ? PPCTimer_getRawTsc() : 0;
	const LatteTextureUploadResult l_loadResult = LatteTextureLoader_loadTextureDataIntoSlice(tex, textureLoader.width, textureLoader.height, depth, mipLevels, pixelData, sliceIndex, mipIndex, imageSize, texDecoder->getBytesPerTexel(&textureLoader), out);
	if (l_b1p) WyB1ProfAddDecodeUpload(l_b1DecTsc, PPCTimer_getRawTsc() - l_u0);
	if (out)
	{
		out->uploadResult = l_loadResult == LatteTextureUploadResult::Uploaded ? 1 : (l_loadResult == LatteTextureUploadResult::Cleared ? 2 : (l_loadResult == LatteTextureUploadResult::Skipped ? 3 : 4));
		if (l_loadResult != LatteTextureUploadResult::Uploaded)
			out->payloadSkipMask |= 4u;
	}
	if (wyLogMip && out)
	{
		static std::atomic<uint32> s_wyDiagMipLogCount{ 0 };
		uint32 l_logIdx = s_wyDiagMipLogCount.load(std::memory_order_relaxed);
		const bool l_force = tex->wyDiagRecreateOfId != 0 && tex->wyDiagRecreateSameKey;
		bool l_allow = l_force;
		if (!l_allow && l_logIdx < 20000)
		{
			uint32 l_old = s_wyDiagMipLogCount.fetch_add(1, std::memory_order_relaxed);
			l_allow = l_old < 20000;
			if (!l_allow)
				l_logIdx = s_wyDiagMipLogCount.load(std::memory_order_relaxed);
		}
		if (l_allow)
		{
			const char* l_resName = out->uploadResult == 1 ? "uploaded" : (out->uploadResult == 2 ? "cleared" : (out->uploadResult == 3 ? "skipped" : "error"));
			const char* l_pathName = LatteTextureLoader_WyDiagPathName(out->readPathMask);
			const uint64 l_srcHashVal = (wyDiagOutHash != nullptr) ? *wyDiagOutHash : 0;
			const uint32 l_srcBytesVal = (wyDiagOutHashBytes != nullptr) ? *wyDiagOutHashBytes : 0;
			cemuLog_log(LogType::Force, "AndWellUTexDiagMip: id={} recreateOf={} sameKey={} reload={} slice={} mip={} fmt={:04x} dim={} texWHtD={}x{}x{} mips={} mipWHtD={}x{}x{} blkW={}x{} pitch={} surfH={} surfD={} bpp={} step={}x{} tileReq={:02x} tileEff={:02x} swz={:02x} pipeSW={} bankSW={} levelOff={:08x} phys={:08x} physMip={:08x} srcOff={:08x} srcSize={} imgSize={} texLow={:08x} texHigh={:08x} decoder={} path={} readAttempt={} readTracked={} readOps={} readMin={} readMaxExcl={} readSpan={} overrunOps={} firstOvStart={} firstOvEnd={} srcHash={:016x} srcBytes={} srcSkip={} payHash={:016x} payBytes={} paySkip={} result={}",
				tex->wyDiagId, tex->wyDiagRecreateOfId, tex->wyDiagRecreateSameKey ? 1 : 0, tex->reloadCount,
				sliceIndex, mipIndex, (uint32)format, (uint32)dim, width, height, depth, mipLevels,
				textureLoader.width, textureLoader.height, textureLoader.surfaceInfoDepth,
				(textureLoader.width + textureLoader.stepX - 1) / textureLoader.stepX,
				(textureLoader.height + textureLoader.stepY - 1) / textureLoader.stepY,
				textureLoader.pitch, textureLoader.surfaceInfoHeight, textureLoader.surfaceInfoDepth, textureLoader.bpp,
				textureLoader.stepX, textureLoader.stepY, (uint32)tileMode, (uint32)textureLoader.tileMode, swizzle,
				textureLoader.pipeSwizzle, textureLoader.bankSwizzle, textureLoader.levelOffset,
				physImagePtr, physMipPtr, sourceOffset, sourceSize, imageSize,
				tex->texDataPtrLow, tex->texDataPtrHigh, out->decoderName ? out->decoderName : "unknown", l_pathName,
				out->readAttempted ? 1 : 0, out->readTracked ? 1 : 0, out->readOps,
				out->readMin == 0xFFFFFFFFu ? 0xFFFFFFFFu : out->readMin, out->readMaxExclusive, out->readSpan,
				out->readOverrunOps, out->firstOverrunStart, out->firstOverrunEnd,
				l_srcHashVal, l_srcBytesVal, out->srcSkipMask,
				out->payloadHash, out->payloadBytes, out->payloadSkipMask, l_resName);
		}
		else
		{
			tex->wyDiagTraceDroppedMipLines++;
		}
	}
	// write texture dump
	if (textureLoader.dump)
	{
		fs::path path = ActiveSettings::GetUserDataPath("dump/textures");
		path /= fmt::format("{:08x}_fmt{:04x}_slice{:d}_mip{:02d}_{:d}x{:d}_tm{:02d}.tga", physImagePtr, (uint32)tex->format, sliceIndex, mipIndex, tex->width, tex->height, tileMode);
		tga_write_rgba(path, textureLoader.width, textureLoader.height, textureLoader.dumpRGBA);
		free(textureLoader.dumpRGBA);
	}
	// clean up
	g_renderer->texture_releaseTextureUploadBuffer(pixelData);
	catchOpenGLError();
	return l_loadResult;
}

// optimized for linear tiling. Automatically handles block compressed formats
template<typename TTexelCopyType>
void optimizedLinearReadbackWriteLoop(LatteTextureLoaderCtx* textureLoader, uint8* linearPixelData, uint32 sourcePitch)
{
	const uint32 bpp = sizeof(TTexelCopyType) * 8;
	sint32 copyWidth = textureLoader->width;
	sint32 copyHeight = textureLoader->height;
	if (textureLoader->stepX == 4)
	{
		// compressed format
		copyWidth = (copyWidth + 3) / 4;
		copyHeight = (copyHeight + 3) / 4;
	}
	for (sint32 y = 0; y < copyHeight; y++)
	{
		TTexelCopyType* rowPixelData = (TTexelCopyType*)(linearPixelData + y * sourcePitch);
		TTexelCopyType* blockData = (TTexelCopyType*)LatteTextureLoader_getInputLinearOptimized_(textureLoader, 0, y, 1, 1, bpp, textureLoader->sliceIndex, 1, 0, textureLoader->pitch, textureLoader->surfaceInfoHeight);
		if constexpr (sizeof(TTexelCopyType) == 4)
		{
			memcpy_dwords(blockData, rowPixelData, copyWidth);
		}
		else
		{
			for (sint32 x = 0; x < copyWidth; x++)
			{
				*blockData = *rowPixelData;
				rowPixelData++;
				blockData++;
			}
		}
	}
}

struct alignas(16) Block16
{
	uint64 data[2];
};

void LatteTextureLoader_writeReadbackTextureToMemory(LatteTextureDefinition* textureData, uint32 sliceIndex, uint32 mipIndex, uint8* linearPixelData, uint32 sourceRowPitch)
{
	LatteTextureLoaderCtx textureLoader = { 0 };
	LatteTextureLoader_begin(&textureLoader, sliceIndex, mipIndex, textureData->physAddress, textureData->physMipAddress, textureData->format, textureData->dim, textureData->width, textureData->height, textureData->depth, textureData->mipLevels, textureData->pitch, textureData->tileMode, textureData->swizzle);

	if (textureLoader.physAddress == MPTR_NULL)
	{
		cemuLog_log(LogType::Force, "_writeReadbackTextureToMemory(): Texture has invalid address");
		return;
	}

	cemuLog_log(LogType::TextureReadback, "[TextureReadback-Write] PhysAddr {:08x} Res {}x{} Fmt {} Slice {} Mip {}", textureData->physAddress, textureData->width, textureData->height, textureData->format, sliceIndex, mipIndex);

	Latte::E_HWFMT hwFormat = Latte::GetHWFormat(textureData->format);
	if (textureData->tileMode == Latte::E_HWTILEMODE::TM_LINEAR_ALIGNED)
	{
		switch (textureLoader.bpp)
		{
		case 8:
			optimizedLinearReadbackWriteLoop<uint8>(&textureLoader, linearPixelData, sourceRowPitch);
			break;
		case 16:
			optimizedLinearReadbackWriteLoop<uint16>(&textureLoader, linearPixelData, sourceRowPitch);
			break;
		case 32:
			optimizedLinearReadbackWriteLoop<uint32>(&textureLoader, linearPixelData, sourceRowPitch);
			break;
		case 64:
			optimizedLinearReadbackWriteLoop<uint64>(&textureLoader, linearPixelData, sourceRowPitch);
			break;
		case 128:
			optimizedLinearReadbackWriteLoop<Block16>(&textureLoader, linearPixelData, sourceRowPitch);
			break;
		default:
			UNREACHABLE;
		}
		return;
	}
	// generic and slow decode loops
	if (hwFormat == Latte::E_HWFMT::HWFMT_8_8_8_8 || hwFormat == Latte::E_HWFMT::HWFMT_2_10_10_10)
	{
		// used in Bayonetta 2 and Color Splash
		for (sint32 y = 0; y < textureLoader.height; y++)
		{
			uint8* pixelInput = linearPixelData + y * sourceRowPitch;
			for (sint32 x = 0; x < textureLoader.width; x++)
			{
				uint8* outputData = LatteTextureLoader_GetInput(&textureLoader, x, y);
				*(uint32*)(outputData + 0) = *(uint32*)pixelInput;
				pixelInput += 4;
			}
		}
	}
	else if (textureData->format == Latte::E_GX2SURFFMT::R16_FLOAT)
	{
		// used in Xenoblade Chronicles X
		for (sint32 y = 0; y < textureLoader.height; y++)
		{
			uint8* pixelInput = linearPixelData + y * sourceRowPitch;
			for (sint32 x = 0; x < textureLoader.width; x++)
			{
				uint8* outputData = LatteTextureLoader_GetInput(&textureLoader, x, y);
				*(uint16*)(outputData + 0) = *(uint16*)pixelInput;
				pixelInput += 2;
			}
		}
	}
	else if (hwFormat == Latte::E_HWFMT::HWFMT_32_FLOAT)
	{
		// required by Wind Waker for direct access to depth buffer
		// Bayonetta 2 also uses this but it converts the depth buffer to a color texture first
		for (sint32 y = 0; y < textureLoader.height; y++)
		{
			uint8* pixelInput = linearPixelData + y * sourceRowPitch;
			for (sint32 x = 0; x < textureLoader.width; x++)
			{
				uint8* outputData = LatteTextureLoader_GetInput(&textureLoader, x, y);
				*(uint32*)(outputData + 0) = *(uint32*)pixelInput;
				pixelInput += 4;
			}
		}
	}
	else if (hwFormat == Latte::E_HWFMT::HWFMT_8_24)
	{
		// D24_S8_UNORM: guest layout packs 24-bit depth in low bits and 8-bit stencil in the high byte
		for (sint32 y = 0; y < textureLoader.height; y++)
		{
			uint8* pixelInput = linearPixelData + y * sourceRowPitch;
			for (sint32 x = 0; x < textureLoader.width; x++)
			{
				uint8* outputData = LatteTextureLoader_GetInput(&textureLoader, x, y);
				*(uint32*)(outputData + 0) = *(uint32*)pixelInput;
				pixelInput += 4;
			}
		}
	}
	else if (hwFormat == Latte::E_HWFMT::HWFMT_X24_8_32_FLOAT)
	{
		// D32_S8_FLOAT: guest layout packs 32-bit float depth in low dword and 8-bit stencil at bit 32
		for (sint32 y = 0; y < textureLoader.height; y++)
		{
			uint8* pixelInput = linearPixelData + y * sourceRowPitch;
			for (sint32 x = 0; x < textureLoader.width; x++)
			{
				uint8* outputData = LatteTextureLoader_GetInput(&textureLoader, x, y);
				*(uint64*)(outputData + 0) = *(uint64*)pixelInput;
				pixelInput += 8;
			}
		}
	}
	else
	{
		cemuLog_logDebug(LogType::Force, "Texture readback unsupported format {:04x} for tileMode 0x{:02x}", (uint32)textureData->format, textureData->tileMode);
	}

}

void LatteTextureLoader_estimateAccessedDataRange(LatteTexture* texture, sint32 sliceIndex, sint32 mipIndex, uint32& addrStart, uint32& addrEnd)
{
	LatteTextureLoaderCtx textureLoader = { 0 };
	LatteTextureLoader_begin(&textureLoader, sliceIndex, mipIndex, texture->physAddress, texture->physMipAddress, texture->format, texture->dim, texture->width, texture->height, texture->depth, texture->mipLevels, texture->pitch, texture->tileMode, texture->swizzle);

	cemu_assert_debug(textureLoader.width > 0);
	cemu_assert_debug(textureLoader.height > 0);

	// estimate data range by checking addresses of corner pixels
	// this isn't very reliable, find a better solution
	uint32 estimatedMinAddr = 0xFFFFFFFF;
	uint32 estimatedMaxAddr = 0x00000000;
	uint32 tempAddr;
	tempAddr = memory_getVirtualOffsetFromPointer(LatteTextureLoader_GetInput(&textureLoader, 0, 0));
	estimatedMinAddr = std::min(estimatedMinAddr, tempAddr);
	estimatedMaxAddr = std::max(estimatedMaxAddr, tempAddr);
	tempAddr = memory_getVirtualOffsetFromPointer(LatteTextureLoader_GetInput(&textureLoader, textureLoader.width - 1, 0));
	estimatedMinAddr = std::min(estimatedMinAddr, tempAddr);
	estimatedMaxAddr = std::max(estimatedMaxAddr, tempAddr);
	tempAddr = memory_getVirtualOffsetFromPointer(LatteTextureLoader_GetInput(&textureLoader, 0, textureLoader.height - 1));
	estimatedMinAddr = std::min(estimatedMinAddr, tempAddr);
	estimatedMaxAddr = std::max(estimatedMaxAddr, tempAddr);
	tempAddr = memory_getVirtualOffsetFromPointer(LatteTextureLoader_GetInput(&textureLoader, textureLoader.width - 1, textureLoader.height - 1));
	estimatedMinAddr = std::min(estimatedMinAddr, tempAddr);
	estimatedMaxAddr = std::max(estimatedMaxAddr, tempAddr);

	addrStart = estimatedMinAddr;
	addrEnd = estimatedMaxAddr;
}

// AndWellU fix15j-diag: recompute the same source fingerprint at delete time (same loader address math,
// same metadata order, same slice/mip traversal as LatteTexture_ReloadData). Observation only.
bool LatteTexture_WyDiagHashCurrentSource(LatteTexture* texture, uint64& outHash, uint32& outBytes)
{
	outHash = 14695981039346656037ULL;
	outBytes = 0;
	if (!texture || !LatteTexture_WyDiagEnabled())
		return false;
	uint64 h = 14695981039346656037ULL;
	uint32 bytes = 0;
	bool allOk = true;
	auto hashSlice = [&](sint32 sliceIndex, sint32 mipIndex)
	{
		if (!allOk)
			return;
		LatteTextureLoaderCtx textureLoader = { 0 };
		LatteTextureLoader_begin(&textureLoader, sliceIndex, mipIndex, texture->physAddress, texture->physMipAddress, texture->format, texture->dim, texture->width, texture->height, texture->depth, texture->mipLevels, texture->pitch, texture->tileMode, texture->swizzle);
		uint32 sourceOffset = memory_getVirtualOffsetFromPointer(textureLoader.inputData);
		uint32 sourceSize = (uint32)std::max<sint32>(0, textureLoader.maxOffsetOutdated);
		if (sourceSize == 0)
			return;
		if (sourceSize > 4u * 1024u * 1024u || bytes > 4u * 1024u * 1024u - sourceSize)
		{
			allOk = false;
			return;
		}
		uint32 sourceRegionEnd = 0;
		bool inTextureRam = LatteTextureLoader_IsSourceInRam(sourceOffset, sourceSize, sourceRegionEnd);
		bool sourceRangeOverflows = sourceOffset != 0 && sourceSize > sourceRegionEnd - std::min(sourceOffset, sourceRegionEnd);
		if (!inTextureRam || sourceRangeOverflows || !memory_isAddressRangeAccessible(sourceOffset, sourceSize))
		{
			allOk = false;
			return;
		}
		h = WyDiagFnvU32(h, (uint32)sliceIndex);
		h = WyDiagFnvU32(h, (uint32)mipIndex);
		h = WyDiagFnvU32(h, (uint32)texture->dim);
		h = WyDiagFnvU32(h, (uint32)texture->format);
		h = WyDiagFnvU32(h, (uint32)texture->width);
		h = WyDiagFnvU32(h, (uint32)texture->height);
		h = WyDiagFnvU32(h, (uint32)texture->depth);
		h = WyDiagFnvU32(h, (uint32)texture->mipLevels);
		h = WyDiagFnvU32(h, (uint32)texture->pitch);
		h = WyDiagFnvU32(h, (uint32)texture->swizzle);
		h = WyDiagFnvU32(h, (uint32)texture->tileMode);
		h = WyDiagFnvU32(h, sourceSize);
		h = WyDiagFnvBytes(h, (const uint8*)textureLoader.inputData, sourceSize);
		bytes += sourceSize;
	};
	for (sint32 mip = 0; mip < texture->mipLevels; mip++)
	{
		if (texture->dim == Latte::E_DIM::DIM_2D_ARRAY || texture->dim == Latte::E_DIM::DIM_2D_ARRAY_MSAA)
		{
			sint32 numSlices = std::max(texture->depth, 1);
			for (sint32 s = 0; s < numSlices; s++)
				hashSlice(s, mip);
		}
		else if (texture->dim == Latte::E_DIM::DIM_CUBEMAP)
		{
			sint32 numFullCubeMaps = texture->depth / 6;
			for (sint32 s = 0; s < numFullCubeMaps * 6; s++)
				hashSlice(s, mip);
		}
		else if (texture->dim == Latte::E_DIM::DIM_3D)
		{
			sint32 mipDepth = std::max(texture->depth >> mip, 1);
			for (sint32 s = 0; s < mipDepth; s++)
				hashSlice(s, mip);
		}
		else
		{
			hashSlice(0, mip);
		}
	}
	if (!allOk || bytes == 0)
		return false;
	outHash = h;
	outBytes = bytes;
	return true;
}
