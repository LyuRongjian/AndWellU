#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "Cafe/HW/Latte/Core/WyCpuShadowBits.h"

// B-1 directed tests: exercise the exact production WyCpuShadowBits helpers and a
// dependency-free model of the B-1 source-selection path (record pieces -> CPU shadow
// vs ring mapping, diag mismatch fallback, ring wrap).
namespace
{
	struct ShadowModel
	{
		uint32_t size;
		std::vector<uint8_t> data;
		std::vector<uint64_t> bits;

		explicit ShadowModel(uint32_t s)
			: size(s), data(s, 0xEE), bits(WyCpuShadowBits::BitWordCount(s), 0)
		{
		}

		void Upload(uint32_t off, uint32_t len, uint8_t seed)
		{
			std::vector<uint8_t> tmp(len);
			for (uint32_t i = 0; i < len; ++i)
				tmp[i] = (uint8_t)(seed + i * 7u);
			WyCpuShadowBits::Write(data.data(), bits.data(), size, tmp.data(), len, off);
		}

		bool Valid(uint32_t off, uint32_t len) const
		{
			return WyCpuShadowBits::RangeValid(data.data(), bits.data(), size, off, len);
		}

		void Invalidate(uint32_t off, uint32_t len)
		{
			WyCpuShadowBits::Invalidate(data.data(), bits.data(), size, off, len);
		}

		void MarkValid(uint32_t off, uint32_t len)
		{
			WyCpuShadowBits::MarkValid(data.data(), bits.data(), size, off, len);
		}

		// Mirrors VulkanRenderer::bufferCache_copy shadow maintenance.
		void Copy(uint32_t src, uint32_t dst, uint32_t len)
		{
			const bool srcValid = Valid(src, len);
			if (srcValid)
				std::memmove(data.data() + dst, data.data() + src, len);
			Invalidate(dst, len);
			if (srcValid)
				MarkValid(dst, len);
		}

		// Mirrors bufferCache_copyStreamoutToMainBuffer GPU-write invalidation.
		void GpuWrite(uint32_t dst, uint32_t len)
		{
			Invalidate(dst, len);
		}
	};

	struct Piece
	{
		uint32_t dstOff;
		uint32_t srcOff;
		uint32_t len;
		uint8_t fromMirror; // 0=record, 1=mirror gap, 2=base record
	};

	struct Ring
	{
		std::vector<uint8_t> mem;
		uint32_t cursor = 0;

		explicit Ring(uint32_t size) : mem(size, 0) {}

		uint32_t Alloc(uint32_t size, uint32_t align)
		{
			uint32_t off = (cursor + align - 1u) & ~(align - 1u);
			if (off + size > (uint32_t)mem.size())
			{
				off = 0;
				cursor = 0;
			}
			cursor = off + size;
			return off;
		}
	};

	struct AssembleResult
	{
		std::vector<uint8_t> out;
		uint32_t slotOff = 0;
		uint32_t hit = 0;
		uint32_t fallback = 0;
		uint32_t coalesce = 0;
		uint32_t cmp = 0;
		uint32_t unsafe = 0;
		uint32_t ringWraps = 0;
	};

	// Mirrors the B-1 source selection in VulkanRenderer.cpp after the Copilot review fixes:
	// - coalesce only when every piece is a record piece, dstOff is contiguous 0..size, and
	//   the whole shadow range is valid;
	// - diag sampling mismatch must fall back to original ring source bytes;
	// - ring allocation wraps independently of shadow validity.
	AssembleResult Assemble(ShadowModel& shadow, Ring& ring, uint32_t cacheOff, uint32_t cacheSize,
		const std::vector<Piece>& pieces, bool diagEnabled)
	{
		AssembleResult res;
		const uint32_t size = cacheSize;
		res.out.assign(size, 0);
		bool coalesceShadow = !pieces.empty() && shadow.Valid(cacheOff, size);
		if (coalesceShadow)
		{
			uint32_t cov = 0;
			for (const Piece& pc : pieces)
			{
				if (pc.fromMirror != 0u || pc.dstOff != cov)
				{
					coalesceShadow = false;
					break;
				}
				cov += pc.len;
			}
			if (cov != size)
				coalesceShadow = false;
		}
		uint32_t shadowHitSeq = 0; // per-call local mirror of performanceMonitor hit sequence
		if (coalesceShadow)
		{
			bool useShadow = true;
			if (diagEnabled && (shadowHitSeq & 7u) < (uint32_t)pieces.size())
			{
				bool eq = true;
				for (const Piece& pc : pieces)
				{
					if (std::memcmp(shadow.data.data() + cacheOff + pc.dstOff, ring.mem.data() + pc.srcOff, pc.len) != 0)
					{
						eq = false;
						break;
					}
				}
				res.cmp++;
				if (!eq)
				{
					res.unsafe++;
					useShadow = false;
				}
			}
			if (useShadow)
			{
				res.hit += (uint32_t)pieces.size();
				res.coalesce++;
				for (uint32_t i = 0; i < size; ++i)
					res.out[i] = shadow.data[cacheOff + i];
			}
			else
			{
				res.fallback += (uint32_t)pieces.size();
				for (const Piece& pc : pieces)
					std::memcpy(res.out.data() + pc.dstOff, ring.mem.data() + pc.srcOff, pc.len);
			}
		}
		else
		{
			for (size_t i = 0; i < pieces.size(); ++i)
			{
				const Piece& pc = pieces[i];
				if (pc.fromMirror == 0u || pc.fromMirror == 2u)
				{
					if (pc.fromMirror == 0u && shadow.Valid(cacheOff + pc.dstOff, pc.len))
					{
						bool useShadow = true;
						const uint32_t hitSeq = shadowHitSeq + 1u;
						if (diagEnabled && (hitSeq & 7u) == 0u)
						{
							res.cmp++;
							if (std::memcmp(shadow.data.data() + cacheOff + pc.dstOff, ring.mem.data() + pc.srcOff, pc.len) != 0)
							{
								res.unsafe++;
								useShadow = false;
							}
						}
						if (useShadow)
						{
							shadowHitSeq = hitSeq;
							res.hit++;
							std::memcpy(res.out.data() + pc.dstOff, shadow.data.data() + cacheOff + pc.dstOff, pc.len);
						}
						else
						{
							res.fallback++;
							std::memcpy(res.out.data() + pc.dstOff, ring.mem.data() + pc.srcOff, pc.len);
						}
					}
					else
					{
						res.fallback++;
						std::memcpy(res.out.data() + pc.dstOff, ring.mem.data() + pc.srcOff, pc.len);
					}
				}
				else
				{
					std::memcpy(res.out.data() + pc.dstOff, ring.mem.data() + pc.srcOff, pc.len);
				}
			}
		}
		const uint32_t before = ring.cursor;
		res.slotOff = ring.Alloc(size, 64);
		if (res.slotOff < before || (before == 0 && res.slotOff == 0))
			res.ringWraps++;
		std::memcpy(ring.mem.data() + res.slotOff, res.out.data(), size);
		return res;
	}

	bool NaiveValid(const ShadowModel& s, uint32_t off, uint32_t len)
	{
		uint32_t w = off >> 2;
		const uint32_t wEnd = (off + len - 1u) >> 2;
		for (; w <= wEnd; ++w)
			if ((s.bits[w >> 6] & (1ull << (w & 63u))) == 0)
				return false;
		return true;
	}

	void TestRangeValidWordBoundaries()
	{
		const uint32_t kSize = 0x8000; // 64-bit bitmap word covers 256 bytes
		ShadowModel s(kSize);
		s.Upload(0, kSize, 0x11);
		assert(s.Valid(0, kSize));
		// Word boundaries around the first 64-bit bitmap transition (64 * 4 = 256 bytes).
		for (uint32_t off : {0u, 1u, 3u, 252u, 253u, 255u, 256u, 257u, 259u, 511u, 512u, 1023u})
		{
			for (uint32_t len : {1u, 2u, 3u, 4u, 7u, 16u, 255u, 256u, 257u, 1024u})
			{
				if ((uint64_t)off + len > kSize)
					continue;
				assert(s.Valid(off, len));
				assert(NaiveValid(s, off, len));
			}
		}
		// Invalidate exactly one 4-byte word at each edge of a 64-bit batch.
		for (uint32_t word : {0u, 1u, 63u, 64u, 65u, 127u, 128u, 255u, 1023u, 2047u})
		{
			ShadowModel m(kSize);
			m.Upload(0, kSize, 0x33);
			const uint32_t off = word * 4u;
			m.Invalidate(off, 4u);
			assert(!m.Valid(off, 4u));
			if (word > 0u)
			{
				assert(!m.Valid(off - 4u, 8u)); // span touching invalid word
				assert(m.Valid(off - 4u, 4u));  // left neighbor stays valid
			}
			if (off + 8u <= kSize)
			{
				assert(!m.Valid(off, 8u));      // span touching invalid word
				assert(m.Valid(off + 4u, 4u));  // right neighbor stays valid
			}
			assert(!m.Valid(off, 1u));
			assert(!m.Valid(off + 3u, 1u));
			assert(!NaiveValid(m, off, 4u));
		}
		// Bounds checks.
		assert(!s.Valid(0, 0));
		assert(!s.Valid(kSize, 1));
		assert(!s.Valid(kSize - 1u, 2));
		// Deterministic pseudo-random invalidation/query differential check against naive word walk.
		uint32_t rng = 0x12345678u;
		for (int round = 0; round < 120; ++round)
		{
			rng = rng * 1664525u + 1013904223u;
			const uint32_t off = (rng % kSize) & ~3u;
			rng = rng * 1664525u + 1013904223u;
			const uint32_t words = 1u + (rng % 80u);
			const uint32_t len = (words * 4u > (kSize - off)) ? (kSize - off) : words * 4u;
			if ((round % 3) == 0)
				s.Invalidate(off, len);
			else if ((round % 3) == 1)
				s.Upload(off, len, (uint8_t)round);
			rng = rng * 1664525u + 1013904223u;
			const uint32_t qoff = rng % (kSize - 17u);
			rng = rng * 1664525u + 1013904223u;
			const uint32_t qlen = 1u + (rng % 17u);
			assert(s.Valid(qoff, qlen) == NaiveValid(s, qoff, qlen));
		}
	}

	void TestPartialOverwrite()
	{
		// Unaligned partial upload over an already-valid shadow must invalidate the partial
		// leading/trailing 4-byte words, while fully covered interior words stay valid.
		ShadowModel s(0x4000);
		s.Upload(0, 0x4000, 0x21);
		const uint32_t off = 0x3A1;
		const uint32_t len = 9; // bytes 0x3A1..0x3A9: partial leading word (0x3A0), full word (0x3A4), partial trailing word (0x3A8)
		s.Upload(off, len, 0x55);
		assert(!s.Valid(0x3A0, 4)); // partial leading word was cleared
		assert(s.Valid(0x3A4, 4));  // fully covered interior word stays valid
		assert(!s.Valid(0x3A8, 4)); // partial trailing word was cleared
		assert(!s.Valid(0x3A0, 0x14));
		assert(s.Valid(0x3BC, 4));  // untouched neighbor remains valid
		for (uint32_t i = 0; i < len; ++i)
			assert(s.data[off + i] == (uint8_t)(0x55 + i * 7u));
		// A tiny write hitting two partial words clears both.
		ShadowModel t(0x100);
		t.Upload(0, 0x100, 1);
		t.Upload(2, 3, 2); // bytes 2..4 -> word0 partial, word1 partial
		assert(!t.Valid(0, 4));
		assert(!t.Valid(4, 4));
		assert(t.Valid(8, 4));
		// A full aligned overwrite restores validity and new bytes.
		s.Upload(0x3A0, 0x10, 0x77);
		assert(s.Valid(0x3A0, 0x10));
		assert(s.Valid(0x3A0, 0x100));
		for (uint32_t i = 0; i < 0x10; ++i)
			assert(s.data[0x3A0 + i] == (uint8_t)(0x77 + i * 7u));
	}

	void TestBufferCacheCopy()
	{
		ShadowModel s(0x2000);
		s.Upload(0x100, 0x100, 0x40);
		assert(s.Valid(0x100, 0x100));
		// Copy from valid source marks destination valid and carries bytes.
		s.Copy(0x100, 0x1800, 0x100);
		assert(s.Valid(0x1800, 0x100));
		for (uint32_t i = 0; i < 0x100; ++i)
			assert(s.data[0x1800 + i] == s.data[0x100 + i]);
		// Copy from an invalidated source invalidates destination (including a previously valid dst).
		s.Invalidate(0x300, 0x10);
		s.Copy(0x300, 0x1800, 0x10);
		assert(!s.Valid(0x1800, 0x10));
		assert(s.Valid(0x1810, 0xF0)); // rest of previous copy stays valid
		// Copy touching one invalid word invalidates the whole destination request.
		s.Copy(0x2F0, 0x1A00, 0x20); // src spans words 0x2F0..0x30F; 0x300..0x30F invalid
		assert(!s.Valid(0x1A00, 0x20));
	}

	void TestGpuWriteInvalidation()
	{
		ShadowModel s(0x2000);
		s.Upload(0, 0x2000, 0x60);
		assert(s.Valid(0, 0x2000));
		// Streamout/GPU write invalidates only the overwritten words.
		s.GpuWrite(0x200, 0x80);
		assert(!s.Valid(0x200, 0x80));
		assert(!s.Valid(0x200, 1));
		assert(!s.Valid(0x27F, 1));
		assert(!s.Valid(0x1C0, 0x80)); // overlaps start (0x1C0..0x240)
		assert(!s.Valid(0x240, 0x40)); // overlaps end (0x240..0x280)
		assert(!s.Valid(0x240, 0x80)); // spans tail of invalid and start of valid
		assert(s.Valid(0x1C0, 0x40));  // before
		assert(s.Valid(0x280, 0x40));  // after
		// A CPU re-upload of the range restores validity.
		s.Upload(0x200, 0x80, 0x90);
		assert(s.Valid(0x200, 0x80));
	}

	void TestRingWrapAndShadowCopy()
	{
		ShadowModel s(0x2000);
		s.Upload(0x200, 0x80, 0x10); // cache range [0x200,0x280)
		Ring ring(0x400);
		// Old ring record sources hold the same bytes as shadow initially.
		for (uint32_t i = 0; i < 0x80; ++i)
			ring.mem[0x100 + i] = s.data[0x200 + i];
		std::vector<Piece> pieces;
		for (uint32_t i = 0; i < 4; ++i)
			pieces.push_back({i * 0x20u, 0x100u + i * 0x20u, 0x20u, 0});
		ring.cursor = 0x380;
		// First build ends at the ring edge, second build must wrap to offset 0.
		AssembleResult r1 = Assemble(s, ring, 0x200, 0x80, pieces, true);
		assert(r1.coalesce == 1 && r1.hit == 4 && r1.fallback == 0 && r1.unsafe == 0);
		assert(r1.slotOff == 0x380);
		assert(std::memcmp(ring.mem.data() + 0x380, s.data.data() + 0x200, 0x80) == 0);
		AssembleResult r2 = Assemble(s, ring, 0x200, 0x80, pieces, true);
		assert(r2.coalesce == 1 && r2.hit == 4 && r2.fallback == 0 && r2.unsafe == 0);
		assert(r2.slotOff == 0 && r2.ringWraps == 1);
		assert(std::memcmp(ring.mem.data() + 0, s.data.data() + 0x200, 0x80) == 0);
		// New CPU upload after wrap: shadow stays authoritative and independent of ring rotation.
		s.Upload(0x200, 0x80, 0xAA);
		ring.cursor = 0x3C0;
		AssembleResult r3 = Assemble(s, ring, 0x200, 0x80, pieces, false);
		assert(r3.slotOff == 0 && r3.ringWraps == 1);
		assert(r3.coalesce == 1 && r3.hit == 4 && r3.unsafe == 0);
		assert(std::memcmp(ring.mem.data() + 0, s.data.data() + 0x200, 0x80) == 0);
		// Partial invalidation (e.g. GPU write) forces that range off the shadow path; untouched
		// record pieces still come from shadow.
		s.Invalidate(0x220, 0x20); // second piece word-invalid
		ring.cursor = 0x3C0; // force the next allocation to wrap to offset 0 again
		std::vector<Piece> pieces2 = pieces;
		AssembleResult r4 = Assemble(s, ring, 0x200, 0x80, pieces2, false);
		assert(r4.coalesce == 0);
		assert(r4.hit == 3 && r4.fallback == 1);
		// The invalid piece copies from its ring record source (old bytes), valid pieces use shadow.
		assert(std::memcmp(r4.out.data() + 0x20, ring.mem.data() + 0x120, 0x20) == 0);
		assert(std::memcmp(r4.out.data() + 0x00, s.data.data() + 0x200, 0x20) == 0);
		assert(r4.slotOff == 0 && r4.ringWraps == 1);
	}

	void TestDiagMismatchFallsBackToRing()
	{
		// Simulate a missing invalidation: shadow says valid and contains newer bytes, but the
		// ring record source still holds older bytes. Diag must detect mismatch and deliver the
		// original ring bytes, not the shadow bytes.
		ShadowModel s(0x1000);
		s.Upload(0x100, 0x80, 0x33);
		Ring ring(0x400);
		for (uint32_t i = 0; i < 0x80; ++i)
			ring.mem[0x80 + i] = (uint8_t)(0xC0 + (i & 0x3F)); // deliberately different old ring bytes
		std::vector<Piece> pieces;
		for (uint32_t i = 0; i < 4; ++i)
			pieces.push_back({i * 0x20u, 0x80u + i * 0x20u, 0x20u, 0});
		AssembleResult r = Assemble(s, ring, 0x100, 0x80, pieces, true);
		assert(r.cmp == 1);
		assert(r.unsafe == 1);
		assert(r.hit == 0 && r.coalesce == 0 && r.fallback == 4);
		assert(std::memcmp(r.out.data(), ring.mem.data() + 0x80, 0x80) == 0);
	}

	void TestDiagFallbackPieceDirect()
	{
		// Build a request where coalesce is false due to one invalid final word, and compare
		// per-piece behavior: 7 valid pieces use shadow; the 8th (sampled) mismatch falls back ring.
		ShadowModel s(0x1000);
		s.Upload(0, 0x100, 0x22);
		Ring ring(0x400);
		std::vector<Piece> pieces;
		for (uint32_t i = 0; i < 8; ++i)
		{
			pieces.push_back({i * 0x20u, 0x100u + i * 0x20u, 0x20u, 0});
			std::memcpy(ring.mem.data() + 0x100 + i * 0x20u, s.data.data() + i * 0x20u, 0x20);
		}
		// Invalidate last word of the 8th piece so whole-range coalesce is false, while the
		// 8th piece is also invalid => per-piece fallback; set up mismatch on 8th instead:
		// make piece 7's *shadow* invalid? We need per-piece branch with shadow valid for all 8
		// and diag sampling at hitSeq=8. Coalesce will be true unless a non-record piece exists.
		// Add a base piece (fromMirror=2) at dst 0x100? It extends beyond size; instead make
		// request size 0x20 larger and place base piece at the end covering [0x100,0x120) using
		// cacheOff 0. Then coalesce check fails because last piece fromMirror=2.
		ShadowModel s2(0x1000);
		s2.Upload(0, 0x120, 0x44);
		Ring ring2(0x400);
		std::vector<Piece> p2;
		for (uint32_t i = 0; i < 8; ++i)
		{
			p2.push_back({i * 0x20u, 0x200u + i * 0x20u, 0x20u, 0});
			std::memcpy(ring2.mem.data() + 0x200 + i * 0x20u, s2.data.data() + i * 0x20u, 0x20);
		}
		p2.push_back({0x100u, 0x0u, 0x20u, 2}); // base piece, coalesce disabled
		// Mismatch only in the 8th record piece's ring source; sample triggers at hitSeq=8.
		ring2.mem[0x200 + 7u * 0x20u + 9u] ^= 0xA5;
		AssembleResult r = Assemble(s2, ring2, 0, 0x120, p2, true);
		assert(r.cmp == 1);
		assert(r.unsafe == 1);
		assert(r.coalesce == 0);
		assert(r.hit == 7 && r.fallback == 2); // 8th record + base piece are ring-sourced
		// First 7 pieces match shadow; 8th piece equals the (corrupted) ring source.
		assert(std::memcmp(r.out.data(), s2.data.data(), 7u * 0x20u) == 0);
		assert(std::memcmp(r.out.data() + 7u * 0x20u, ring2.mem.data() + 0x200 + 7u * 0x20u, 0x20u) == 0);
	}
}

int main()
{
	TestRangeValidWordBoundaries();
	TestPartialOverwrite();
	TestBufferCacheCopy();
	TestGpuWriteInvalidation();
	TestRingWrapAndShadowCopy();
	TestDiagMismatchFallsBackToRing();
	TestDiagFallbackPieceDirect();
	printf("WyCpuShadowModelTests: all passed\n");
	return 0;
}