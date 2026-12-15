#include "Cafe/HW/Latte/Core/LatteTextureLoader.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "Cafe/HW/MMU/MMU.h"
#include "config/ActiveSettings.h"
#include "Cafe/CafeSystem.h"
#include "util/helpers/helpers.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

//#define BENCHMARK_TEXTURE_DECODING		// if defined, time it takes to decode textures will be measured and logged to log.txt

#ifdef BENCHMARK_TEXTURE_DECODING
uint64 textureDecodeBenchmark_perFormatSum[0x40] = { 0 }; // duration sum per texture format (hw format) - in microseconds
uint64 textureDecodeBenchmark_totalSum = 0;
#endif

// EzLang: single-shot, address-targeted texture dump used by the text probe.
// When the target is non-zero only the texture uploaded at that physical address is decoded
// to RGBA and written out, and the dump switch turns itself off afterwards.
// EZ_TEXDUMP_LARGE makes it match any large texture instead of one address, because the atlas
// address reported by the draw probe does not necessarily equal the address the loader sees.
#define EZ_TEXDUMP_LARGE 0xFFFFFFFFu
static std::atomic<uint32> s_ezlangTexDumpTarget{ 0 };

// Rolling record of texture uploads, so the probe can tell whether the atlas goes through
// this path at all and under which address/size/tile mode.
struct EzLangTexRec
{
	uint32 addr;
	uint32 width;
	uint32 height;
	uint32 tileMode;
	uint32 format;
};
static EzLangTexRec s_ezlangTexRec[1024];
static std::atomic<uint32> s_ezlangTexRecCount{ 0 };
static std::atomic<uint32> s_ezlangDumpsDone{ 0 };

static bool EzLang_RecordTexUpload(uint32 addr, uint32 width, uint32 height, uint32 tileMode, uint32 format)
{
	// 字图集可能不是 macro tiled，也可能很小，所以这里只挡"不可能是字库"的东西：
	// 尺寸过小（图标/遮罩）和 1080p 级的画面帧由调用方的尺寸门槛处理。
	if (width < 256 && height < 256)
		return false;
	uint32 slot = s_ezlangTexRecCount.load();
	for (uint32 i = 0; i < slot; i++)
	{
		if (s_ezlangTexRec[i].addr == addr)
			return false;
	}
	if (slot >= 1024)
		return false;
	if (s_ezlangTexRecCount.compare_exchange_strong(slot, slot + 1))
	{
		s_ezlangTexRec[slot].addr = addr;
		s_ezlangTexRec[slot].width = width;
		s_ezlangTexRec[slot].height = height;
		s_ezlangTexRec[slot].tileMode = tileMode;
		s_ezlangTexRec[slot].format = format;
		return true;
	}
	return false;
}

bool EzLang_HasTexDumpTarget()
{
	return s_ezlangTexDumpTarget.load() != 0;
}

// ---------------------------------------------------------------------------
// EzLang glyph patch
//
// The game re-decodes and re-uploads its font atlas from guest memory on every
// frame.  That gives us a clean injection point: after the atlas is decoded but
// before it is handed to the GPU we overlay our own glyph bitmaps on top of it.
// Guest memory and the host texture cache stay untouched, and characters the
// game already has keep their original shapes.
//
// File format (<external files>/ezlang_glyph_patch.bin, little endian):
//   char magic[4] = "EZGP"
//   u32 version   = 1 or 2
//   u32 count
//   v1 entry: { u32 addr, u32 x, u32 y, u32 w, u32 h, u8 alpha[w*h] }  (white RGB + alpha)
//   v2 entry: { u32 addr, u32 x, u32 y, u32 w, u32 h, u8 mode, data }
//             mode 0: alpha[w*h]  -> white RGB + alpha
//             mode 1: rgba[w*h*4] -> full RGBA override
// ---------------------------------------------------------------------------
struct EzLangGlyphPatch
{
	uint32 addr;
	uint32 x, y, w, h;
	bool rgba = false;
	std::vector<uint8> alpha;
};

static std::vector<EzLangGlyphPatch> s_ezlangGlyphs;
static std::atomic<bool> s_ezlangGlyphsLoaded{ false };
static std::atomic<uint32> s_ezlangGlyphHits{ 0 };

static const char* EzLang_GlyphPatchPaths[] = {
	"/sdcard/Android/data/dev.andwellu.emulator.debug/files/ezlang_glyph_patch.bin",
	"/sdcard/Android/data/dev.andwellu.emulator/files/ezlang_glyph_patch.bin",
};

static void EzLang_LoadGlyphPatches()
{
	s_ezlangGlyphsLoaded.store(true);
	FILE* f = nullptr;
	for (const char* p : EzLang_GlyphPatchPaths)
	{
		f = fopen(p, "rb");
		if (f)
			break;
	}
	if (!f)
	{
		cemuLog_log(LogType::Force, "EzLang: no glyph patch file found, atlas left untouched");
		return;
	}
	char magic[4] = {};
	uint32 version = 0, count = 0;
	if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "EZGP", 4) != 0 ||
		fread(&version, 4, 1, f) != 1 || (version != 1 && version != 2) ||
		fread(&count, 4, 1, f) != 1 || count == 0 || count > 8192)
	{
		fclose(f);
		cemuLog_log(LogType::Force, "EzLang: glyph patch file has a bad header");
		return;
	}
	s_ezlangGlyphs.reserve(count);
	for (uint32 i = 0; i < count; i++)
	{
		EzLangGlyphPatch g;
		if (fread(&g.addr, 4, 1, f) != 1 || fread(&g.x, 4, 1, f) != 1 ||
			fread(&g.y, 4, 1, f) != 1 || fread(&g.w, 4, 1, f) != 1 || fread(&g.h, 4, 1, f) != 1)
			break;
		if (g.w == 0 || g.h == 0 || g.w > 4096 || g.h > 4096)
			break;
		uint8 mode = 0;
		if (version == 2 && fread(&mode, 1, 1, f) != 1)
			break;
		g.rgba = (mode == 1);
		size_t need = (size_t)g.w * g.h * (g.rgba ? 4 : 1);
		g.alpha.resize(need);
		if (fread(g.alpha.data(), 1, need, f) != need)
			break;
		s_ezlangGlyphs.push_back(std::move(g));
	}
	fclose(f);
	cemuLog_log(LogType::Force, "EzLang: loaded {} glyph patches (v{})", (uint32)s_ezlangGlyphs.size(), version);
}

// Optional decoded-texture dump: list of physical addresses in ezlang_texdump.txt,
// one hex address per line. Each matching upload writes its decoded RGBA8 pixels
// (plus an 8 byte w/h header) to ezlang_tex_<addr>.rgba once per process.
// Lets us look at BC2 UI textures whose Cemu-side dump is broken.
static void EzLang_MaybeLinearDump(uint32 addr, uint32 width, uint32 height, uint8* pixelData)
{
	static std::vector<uint32> s_addrs;
	static bool s_init = false;
	static std::unordered_map<uint32, int> s_done;
	if (!s_init)
	{
		s_init = true;
		FILE* f = fopen("/sdcard/Android/data/dev.andwellu.emulator.debug/files/ezlang_texdump.txt", "r");
		if (f)
		{
			char line[64];
			while (fgets(line, sizeof(line), f))
			{
				uint32 a = 0;
				if (sscanf(line, "%x", &a) == 1 && a != 0)
					s_addrs.push_back(a);
			}
			fclose(f);
			cemuLog_log(LogType::Force, "EzLang: {} linear texture dumps requested", (uint32)s_addrs.size());
		}
	}
	if (s_addrs.empty())
		return;
	bool want = false;
	for (uint32 a : s_addrs)
		if (a == addr)
			want = true;
	if (!want || s_done[addr] >= 1)
		return;
	s_done[addr]++;
	char path[256];
	snprintf(path, sizeof(path), "/sdcard/Android/data/dev.andwellu.emulator.debug/files/ezlang_tex_%08x.rgba", addr);
	FILE* out = fopen(path, "wb");
	if (!out)
		return;
	uint32 hdr[2] = { width, height };
	fwrite(hdr, 4, 2, out);
	fwrite(pixelData, 1, (size_t)width * height * 4, out);
	fclose(out);
	cemuLog_log(LogType::Force, "EzLang: linear dump {}x{} -> {}", width, height, path);
}

// The font atlas is uploaded as HWFMT_8_8_8_8 (RGBA8), four bytes per texel, and the
// glyph coverage lives in alpha with RGB pinned to white - which is why the dumped
// atlas only shows up when alpha is used as the greyscale channel.
static void EzLang_ApplyGlyphPatches(uint32 addr, uint32 width, uint32 height, uint8* pixelData)
{
	if (s_ezlangGlyphs.empty())
		return;
	if (s_ezlangGlyphsLoaded.load() == false)
		return;
	uint32 applied = 0;
	for (const EzLangGlyphPatch& g : s_ezlangGlyphs)
	{
		// addr == 0 means "any atlas": the physical address the loader sees for the
		// font atlas does not always match the address it was dumped under, so the
		// entry can opt out of address matching and rely on format+size instead.
		if (g.addr != 0 && g.addr != addr)
			continue;
		applied++;
		for (uint32 gy = 0; gy < g.h; gy++)
		{
			uint32 py = g.y + gy;
			if (py >= height)
				break;
			uint8* row = pixelData + ((size_t)py * width) * 4;
			const uint8* src = g.alpha.data() + (size_t)gy * g.w * (g.rgba ? 4 : 1);
			for (uint32 gx = 0; gx < g.w; gx++)
			{
				uint32 px = g.x + gx;
				if (px >= width)
					break;
				uint8* p = row + px * 4;
				if (g.rgba)
				{
					p[0] = src[gx * 4 + 0];
					p[1] = src[gx * 4 + 1];
					p[2] = src[gx * 4 + 2];
					p[3] = src[gx * 4 + 3];
				}
				else
				{
					p[0] = 0xFF;
					p[1] = 0xFF;
					p[2] = 0xFF;
					p[3] = src[gx];
				}
			}
		}
	}
	if (applied)
		s_ezlangGlyphHits.fetch_add(applied);
}

// 每个纹理地址最多抓 4 版：字图集是"每帧重传同一块内存"，抓太少会只拿到未填充的首帧；
// 抓太多会让一个地址吃光整个预算，把别的候选挤掉。
static bool EzLang_DumpBudget(uint32 addr)
{
	static uint32 s_addr[160] = { 0 };
	static uint32 s_hits[160] = { 0 };
	static uint32 s_n = 0;
	for (uint32 i = 0; i < s_n; i++)
	{
		if (s_addr[i] == addr)
		{
			if (s_hits[i] >= 4)
				return false;
			s_hits[i]++;
			return true;
		}
	}
	if (s_n >= 160)
		return false;
	s_addr[s_n] = addr;
	s_hits[s_n] = 1;
	s_n++;
	return true;
}

void EzLang_SetTexDumpTarget(uint32 physAddr)
{
	s_ezlangTexDumpTarget.store(physAddr);
	s_ezlangDumpsDone.store(0);
	if (physAddr != 0)
	{
		std::error_code ec;
		fs::create_directories(ActiveSettings::GetUserDataPath("dump/textures"), ec);
	}
	ActiveSettings::EnableDumpTextures(physAddr != 0);
}

// Dumps the collected upload record to dump/texlog.txt and returns the path.
std::string EzLang_WriteTexLog()
{
	fs::path dir = ActiveSettings::GetUserDataPath("dump");
	std::error_code ec;
	fs::create_directories(dir, ec);
	fs::path path = dir / "texlog.txt";
	FILE* f = fopen(_pathToUtf8(path).c_str(), "w");
	if (f == nullptr)
		return std::string();
	uint32 count = s_ezlangTexRecCount.load();
	fprintf(f, "count %u\n", count);
	for (uint32 i = 0; i < count; i++)
		fprintf(f, "%08x %ux%u tm%02x fmt%04x\n", s_ezlangTexRec[i].addr, s_ezlangTexRec[i].width, s_ezlangTexRec[i].height, s_ezlangTexRec[i].tileMode, s_ezlangTexRec[i].format);
	fclose(f);
	return _pathToUtf8(path);
}

extern "C" void EzLang_SetTexDumpTargetAddr(unsigned int physAddr)
{
	EzLang_SetTexDumpTarget((uint32)physAddr);
}

extern "C" unsigned int EzLang_WriteTexLogAddr(char* buf, unsigned int bufLen)
{
	std::string path = EzLang_WriteTexLog();
	if (buf == nullptr || bufLen == 0)
		return (unsigned int)path.size();
	unsigned int copy = std::min<unsigned int>(bufLen - 1, (unsigned int)path.size());
	memcpy(buf, path.data(), copy);
	buf[copy] = 0;
	return copy;
}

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

	red[0] = ((float)(*(sint8*)(blockInput + 0)) + 128.0f) / 255.0f;
	red[1] = ((float)(*(sint8*)(blockInput + 1)) + 128.0f) / 255.0f;
	red[0] = (red[0] * 2.0f - 1.0f);
	red[1] = (red[1] * 2.0f - 1.0f);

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

	green[0] = ((float)(*(sint8*)(blockInput + 8)) + 128.0f) / 255.0f;
	green[1] = ((float)(*(sint8*)(blockInput + 9)) + 128.0f) / 255.0f;
	green[0] = (green[0] * 2.0f - 1.0f);
	green[1] = (green[1] * 2.0f - 1.0f);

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

void LatteTextureLoader_loadTextureDataIntoSlice(LatteTexture* hostTexture, sint32 width, sint32 height, sint32 depth, sint32 mipLevels, void* pixelData, sint32 sliceIndex, sint32 mipIndex, uint32 compressedImageSize)
{
	if (mipIndex == 0)
	{
		cemu_assert_debug(width == hostTexture->width);
		cemu_assert_debug(height == hostTexture->height);
		cemu_assert_debug(depth == hostTexture->depth);
	}
	cemu_assert_debug(mipLevels == hostTexture->mipLevels);
	if (hostTexture->overwriteInfo.hasResolutionOverwrite || hostTexture->overwriteInfo.hasFormatOverwrite)
	{
		// todo - ideally, we should scale/convert the data to the new format and resolution
		g_renderer->texture_clearSlice(hostTexture, sliceIndex, mipIndex);
	}
	else
	{
		g_renderer->texture_loadSlice(hostTexture, width, height, depth, pixelData, sliceIndex, mipIndex, compressedImageSize);
	}
}

static bool LatteTextureLoader_IsSourceInRam(uint32 offset, uint32 size, uint32& regionEnd)
{
	// Texture data may live in MEM2, MEM1 or the GPU-visible bucket/aperture
	// aliases. Anything else (low code caves, module text, the MEM1/MEM2 hole)
	// is not backed texture storage even if the MMU has a mapping for it.
	if (offset == 0)
	{
		regionEnd = 0x02000000;
		return false; // MPTR_NULL: no backing storage, keep the host texture untouched
	}
	// MEM2 is 0x10000000..0x50000000 (1 GiB), not just its first 256 MiB
	if (offset >= 0x10000000 && offset < 0x50000000) { regionEnd = 0x50000000; return true; }
	if (offset >= 0xF4000000 && offset < 0xF6000000) { regionEnd = 0xF6000000; return true; }
	if (offset >= 0xE0000000 && offset < 0xEA000000) { regionEnd = 0xEA000000; return true; }
	return false;
}

void LatteTextureLoader_UpdateTextureSliceData(LatteTexture* tex, uint32 sliceIndex, uint32 mipIndex, MPTR physImagePtr, MPTR physMipPtr, Latte::E_DIM dim, uint32 width, uint32 height, uint32 depth, uint32 mipLevels, uint32 pitch, Latte::E_HWTILEMODE tileMode, uint32 swizzle, bool dumpTex)
{
	LatteTextureLoaderCtx textureLoader = { 0 };

	Latte::E_GX2SURFFMT format = tex->format;
	LatteTextureLoader_begin(&textureLoader, sliceIndex, mipIndex, physImagePtr, physMipPtr, format, dim, width, height, depth, mipLevels, pitch, tileMode, swizzle);

	// enable texture dumping
	textureLoader.dump = ActiveSettings::DumpTexturesEnabled();
	const uint32 ezlangTarget = s_ezlangTexDumpTarget.load();
	EzLang_RecordTexUpload(physImagePtr, width, height, (uint32)tileMode, (uint32)format);
	if (textureLoader.dump && ezlangTarget != 0)
	{
		// EzLang targeted dump: either one exact address, or "everything that could be a glyph
		// atlas". 动态字图集每帧都会重传，所以这里不能只认第一次出现的地址 —— 每个地址
		// 允许抓几次，同时把 CG 的两个平面尺寸排除掉，剩下的方形/细长条才可能是字库。
		if (ezlangTarget == EZ_TEXDUMP_LARGE)
		{
			const bool plausible = (width >= 256 && height >= 128) &&
				!(width == 1920 && height == 1080) && !(width == 960 && height == 540) &&
				!(width == 1280 && height == 720) && !(width == 640 && height == 360);
			textureLoader.dump = plausible && EzLang_DumpBudget(physImagePtr);
		}
		else
			textureLoader.dump = (physImagePtr == ezlangTarget);
	}
	if (textureLoader.dump)
	{
		uint32 dumpSize = (((textureLoader.width + 4)&~4) * ((textureLoader.height + 4)&~4)) * 4;
		textureLoader.dumpRGBA = (uint8*)malloc(dumpSize);
		memset(textureLoader.dumpRGBA, 0x00, dumpSize);
	}

	// query texture decoder from renderer
	TextureDecoder* texDecoder = nullptr;
	texDecoder = g_renderer->texture_chooseDecodedFormat(format, tex->isDepth, dim, width, height);

	if (tex->isDataDefined == false)
	{
		tex->AllocateOnHost();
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
		return;

	textureLoader.decodedTexelCountX = texDecoder->getTexelCountX(&textureLoader);
	textureLoader.decodedTexelCountY = texDecoder->getTexelCountY(&textureLoader);

	// allocate memory for decoded texture
	uint32 imageSize = texDecoder->calculateImageSize(&textureLoader);
	// Reject textures whose source range is not backed by guest RAM. Some games
	// (and some uninitialised GX2 state) hand us addresses in the reserved hole
	// between MEM1 and MEM2; reading them would take down the Latte thread.
	uint32 sourceOffset = memory_getVirtualOffsetFromPointer(textureLoader.inputData);
	uint32 sourceSize = (uint32)std::max<sint32>(0, textureLoader.maxOffsetOutdated);
	// Rate limited upload log (per texture address): first 4 uploads, then every 300th
	{
		static std::unordered_map<uint32, uint32> s_uploadCount;
		static std::mutex s_uploadCountMtx;
		uint32 idx;
		{
			std::lock_guard<std::mutex> lock(s_uploadCountMtx);
			idx = s_uploadCount[physImagePtr]++;
		}
		if (idx < 4 || (idx % 300) == 0)
			if (cemuLog_spam()) cemuLog_log(LogType::Force, "TexUpload #{}: f={} {}x{} fmt={:04x} tile={:02x} pitch={} phys={:08x} mip={} slice={} srcOff={:08x} srcSize={} imgSize={} gpuUpdated={} obj={:p}",
				idx, LatteGPUState.frameCounter, width, height, (uint32)format, (uint32)tileMode, textureLoader.pitch, physImagePtr, mipIndex, sliceIndex, sourceOffset, sourceSize, imageSize, (int)tex->isUpdatedOnGPU, (void*)tex);
	}
	// A physical address of zero is a valid "texture not yet written" case in
	// several games; only reject non-zero ranges that are outside backed RAM.
	// Module text, low code caves and the MEM1/MEM2 hole can be MMU-mapped but
	// are not texture storage; a stale pointer there must not reach the decoder.
	uint32 sourceRegionEnd = 0;
	bool inTextureRam = LatteTextureLoader_IsSourceInRam(sourceOffset, sourceSize, sourceRegionEnd);
	bool sourceRangeOverflows = sourceOffset != 0 && sourceSize > sourceRegionEnd - std::min(sourceOffset, sourceRegionEnd);
	if (!inTextureRam || sourceRangeOverflows || !memory_isAddressRangeAccessible(sourceOffset, sourceSize))
	{
		static std::atomic<uint32> s_invalidTextureCount{0};
		uint32 invalidIndex = s_invalidTextureCount.fetch_add(1);
		if (cemuLog_spam()) cemuLog_log(LogType::Force, "TexUpload: skipping unbacked source #{} {}x{} fmt={:04x} tile={:02x} phys={:08x} srcOff={:08x} size={} ({} bytes)", invalidIndex, width, height, (uint32)format, (uint32)tileMode, physImagePtr, sourceOffset, sourceSize, imageSize);
		// Keep whatever the host texture already contains.
		return;
	}

	uint8* pixelData = (uint8*)g_renderer->texture_acquireTextureUploadBuffer(imageSize);
	// decode texture (if data is required)
#ifdef BENCHMARK_TEXTURE_DECODING
	LARGE_INTEGER benchmark_begin;
	LARGE_INTEGER benchmark_end;
	LARGE_INTEGER benchmark_freq;
	QueryPerformanceCounter(&benchmark_begin);
#endif
	if (tex->overwriteInfo.hasFormatOverwrite == false && tex->overwriteInfo.hasResolutionOverwrite == false)
	{
		texDecoder->decode(&textureLoader, pixelData);
	}
	// EzLang: overlay our glyphs on the game's font atlas right before upload.
	// Every decoder writes RGBA8 into pixelData no matter the source format, so this
	// works for the RGBA8 atlases as well as the BC2 (DXT3) UI textures.
	if (s_ezlangGlyphsLoaded.load() == false)
		EzLang_LoadGlyphPatches();
	EzLang_MaybeLinearDump(physImagePtr, textureLoader.width, textureLoader.height, pixelData);
	if (s_ezlangGlyphsLoaded.load() && !s_ezlangGlyphs.empty())
		EzLang_ApplyGlyphPatches(physImagePtr, textureLoader.width, textureLoader.height, pixelData);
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
	if (mipIndex == 0 || (tex->texDataPtrLow == 0 && tex->texDataPtrHigh == 0))
	{
		tex->texDataPtrLow = physImagePtr + textureLoader.minOffsetOutdated; // always zero
		tex->texDataPtrHigh = physImagePtr + textureLoader.maxOffsetOutdated; // currently set to surface size
		LatteTC_ResetTextureChangeTracker(tex, true);
	}
	// load slice
	//debug_printf("[Load Slice] Addr: %08x MIP: %02d Slice: %02d Res %04x/%04x Texel Res %04x/%04x Fmt %04x Tm %d\n", textureLoader.physAddress, mipIndex, sliceIndex, textureLoader.width, textureLoader.height, textureLoader.texelCountX, textureLoader.texelCountY, (int)format, tileMode);
	LatteTextureLoader_loadTextureDataIntoSlice(tex, textureLoader.width, textureLoader.height, depth, mipLevels, pixelData, sliceIndex, mipIndex, imageSize);
	// write texture dump
	if (textureLoader.dump)
	{
		// One-shot diagnostics: is there a CPU decoder at all, and what does the loader think
		// the surface looks like? Without a decoder decodePixelToRGBA is never called and the
		// dump stays black, which looks exactly like "the texture is empty".
		if (ezlangTarget != 0)
		{
			static std::atomic<uint32> s_ezlangDiagDone{ 0 };
			if (s_ezlangDiagDone.fetch_add(1) == 0)
			{
				fs::path diagPath = ActiveSettings::GetUserDataPath("dump");
				std::error_code ec;
				fs::create_directories(diagPath, ec);
				FILE* f = fopen(_pathToUtf8(diagPath / "texdiag.txt").c_str(), "a");
				if (f != nullptr)
				{
					fprintf(f, "addr=%08x w=%u h=%u fmt=%04x tm=%02x decoder=%d pitch=%u surfH=%u imgSize=%u slice=%u mip=%u\n",
						physImagePtr, textureLoader.width, textureLoader.height, (uint32)format, (uint32)tileMode,
						texDecoder != nullptr ? 1 : 0, textureLoader.pitch, textureLoader.surfaceInfoHeight, imageSize, sliceIndex, mipIndex);
					fclose(f);
				}
			}
		}
		// An upload can carry an empty allocation (the atlas is often allocated first and filled
		// a frame or two later), so only keep versions that actually contain pixels.
		bool nonEmpty = false;
		{
			const size_t n4 = (size_t)textureLoader.width * (size_t)textureLoader.height * 4;
			const uint8* src = textureLoader.dumpRGBA;
			for (size_t i = 0; i + 3 < n4; i += 4)
			{
				if ((src[i] | src[i + 1] | src[i + 2] | src[i + 3]) != 0)
				{
					nonEmpty = true;
					break;
				}
			}
		}
		if (nonEmpty)
		{
			static std::atomic<uint32> s_ezlangDumpSeq{ 0 };
			const uint32 seq = s_ezlangDumpSeq.fetch_add(1);
			fs::path path = ActiveSettings::GetUserDataPath("dump/textures");
			path /= fmt::format("{:08x}_fmt{:04x}_slice{:d}_mip{:02d}_{:d}x{:d}_tm{:02d}_v{:02d}.tga", physImagePtr, (uint32)tex->format, sliceIndex, mipIndex, tex->width, tex->height, tileMode, seq);
			tga_write_rgba(path, textureLoader.width, textureLoader.height, textureLoader.dumpRGBA);
		}
		free(textureLoader.dumpRGBA);
		textureLoader.dumpRGBA = nullptr;
		if (ezlangTarget != 0 && nonEmpty)
		{
			// EzLang probe dump: keep collecting for a while so later, fully populated versions
			// of the same texture are captured too.
			const uint32 done = s_ezlangDumpsDone.fetch_add(1) + 1;
			const uint32 limit = (ezlangTarget == EZ_TEXDUMP_LARGE) ? 220 : 16;
			if (done >= limit)
			{
				s_ezlangTexDumpTarget.store(0);
				ActiveSettings::EnableDumpTextures(false);
			}
		}
	}
	// clean up
	g_renderer->texture_releaseTextureUploadBuffer(pixelData);
	catchOpenGLError();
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
