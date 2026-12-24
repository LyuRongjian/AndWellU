// B-1R model tests for the production WyRingShadowBits.h validity bitmap.
// These exercise the exact unit/bitmap operations used by VulkanRenderer for ring-shadow
// publication, GPU-write invalidation and region-wrap clearing.
#include "Cafe/HW/Latte/Core/WyRingShadowBits.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

static int g_fail = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++g_fail; } } while (0)

static std::vector<uint64_t> MakeBits(uint32_t ringSize)
{
	std::vector<uint64_t> b(WyRingShadowBits::WordCount(ringSize), 0);
	return b;
}

int main()
{
	using namespace WyRingShadowBits;
	const uint32_t kRing = 1u << 20; // 1MB model ring, 4096 units, 64 words

	// 1) Reset + complete-unit mark/valid semantics.
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		CHECK(!RangeValid(bits.data(), kRing, 0, 256));
		MarkRange(bits.data(), kRing, 0, 256);
		CHECK(RangeValid(bits.data(), kRing, 0, 256));
		CHECK(RangeValid(bits.data(), kRing, 128, 100)); // inside marked unit 0
		CHECK(!RangeValid(bits.data(), kRing, 128, 256)); // crosses into unmarked unit 1
		CHECK(!RangeValid(bits.data(), kRing, 0, 512));
		MarkRange(bits.data(), kRing, 0, 512);
		CHECK(RangeValid(bits.data(), kRing, 0, 512));
		CHECK(!RangeValid(bits.data(), kRing, 0, 768));
	}

	// 1b) Unaligned/tail mark only publishes complete 256B units.
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		MarkRange(bits.data(), kRing, 100, 300); // start unit 1 incomplete, end 400 -> no complete unit
		CHECK(!RangeValid(bits.data(), kRing, 256, 256));
		MarkRange(bits.data(), kRing, 256, 256);
		CHECK(RangeValid(bits.data(), kRing, 256, 256));
		// subrange validation still requires every overlapping unit
		CHECK(RangeValid(bits.data(), kRing, 300, 100));
		CHECK(!RangeValid(bits.data(), kRing, 300, 300));
	}

	// 1c) AnyValid detects a single missed clear bit even when RangeValid is already false.
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		CHECK(!AnyValid(bits.data(), kRing, 0, 512));
		MarkRange(bits.data(), kRing, 0, 512);
		CHECK(AnyValid(bits.data(), kRing, 0, 512));
		ClearRange(bits.data(), kRing, 0, 256); // simulate one unit missed: unit 1 remains valid
		CHECK(!RangeValid(bits.data(), kRing, 0, 512));
		CHECK(AnyValid(bits.data(), kRing, 0, 512)); // partial missed clear must be visible
		CHECK(!AnyValid(bits.data(), kRing, 0, 256));
		CHECK(AnyValid(bits.data(), kRing, 0, 512));
		ClearRange(bits.data(), kRing, 256, 256);
		CHECK(!AnyValid(bits.data(), kRing, 0, 512));
		CHECK(!AnyValid(bits.data(), kRing, 0, 0));
	}

	// 2) Out-of-bounds marks/clears are ignored/clipped, never corrupt the bitmap.
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		MarkRange(bits.data(), kRing, kRing - 256, 512); // end beyond ring -> ignored entirely
		CHECK(!RangeValid(bits.data(), kRing, kRing - 256, 256));
		MarkRange(bits.data(), kRing, kRing - 256, 256);
		CHECK(RangeValid(bits.data(), kRing, kRing - 256, 256));
		ClearRange(bits.data(), kRing, kRing - 100, 1000); // clip to end
		CHECK(!RangeValid(bits.data(), kRing, kRing - 256, 256));
		CHECK(!RangeValid(bits.data(), kRing, 0, 1)); // empty not valid? size nonzero unmarked false
		CHECK(RangeValid(bits.data(), kRing, 0, 0)); // zero-size is vacuous
	}

	// 3) Shadow-first upload + record shadowValid publication gate + GPU copy invalidation.
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		std::vector<uint8_t> shadow(kRing, 0xEE);
		std::vector<uint8_t> ring(kRing, 0x11);
		std::vector<uint8_t> upload(1000, 0x5A);
		const uint32_t off = 4096; // 256-aligned ring slot
		const uint32_t aligned = (uint32_t)((upload.size() + 255u) & ~255u);
		CHECK(aligned == 1024);
		// bufferCache_uploadParts shadow-first: shadow slot, zero padding, copy whole slot to ring, mark
		memcpy(shadow.data() + off, upload.data(), upload.size());
		memset(shadow.data() + off + upload.size(), 0, aligned - upload.size());
		memcpy(ring.data() + off, shadow.data() + off, aligned);
		MarkRange(bits.data(), kRing, off, aligned);
		bool shadowValid = true; // record publication only after both writes
		CHECK(shadowValid && RangeValid(bits.data(), kRing, off, upload.size()));
		CHECK(RangeValid(bits.data(), kRing, off + aligned - 1, 1));
		CHECK(memcmp(shadow.data() + off, ring.data() + off, aligned) == 0);

		// GPU writes a 224-byte piece overlapping the record slot before command enqueue -> invalidates units
		ClearRange(bits.data(), kRing, off + 128, 224);
		CHECK(!RangeValid(bits.data(), kRing, off, upload.size()));
		CHECK(!RangeValid(bits.data(), kRing, off + 128, 1));
		// untouched aligned ranges outside the cleared units stay valid where applicable
		ClearRange(bits.data(), kRing, off, 128); // clears unit 0 only
		CHECK(!RangeValid(bits.data(), kRing, off, 128));
		CHECK(!RangeValid(bits.data(), kRing, off + 256, 256));

		// CPU rewrite via shadow-first restores validity
		memcpy(shadow.data() + off, upload.data(), upload.size());
		memset(shadow.data() + off + upload.size(), 0, aligned - upload.size());
		memcpy(ring.data() + off, shadow.data() + off, aligned);
		MarkRange(bits.data(), kRing, off, aligned);
		CHECK(RangeValid(bits.data(), kRing, off, upload.size()));
	}

	// 4) Coalesce legality requires identical srcOff - dstOff for every piece.
	{
		const int64_t d = (int64_t)0x20000 - 0;
		CHECK(SameSourceDelta(d, 0x20000, 0));
		CHECK(SameSourceDelta(d, 0x20000 + 512, 512));
		CHECK(!SameSourceDelta(d, 0x20000 + 768, 512)); // physically non-contiguous ring source
		CHECK(SameSourceDelta(-1, 0, 1)); // caller separately rejects negative delta
		CHECK(!SameSourceDelta(-1, 0, 2));
	}

	// 5) Ring wrap / region recycle clears stale valid bits across the entire region.
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		const uint32_t regionBase = kRing / 2;
		const uint32_t regionSize = kRing / 4;
		MarkRange(bits.data(), kRing, regionBase, regionSize);
		CHECK(RangeValid(bits.data(), kRing, regionBase, regionSize));
		CHECK(RangeValid(bits.data(), kRing, regionBase + regionSize - 256, 256));
		// wyRingTryRotateRegion recycle: clear the whole region bitmap segment
		ClearRange(bits.data(), kRing, regionBase, regionSize);
		CHECK(!RangeValid(bits.data(), kRing, regionBase, 256));
		CHECK(!RangeValid(bits.data(), kRing, regionBase + regionSize - 256, 256));
		// writes after rotation restore only newly published units
		MarkRange(bits.data(), kRing, regionBase, 256);
		CHECK(RangeValid(bits.data(), kRing, regionBase, 256));
		CHECK(!RangeValid(bits.data(), kRing, regionBase + 256, 256));
	}

	// 6) Mixed CPU + GPU snapshot: slot cleared first, CPU pieces written to shadow, GPU piece invalidates;
	// publication is withheld when any GPU mirror piece exists (modeled by not marking the slot).
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		const uint32_t slot = 64 * 1024;
		ClearRange(bits.data(), kRing, slot, 4096);
		for (uint32_t u = 0; u < 16; ++u)
			CHECK(!RangeValid(bits.data(), kRing, slot + u * 256, 256));
		// CPU pieces would write shadow dest; GPU mirror piece range invalidated at enqueue
		ClearRange(bits.data(), kRing, slot + 2048, 512);
		CHECK(!RangeValid(bits.data(), kRing, slot + 2048, 512));
		// no MarkRange because l_gpuMirrorPieces != 0
		CHECK(!RangeValid(bits.data(), kRing, slot, 256));
	}

	// 7) Misaligned reader cannot be satisfied by unaligned write tail.
	{
		auto bits = MakeBits(kRing);
		Reset(bits.data(), kRing);
		MarkRange(bits.data(), kRing, 256, 1024);
		CHECK(RangeValid(bits.data(), kRing, 512, 768));
		CHECK(!RangeValid(bits.data(), kRing, 1024, 512)); // beyond marked range (unit 4 starts at 1024)
	}

	if (g_fail == 0)
	{
		std::printf("WyRingShadowModelTests: all passed\n");
		return 0;
	}
	std::printf("WyRingShadowModelTests: %d failed\n", g_fail);
	return 1;
}