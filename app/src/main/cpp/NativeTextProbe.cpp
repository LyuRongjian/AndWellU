// Guest memory text probe.
//
// Cafe OS has no text drawing API, so there is nothing to intercept: if we want the
// game's own strings we have to look at memory. This walks MEM2 once and reports
// NUL terminated runs that decode as Japanese text, either UTF-8 (what Wii U era
// titles prefer) or Shift-JIS (older/localised builds).
//
// This is a diagnostic, not a shipping path: it reads the whole 1GB main memory and is
// meant to be triggered on demand.

#include <jni.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <thread>
#include <chrono>

#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include "Common/MemPtr.h"
#include "Cafe/HW/MMU/MMU.h"
#include <string_view>

namespace
{
	constexpr uint32 MEM2_PHYS_BASE = 0x10000000;
	constexpr uint32 MEM2_SIZE = 0x40000000;

	constexpr uint32 MIN_RUN_BYTES = 6;
	constexpr uint32 MIN_JP_CHARS = 3;
	constexpr uint32 MIN_KANA_CHARS = 1;
	constexpr uint32 MAX_RUN_BYTES = 2048;
	constexpr size_t MAX_SAMPLES = 96;
	constexpr size_t MAX_DUMP_RUNS = 20000;

	enum class Encoding
	{
		Utf8,
		Sjis,
	};

	inline bool IsSjisLead(uint8 b)
	{
		return (b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xEF);
	}

	inline bool IsSjisTrail(uint8 b)
	{
		return (b >= 0x40 && b <= 0x7E) || (b >= 0x80 && b <= 0xFC);
	}

	inline bool IsKana(uint8 lead, uint8 trail)
	{
		if (lead == 0x82)
			return trail >= 0x9F && trail <= 0xF1;
		if (lead == 0x83)
			return trail >= 0x40 && trail <= 0x96;

		return false;
	}

	inline bool IsRunFiller(uint8 b)
	{
		return (b >= 0x20 && b <= 0x7E) || (b >= 0xA1 && b <= 0xDF) || b == 0x09 || b == 0x0A || b == 0x0D;
	}

	inline bool IsContinuation(uint8 b)
	{
		return (b & 0xC0) == 0x80;
	}

	// ART aborts the whole process when NewStringUTF() receives invalid modified
	// UTF-8, and guest strings may be raw Shift-JIS. Copy only well formed
	// sequences so a probe can never kill the emulator.
	inline void AppendSanitizedUtf8(std::string& out, const std::string& raw)
	{
		for (size_t i = 0; i < raw.size();)
		{
			const uint8 b = (uint8)raw[i];
			uint32 need = 0;

			if (b < 0x80)
				need = 0;
			else if ((b & 0xE0) == 0xC0 && b >= 0xC2)
				need = 1;
			else if ((b & 0xF0) == 0xE0)
				need = 2;
			else if ((b & 0xF8) == 0xF0 && b <= 0xF4)
				need = 3;
			else
			{
				out += '?';
				i++;
				continue;
			}

			bool ok = i + need < raw.size();
			for (uint32 k = 1; ok && k <= need; k++)
			{
				if (!IsContinuation((uint8)raw[i + k]))
					ok = false;
			}

			if (!ok)
			{
				out += '?';
				i++;
				continue;
			}

			out.append(raw, i, need + 1);
			i += need + 1;
		}
	}

	// Japanese UTF-8 is three bytes: E3..E9 lead. Decode it so kana can be counted.
	inline bool DecodeUtf8Japanese(const uint8* p, uint32& codepoint, uint32& size)
	{
		const uint8 lead = p[0];

		if (lead < 0xE3 || lead > 0xE9)
			return false;
		if (!IsContinuation(p[1]) || !IsContinuation(p[2]))
			return false;

		codepoint = ((uint32)(lead & 0x0F) << 12) | ((uint32)(p[1] & 0x3F) << 6) | (uint32)(p[2] & 0x3F);
		size = 3;

		// Hiragana, katakana, CJK ideographs and fullwidth forms.
		return (codepoint >= 0x3000 && codepoint <= 0x30FF) || (codepoint >= 0x3400 && codepoint <= 0x9FFF) ||
			(codepoint >= 0xFF01 && codepoint <= 0xFF60);
	}

	inline bool IsKanaCodepoint(uint32 codepoint)
	{
		return (codepoint >= 0x3041 && codepoint <= 0x30FA);
	}

	struct Run
	{
		uint32 offset;
		uint32 byteLength;
		uint32 jpChars;
		uint32 kanaChars;
		Encoding encoding;
	};

	// Tries to read one text run starting at offset. Returns the number of bytes
	// consumed (0 when this position does not start a plausible string).
	uint32 ScanRun(const uint8* ram, uint32 offset, Run& run)
	{
		uint32 cursor = offset;
		uint32 jpChars = 0;
		uint32 kanaChars = 0;
		uint32 asciiChars = 0;
		bool sawSjis = false;

		while (cursor < MEM2_SIZE && cursor - offset < MAX_RUN_BYTES)
		{
			uint32 codepoint = 0;
			uint32 size = 0;

			if (cursor + 2 < MEM2_SIZE && DecodeUtf8Japanese(ram + cursor, codepoint, size))
			{
				jpChars++;
				if (IsKanaCodepoint(codepoint))
					kanaChars++;
				cursor += size;
				continue;
			}

			if (cursor + 1 < MEM2_SIZE && IsSjisLead(ram[cursor]) && IsSjisTrail(ram[cursor + 1]))
			{
				sawSjis = true;
				jpChars++;
				if (IsKana(ram[cursor], ram[cursor + 1]))
					kanaChars++;
				cursor += 2;
				continue;
			}

			if (IsRunFiller(ram[cursor]))
			{
				asciiChars++;
				cursor++;
				continue;
			}

			break;
		}

		// Real text is almost never half ASCII noise glued onto a couple of kanji.
		if (asciiChars > jpChars * 3 + 8)
			return 0;

		const uint32 length = cursor - offset;
		const bool terminated = cursor < MEM2_SIZE && ram[cursor] == 0x00;

		if (!terminated || length < MIN_RUN_BYTES || jpChars < MIN_JP_CHARS || kanaChars < MIN_KANA_CHARS)
			return 0;

		run.offset = offset;
		run.byteLength = length;
		run.jpChars = jpChars;
		run.kanaChars = kanaChars;
		// UTF-8 runs report no SJIS pairs; if any SJIS pair matched the run is legacy.
		run.encoding = sawSjis ? Encoding::Sjis : Encoding::Utf8;

		return length;
	}
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_searchGuestText(JNIEnv* env, jclass, jstring needle)
{
	if (memory_base == nullptr)
	{
		return env->NewStringUTF("memory not mapped");
	}
	if (needle == nullptr)
	{
		return env->NewStringUTF("no needle");
	}

	const char* raw = env->GetStringUTFChars(needle, nullptr);
	std::string text = raw != nullptr ? raw : "";
	env->ReleaseStringUTFChars(needle, raw);

	// "all:<needle>" also scans every mapped guest MMU window (MEM1, module text area, ...),
	// not just MEM2. Some UI strings (the Nyanko advice bubble) are not backed by the MEM2
	// message pool, so a MEM2-only search cannot see where they come from.
	bool searchAllVa = false;
	if (text.rfind("all:", 0) == 0)
	{
		searchAllVa = true;
		text = text.substr(4);
	}

	// "hex:30e130a4..." lets the caller search for bytes in any encoding (UTF-16,
	// Shift-JIS, ...) without going through UTF-8 conversion.
	std::string pattern;
	if (text.rfind("hex:", 0) == 0)
	{
		for (size_t i = 4; i + 1 < text.size(); i += 2)
		{
			auto nibble = [](char c) -> int {
				if (c >= '0' && c <= '9')
					return c - '0';
				if (c >= 'a' && c <= 'f')
					return c - 'a' + 10;
				if (c >= 'A' && c <= 'F')
					return c - 'A' + 10;
				return -1;
			};
			const int hi = nibble(text[i]);
			const int lo = nibble(text[i + 1]);
			if (hi < 0 || lo < 0)
			{
				pattern.clear();
				break;
			}
			pattern.push_back((char)((hi << 4) | lo));
		}
	}
	else
	{
		pattern = text;
	}

	if (pattern.empty())
	{
		return env->NewStringUTF("no needle");
	}

	// "dumpfile:<offset_hex>:<length_hex>:<path>" writes raw MEM2 bytes straight to a file.
	// 字图集是 2047x2047 的量级（4MB 级），走下面的 hex 回传会把 JNI 字符串撑爆，
	// 只能落盘再 adb pull。offset 是 MEM2 相对偏移，和 drawProbe 的 texbase 同一套坐标。
	if (text.rfind("dumpfile:", 0) == 0)
	{
		char spec[640] = {0};
		strncpy(spec, text.c_str() + 9, sizeof(spec) - 1);
		uint32 dfOffset = 0, dfLength = 0;
		char dfPath[480] = {0};
		if (sscanf(spec, "%x:%x:%479s", &dfOffset, &dfLength, dfPath) != 3 ||
			dfLength == 0 || dfPath[0] == 0)
		{
			return env->NewStringUTF("bad dumpfile");
		}
		if (dfOffset >= MEM2_SIZE)
		{
			return env->NewStringUTF("dumpfile out of range");
		}
		dfLength = std::min(dfLength, MEM2_SIZE - dfOffset);

		FILE* dfFile = fopen(dfPath, "wb");
		if (dfFile == nullptr)
		{
			return env->NewStringUTF("dumpfile open failed");
		}
		const size_t written = fwrite(memory_base + MEM2_PHYS_BASE + dfOffset, 1, dfLength, dfFile);
		fclose(dfFile);

		char dfMsg[160];
		snprintf(dfMsg, sizeof(dfMsg), "dumpfile %zu/%u bytes -> %s", written, dfLength, dfPath);
		return env->NewStringUTF(dfMsg);
	}

	// "dump:<offset>:<length>" returns raw bytes of one MEM2 window, so a structure
	// found by a byte search can be inspected without another round of guessing.
	if (text.rfind("dump:", 0) == 0)
	{
		uint32 dumpOffset = 0;
		uint32 dumpLength = 0;
		if (sscanf(text.c_str() + 5, "%x:%x", &dumpOffset, &dumpLength) != 2 || dumpLength == 0)
		{
			return env->NewStringUTF("bad dump");
		}

		if (dumpOffset >= MEM2_SIZE)
		{
			return env->NewStringUTF("dump out of range");
		}

		dumpLength = std::min(dumpLength, MEM2_SIZE - dumpOffset);
		dumpLength = std::min(dumpLength, 8192u);

		static const char* dumpDigits = "0123456789abcdef";
		std::string out;
		out.reserve(dumpLength * 2 + 32);

		char dumpHeader[64];
		snprintf(dumpHeader, sizeof(dumpHeader), "dump=%08x len=%u\n", dumpOffset, dumpLength);
		out += dumpHeader;

		const uint8* dumpRam = memory_base + MEM2_PHYS_BASE + dumpOffset;
		for (uint32 i = 0; i < dumpLength; i++)
		{
			out.push_back(dumpDigits[dumpRam[i] >> 4]);
			out.push_back(dumpDigits[dumpRam[i] & 0xF]);
		}
		out += '\n';

		return env->NewStringUTF(out.c_str());
	}

	const uint8* ram = memory_base;
	const uint32 patternLength = (uint32)pattern.size();
	const uint32 contextBytes = 64;
	constexpr uint32 MAX_HITS = 16;

	std::string out;
	uint32 hits = 0;

	char header[96];

	static const char* digits = "0123456789abcdef";
	auto appendHex = [&](const uint8* data, uint32 count) {
		for (uint32 i = 0; i < count; i++)
		{
			out.push_back(digits[data[i] >> 4]);
			out.push_back(digits[data[i] & 0xF]);
		}
	};

	// MEM2 is always searched (and reported as mem2-relative offsets like the scanner).
	// With "all:" the other mapped MMU windows are appended: MEM1 (0xF4000000 + low aliases),
	// the 224MB module text area, the FG bucket, ... Only ranges whose pages are actually
	// mapped (MMURange::isMapped) are touched so the scan cannot fault on a virtual hole.
	struct SearchRegion
	{
		const char* tag;
		uint32 base;
		uint32 size;
		bool printVa;
	};

	std::vector<SearchRegion> regions;
	regions.push_back({ "m2", MEM2_PHYS_BASE, MEM2_SIZE, false });
	if (searchAllVa)
	{
		for (MMURange* range : memory_getMMURanges())
		{
			if (range == nullptr || !range->isMapped() || range->getSize() == 0)
				continue;
			if (range->getBase() == MEM2_PHYS_BASE && range->getSize() == MEM2_SIZE)
				continue;
			regions.push_back({ range->getName().data(), range->getBase(), range->getSize(), true });
		}
	}

	for (const auto& region : regions)
	{
		uint32 offset = 0;
		while (offset + patternLength <= region.size && hits < MAX_HITS)
		{
			if (ram[region.base + offset] != (uint8)pattern[0])
			{
				offset++;
				continue;
			}

			if (memcmp(ram + region.base + offset, pattern.data(), patternLength) != 0)
			{
				offset++;
				continue;
			}

			hits++;

			const uint32 beforeStart = offset > contextBytes ? offset - contextBytes : 0;
			const uint32 afterStart = offset + patternLength;
			const uint32 afterEnd = std::min(afterStart + contextBytes, region.size);

			snprintf(header, sizeof(header), "%s:%08x|%u|", region.tag,
				region.printVa ? (region.base + offset) : offset, beforeStart);
			out += header;
			appendHex(ram + region.base + beforeStart, offset - beforeStart);
			out += '|';
			appendHex(ram + region.base + offset, patternLength);
			out += '|';
			appendHex(ram + region.base + afterStart, afterEnd - afterStart);
			out += '\n';

			offset += patternLength;
		}
	}

	snprintf(header, sizeof(header), "hits=%u len=%u\n", hits, patternLength);
	out = std::string(header) + out;

	return env->NewStringUTF(out.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_scanGuestText(JNIEnv* env, jclass, jint maxSamples)
{
	if (memory_base == nullptr)
	{
		return env->NewStringUTF("memory not mapped");
	}

	const uint8* ram = memory_base + MEM2_PHYS_BASE;

	// maxSamples <= 0 means "dump everything we can find", used when diffing two
	// snapshots to locate the buffer that changes when dialogue advances.
	const bool dumpAll = maxSamples <= 0;
	const size_t keepLimit = dumpAll ? MAX_DUMP_RUNS : (size_t)std::max(maxSamples, 1) * 4;

	uint64 runCount = 0;
	uint64 utf8RunCount = 0;
	uint64 sjisRunCount = 0;
	uint64 totalJpChars = 0;
	std::vector<Run> runs;
	runs.reserve(dumpAll ? 4096 : MAX_SAMPLES * 4);

	uint32 offset = 0;
	while (offset + 2 < MEM2_SIZE)
	{
		// Text tables are NUL separated, so a run only counts when it starts right
		// after a terminator. That alone removes most in-stream false positives.
		if (offset != 0 && ram[offset - 1] != 0x00)
		{
			offset++;
			continue;
		}

		Run run{};
		const uint32 consumed = ScanRun(ram, offset, run);

		if (consumed == 0)
		{
			offset++;
			continue;
		}

		runCount++;
		totalJpChars += run.jpChars;
		if (run.encoding == Encoding::Utf8)
			utf8RunCount++;
		else
			sjisRunCount++;

		runs.push_back(run);

		if (runs.size() > keepLimit)
		{
			if (dumpAll)
			{
				// Keep memory bounded: drop the middle chunk, we only need a wide sample.
				runs.erase(runs.begin() + runs.size() / 2, runs.begin() + runs.size() / 2 + keepLimit / 4);
			}
			else
			{
				std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) {
					return a.kanaChars > b.kanaChars;
				});
				runs.resize(keepLimit / 2);
			}
		}

		offset += consumed;
	}

	std::string out;
	out.reserve(256 + runs.size() * 72);

	if (dumpAll)
	{
		std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) {
			return a.offset < b.offset;
		});
	}
	else
	{
		std::sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) {
			return a.kanaChars > b.kanaChars;
		});
	}

	const size_t sampleCount = dumpAll ? runs.size() : std::min(runs.size(), (size_t)std::max(maxSamples, 1));

	char header[192];
	snprintf(header, sizeof(header), "runs=%llu utf8=%llu sjis=%llu jpChars=%llu samples=%zu\n",
		(unsigned long long)runCount, (unsigned long long)utf8RunCount, (unsigned long long)sjisRunCount,
		(unsigned long long)totalJpChars, sampleCount);
	out += header;

	for (size_t i = 0; i < sampleCount; i++)
	{
		const Run& run = runs[i];

		char line[96];
		snprintf(line, sizeof(line), "%08x|%u|%u|%u|%s|", run.offset, run.byteLength, run.jpChars,
			run.kanaChars, run.encoding == Encoding::Utf8 ? "utf8" : "sjis");
		out += line;

		if (run.encoding == Encoding::Utf8)
		{
			out.append(reinterpret_cast<const char*>(ram + run.offset), run.byteLength);
		}
		else
		{
			static const char* digits = "0123456789abcdef";
			for (uint32 b = 0; b < run.byteLength; b++)
			{
				const uint8 value = ram[run.offset + b];
				out.push_back(digits[value >> 4]);
				out.push_back(digits[value & 0xF]);
			}
		}

		out += '\n';
	}

	return env->NewStringUTF(out.c_str());
}

// EzLang auto apply: list every NUL terminated UTF-8 Japanese string in MEM2.
//
// The dialogue scanner above insists on kana and caps its sample count; that is
// right for "which text is dialogue" but a translation pass needs every string
// the game can draw, including kanji only labels and 200+ byte help blocks that
// the table reader truncates at 192 bytes.
// Rows are "offset|byteLength|text" with \\ \r \n \t escaped so multi-line
// strings stay on one line. Only well formed 1..3 byte UTF-8 sequences are
// returned: JNI NewStringUTF is modified UTF-8 and aborts on 4 byte ones.
// ---------------------------------------------------------------------------
extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_listGuestStrings(JNIEnv* env, jclass)
{
	if (memory_base == nullptr)
		return env->NewStringUTF("memory not mapped");

	const uint8* ram = memory_base + MEM2_PHYS_BASE;
	constexpr uint32 MAX_LIST_RUN_BYTES = 2048;
	constexpr size_t MAX_LIST_OUTPUT = 4u << 20;
	std::string out;
	out.reserve(1 << 20);
	uint32 count = 0;

	uint32 offset = 0;
	while (offset + 2 < MEM2_SIZE && out.size() < MAX_LIST_OUTPUT)
	{
		if (offset != 0 && ram[offset - 1] != 0x00)
		{
			offset++;
			continue;
		}

		uint32 cursor = offset;
		uint32 cps = 0;
		uint32 jp = 0;
		uint32 ascii = 0;
		bool hasUpper = false;
		bool labelLike = true;
		bool ok = true;
		while (cursor < MEM2_SIZE && cursor - offset < MAX_LIST_RUN_BYTES)
		{
			const uint8 b = ram[cursor];
			if (b == 0x00)
				break;
			if (b < 0x80)
			{
				if ((b >= 0x20 && b <= 0x7E) || b == 0x09 || b == 0x0A || b == 0x0D)
				{
					if (b >= 'A' && b <= 'Z') hasUpper = true;
					if (!((b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == ' ')) labelLike = false;
					ascii++;
					cps++;
					cursor++;
					continue;
				}
				ok = false;
				break;
			}
			uint32 need = 0;
			if ((b & 0xE0) == 0xC0 && b >= 0xC2) need = 1;
			else if ((b & 0xF0) == 0xE0) need = 2;
			else { ok = false; break; }   // 4 byte sequences would break NewStringUTF
			if (cursor + need >= MEM2_SIZE) { ok = false; break; }
			bool good = true;
			for (uint32 k = 1; k <= need; k++)
				if ((ram[cursor + k] & 0xC0) != 0x80) { good = false; break; }
			if (!good) { ok = false; break; }
			uint32 cp = 0;
			if (need == 1)
				cp = ((uint32)(b & 0x1F) << 6) | (ram[cursor + 1] & 0x3F);
			else
				cp = ((uint32)(b & 0x0F) << 12) | ((uint32)(ram[cursor + 1] & 0x3F) << 6) | (ram[cursor + 2] & 0x3F);
			if ((cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0x3400 && cp <= 0x9FFF) ||
				(cp >= 0xFF01 && cp <= 0xFF60) || (cp >= 0x2010 && cp <= 0x203B))
				jp++;
			cps++;
			cursor += need + 1;
		}

		if (!ok || cursor >= MEM2_SIZE || ram[cursor] != 0x00 || cursor == offset || cps < 2)
		{
			offset++;
			continue;
		}
		if (jp == 0)
		{
			// 纯 ASCII 的界面词同样要能被译文覆盖（TYPE 1 / NO DATA 之类）。
			// 只收“标签模样”的短串（大写字母/数字/空格），否则 MEM2 里的英文数据会把输出撑爆。
			if (ascii != cps || cps > 24 || !hasUpper || !labelLike)
			{
				offset++;
				continue;
			}
		}
		else if (ascii > jp * 3 + 8)
		{
			offset++;
			continue;
		}

		const uint32 length = cursor - offset;
		char head[32];
		snprintf(head, sizeof(head), "%08x|%u|", offset, length);
		out += head;
		for (uint32 i = 0; i < length; i++)
		{
			const uint8 b = ram[offset + i];
			switch (b)
			{
			case '\\': out += "\\\\"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default: out.push_back((char)b); break;
			}
		}
		out += '\n';
		count++;
		offset = cursor + 1;
	}

	std::string result;
	result.reserve(out.size() + 32);
	char hdr[48];
	snprintf(hdr, sizeof(hdr), "strings=%u\n", count);
	result += hdr;
	result += out;
	return env->NewStringUTF(result.c_str());
}

// ---------------------------------------------------------------------------
// Read watch
//
// We own the guest memory map, so "which entry did the game just fetch" does not
// have to be guessed: unmap read access on one page, and the first load that touches
// it traps. si_addr then names the exact byte, i.e. the array index for a pointer
// table, which resolves the string the game is about to draw.
// ---------------------------------------------------------------------------

namespace
{
	constexpr uint32 WATCH_MAX_HITS = 256;
	// Rearming is what keeps substitutions arriving for text the game fetches later, so the
	// budget has to outlast a menu session; one rearm per 120ms caps the fault rate anyway.
	constexpr uint32 WATCH_REARM_LIMIT = 4000;
	constexpr uint32 WATCH_MAX_RANGES = 8;

	std::atomic<bool> s_watchArmed{ false };
	std::atomic<uint32> s_watchHits{ 0 };
	std::atomic<uint32> s_watchRearms{ 0 };
	// Slots are reused once the buffer fills, so a long armed session keeps reporting the
	// freshest reads instead of stopping dead at the capacity.
	std::atomic<uint32> s_watchWriteIdx{ 0 };

	// One guarded page per watched table: a game can keep several message tables
	// alive at once (menu help, NPC bubble, quest text) and we want all of them.
	struct WatchRange
	{
		uint8* page = nullptr;
		size_t len = 0;
		uint32 tableOffset = 0;
		uint32 tableCount = 0;
		volatile uint32 faults = 0;
	};

	WatchRange s_watchRanges[WATCH_MAX_RANGES];
	uint32 s_watchRangeCount = 0;

	// Read-time substitution.
	//
	// Poking the message table while the game is idle does nothing: the text was already
	// copied out and baked when the screen came up, and what is left on screen is a glyph
	// texture, not a string. Substituting at the moment the guard faults means the copy the
	// game is performing right now already carries the translation, so the atlas lookup, the
	// layout and the animation are all the game's own.
	constexpr uint32 REPLACE_MAX = 1024;
	constexpr uint32 REPLACE_MAX_BYTES = 128;

	struct ReplacementEntry
	{
		uint8* target = nullptr;   // host pointer into the guest mapping
		uint32 len = 0;            // bytes to write (already truncated)
		uint8 bytes[REPLACE_MAX_BYTES];
		volatile uint32 applied = 0;
		volatile uint32 lastFault = 0;
	};

	ReplacementEntry s_replacements[REPLACE_MAX];
	uint32 s_replacementCount = 0;
	volatile uint32 s_replacementFaults = 0;

	// Writes every staged replacement whose bytes fall inside the page that just faulted.
	// Idempotent: re-running it after the game re-arms the guard costs a memcpy and keeps the
	// table in the translated state.
	void ApplyStagedReplacements(const WatchRange& range)
	{
		const uintptr_t guardStart = (uintptr_t)range.page;
		const uintptr_t guardEnd = guardStart + range.len;

		for (uint32 i = 0; i < s_replacementCount; i++)
		{
			ReplacementEntry& entry = s_replacements[i];
			if (entry.len == 0 || entry.target == nullptr)
				continue;

			const uintptr_t start = (uintptr_t)entry.target;
			if (start < guardStart || start >= guardEnd)
				continue;

			if (mprotect((void*)(guardStart & ~(uintptr_t)0xFFF), range.len, PROT_READ | PROT_WRITE) != 0)
				continue;

			memcpy(entry.target, entry.bytes, entry.len);
			entry.applied++;
			entry.lastFault = s_replacementFaults;
		}
	}

	uint32 s_watchPageEndOffset = 0;

	volatile uintptr_t s_watchAddr[WATCH_MAX_HITS];
	volatile uintptr_t s_watchPc[WATCH_MAX_HITS];
	volatile uint32 s_watchHitTableOffset[WATCH_MAX_HITS];
	volatile uint32 s_watchHitTableCount[WATCH_MAX_HITS];

	struct sigaction s_previousSegvAction;
	bool s_handlerInstalled = false;

	inline uint32 ReadBeU32(const uint8* p)
	{
		return ((uint32)p[0] << 24) | ((uint32)p[1] << 16) | ((uint32)p[2] << 8) | (uint32)p[3];
	}

	inline bool LooksLikeJapanese(const uint8* p)
	{
		return (p[0] >= 0xE3 && p[0] <= 0xE9) || (p[0] >= 0x81 && p[0] <= 0x9F) || (p[0] >= 0xE0 && p[0] <= 0xEF);
	}

	// Copies one NUL terminated guest string into out (UTF-8 bytes stay untouched).
	void ReadGuestString(uint32 mem2Offset, uint32 maxBytes, std::string& out)
	{
		out.clear();
		if (mem2Offset >= MEM2_SIZE)
			return;

		// Never step outside the mapped MEM2 window: a pointer sitting a few bytes before
		// the end of the region is still a valid pointer but the tail is not readable.
		maxBytes = std::min(maxBytes, MEM2_SIZE - mem2Offset);

		const uint8* base = memory_base + MEM2_PHYS_BASE;
		for (uint32 i = 0; i < maxBytes; i++)
		{
			const uint8 c = base[mem2Offset + i];
			if (c == 0x00)
				break;
			out.push_back((char)c);
		}
	}

	// Resolves a hit inside the armed message table to "index + string".
	void ResolveWatchHit(uint32 hit, uint32& index, uint32& pointer, std::string& text)
	{
		index = 0;
		pointer = 0;
		text.clear();

		const uint32 tableOffset = s_watchHitTableOffset[hit];
		const uint32 tableCount = s_watchHitTableCount[hit];
		const uintptr_t faultAddress = s_watchAddr[hit];

		if (tableCount != 0 && tableOffset != 0)
		{
			const uint64 tableBase = (uint64)memory_base + MEM2_PHYS_BASE + tableOffset;
			if (faultAddress >= tableBase)
			{
				const uint64 delta = faultAddress - tableBase;
				if (delta < (uint64)tableCount * 4)
				{
					index = (uint32)(delta / 4);
					pointer = ReadBeU32(memory_base + MEM2_PHYS_BASE + tableOffset + index * 4);

					if (pointer >= 0x10000000 && pointer < 0x10000000 + MEM2_SIZE)
					{
						ReadGuestString(pointer - 0x10000000, 192, text);
						if (!text.empty())
							return;
					}
				}
			}
		}

		// Fallback that needs no table metadata at all: the fault address IS the entry
		// the guest just loaded, so align it and dereference it directly.
		const uintptr_t entryAddress = faultAddress & ~(uintptr_t)3;
		const uintptr_t mem2Start = (uintptr_t)memory_base + MEM2_PHYS_BASE;
		const uintptr_t mem2End = mem2Start + MEM2_SIZE;

		if (entryAddress < mem2Start || entryAddress + 4 > mem2End)
			return;

		const uint32 fallbackPointer = ReadBeU32((const uint8*)entryAddress);
		if (fallbackPointer < 0x10000000 || fallbackPointer >= 0x10000000 + MEM2_SIZE)
			return;

		const uint32 fallbackOffset = fallbackPointer - 0x10000000;
		if (!LooksLikeJapanese(memory_base + MEM2_PHYS_BASE + fallbackOffset))
			return;

		pointer = fallbackPointer;
		index = (uint32)((entryAddress - mem2Start) / 4);
		ReadGuestString(fallbackOffset, 192, text);
	}

	void WatchArmPage()
	{
		for (uint32 i = 0; i < s_watchRangeCount; i++)
		{
			if (s_watchRanges[i].page != nullptr && s_watchRanges[i].len != 0)
				mprotect(s_watchRanges[i].page, s_watchRanges[i].len, PROT_NONE);
		}
	}

	void WatchRearmLater()
	{
		if (s_watchRearms.load() >= WATCH_REARM_LIMIT)
			return;

		s_watchRearms.fetch_add(1);
		std::thread([]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(120));
			if (s_watchArmed.load())
				WatchArmPage();
		}).detach();
	}

	void WatchSegvHandler(int sig, siginfo_t* info, void* context)
	{
		const uintptr_t faultAddress = (uintptr_t)info->si_addr;

		if (memory_base != nullptr)
		{
			for (uint32 i = 0; i < s_watchRangeCount; i++)
			{
				WatchRange& range = s_watchRanges[i];
				if (range.page == nullptr || range.len == 0)
					continue;
				if (faultAddress < (uintptr_t)range.page || faultAddress >= (uintptr_t)range.page + range.len)
					continue;

				const uint32 slot = s_watchWriteIdx.fetch_add(1) % WATCH_MAX_HITS;
				{
					uintptr_t pc = 0;
#if defined(__aarch64__)
					if (context != nullptr)
						pc = (uintptr_t)((ucontext_t*)context)->uc_mcontext.pc;
#endif
					s_watchAddr[slot] = faultAddress;
					s_watchPc[slot] = pc;
					s_watchHitTableOffset[slot] = range.tableOffset;
					s_watchHitTableCount[slot] = range.tableCount;
					const uint32 previous = s_watchHits.load();
					if (previous < WATCH_MAX_HITS)
						s_watchHits.store(previous + 1);
				}

				// Substitute before letting the faulting load through, so the bytes this very
				// copy reads are already the translation.
				range.faults++;
				if (s_replacementCount != 0)
				{
					s_replacementFaults++;
					ApplyStagedReplacements(range);
				}

				// Let the read through, then put the guard back a little later so a burst of
				// accesses does not turn into a fault storm.
				mprotect(range.page, range.len, PROT_READ | PROT_WRITE);
				WatchRearmLater();
				return;
			}
		}

		if (s_handlerInstalled && s_previousSegvAction.sa_sigaction != nullptr)
		{
			s_previousSegvAction.sa_sigaction(sig, info, context);
			return;
		}

		// Not ours: restore the default action so the crash is reported normally.
		signal(sig, SIG_DFL);
	}

	void EnsureHandlerInstalled()
	{
		if (s_handlerInstalled)
			return;

		struct sigaction action;
		memset(&action, 0, sizeof(action));
		action.sa_sigaction = WatchSegvHandler;
		action.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigemptyset(&action.sa_mask);
		sigaction(SIGSEGV, &action, &s_previousSegvAction);
		sigaction(SIGBUS, &action, nullptr);
		s_handlerInstalled = true;
	}

	void WatchReset()
	{
		s_watchArmed.store(false);

		for (uint32 i = 0; i < s_watchRangeCount; i++)
		{
			if (s_watchRanges[i].page != nullptr && s_watchRanges[i].len != 0)
				mprotect(s_watchRanges[i].page, s_watchRanges[i].len, PROT_READ | PROT_WRITE);
		}

		s_watchRangeCount = 0;
		s_watchHits.store(0);
		s_watchWriteIdx.store(0);
		s_watchRearms.store(0);
	}

	bool WatchAddRange(uint32 mem2Offset, uint32 length, uint32 tableOffset, uint32 tableCount)
	{
		if (s_watchRangeCount >= WATCH_MAX_RANGES || length == 0 || mem2Offset >= MEM2_SIZE)
			return false;

		const long pageSize = sysconf(_SC_PAGESIZE);
		const uint64 rawStart = (uint64)MEM2_PHYS_BASE + mem2Offset;
		const uint64 pageStart = rawStart & ~(uint64)(pageSize - 1);
		const uint64 rawEnd = std::min((uint64)MEM2_PHYS_BASE + mem2Offset + length, (uint64)MEM2_PHYS_BASE + MEM2_SIZE);
		const uint64 pageEnd = (rawEnd + pageSize - 1) & ~(uint64)(pageSize - 1);

		WatchRange& range = s_watchRanges[s_watchRangeCount++];
		range.page = memory_base + pageStart;
		range.len = (size_t)(pageEnd - pageStart);
		range.tableOffset = tableOffset;
		range.tableCount = tableCount;

		s_watchPageEndOffset = (uint32)(pageEnd - MEM2_PHYS_BASE);
		return true;
	}

	std::string ArmWatchRange(uint32 mem2Offset, uint32 length)
	{
		if (memory_base == nullptr)
			return "memory not mapped";

		if (length == 0 || mem2Offset >= MEM2_SIZE)
			return "bad range";

		WatchReset();

		if (!WatchAddRange(mem2Offset, length, 0, 0))
			return "bad range";

		EnsureHandlerInstalled();
		s_watchArmed.store(true);
		WatchArmPage();

		char out[160];
		snprintf(out, sizeof(out), "armed=%08x len=%zu ranges=%u",
			(uint32)((uint64)s_watchRanges[0].page - (uint64)memory_base - MEM2_PHYS_BASE),
			s_watchRanges[0].len, s_watchRangeCount);
		return out;
	}
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_armReadWatch(JNIEnv* env, jclass, jint mem2Offset, jint length)
{
	const std::string result = ArmWatchRange((uint32)mem2Offset, (uint32)length);
	return env->NewStringUTF(result.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_disarmReadWatch(JNIEnv* env, jclass)
{
	s_watchArmed.store(false);
	WatchReset();

	return env->NewStringUTF("disarmed");
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_readWatchLog(JNIEnv* env, jclass)
{
	std::string out;
	char line[128];

	const uint32 hits = s_watchHits.load();
	snprintf(line, sizeof(line), "watchHits=%u ranges=%u\n", hits, s_watchRangeCount);
	out += line;

	const uint32 count = std::min(hits, (uint32)WATCH_MAX_HITS);
	for (uint32 i = 0; i < count; i++)
	{
		uint32 index = 0;
		uint32 pointer = 0;
		std::string text;
		ResolveWatchHit(i, index, pointer, text);

		snprintf(line, sizeof(line), "%08x|pc=%llx|", 
			(uint32)(s_watchAddr[i] - (uintptr_t)memory_base - MEM2_PHYS_BASE),
			(unsigned long long)s_watchPc[i]);
		out += line;

		if (!text.empty())
		{
			snprintf(line, sizeof(line), "idx=%u|%08x|", index, pointer);
			out += line;
			AppendSanitizedUtf8(out, text);
		}
		out += '\n';
	}

	return env->NewStringUTF(out.c_str());
}

// ---------------------------------------------------------------------------
// Text table discovery
//
// Looking for message tables by hand does not scale to other titles, but the shape is
// recognisable without knowing the game: a run of big-endian pointers that all land on
// bytes which decode as Japanese. That is what this pass reports.
// ---------------------------------------------------------------------------

namespace
{
	struct TextTable
	{
		uint32 offset;
		uint32 count;
		uint32 firstString;
	};

	std::vector<TextTable> s_textTables;

	inline bool IsTextPointer(const uint8* ram, uint32 pointer)
	{
		if (pointer < 0x10000000 || pointer >= 0x10000000 + MEM2_SIZE)
			return false;

		const uint32 offset = pointer - 0x10000000;

		// Leave room for the three byte lookahead so the check itself cannot fault.
		if (offset + 4 >= MEM2_SIZE)
			return false;

		return LooksLikeJapanese(ram + offset);
	}

	void DiscoverTextTables(uint32 scanLength)
	{
		s_textTables.clear();

		const uint8* ram = memory_base + MEM2_PHYS_BASE;
		constexpr uint32 MIN_TABLE_ENTRIES = 8;
		// A full message corpus is spread over many small per-pack tables, so the cap has to be
		// generous or the dump only ever sees the first screenful.
		constexpr uint32 MAX_TABLES = 4096;

		scanLength = std::min(scanLength, MEM2_SIZE);

		uint32 offset = 0;
		while (offset + 4 <= scanLength && s_textTables.size() < MAX_TABLES)
		{
			const uint32 pointer = ReadBeU32(ram + offset);

			if (!IsTextPointer(ram, pointer))
			{
				offset += 4;
				continue;
			}

			// Walk forward while entries keep pointing at Japanese text.
			uint32 count = 0;
			uint32 cursor = offset;
			while (cursor + 4 <= MEM2_SIZE)
			{
				const uint32 candidate = ReadBeU32(ram + cursor);
				if (!IsTextPointer(ram, candidate))
					break;
				count++;
				cursor += 4;
			}

			if (count >= MIN_TABLE_ENTRIES)
			{
				TextTable table{};
				table.offset = offset;
				table.count = count;
				table.firstString = ReadBeU32(ram + offset) - 0x10000000;
				s_textTables.push_back(table);
				offset = cursor;
			}
			else
			{
				offset += 4;
			}
		}
	}
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_discoverTextTables(JNIEnv* env, jclass, jint scanLength)
{
	if (memory_base == nullptr)
	{
		return env->NewStringUTF("memory not mapped");
	}

	DiscoverTextTables(scanLength > 0 ? (uint32)scanLength : MEM2_SIZE);

	std::string out;
	char line[160];
	snprintf(line, sizeof(line), "tables=%zu\n", s_textTables.size());
	out += line;

	for (size_t i = 0; i < s_textTables.size() && i < 40; i++)
	{
		std::string sample;
		ReadGuestString(s_textTables[i].firstString, 60, sample);

		snprintf(line, sizeof(line), "%zu|%08x|%u|", i, s_textTables[i].offset, s_textTables[i].count);
		out += line;
		AppendSanitizedUtf8(out, sample);
		out += '\n';
	}

	return env->NewStringUTF(out.c_str());
}

// Lists "stringOffset|text" for the entries of one discovered table, which is what a
// pre-translation pass needs: stage every line before the game ever reads it, so the very
// first display already comes out translated.
extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_tableEntryTexts(JNIEnv* env, jclass, jint tableIndex, jint maxEntries)
{
	if (memory_base == nullptr)
		return env->NewStringUTF("memory not mapped");

	if (s_textTables.empty())
		DiscoverTextTables(MEM2_SIZE);

	if (tableIndex < 0 || (size_t)tableIndex >= s_textTables.size())
		return env->NewStringUTF("no such table");

	const TextTable& table = s_textTables[(size_t)tableIndex];
	const uint8* ram = memory_base + MEM2_PHYS_BASE;
	const uint32 budget = maxEntries > 0 ? (uint32)maxEntries : table.count;
	const uint32 count = std::min(budget, table.count);

	std::string out;
	char line[96];
	snprintf(line, sizeof(line), "table=%d at %08x count=%u\n", tableIndex, table.offset, count);
	out += line;

	for (uint32 i = 0; i < count; i++)
	{
		const uint32 pointer = ReadBeU32(ram + table.offset + i * 4);
		if (pointer < 0x10000000 || pointer >= 0x10000000 + MEM2_SIZE)
			continue;

		const uint32 stringOffset = pointer - 0x10000000;
		std::string text;
		ReadGuestString(stringOffset, 192, text);
		if (text.empty())
			continue;

		snprintf(line, sizeof(line), "%08x|", stringOffset);
		out += line;
		AppendSanitizedUtf8(out, text);
		out += '\n';
	}

	return env->NewStringUTF(out.c_str());
}

// Which discovered tables have actually been read since arming. Restricting substitutions to
// these keeps item, monster and place-name tables out of the way: only the table the screen is
// really pulling dialogue from gets touched.
extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_hitTableIndices(JNIEnv* env, jclass)
{
	if (memory_base == nullptr)
		return env->NewStringUTF("memory not mapped");

	std::string out;
	char line[48];
	uint32 listed = 0;

	for (uint32 i = 0; i < s_watchRangeCount; i++)
	{
		const WatchRange& range = s_watchRanges[i];
		if (range.faults == 0 || range.tableOffset == 0)
			continue;

		for (size_t t = 0; t < s_textTables.size(); t++)
		{
			if (s_textTables[t].offset != range.tableOffset)
				continue;
			snprintf(line, sizeof(line), "%zu|%u\n", t, (uint32)range.faults);
			out += line;
			listed++;
			break;
		}
	}

	return listed == 0 ? env->NewStringUTF("none") : env->NewStringUTF(out.c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_armTableWatch(JNIEnv* env, jclass, jint tableIndex){
	if (memory_base == nullptr)
	{
		return env->NewStringUTF("memory not mapped");
	}

	if (s_textTables.empty())
		DiscoverTextTables(0x0C000000);

	if (tableIndex < 0 || (size_t)tableIndex >= s_textTables.size())
	{
		return env->NewStringUTF("no such table");
	}

	const TextTable& table = s_textTables[tableIndex];

	if (memory_base == nullptr)
		return env->NewStringUTF("memory not mapped");

	WatchReset();

	if (!WatchAddRange(table.offset, table.count * 4, table.offset, table.count))
		return env->NewStringUTF("bad table");

	EnsureHandlerInstalled();
	s_watchArmed.store(true);
	WatchArmPage();

	char summary[192];
	snprintf(summary, sizeof(summary), "table=%d base=%08x count=%u armed=%08x ranges=%u",
		(int)tableIndex, table.offset, table.count,
		(uint32)((uint64)s_watchRanges[0].page - (uint64)memory_base - MEM2_PHYS_BASE), s_watchRangeCount);
	return env->NewStringUTF(summary);
}

// Sentences ("...します。", "...ください") are written with hiragana, while item and
// monster names are mostly kanji/katakana. Ranking by hiragana density is a generic
// way to put the message tables at the front of the watch budget.
uint32 ScoreTableHiragana(size_t tableIndex)
{
	const TextTable& table = s_textTables[tableIndex];
	const uint8* ram = memory_base + MEM2_PHYS_BASE;

	uint32 score = 0;
	const uint32 samples = std::min<uint32>(table.count, 8);
	for (uint32 i = 0; i < samples; i++)
	{
		const uint32 pointer = ReadBeU32(ram + table.offset + i * 4);
		if (pointer < 0x10000000 || pointer >= 0x10000000 + MEM2_SIZE)
			continue;

		std::string text;
		ReadGuestString(pointer - 0x10000000, 192, text);
		if (text.size() < 12)
			continue;

		for (size_t k = 0; k + 2 < text.size(); k++)
		{
			const uint8 b0 = (uint8)text[k];
			const uint8 b1 = (uint8)text[k + 1];
			if (b0 == 0xE3 && b1 == 0x81)
			{
				const uint8 b2 = (uint8)text[k + 2];
				if (b2 >= 0x81 && b2 <= 0xBF)
					score++;
			}
		}
	}

	return score;
}

// Arms every discovered table page at once: a game keeps several message tables alive
// (bubble hints, menu help, quest text) and any of them may feed the next drawn line.
extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_armAllTableWatch(JNIEnv* env, jclass, jint tableLimit)
{
	if (memory_base == nullptr)
		return env->NewStringUTF("memory not mapped");

	if (s_textTables.empty())
		DiscoverTextTables(0x0C000000);

	const size_t limit = tableLimit > 0
		? std::min((size_t)tableLimit, (size_t)WATCH_MAX_RANGES)
		: (size_t)WATCH_MAX_RANGES;

	std::vector<std::pair<uint32, size_t>> ranked;
	ranked.reserve(s_textTables.size());
	for (size_t i = 0; i < s_textTables.size(); i++)
		ranked.emplace_back(ScoreTableHiragana(i), i);
	std::stable_sort(ranked.begin(), ranked.end(),
		[](const std::pair<uint32, size_t>& a, const std::pair<uint32, size_t>& b) { return a.first > b.first; });

	WatchReset();

	uint32 added = 0;
	const long pageSize = sysconf(_SC_PAGESIZE);
	for (size_t i = 0; i < ranked.size() && s_watchRangeCount < limit; i++)
	{
		const size_t index = ranked[i].second;
		const uint32 pageOffset = s_textTables[index].offset & ~(uint32)(pageSize - 1);

		// Several small tables often share one page; the guard is per page, so only the
		// first one of a page is armed and the address fallback resolves the rest.
		bool duplicate = false;
		for (uint32 r = 0; r < s_watchRangeCount; r++)
		{
			const uintptr_t armedPage = (uintptr_t)s_watchRanges[r].page - (uintptr_t)memory_base - MEM2_PHYS_BASE;
			if ((uint32)armedPage == pageOffset)
			{
				duplicate = true;
				break;
			}
		}
		if (duplicate)
			continue;

		if (WatchAddRange(s_textTables[index].offset, s_textTables[index].count * 4,
			s_textTables[index].offset, s_textTables[index].count))
			added++;
	}

	if (added == 0)
		return env->NewStringUTF("no tables armed");

	EnsureHandlerInstalled();
	s_watchArmed.store(true);
	WatchArmPage();

	char summary[192];
	snprintf(summary, sizeof(summary), "watchall armed=%u ranges=%u of=%zu best=%08x",
		added, s_watchRangeCount, s_textTables.size(),
		added > 0 ? s_watchRanges[0].tableOffset : 0u);
	return env->NewStringUTF(summary);
}
// Newest resolved line of the armed watch: the pipeline pulls this instead of the whole log.
extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_latestWatchText(JNIEnv* env, jclass)
{
	const uint32 hits = s_watchHits.load();
	if (hits == 0)
		return env->NewStringUTF("");

	const uint32 slot = (s_watchWriteIdx.load() - 1u) % WATCH_MAX_HITS;

	uint32 index = 0;
	uint32 pointer = 0;
	std::string text;
	ResolveWatchHit(slot, index, pointer, text);

	std::string out;
	AppendSanitizedUtf8(out, text);
	return env->NewStringUTF(out.c_str());
}

// Registers a substitution: when a guarded read later touches these bytes, the replacement
// is written first so the copy the game is performing carries the translated text.
extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_stageReplacement(JNIEnv* env, jclass, jint mem2Offset, jstring utf8Text, jint maxBytes)
{
	if (memory_base == nullptr)
		return env->NewStringUTF("memory not mapped");
	if (utf8Text == nullptr)
		return env->NewStringUTF("no text");
	if (mem2Offset < 0 || (uint32)mem2Offset >= MEM2_SIZE)
		return env->NewStringUTF("offset out of range");

	const char* raw = env->GetStringUTFChars(utf8Text, nullptr);
	std::string text = raw != nullptr ? raw : "";
	env->ReleaseStringUTFChars(utf8Text, raw);

	if (text.empty())
		return env->NewStringUTF("empty replacement");

	// The bytes after the original string belong to the next entry, so a translation that is
	// longer than what the game stored there has to be cut down. With no explicit budget, use
	// the length of the string that is currently sitting there (NUL included).
	uint32 limit = (uint32)maxBytes;
	if (limit == 0)
	{
		const uint8* existing = memory_base + MEM2_PHYS_BASE + (uint32)mem2Offset;
		uint32 found = 0;
		while (found < REPLACE_MAX_BYTES && found < MEM2_SIZE - (uint32)mem2Offset && existing[found] != 0x00)
			found++;
		limit = found + 1; // keep room for the terminator
	}
	limit = std::min(limit, (uint32)REPLACE_MAX_BYTES);
	limit = std::min(limit, MEM2_SIZE - (uint32)mem2Offset);
	if (text.size() > limit)
	{
		// Do not split a UTF-8 sequence: trimming mid-codepoint renders a broken glyph.
		while (text.size() > 1 && ((uint8)text[text.size() - 1] & 0xC0) == 0x80)
			text.pop_back();
	}

	uint8* target = memory_base + MEM2_PHYS_BASE + (uint32)mem2Offset;

	// Pad up to the full budget so leftover bytes of the original cannot survive the swap and
	// render as trailing kana behind the translation.
	std::string padded = text;
	if (padded.size() < limit)
		padded.resize(limit, '\0');
	else
		padded.resize(limit);

	// Apply straight away as well as staging: a line the game has not fetched yet is already
	// Chinese the moment it is displayed, and waiting for the guard to trip would only cover
	// the few pages that happen to be watched.
	{
		const long pageSize = sysconf(_SC_PAGESIZE);
		const uintptr_t start = (uintptr_t)target;
		const uintptr_t pageStart = start & ~(uintptr_t)(pageSize - 1);
		const uintptr_t pageEnd = (start + padded.size() + (uintptr_t)pageSize - 1) & ~(uintptr_t)(pageSize - 1);
		if (mprotect((void*)pageStart, (size_t)(pageEnd - pageStart), PROT_READ | PROT_WRITE) == 0)
			memcpy(target, padded.data(), padded.size());
	}

	for (uint32 i = 0; i < s_replacementCount; i++)
	{
		if (s_replacements[i].target != target)
			continue;
		s_replacements[i].len = (uint32)padded.size();
		memcpy(s_replacements[i].bytes, padded.data(), padded.size());
		s_replacements[i].applied = 0;
		char summary[160];
		snprintf(summary, sizeof(summary), "updated stage at %08x: %zu/%u bytes",
			(uint32)mem2Offset, text.size(), limit);
		return env->NewStringUTF(summary);
	}

	if (s_replacementCount >= REPLACE_MAX)
		return env->NewStringUTF("replacement table full");

	ReplacementEntry& entry = s_replacements[s_replacementCount];
	entry.target = target;
	entry.len = (uint32)padded.size();
	memset(entry.bytes, 0, sizeof(entry.bytes));
	memcpy(entry.bytes, padded.data(), padded.size());
	entry.applied = 0;
	entry.lastFault = 0;
	s_replacementCount++;

	char summary[160];
	snprintf(summary, sizeof(summary), "staged %u at %08x: %zu/%u bytes",
		s_replacementCount, (uint32)mem2Offset, text.size(), limit);
	return env->NewStringUTF(summary);
}

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_replacementReport(JNIEnv* env, jclass)
{
	std::string out;
	char line[192];

	snprintf(line, sizeof(line), "staged=%u faults=%u\n", s_replacementCount, (uint32)s_replacementFaults);
	out += line;

	for (uint32 i = 0; i < s_replacementCount; i++)
	{
		const ReplacementEntry& entry = s_replacements[i];
		const uint32 offset = entry.target != nullptr
			? (uint32)((uintptr_t)entry.target - (uintptr_t)memory_base - MEM2_PHYS_BASE)
			: 0;
		snprintf(line, sizeof(line), "%08x len=%u applied=%u fault=%u ",
			offset, entry.len, (uint32)entry.applied, (uint32)entry.lastFault);
		out += line;
		// Entries are NUL padded to the original slot size; handing that to c_str() would cut
		// the whole report short at the first pad byte.
		uint32 used = 0;
		while (used < entry.len && entry.bytes[used] != 0)
			used++;
		AppendSanitizedUtf8(out, std::string((const char*)entry.bytes, used));
		out += '\n';
	}

	return env->NewStringUTF(out.c_str());
}

extern "C"
JNIEXPORT void JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_clearReplacements(JNIEnv*, jclass)
{
	for (uint32 i = 0; i < s_replacementCount; i++)
	{
		s_replacements[i].target = nullptr;
		s_replacements[i].len = 0;
		s_replacements[i].applied = 0;
	}
	s_replacementCount = 0;
	s_replacementFaults = 0;
}

// Writes UTF-8 text straight into guest MEM2.
//
// This is the shortest route to an on screen translation: the game paints the string out
// of its own font atlas, so position, wrapping and per-character animation come for free.
// The one thing that can fail is the atlas not having the glyphs, which the caller has to
// check by looking at the screen.
extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_writeGuestText(JNIEnv* env, jclass, jint mem2Offset, jstring utf8Text, jint maxBytes)
{
	if (memory_base == nullptr)
		return env->NewStringUTF("memory not mapped");
	if (utf8Text == nullptr)
		return env->NewStringUTF("no text");
	if (mem2Offset < 0 || (uint32)mem2Offset >= MEM2_SIZE)
		return env->NewStringUTF("offset out of range");

	const char* raw = env->GetStringUTFChars(utf8Text, nullptr);
	std::string text = raw != nullptr ? raw : "";
	env->ReleaseStringUTFChars(utf8Text, raw);

	// Never write past the original string: the bytes after it belong to the next entry.
	uint32 limit = maxBytes > 0 ? (uint32)maxBytes : (uint32)text.size();
	if (limit > MEM2_SIZE - (uint32)mem2Offset)
		limit = MEM2_SIZE - (uint32)mem2Offset;
	// Clamp on a UTF-8 character boundary: cutting mid-sequence would leave a broken byte on
	// screen (and an invalid string for anything that later re-encodes it).
	if (text.size() > limit)
	{
		size_t cut = limit;
		while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80)
			cut--;
		text.resize(cut);
	}

	uint8* target = memory_base + MEM2_PHYS_BASE + (uint32)mem2Offset;

	// Guest pages can be mapped read-only while a read watch is armed; make the range
	// writable before touching it so the write can't fault the emulation thread.
	const long pageSize = sysconf(_SC_PAGESIZE);
	const uintptr_t start = (uintptr_t)target;
	const uintptr_t pageStart = start & ~(uintptr_t)(pageSize - 1);
	const uintptr_t pageEnd = (start + limit + (uintptr_t)pageSize - 1) & ~(uintptr_t)(pageSize - 1);
	if (mprotect((void*)pageStart, (size_t)(pageEnd - pageStart), PROT_READ | PROT_WRITE) != 0)
		return env->NewStringUTF("mprotect failed");

	memcpy(target, text.data(), text.size());
	if (limit > text.size())
		memset(target + text.size(), 0, limit - text.size());

	// Byte counts only: slicing the (possibly CJK) text at a fixed byte count would cut a
	// multi-byte character in half and NewStringUTF aborts the whole process on that.
	char summary[160];
	snprintf(summary, sizeof(summary), "wrote %zu/%u at %08x",
		text.size(), limit, (uint32)mem2Offset);
	return env->NewStringUTF(summary);
}

// EzLang: ask the renderer to decode and write out one specific texture.
//
// The font atlas here is a baked GX2 tiled surface, so reading MEM2 linearly only produces
// diagonal stripes. The renderer already contains the correct tile decoder and a TGA writer,
// so instead of re-implementing that in the probe we just point at the physical address and
// let the normal texture upload path dump it once, then switch itself off.
extern "C" void EzLang_SetTexDumpTargetAddr(unsigned int physAddr);

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_setTexDumpTarget(JNIEnv* env, jclass, jlong physAddr)
{
	// Keep the full 32 bits: 0xFFFFFFFF is the "any large texture" marker, not an address.
	unsigned int addr = (unsigned int)(physAddr & 0xFFFFFFFFLL);
	EzLang_SetTexDumpTargetAddr(addr);
	char buf[160];
	snprintf(buf, sizeof(buf), "texdump target %08x armed (one shot)", addr);
	return env->NewStringUTF(buf);
}

extern "C" unsigned int EzLang_WriteTexLogAddr(char* buf, unsigned int bufLen);

extern "C"
JNIEXPORT jstring JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeTextProbe_writeTexLog(JNIEnv* env, jclass)
{
	char buf[512] = { 0 };
	unsigned int n = EzLang_WriteTexLogAddr(buf, (unsigned int)sizeof(buf));
	if (n == 0)
		return env->NewStringUTF("texlog write failed");
	char summary[600];
	snprintf(summary, sizeof(summary), "wrote %u bytes -> %s", n, buf);
	return env->NewStringUTF(summary);
}
