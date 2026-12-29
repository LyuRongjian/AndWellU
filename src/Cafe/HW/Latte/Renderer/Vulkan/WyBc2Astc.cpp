#include "Cafe/HW/Latte/Renderer/Vulkan/WyBc2Astc.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureViewVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cemu/Logging/CemuLogging.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace WyBc2Astc
{

namespace
{
	// -------------------------------------------------------------------------
	// Khronos ASTC 4x4 LDR Analytical Block Encoder (Mode A/B/C)
	// -------------------------------------------------------------------------
	// Table 98 (5 trits -> 8-bit container) & Table 103 (Range 47: 1 trit + 4 bits)
	struct AstcLuts
	{
		uint8_t tritTo8Bit[243]{};
		uint8_t byteToR47[256]{};
		uint8_t r47Unquant[48]{};

		AstcLuts()
		{
			std::memset(tritTo8Bit, 0, sizeof(tritTo8Bit));
			bool seen[243]{};
			for (uint32_t T = 0; T < 256; ++T)
			{
				uint32_t C, t0, t1, t2, t3, t4;
				if (((T >> 2) & 7u) == 7u)
				{
					C = (((T >> 5) & 7u) << 2) | (T & 3u);
					t4 = 2;
					t3 = 2;
				}
				else
				{
					C = T & 31u;
					if (((T >> 5) & 3u) == 3u)
					{
						t4 = 2;
						t3 = (T >> 7) & 1u;
					}
					else
					{
						t4 = (T >> 7) & 1u;
						t3 = (T >> 5) & 3u;
					}
				}
				if ((C & 3u) == 3u)
				{
					t2 = 2;
					t1 = (C >> 4) & 1u;
					t0 = (((C >> 3) & 1u) << 1) | (((C >> 2) & 1u) & (~((C >> 3) & 1u) & 1u));
				}
				else if (((C >> 2) & 3u) == 3u)
				{
					t2 = 2;
					t1 = 2;
					t0 = C & 3u;
				}
				else
				{
					t2 = (C >> 4) & 1u;
					t1 = (C >> 2) & 3u;
					t0 = (((C >> 1) & 1u) << 1) | ((C & 1u) & (~((C >> 1) & 1u) & 1u));
				}
				if (t0 <= 2 && t1 <= 2 && t2 <= 2 && t3 <= 2 && t4 <= 2)
				{
					const uint32_t idx = t0 + t1 * 3u + t2 * 9u + t3 * 27u + t4 * 81u;
					if (!seen[idx])
					{
						seen[idx] = true;
						tritTo8Bit[idx] = (uint8_t)T;
					}
				}
			}

			for (uint32_t val = 0; val < 48; ++val)
			{
				const uint32_t t = val >> 4;
				const uint32_t m = val & 15u;
				const uint32_t a = (m & 1u) ? 0x1FFu : 0u;
				const uint32_t b2 = (m >> 3) & 1u;
				const uint32_t b1 = (m >> 2) & 1u;
				const uint32_t b0 = (m >> 1) & 1u;
				const uint32_t B = (b2 << 8) | (b1 << 7) | (b0 << 6) | (b2 << 2) | (b1 << 1) | b0;
				uint32_t res = t * 23u + B;
				res ^= a;
				r47Unquant[val] = (uint8_t)((a & 0x80u) | (res >> 2));
			}

			for (uint32_t byteVal = 0; byteVal < 256; ++byteVal)
			{
				uint32_t bestVal = 0;
				uint32_t bestErr = 9999;
				for (uint32_t v = 0; v < 48; ++v)
				{
					const int diff = (int)r47Unquant[v] - (int)byteVal;
					const uint32_t err = (uint32_t)(diff < 0 ? -diff : diff);
					if (err < bestErr)
					{
						bestErr = err;
						bestVal = v;
					}
				}
				byteToR47[byteVal] = (uint8_t)bestVal;
			}
		}
	};

	static const AstcLuts& GetAstcLuts()
	{
		static const AstcLuts s_luts;
		return s_luts;
	}

	struct BitWriter128
	{
		uint64_t lo = 0;
		uint64_t hi = 0;

		inline void WriteBits(uint32_t pos, uint32_t count, uint64_t val)
		{
			const uint64_t mask = (count == 64) ? ~0ULL : ((1ULL << count) - 1ULL);
			val &= mask;
			if (pos + count <= 64)
			{
				lo |= (val << pos);
			}
			else if (pos >= 64)
			{
				hi |= (val << (pos - 64));
			}
			else
			{
				const uint32_t loBits = 64 - pos;
				lo |= (val << pos);
				hi |= (val >> loBits);
			}
		}

		// ASTC weight stream is stored bit-reversed from bit 127 downward.
		inline void WriteWeightBit(uint32_t wBitIdx, uint32_t bitVal)
		{
			if (!bitVal)
				return;
			const uint32_t pos = 127u - wBitIdx;
			if (pos >= 64)
				hi |= (1ULL << (pos - 64));
			else
				lo |= (1ULL << pos);
		}

		inline void Store(uint8_t* out) const
		{
			std::memcpy(out, &lo, 8);
			std::memcpy(out + 8, &hi, 8);
		}
	};

	static inline uint32_t QuantizeWeight2Bit(float t)
	{
		// ASTC 2-bit weight levels: {0, 21, 43, 64} / 64 -> midpoints 0.164, 0.5, 0.836
		if (t < 0.1640625f) return 0u;
		if (t < 0.5f) return 1u;
		if (t < 0.8359375f) return 2u;
		return 3u;
	}

	// Fast principal-axis 2-endpoint RGB fit for a 4x4 block (zero iterative search)
	static inline void FitRgbEndpoints(const uint8_t px[16][4],
		uint8_t& r0, uint8_t& g0, uint8_t& b0,
		uint8_t& r1, uint8_t& g1, uint8_t& b1,
		uint8_t outWeights[16])
	{
		uint8_t minR = 255, minG = 255, minB = 255;
		uint8_t maxR = 0, maxG = 0, maxB = 0;
		for (int i = 0; i < 16; ++i)
		{
			minR = std::min(minR, px[i][0]); maxR = std::max(maxR, px[i][0]);
			minG = std::min(minG, px[i][1]); maxG = std::max(maxG, px[i][1]);
			minB = std::min(minB, px[i][2]); maxB = std::max(maxB, px[i][2]);
		}
		// Pick the axis along the bounding-box diagonal oriented by the widest channel
		// using actual block extreme pixels to preserve BC1 RGB565 endpoints cleanly.
		float dr = (float)(maxR - minR);
		float dg = (float)(maxG - minG);
		float db = (float)(maxB - minB);
		if (dr == 0.0f && dg == 0.0f && db == 0.0f)
		{
			r0 = r1 = minR; g0 = g1 = minG; b0 = b1 = minB;
			std::memset(outWeights, 0, 16);
			return;
		}
		// Compute covariance-guided sign relative to mean so anti-correlated channels align
		float mr = 0.0f, mg = 0.0f, mb = 0.0f;
		for (int i = 0; i < 16; ++i) { mr += px[i][0]; mg += px[i][1]; mb += px[i][2]; }
		mr *= 0.0625f; mg *= 0.0625f; mb *= 0.0625f;

		float covRG = 0.0f, covRB = 0.0f, covGB = 0.0f;
		for (int i = 0; i < 16; ++i)
		{
			const float xr = px[i][0] - mr;
			const float xg = px[i][1] - mg;
			const float xb = px[i][2] - mb;
			covRG += xr * xg;
			covRB += xr * xb;
			covGB += xg * xb;
		}
		float ax = dr, ay = dg, az = db;
		if (dr >= dg && dr >= db)
		{
			if (covRG < 0.0f) ay = -ay;
			if (covRB < 0.0f) az = -az;
		}
		else if (dg >= dr && dg >= db)
		{
			if (covRG < 0.0f) ax = -ax;
			if (covGB < 0.0f) az = -az;
		}
		else
		{
			if (covRB < 0.0f) ax = -ax;
			if (covGB < 0.0f) ay = -ay;
		}

		float minProj = 1e30f, maxProj = -1e30f;
		int idxMin = 0, idxMax = 0;
		for (int i = 0; i < 16; ++i)
		{
			const float p = px[i][0] * ax + px[i][1] * ay + px[i][2] * az;
			if (p < minProj) { minProj = p; idxMin = i; }
			if (p > maxProj) { maxProj = p; idxMax = i; }
		}
		r0 = px[idxMin][0]; g0 = px[idxMin][1]; b0 = px[idxMin][2];
		r1 = px[idxMax][0]; g1 = px[idxMax][1]; b1 = px[idxMax][2];

		const float vx = (float)r1 - (float)r0;
		const float vy = (float)g1 - (float)g0;
		const float vz = (float)b1 - (float)b0;
		const float denom = vx * vx + vy * vy + vz * vz;
		if (denom < 1e-3f)
		{
			std::memset(outWeights, 0, 16);
			return;
		}
		const float invDenom = 1.0f / denom;
		for (int i = 0; i < 16; ++i)
		{
			const float t = ((px[i][0] - (float)r0) * vx +
				(px[i][1] - (float)g0) * vy +
				(px[i][2] - (float)b0) * vz) * invDenom;
			outWeights[i] = (uint8_t)QuantizeWeight2Bit(t);
		}
	}

	static inline void EncodeBlock4x4(const uint8_t px[16][4], uint8_t* out16)
	{
		// Check solid color & alpha range
		uint8_t minA = 255, maxA = 0;
		bool allSame = true;
		const uint8_t firstR = px[0][0], firstG = px[0][1], firstB = px[0][2], firstA = px[0][3];
		for (int i = 0; i < 16; ++i)
		{
			minA = std::min(minA, px[i][3]);
			maxA = std::max(maxA, px[i][3]);
			if (px[i][0] != firstR || px[i][1] != firstG || px[i][2] != firstB || px[i][3] != firstA)
				allSame = false;
		}

		// Mode C: Void-Extent LDR (100% lossless solid block)
		if (allSame)
		{
			BitWriter128 bw;
			bw.lo = 0xFFFFFFFFFFFFFDFCULL;
			const uint64_t r16 = ((uint64_t)firstR << 8) | firstR;
			const uint64_t g16 = ((uint64_t)firstG << 8) | firstG;
			const uint64_t b16 = ((uint64_t)firstB << 8) | firstB;
			const uint64_t a16 = ((uint64_t)firstA << 8) | firstA;
			bw.hi = r16 | (g16 << 16) | (b16 << 32) | (a16 << 48);
			bw.Store(out16);
			return;
		}

		uint8_t r0, g0, b0, r1, g1, b1;
		uint8_t wRgb[16];
		FitRgbEndpoints(px, r0, g0, b0, r1, g1, b1, wRgb);

		// Mode A1: Opaque (minA == maxA == 255) -> single-plane 4x4, 2-bit weights, CEM=8 (LDR RGB Direct)
		// Mode A2: Constant alpha (minA == maxA < 255) -> single-plane 4x4, 2-bit weights, CEM=12 (LDR RGBA Direct)
		if (minA == maxA)
		{
			BitWriter128 bw;
			// Block mode 0x042: D=0, H=0, B=0 (w=4), A=2 (h=4), R=4 (0b100 -> range 3 = 2-bit weights, 32 bits >= 24 min)
			bw.WriteBits(0, 11, 0x042u);
			bw.WriteBits(11, 2, 0u); // 1 partition
			if (minA == 255)
			{
				bw.WriteBits(13, 4, 8u); // CEM = 8 (LDR RGB Direct, 6 x 8-bit values)
				bw.WriteBits(17, 8, r0);
				bw.WriteBits(25, 8, r1);
				bw.WriteBits(33, 8, g0);
				bw.WriteBits(41, 8, g1);
				bw.WriteBits(49, 8, b0);
				bw.WriteBits(57, 8, b1);
			}
			else
			{
				bw.WriteBits(13, 4, 12u); // CEM = 12 (LDR RGBA Direct, 8 x 8-bit values)
				bw.WriteBits(17, 8, r0);
				bw.WriteBits(25, 8, r1);
				bw.WriteBits(33, 8, g0);
				bw.WriteBits(41, 8, g1);
				bw.WriteBits(49, 8, b0);
				bw.WriteBits(57, 8, b1);
				bw.WriteBits(65, 8, minA);
				bw.WriteBits(73, 8, maxA);
			}
			for (uint32_t i = 0; i < 16; ++i)
			{
				bw.WriteWeightBit(i * 2u + 0u, wRgb[i] & 1u);
				bw.WriteWeightBit(i * 2u + 1u, (wRgb[i] >> 1) & 1u);
			}
			bw.Store(out16);
			return;
		}

		// Mode B: Varying alpha -> Dual-plane 4x4 (0x441), CEM=12 (LDR RGBA Direct), CCS=3 (Alpha on plane 1),
		// 2-bit weights per plane (64 bits), 8 endpoints in Range 47 (1 trit + 4 bits = 45 bits).
		const AstcLuts& luts = GetAstcLuts();
		const uint8_t epBytes[8] = { r0, r1, g0, g1, b0, b1, minA, maxA };
		uint8_t epTrits[10]{};
		uint8_t epBits[10]{};
		for (int i = 0; i < 8; ++i)
		{
			const uint8_t qv = luts.byteToR47[epBytes[i]];
			epTrits[i] = (uint8_t)(qv >> 4);
			epBits[i] = (uint8_t)(qv & 15u);
		}
		const uint8_t T0 = luts.tritTo8Bit[epTrits[0] + epTrits[1] * 3u + epTrits[2] * 9u + epTrits[3] * 27u + epTrits[4] * 81u];
		const uint8_t T1 = luts.tritTo8Bit[epTrits[5] + epTrits[6] * 3u + epTrits[7] * 9u];

		BitWriter128 bw;
		bw.WriteBits(0, 11, 0x442u); // D=1, H=0, w=4, h=4, R=4 (0b100 -> 2-bit weights per plane, 64 bits)
		bw.WriteBits(11, 2, 0u);     // 1 partition
		bw.WriteBits(13, 4, 12u);    // CEM = 12 (LDR RGBA Direct)

		// Pack 8 Range-47 (trit + 4-bit) endpoint values starting at bit 17 (45 bits -> bits 17..61)
		// Group 0 (values 0..4, 28 bits): m0(4), T0[1:0](2), m1(4), T0[3:2](2), m2(4), T0[4](1), m3(4), T0[6:5](2), m4(4), T0[7](1)
		uint32_t pos = 17;
		bw.WriteBits(pos, 4, epBits[0]); pos += 4;
		bw.WriteBits(pos, 2, T0 & 3u); pos += 2;
		bw.WriteBits(pos, 4, epBits[1]); pos += 4;
		bw.WriteBits(pos, 2, (T0 >> 2) & 3u); pos += 2;
		bw.WriteBits(pos, 4, epBits[2]); pos += 4;
		bw.WriteBits(pos, 1, (T0 >> 4) & 1u); pos += 1;
		bw.WriteBits(pos, 4, epBits[3]); pos += 4;
		bw.WriteBits(pos, 2, (T0 >> 5) & 3u); pos += 2;
		bw.WriteBits(pos, 4, epBits[4]); pos += 4;
		bw.WriteBits(pos, 1, (T0 >> 7) & 1u); pos += 1;
		// Group 1 (values 5..7, 17 bits): m5(4), T1[1:0](2), m6(4), T1[3:2](2), m7(4), T1[4](1)
		bw.WriteBits(pos, 4, epBits[5]); pos += 4;
		bw.WriteBits(pos, 2, T1 & 3u); pos += 2;
		bw.WriteBits(pos, 4, epBits[6]); pos += 4;
		bw.WriteBits(pos, 2, (T1 >> 2) & 3u); pos += 2;
		bw.WriteBits(pos, 4, epBits[7]); pos += 4;
		bw.WriteBits(pos, 1, (T1 >> 4) & 1u); pos += 1;
		// pos == 62

		// CCS = 3 (Alpha on plane 1) at bits [62..63] (immediately below 64-bit weight stream)
		bw.WriteBits(62, 2, 3u);

		// Weights: 16 texels x 2 planes x 2 bits = 64 bits (reversed from bit 127 down to bit 64)
		const float invAlphaSpan = 1.0f / (float)(maxA - minA);
		for (uint32_t i = 0; i < 16; ++i)
		{
			const uint32_t wA = QuantizeWeight2Bit((float)(px[i][3] - minA) * invAlphaSpan);
			bw.WriteWeightBit(i * 4u + 0u, wRgb[i] & 1u);
			bw.WriteWeightBit(i * 4u + 1u, (wRgb[i] >> 1) & 1u);
			bw.WriteWeightBit(i * 4u + 2u, wA & 1u);
			bw.WriteWeightBit(i * 4u + 3u, (wA >> 1) & 1u);
		}
		bw.Store(out16);
	}

	// -------------------------------------------------------------------------
	// Content-Hashed 512MB LRU Cache + Background Worker + Ready Upload Queue
	// -------------------------------------------------------------------------
	static inline uint64_t HashBytes64(const uint8_t* data, size_t len, uint64_t seed = 0xCBF29CE484222325ULL)
	{
		uint64_t h = seed;
		const size_t n8 = len / 8;
		const uint64_t* p8 = reinterpret_cast<const uint64_t*>(data);
		for (size_t i = 0; i < n8; ++i)
		{
			h ^= p8[i];
			h *= 0x100000001B3ULL;
		}
		for (size_t i = n8 * 8; i < len; ++i)
		{
			h ^= data[i];
			h *= 0x100000001B3ULL;
		}
		return h;
	}

	struct CacheKey
	{
		uint64_t contentHash = 0;
		uint32_t version = kTranscoderVersion;
		uint32_t gx2Format = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		uint16_t mipLevels = 0;
		uint16_t arrayLayers = 0;

		bool operator==(const CacheKey& o) const
		{
			return contentHash == o.contentHash && version == o.version && gx2Format == o.gx2Format &&
				width == o.width && height == o.height && mipLevels == o.mipLevels && arrayLayers == o.arrayLayers;
		}
	};

	struct CacheKeyHash
	{
		size_t operator()(const CacheKey& k) const
		{
			uint64_t h = k.contentHash;
			h ^= ((uint64_t)k.gx2Format << 32) | k.version;
			h *= 0x9E3779B97F4A7C15ULL;
			h ^= ((uint64_t)k.width << 32) | k.height;
			h ^= ((uint64_t)k.mipLevels << 16) | k.arrayLayers;
			return (size_t)(h ^ (h >> 33));
		}
	};

	struct AstcSubresource
	{
		uint32_t mip = 0;
		uint32_t layer = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t offset = 0;
		uint32_t size = 0;
	};

	struct CacheEntry
	{
		CacheKey key;
		std::vector<uint8_t> astcBytes;
		std::vector<AstcSubresource> subresources;
	};

	struct PendingSlice
	{
		uint32_t mip = 0;
		uint32_t layer = 0;
		uint32_t width = 0;
		uint32_t height = 0;
		std::vector<uint8_t> rgba;
		uint64_t hash = 0;
	};

	struct PendingTextureAssembly
	{
		uint64_t textureId = 0;
		uint64_t expectedTransferWriteSeq = 0;
		uint32_t gx2Format = 0;
		uint32_t baseW = 0;
		uint32_t baseH = 0;
		uint16_t mipLevels = 0;
		uint16_t arrayLayers = 0;
		uint32_t receivedCount = 0;
		std::vector<PendingSlice> slices;
	};

	struct TranscodeJob
	{
		uint64_t textureId = 0;
		uint64_t expectedTransferWriteSeq = 0;
		CacheKey key;
		std::vector<PendingSlice> slices;
	};

	struct ReadySwap
	{
		uint64_t textureId = 0;
		uint64_t expectedTransferWriteSeq = 0;
		std::shared_ptr<CacheEntry> entry;
	};

	struct Manager
	{
		static constexpr size_t kMaxPendingJobs = 96;
		static constexpr uint32_t kMaxSwapsPerFrame = 4;
		static constexpr uint32_t kMaxSwapBytesPerFrame = 2 * 1024 * 1024;

		// Only accessed on LatteThread
		std::unordered_map<uint64_t, LatteTextureVk*> liveTextures;
		std::unordered_map<uint64_t, PendingTextureAssembly> assemblies;

		// Shared between LatteThread and worker
		std::mutex mtx;
		std::condition_variable cv;
		bool stop = false;
		bool workerStarted = false;
		std::thread worker;

		// 512MB LRU cache
		std::list<std::shared_ptr<CacheEntry>> lruList;
		std::unordered_map<CacheKey, std::list<std::shared_ptr<CacheEntry>>::iterator, CacheKeyHash> lruMap;
		uint64_t cacheBytes = 0;

		std::deque<TranscodeJob> jobQueue;
		std::deque<ReadySwap> readyQueue;

		// Stats (R2/R3/Qoder #4 reporting)
		std::atomic<uint64_t> statHits{ 0 };
		std::atomic<uint64_t> statMisses{ 0 };
		std::atomic<uint64_t> statTranscoded{ 0 };
		std::atomic<uint64_t> statSwapped{ 0 };
		std::atomic<uint64_t> statFallbacks{ 0 };
		std::atomic<uint64_t> statInvalidated{ 0 };
		std::atomic<uint64_t> statEvictions{ 0 };
		std::atomic<uint64_t> statTranscodeUsTotal{ 0 };
		uint64_t lastLogFrame = 0;

		~Manager() { StopWorker(); }

		void EnsureWorkerLocked()
		{
			if (workerStarted)
				return;
			workerStarted = true;
			stop = false;
			worker = std::thread([this]() { WorkerLoop(); });
		}

		void StopWorker()
		{
			{
				std::lock_guard<std::mutex> lk(mtx);
				if (!workerStarted)
					return;
				stop = true;
			}
			cv.notify_all();
			if (worker.joinable())
				worker.join();
			workerStarted = false;
		}

		std::shared_ptr<CacheEntry> LookupCacheLocked(const CacheKey& key)
		{
			auto it = lruMap.find(key);
			if (it == lruMap.end())
				return nullptr;
			lruList.splice(lruList.begin(), lruList, it->second);
			return *it->second;
		}

		void InsertCacheLocked(std::shared_ptr<CacheEntry> entry)
		{
			const uint64_t sz = entry->astcBytes.size();
			if (sz > kCacheBudgetBytes)
				return;
			if (lruMap.find(entry->key) != lruMap.end())
				return;
			while (cacheBytes + sz > kCacheBudgetBytes && !lruList.empty())
			{
				auto victim = lruList.back();
				cacheBytes -= victim->astcBytes.size();
				lruMap.erase(victim->key);
				lruList.pop_back();
				statEvictions.fetch_add(1, std::memory_order_relaxed);
			}
			lruList.push_front(entry);
			lruMap.emplace(entry->key, lruList.begin());
			cacheBytes += sz;
		}

		void WorkerLoop()
		{
			for (;;)
			{
				TranscodeJob job;
				{
					std::unique_lock<std::mutex> lk(mtx);
					cv.wait(lk, [this]() { return stop || !jobQueue.empty(); });
					if (stop)
						return;
					job = std::move(jobQueue.front());
					jobQueue.pop_front();
				}

				// Check if another identical content job already populated the cache
				{
					std::lock_guard<std::mutex> lk(mtx);
					if (auto hit = LookupCacheLocked(job.key))
					{
						statHits.fetch_add(1, std::memory_order_relaxed);
						readyQueue.push_back(ReadySwap{ job.textureId, job.expectedTransferWriteSeq, std::move(hit) });
						continue;
					}
				}

				const auto t0 = std::chrono::steady_clock::now();
				auto entry = std::make_shared<CacheEntry>();
				entry->key = job.key;
				uint64_t totalAstcBytes = 0;
				entry->subresources.reserve(job.slices.size());
				for (const auto& s : job.slices)
				{
					const uint32_t bx = (s.width + 3u) / 4u;
					const uint32_t by = (s.height + 3u) / 4u;
					const uint32_t bytes = bx * by * 16u;
					AstcSubresource sr;
					sr.mip = s.mip;
					sr.layer = s.layer;
					sr.width = s.width;
					sr.height = s.height;
					sr.offset = (uint32_t)totalAstcBytes;
					sr.size = bytes;
					entry->subresources.push_back(sr);
					totalAstcBytes += bytes;
				}
				entry->astcBytes.resize((size_t)totalAstcBytes);
				for (size_t i = 0; i < job.slices.size(); ++i)
				{
					const auto& s = job.slices[i];
					const auto& sr = entry->subresources[i];
					EncodeRgba8ToAstc4x4(s.rgba.data(), s.width, s.height, entry->astcBytes.data() + sr.offset);
				}
				const auto t1 = std::chrono::steady_clock::now();
				const uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
				statTranscoded.fetch_add(1, std::memory_order_relaxed);
				statTranscodeUsTotal.fetch_add(us, std::memory_order_relaxed);

				{
					std::lock_guard<std::mutex> lk(mtx);
					InsertCacheLocked(entry);
					readyQueue.push_back(ReadySwap{ job.textureId, job.expectedTransferWriteSeq, std::move(entry) });
				}
			}
		}
	};

	static Manager& GetMgr()
	{
		static Manager s_mgr;
		return s_mgr;
	}
} // anonymous namespace

bool Enabled()
{
	static const bool s_enabled = []() {
#ifdef __ANDROID__
		char p[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.bc2astc", p) > 0 && p[0] == '1')
			return true;
		return false; // Default OFF (0); opt-in via debug.andwellu.bc2astc=1
#else
		return false;
#endif
	}();
	return s_enabled;
}

bool IsEligibleFormat(Latte::E_GX2SURFFMT fmt)
{
	switch (fmt)
	{
	case Latte::E_GX2SURFFMT::BC1_UNORM:
	case Latte::E_GX2SURFFMT::BC1_SRGB:
	case Latte::E_GX2SURFFMT::BC3_UNORM:
	case Latte::E_GX2SURFFMT::BC3_SRGB:
		return true;
	default:
		return false;
	}
}

VkFormat GetAstcVkFormat(Latte::E_GX2SURFFMT fmt)
{
	switch (fmt)
	{
	case Latte::E_GX2SURFFMT::BC1_SRGB:
	case Latte::E_GX2SURFFMT::BC3_SRGB:
		return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
	case Latte::E_GX2SURFFMT::BC1_UNORM:
	case Latte::E_GX2SURFFMT::BC3_UNORM:
		return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
	default:
		return VK_FORMAT_UNDEFINED;
	}
}

void EncodeRgba8ToAstc4x4(const uint8_t* rgba, uint32_t width, uint32_t height, uint8_t* outBlocks)
{
	const uint32_t bxCount = (width + 3u) / 4u;
	const uint32_t byCount = (height + 3u) / 4u;
	uint8_t px[16][4];
	for (uint32_t by = 0; by < byCount; ++by)
	{
		for (uint32_t bx = 0; bx < bxCount; ++bx)
		{
			for (uint32_t ly = 0; ly < 4u; ++ly)
			{
				const uint32_t sy = std::min(by * 4u + ly, height - 1u);
				const uint8_t* row = rgba + (size_t)sy * (size_t)width * 4u;
				for (uint32_t lx = 0; lx < 4u; ++lx)
				{
					const uint32_t sx = std::min(bx * 4u + lx, width - 1u);
					const uint8_t* src = row + (size_t)sx * 4u;
					uint8_t* dst = px[ly * 4u + lx];
					dst[0] = src[0];
					dst[1] = src[1];
					dst[2] = src[2];
					dst[3] = src[3];
				}
			}
			EncodeBlock4x4(px, outBlocks + ((size_t)by * (size_t)bxCount + (size_t)bx) * 16u);
		}
	}
}

void NotifyTextureCreated(LatteTextureVk* tex)
{
	if (!Enabled() || !tex)
		return;
	GetMgr().liveTextures[tex->wyD720TextureId] = tex;
}

void NotifyTextureDestroyed(uint64_t textureId)
{
	if (!Enabled())
		return;
	auto& mgr = GetMgr();
	mgr.liveTextures.erase(textureId);
	mgr.assemblies.erase(textureId);
}

void NotifyTextureInvalidated(uint64_t textureId)
{
	if (!Enabled())
		return;
	auto& mgr = GetMgr();
	mgr.assemblies.erase(textureId);
	mgr.statInvalidated.fetch_add(1, std::memory_order_relaxed);
}

void NotifySliceUploaded(VulkanRenderer* vkr, LatteTextureVk* tex,
	uint32_t sliceIndex, uint32_t mipIndex,
	uint32_t width, uint32_t height,
	const void* rgbaData, uint32_t rgbaSize)
{
	if (!Enabled() || !vkr || !tex || !rgbaData || width == 0 || height == 0)
		return;
	if (!vkr->m_supportedFormatInfo.fmt_astc_4x4)
		return;
	if (!IsEligibleFormat(tex->format))
		return;
	// Only transcode when hardware BC1/BC3 is unavailable (host fell back to RGBA8)
	if ((tex->format == Latte::E_GX2SURFFMT::BC1_UNORM || tex->format == Latte::E_GX2SURFFMT::BC1_SRGB) && vkr->m_supportedFormatInfo.fmt_bc1)
		return;
	if ((tex->format == Latte::E_GX2SURFFMT::BC3_UNORM || tex->format == Latte::E_GX2SURFFMT::BC3_SRGB) && vkr->m_supportedFormatInfo.fmt_bc3)
		return;
	if (tex->isDepth || tex->isUpdatedOnGPU || tex->enableReadback || tex->WyIsPpAltActive() ||
		tex->overwriteInfo.hasFormatOverwrite || tex->overwriteInfo.hasResolutionOverwrite)
	{
		GetMgr().statFallbacks.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	if (tex->dim != Latte::E_DIM::DIM_2D && tex->dim != Latte::E_DIM::DIM_2D_ARRAY && tex->dim != Latte::E_DIM::DIM_CUBEMAP)
	{
		GetMgr().statFallbacks.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	const uint32_t expectedBytes = width * height * 4u;
	if (rgbaSize < expectedBytes)
	{
		GetMgr().statFallbacks.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	const uint32_t totalMips = std::max<uint32_t>(tex->mipLevels, 1u);
	const uint32_t totalLayers = std::max<uint32_t>(tex->depth, 1u);
	if (mipIndex >= totalMips || sliceIndex >= totalLayers)
		return;
	const uint32_t totalSubresources = totalMips * totalLayers;
	const uint32_t flatIdx = mipIndex * totalLayers + sliceIndex;

	auto& mgr = GetMgr();
	mgr.liveTextures[tex->wyD720TextureId] = tex;

	auto& asmEntry = mgr.assemblies[tex->wyD720TextureId];
	if (asmEntry.textureId != tex->wyD720TextureId || asmEntry.slices.size() != totalSubresources)
	{
		asmEntry = PendingTextureAssembly{};
		asmEntry.textureId = tex->wyD720TextureId;
		asmEntry.gx2Format = (uint32_t)tex->format;
		asmEntry.baseW = tex->width;
		asmEntry.baseH = tex->height;
		asmEntry.mipLevels = (uint16_t)totalMips;
		asmEntry.arrayLayers = (uint16_t)totalLayers;
		asmEntry.slices.resize(totalSubresources);
	}
	asmEntry.expectedTransferWriteSeq = tex->m_wyTransferWriteSeq;

	auto& slot = asmEntry.slices[flatIdx];
	if (slot.rgba.empty())
		asmEntry.receivedCount++;
	slot.mip = mipIndex;
	slot.layer = sliceIndex;
	slot.width = width;
	slot.height = height;
	slot.rgba.resize(expectedBytes);
	std::memcpy(slot.rgba.data(), rgbaData, expectedBytes);
	slot.hash = HashBytes64(slot.rgba.data(), expectedBytes);

	if (asmEntry.receivedCount < totalSubresources)
		return;

	// All subresources arrived: compute combined content hash (R2)
	uint64_t combinedHash = 0xCBF29CE484222325ULL;
	for (const auto& s : asmEntry.slices)
	{
		combinedHash ^= s.hash;
		combinedHash *= 0x100000001B3ULL;
	}
	CacheKey key;
	key.contentHash = combinedHash;
	key.version = kTranscoderVersion;
	key.gx2Format = asmEntry.gx2Format;
	key.width = asmEntry.baseW;
	key.height = asmEntry.baseH;
	key.mipLevels = asmEntry.mipLevels;
	key.arrayLayers = asmEntry.arrayLayers;

	PendingTextureAssembly finished = std::move(asmEntry);
	mgr.assemblies.erase(tex->wyD720TextureId);

	std::lock_guard<std::mutex> lk(mgr.mtx);
	if (auto hit = mgr.LookupCacheLocked(key))
	{
		mgr.statHits.fetch_add(1, std::memory_order_relaxed);
		mgr.readyQueue.push_back(ReadySwap{ finished.textureId, finished.expectedTransferWriteSeq, std::move(hit) });
		return;
	}
	mgr.statMisses.fetch_add(1, std::memory_order_relaxed);
	if (mgr.jobQueue.size() >= Manager::kMaxPendingJobs)
	{
		mgr.statFallbacks.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	mgr.EnsureWorkerLocked();
	TranscodeJob job;
	job.textureId = finished.textureId;
	job.expectedTransferWriteSeq = finished.expectedTransferWriteSeq;
	job.key = key;
	job.slices = std::move(finished.slices);
	mgr.jobQueue.push_back(std::move(job));
	mgr.cv.notify_one();
}

void ProcessReadyUploads(VulkanRenderer* vkr, VkCommandBuffer cmdBuf)
{
	if (!Enabled() || !vkr || cmdBuf == VK_NULL_HANDLE)
		return;
	auto& mgr = GetMgr();
	uint32_t swapsDone = 0;
	uint32_t bytesDone = 0;

	while (swapsDone < Manager::kMaxSwapsPerFrame && bytesDone < Manager::kMaxSwapBytesPerFrame)
	{
		ReadySwap item;
		{
			std::lock_guard<std::mutex> lk(mgr.mtx);
			if (mgr.readyQueue.empty())
				break;
			item = std::move(mgr.readyQueue.front());
			mgr.readyQueue.pop_front();
		}
		auto it = mgr.liveTextures.find(item.textureId);
		if (it == mgr.liveTextures.end())
			continue;
		LatteTextureVk* tex = it->second;
		if (!tex || !item.entry)
			continue;
		// R2 invalidation & R3 safety checks
		if (tex->m_wyTransferWriteSeq != item.expectedTransferWriteSeq)
		{
			mgr.statInvalidated.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		if (tex->isDepth || tex->isUpdatedOnGPU || tex->enableReadback || tex->WyIsPpAltActive() || tex->WyIsAstcSwapped())
		{
			mgr.statFallbacks.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		bool viewSafe = true;
		for (LatteTextureView* v : tex->views)
		{
			if (!v || !v->list_associatedFbo.empty() || v->format != tex->format)
			{
				viewSafe = false;
				break;
			}
		}
		if (!viewSafe)
		{
			mgr.statFallbacks.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		const VkFormat astcFmt = GetAstcVkFormat(tex->format);
		if (astcFmt == VK_FORMAT_UNDEFINED)
		{
			mgr.statFallbacks.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		// Build region array and perform atomic swap on LatteThread
		std::vector<LatteTextureVk::WyAstcSubresourceUpload> regions;
		regions.reserve(item.entry->subresources.size());
		for (const auto& sr : item.entry->subresources)
			regions.push_back({ sr.mip, sr.layer, sr.width, sr.height, sr.offset, sr.size });

		if (tex->WySwapToAstc(cmdBuf, astcFmt, item.entry->astcBytes.data(), (uint32_t)item.entry->astcBytes.size(), regions))
		{
			mgr.statSwapped.fetch_add(1, std::memory_order_relaxed);
			swapsDone++;
			bytesDone += (uint32_t)item.entry->astcBytes.size();
		}
		else
		{
			mgr.statFallbacks.fetch_add(1, std::memory_order_relaxed);
		}
	}
}

void LogStatsPeriodic(uint64_t frameCounter)
{
	if (!Enabled())
		return;
	auto& mgr = GetMgr();
	if (frameCounter < mgr.lastLogFrame + 300)
		return;
	mgr.lastLogFrame = frameCounter;
	uint64_t cacheB = 0;
	size_t qPending = 0, qReady = 0;
	{
		std::lock_guard<std::mutex> lk(mgr.mtx);
		cacheB = mgr.cacheBytes;
		qPending = mgr.jobQueue.size();
		qReady = mgr.readyQueue.size();
	}
	const uint64_t tc = mgr.statTranscoded.load(std::memory_order_relaxed);
	const uint64_t us = mgr.statTranscodeUsTotal.load(std::memory_order_relaxed);
	const uint64_t avgUs = tc ? (us / tc) : 0;
	cemuLog_log(LogType::Force,
		"AndWellUBc2Astc: f={} ver={} hits={} misses={} transcoded={} swapped={} fallbacks={} invalidated={} cacheMB={:.1f} evictions={} avgUs={} qPend={} qReady={}",
		frameCounter, kTranscoderVersion,
		mgr.statHits.load(std::memory_order_relaxed),
		mgr.statMisses.load(std::memory_order_relaxed),
		tc,
		mgr.statSwapped.load(std::memory_order_relaxed),
		mgr.statFallbacks.load(std::memory_order_relaxed),
		mgr.statInvalidated.load(std::memory_order_relaxed),
		(double)cacheB / (1024.0 * 1024.0),
		mgr.statEvictions.load(std::memory_order_relaxed),
		avgUs, qPending, qReady);
}

void Shutdown()
{
	GetMgr().StopWorker();
}

} // namespace WyBc2Astc
