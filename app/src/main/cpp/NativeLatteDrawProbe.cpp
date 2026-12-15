// Renderside probe for on-screen text.
//
// The guest message tables only carry strings, no coordinates: where a line ends up on
// screen only exists as the vertices that the UI code rebuilds every frame. So instead of
// asking OCR where the text landed, observe the draws themselves. For every small
// drawcall this records the bound texture size/format, the viewport, the screen space
// bounding box of the position attribute and the UV box, which together describe the rect
// a translation can be painted on.
//
// Diagnostic only: it accumulates a few lines per frame and hands them to Java on request.

#include <android/log.h>
#include <jni.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include "Common/MemPtr.h"
#include "Cafe/HW/Latte/Core/Latte.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/ISA/RegDefines.h"

namespace
{
	constexpr const char* LOG_TAG = "AndWellUDrawProbe";

	// 文字要能进日志得放开两处老条件：
	// 1) 原来这个上限名字叫 quad，实际拿去和 indexCount 比，超过 24 个字形的整行批次被当成
	//    场景几何扔掉；
	// 2) MT Framework 的字形走"一个四边形 + instanceCount=字数"的实例化画法，原来
	//    `instanceCount > 1` 直接 return 等于把文字全筛掉（真机实测：一帧 19 次绘制只有
	//    2 次进得来，kept 恒为 0，字图集规格一次都没采到）。
	constexpr uint32 MAX_INDEX_COUNT = 8192;
	constexpr size_t MAX_LOG_LINES = 1500;
	constexpr uint32 MAX_LARGE_LINES = 200; // 静态界面上"大块"里有文字，得放宽

	// Each distinct draw is reported once. Without this the video/background quads that
	// every frame re-issues would fill the log and hide the UI draws behind them.
	constexpr uint32 SEEN_CAPACITY = 64;
	uint32 s_seenAddr[SEEN_CAPACITY] = {};
	uint32 s_seenCount = 0;
	uint32 s_seenNext = 0;

	std::mutex s_mutex;
	std::string s_log;
	uint32 s_frame = 0xFFFFFFFFu;
	uint32 s_inFrame = 0;
	bool s_enabled = true;

	struct FrameStats
	{
		uint32 total = 0;   // every draw the guest issued
		uint32 small = 0;   // few enough vertices to be a glyph quad
		uint32 noPos = 0;   // position attribute not found / unreadable
		uint32 big = 0;     // covers a large part of the viewport
		uint32 kept = 0;    // reported
		uint32 inst = 0;    // 实例化批次（instanceCount>1）——MT Framework 的文字走这条
		uint32 vp854 = 0;   // draws seen at the 854x480 viewport (DRC / low res pass)
		uint32 vp1080 = 0;
	};

	FrameStats s_cur;
	uint32 s_summaryLines = 0;
	uint32 s_largeLines = 0;

	void AppendText(const std::string& text);

	void FlushStats()
	{
		if (s_cur.total == 0 || s_summaryLines >= 120)
			return;
		// Steady state frames are all the same full screen blits; sampling them every
		// frame would push the interesting (UI redraw) frames out of the window.
		const bool steady = s_cur.total <= 4;
		if (steady && (s_frame % 20) != 0)
			return;
		s_summaryLines++;
		char line[256];
		snprintf(line, sizeof(line), "frame=%u total=%u small=%u inst=%u noPos=%u big=%u kept=%u vp854=%u vp1080=%u",
			s_frame, s_cur.total, s_cur.small, s_cur.inst, s_cur.noPos, s_cur.big, s_cur.kept, s_cur.vp854, s_cur.vp1080);
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			AppendText(line);
		}
		__android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s", line);
	}

	bool SeenBefore(uint32 key)
	{
		for (uint32 i = 0; i < s_seenCount; i++)
			if (s_seenAddr[i] == key)
				return true;
		s_seenAddr[s_seenNext] = key;
		s_seenNext = (s_seenNext + 1) % SEEN_CAPACITY;
		if (s_seenCount < SEEN_CAPACITY)
			s_seenCount++;
		return false;
	}

	uint32 ByteSwap32(uint32 v)
	{
		return __builtin_bswap32(v);
	}

	// Guest floats are big endian. Reading them as host floats silently yields denormals
	// that look finite but are meaningless, so always try the byte swapped reading first.
	float ReadGuestF32(const uint8* p)
	{
		uint32 raw = 0;
		memcpy(&raw, p, 4);
		uint32 swapped = ByteSwap32(raw);
		float be = 0.0f;
		memcpy(&be, &swapped, 4);
		if (std::isfinite(be) && std::fabs(be) < 1.0e6f)
			return be;
		float le = 0.0f;
		memcpy(&le, &raw, 4);
		return le;
	}

	void AppendText(const std::string& text)
	{
		if (!s_log.empty())
			s_log += '\n';
		s_log += text;
		// trim from the front when it grows past the budget
		if (s_log.size() > MAX_LOG_LINES * 200)
		{
			size_t cut = s_log.find('\n', s_log.size() - MAX_LOG_LINES * 150);
			if (cut != std::string::npos)
				s_log.erase(0, cut + 1);
		}
	}
}

extern "C" void AndWellULatteDrawProbe_OnDraw(uint32 indexCount, uint32 primitiveMode, uint32 instanceCount, uint32 indexType, uint32 indexDataMptr)
{
	// Per frame ledger. Landing in the log as one summary line per frame is what makes it
	// possible to tell "no small draws happened" from "they were all filtered out".
	if (LatteGPUState.frameCounter != s_frame)
	{
		if (s_frame != 0xFFFFFFFFu)
			FlushStats();
		s_frame = LatteGPUState.frameCounter;
		s_inFrame = 0;
		s_cur = FrameStats();
	}
	s_cur.total++;

	if (!s_enabled || indexCount < 3 || indexCount > MAX_INDEX_COUNT)
		return;
	s_cur.small++;
	if (instanceCount > 1)
		s_cur.inst++;

	// first bound pixel shader texture that has a real size
	uint32 texW = 0, texH = 0, texFmt = 0;
	uint32 texTileMode = 0, texPitch = 0, texDim = 0, texMip = 0;
	MPTR texBase = 0;
	uint32 texWord[5] = {0, 0, 0, 0, 0};
	for (uint32 i = 0; i < 4; i++)
	{
		const auto& unit = LatteGPUState.contextNew.SQ_TEX_START_PS[i];
		uint32 w = unit.word0.get_WIDTH();
		uint32 h = unit.word1.get_HEIGHT();
		if (w == 0 || h == 0)
			continue;
		texW = w;
		texH = h;
		texFmt = static_cast<uint32>(unit.word1.get_DATA_FORMAT());
		texBase = unit.word2.get_BASE_ADDRESS();
		// 纹理是 tiled 的，光有 base+尺寸解不出像素：tileMode 和 pitch 决定每个 micro tile
		// 在内存里怎么铺。两者都在 WORD0（TILE_MODE 占 bit3-6，PITCH 占 bit8-18）。
		texTileMode = static_cast<uint32>(unit.word0.get_TILE_MODE());
		texPitch = static_cast<uint32>(unit.word0.get_PITCH());
		texDim = static_cast<uint32>(unit.word0.get_DIM());
		texWord[0] = unit.word0.getRawValue();
		texWord[1] = unit.word1.getRawValue();
		texWord[2] = unit.word2.getRawValue();
		texWord[3] = unit.word3.getRawValue();
		texWord[4] = unit.word4.getRawValue();
		break;
	}

	const auto& lcr = LatteGPUState.contextNew;
	float vpW = lcr.PA_CL_VPORT_XSCALE.get_SCALE() / 0.5f;
	float vpX = lcr.PA_CL_VPORT_XOFFSET.get_OFFSET() - lcr.PA_CL_VPORT_XSCALE.get_SCALE();
	float vpH = lcr.PA_CL_VPORT_YSCALE.get_SCALE() / -0.5f;
	float vpY = lcr.PA_CL_VPORT_YOFFSET.get_OFFSET() + lcr.PA_CL_VPORT_YSCALE.get_SCALE();
	if (vpW < 900.0f)
		s_cur.vp854++;
	else
		s_cur.vp1080++;

	bool havePos = false;
	float minX = 0, minY = 0, maxX = 0, maxY = 0;
	float minU = 0, minV = 0, maxU = 0, maxV = 0;
	bool haveUv = false;
	uint32 posStride = 0, posFormat = 0;
	uint32 v0x = 0, v0y = 0;
	// 每格字形的 UV 只有逐个顶点看才看得出来（整体包围盒会被整行拉扁），
	// 这是推断图集格子像素尺寸的唯一现场证据：cell_px = texW * (u 差)。
	float uvSample[32] = {};
	uint32 uvN = 0;
	MPTR posAddr = 0;
	char attribList[192] = {0};

	LatteFetchShader* fs = LatteSHRC_GetActiveFetchShader();
	if (fs != nullptr && memory_base != nullptr)
	{
		for (auto& group : fs->bufferGroups)
		{
			if (group.attribCount <= 0 || group.attrib == nullptr)
				continue;
			uint32 bufIdx = group.attributeBufferIndex;
			if (bufIdx >= 16)
				continue;
			const uint32 reg = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufIdx * 7;
			MPTR mptr = LatteGPUState.contextRegister[reg];
			uint32 stride = (LatteGPUState.contextRegister[reg + 2] >> 11) & 0xFFFF;
			if (stride == 0 || mptr == 0)
				continue;

			// What the vertex layout actually looks like: semantic:format:offset per attrib.
			// This is what tells a font quad apart from scene geometry.
			if (attribList[0] == 0)
			{
				for (sint32 a = 0; a < group.attribCount && a < 8; a++)
				{
					char t[32];
					snprintf(t, sizeof(t), "%u:%u:%u ", group.attrib[a].semanticId, (uint32)group.attrib[a].format, group.attrib[a].offset);
					strncat(attribList, t, sizeof(attribList) - strlen(attribList) - 1);
				}
			}

			const LatteParsedFetchShaderAttribute* posA = nullptr;
			const LatteParsedFetchShaderAttribute* uvA = nullptr;
			for (sint32 a = 0; a < group.attribCount; a++)
			{
				const auto& at = group.attrib[a];
				if (at.semanticId == 0 && posA == nullptr)
					posA = &at;
				else if (at.semanticId == 1 && uvA == nullptr)
					uvA = &at;
			}
			if (posA == nullptr)
				continue;

			const uint8* buf = memory_base + mptr;
			havePos = true;
			posStride = stride;
			posFormat = static_cast<uint32>(posA->format);
			posAddr = mptr + posA->offset;

			// Indexed draws point at arbitrary vertices, so follow the index list instead
			// of assuming the first N vertices are the ones on screen.
			const bool indexed = indexDataMptr != 0 && indexType != 0xFFFF;
			const uint8* ib = indexed ? (memory_base + indexDataMptr) : nullptr;

			// 一批文字可能有上百个顶点，只采前 64 个会把行尾截掉；放到 256。
			uint32 sampleCount = indexCount < 256 ? indexCount : 256;
			uint32 used = 0;
			for (uint32 s = 0; s < sampleCount; s++)
			{
				uint32 v = s;
				if (indexed)
				{
					if (indexType == 4) // U16_BE
						v = ((uint32)ib[s * 2] << 8) | ib[s * 2 + 1];
					else if (indexType == 9) // U32_BE
						v = ((uint32)ib[s * 4] << 24) | ((uint32)ib[s * 4 + 1] << 16) | ((uint32)ib[s * 4 + 2] << 8) | ib[s * 4 + 3];
					else if (indexType == 0) // U16_LE
						v = ib[s * 2] | ((uint32)ib[s * 2 + 1] << 8);
					else if (indexType == 1) // U32_LE
						v = ib[s * 4] | ((uint32)ib[s * 4 + 1] << 8) | ((uint32)ib[s * 4 + 2] << 16) | ((uint32)ib[s * 4 + 3] << 24);
					if (v > 65535)
						continue;
				}
				const uint8* vp = buf + v * stride;
				float x = ReadGuestF32(vp + posA->offset);
				float y = ReadGuestF32(vp + posA->offset + 4);
				if (!std::isfinite(x) || !std::isfinite(y))
					continue;
				if (used == 0)
				{
					minX = maxX = x;
					minY = maxY = y;
					memcpy(&v0x, vp + posA->offset, 4);
					memcpy(&v0y, vp + posA->offset + 4, 4);
				}
				else
				{
					if (x < minX) minX = x;
					if (x > maxX) maxX = x;
					if (y < minY) minY = y;
					if (y > maxY) maxY = y;
				}
				if (uvA != nullptr)
				{
					// 纹理坐标可能存成 float，也可能存成 16 位定点（UNORM_16_16）——
					// 这台游戏的文字 draw 走的就是定点，以前一律按 float 读，于是 uv 恒为 0。
					// UV 一定落在 [0,1] 里，所以先按 float 读，读不出合理值就换成定点。
					const uint8* up = vp + uvA->offset;
					float u = ReadGuestF32(up);
					float vv = ReadGuestF32(up + 4);
					if (!(u >= -0.02f && u <= 1.02f && vv >= -0.02f && vv <= 1.02f))
					{
						uint16_t u16 = 0, v16 = 0;
						memcpy(&u16, up, 2);
						memcpy(&v16, up + 2, 2);
						u = (float)u16 / 65535.0f;
						vv = (float)v16 / 65535.0f;
					}
					if (std::isfinite(u) && std::isfinite(vv))
					{
						if (uvN + 1 < 32)
						{
							uvSample[uvN++] = u;
							uvSample[uvN++] = vv;
						}
						if (!haveUv)
						{
							minU = maxU = u;
							minV = maxV = vv;
							haveUv = true;
						}
						else
						{
							if (u < minU) minU = u;
							if (u > maxU) maxU = u;
							if (vv < minV) minV = vv;
							if (vv > maxV) maxV = vv;
						}
					}
				}
				used++;
			}
			if (used == 0)
				havePos = false;
			break;
		}
	}

	// vertices are either already window pixels or NDC; report both readings
	float w0 = minX, w1 = maxX, h0 = minY, h1 = maxY;
	bool pixelSpace = std::fabs(minX) > 1.5f || std::fabs(maxX) > 1.5f || std::fabs(maxY) > 1.5f;
	if (!pixelSpace)
	{
		w0 = (minX * 0.5f + 0.5f) * vpW + vpX;
		w1 = (maxX * 0.5f + 0.5f) * vpW + vpX;
		h0 = (minY * 0.5f + 0.5f) * vpH + vpY;
		h1 = (maxY * 0.5f + 0.5f) * vpH + vpY;
	}
	if (w0 > w1) std::swap(w0, w1);
	if (h0 > h1) std::swap(h0, h1);

	if (!havePos)
	{
		s_cur.noPos++;
		return;
	}

	// Full screen blits and clear quads dominate every frame; text is always a small
	// sub rect, so large draws are only reported a handful of times.
	const float rectW = w1 - w0;
	const float rectH = h1 - h0;
	const bool large = rectW * rectH >= vpW * vpH * 0.25f;
	if (large)
	{
		s_cur.big++;
		// 稳态帧全是同一块全屏 blit，逐帧记会把有用的 UI 重绘挤出去，所以仍按行数封顶。
		// 但不能再按"本帧绘制数≤4 就当稳态丢掉"：标题画面这种静态界面一帧恰好只有
		// 3 次绘制（背景 + 面板 + 文字），真机实测 3 条全是 large、全被这条条件扔掉，
		// 字图集的纹理尺寸一个都没记下来。
		if (s_largeLines >= MAX_LARGE_LINES)
			return;
		s_largeLines++;
	}
	if (SeenBefore(posAddr))
		return;
	s_cur.kept++;
	s_inFrame++;

	char line[1024];
	snprintf(line, sizeof(line),
		"%s c=%u ic=%u p=%u it=%u tex=%ux%u f=%u tm=%u pit=%u texbase=%08x w0=%08x w1=%08x w2=%08x w3=%08x w4=%08x vp=%.0fx%.0f@%.0f,%.0f pos=%s[%.2f,%.2f]-[%.2f,%.2f] rect=%.0f,%.0f-%.0f,%.0f uv=%s[%.4f,%.4f]-[%.4f,%.4f] st=%u fmt=%u addr=%08x v0=%08x,%08x a=%s",
		large ? "LARGE" : "small",
		indexCount, instanceCount, primitiveMode, indexType, texW, texH, texFmt,
		texTileMode, texPitch, texBase,
		texWord[0], texWord[1], texWord[2], texWord[3], texWord[4],
		vpW, vpH, vpX, vpY,
		pixelSpace ? "px" : "ndc",
		minX, minY, maxX, maxY,
		w0, h0, w1, h1,
		haveUv ? "yes" : "no", minU, minV, maxU, maxV,
		posStride, posFormat, posAddr, v0x, v0y, attribList);

	// 逐顶点 UV：算图集格子尺寸只有看单个四边形的 u 差才有用，整体包围盒会被整行文字拉扁。
	if (uvN >= 2)
	{
		char tail[512] = {0};
		for (uint32 i = 0; i + 1 < uvN; i += 2)
		{
			char pair[32];
			snprintf(pair, sizeof(pair), "%s%.4f,%.4f", (i ? " " : ""), uvSample[i], uvSample[i + 1]);
			strncat(tail, pair, sizeof(tail) - strlen(tail) - 1);
		}
		strncat(line, " uv0=", sizeof(line) - strlen(line) - 1);
		strncat(line, tail, sizeof(line) - strlen(line) - 1);
	}

	{
		std::lock_guard<std::mutex> lock(s_mutex);
		AppendText(line);
	}

	static uint32 s_logBudget = 0;
	if (s_logBudget < 2000)
	{
		s_logBudget++;
		__android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s", line);
	}
}

extern "C" void AndWellULatteDrawProbe_SetEnabled(bool enabled)
{
	std::lock_guard<std::mutex> lock(s_mutex);
	s_enabled = enabled;
	s_inFrame = 0;
	s_frame = 0xFFFFFFFFu;
	s_seenCount = 0;
	s_seenNext = 0;
	s_largeLines = 0;
	s_summaryLines = 0;
}

extern "C" const char* AndWellULatteDrawProbe_TakeLog()
{
	static std::string s_out;
	std::lock_guard<std::mutex> lock(s_mutex);
	s_out.swap(s_log);
	s_log.clear();
	// Drain resets the sample window: the next lines describe the next seconds only,
	// instead of being swallowed by budgets used up earlier in the session.
	s_summaryLines = 0;
	s_largeLines = 0;
	s_seenCount = 0;
	s_seenNext = 0;
	return s_out.c_str();
}

extern "C" JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_drawProbeLog(JNIEnv* env, jclass)
{
	return env->NewStringUTF(AndWellULatteDrawProbe_TakeLog());
}

extern "C" JNIEXPORT void JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_setDrawProbeEnabled(JNIEnv*, jclass, jboolean enabled)
{
	AndWellULatteDrawProbe_SetEnabled(enabled == JNI_TRUE);
}