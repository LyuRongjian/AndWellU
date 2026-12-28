#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include "util/helpers/Semaphore.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cafe/OS/libs/coreinit/coreinit_SysHeap.h"

#include "Cafe/OS/libs/h264_avc/parser/H264Parser.h"

namespace H264
{
	// OE349p8: steady_clock ms timestamp until which a movie decode session is
	// considered active (refreshed on every H264DECExecute). Used by the GX2
	// flip probe to gate present-cadence tracing to CG playback only.
	extern std::atomic<int64_t> g_movieExecuteUntilMs;
	// OE349p11: global flip counter (incremented in GX2SwapScanBuffers) used to
	// align movie frame delivery to display flip boundaries
	extern std::atomic<uint32_t> g_movieFlipCount;

	class H264DecoderBackend;
	// OE349o56: MediaCodec hardware decoder backend (implemented in the Android app layer, returns nullptr elsewhere)
	H264DecoderBackend* CreateMCDecoderBackend();
	// unconditionally creates the software backend (used by the hardware backend for fallback)
	H264DecoderBackend* CreateSWDecoderBackend();
	// replaces the backend object associated with a session handle (hardware -> software fallback)
	void ReplaceDecoderSession(uint32 handle, H264DecoderBackend* backend);
	// parses coded and visible (post-crop) dimensions from an SPS NAL payload (without start code)
	bool ParseSPSDimensions(uint8* data, uint32 length, uint32& widthOut, uint32& heightOut,
		uint32& visibleWidthOut, uint32& visibleHeightOut,
		uint32& cropTopOut, uint32& cropBottomOut, uint32& cropLeftOut, uint32& cropRightOut);

	class H264DecoderBackend
	{
	  protected:
		struct DataToDecode
		{
			uint8* m_data;
			uint32 m_length;
			std::vector<uint8> m_buffer;
		};

		static constexpr uint32 CMD_FLUSH = 0xFFFFFFFF;
		static constexpr uint32 CMD_DRAIN = 0xFFFFFFFE;

	  public:
		struct DecodeResult
		{
			bool isDecoded{false};
			bool hasFrame{false}; // set to true if a full frame was successfully decoded
			double timestamp{};
			void* imageOutput{nullptr};
			sint32 frameWidth{0};
			sint32 frameHeight{0};
			uint32 bytesPerRow{0};
			bool cropEnable{false};
			sint32 cropTop{0};
			sint32 cropBottom{0};
			sint32 cropLeft{0};
			sint32 cropRight{0};
		};

		struct DecodedSlice
		{
			bool isUsed{false};
			DecodeResult result;
			DataToDecode dataToDecode;
		};

		H264DecoderBackend()
		{
			m_displayQueueEvt = (coreinit::OSEvent*)coreinit::OSAllocFromSystem(sizeof(coreinit::OSEvent), 4);
			coreinit::OSInitEvent(m_displayQueueEvt, coreinit::OSEvent::EVENT_STATE::STATE_NOT_SIGNALED, coreinit::OSEvent::EVENT_MODE::MODE_AUTO);
			m_flushEvt = (coreinit::OSEvent*)coreinit::OSAllocFromSystem(sizeof(coreinit::OSEvent), 4);
			coreinit::OSInitEvent(m_flushEvt, coreinit::OSEvent::EVENT_STATE::STATE_NOT_SIGNALED, coreinit::OSEvent::EVENT_MODE::MODE_AUTO);
		};

		virtual ~H264DecoderBackend()
		{
			coreinit::OSFreeToSystem(m_displayQueueEvt);
			coreinit::OSFreeToSystem(m_flushEvt);
		};

		virtual void Init(bool isBufferedMode) = 0;

		virtual bool CanResumeWithoutFlush() const { return false; }

		// called right after session creation, used by backends that may replace themselves at runtime (OE349o56 hardware backend)
		virtual void SetSessionHandle(uint32 handle) {}

		void QueueForDecode(uint8* data, uint32 length, double timestamp, void* imagePtr)
		{
			std::unique_lock _l(m_decodeQueueMtx);

			DecodedSlice& ds = GetFreeDecodedSliceEntry();

			ds.dataToDecode.m_buffer.assign(data, data + length);
			ds.dataToDecode.m_data = ds.dataToDecode.m_buffer.data();
			ds.dataToDecode.m_length = length;

			ds.result.isDecoded = false;
			ds.result.imageOutput = imagePtr;
			ds.result.timestamp = timestamp;

			m_decodeQueue.push_back(std::distance(m_decodedSliceArray.data(), &ds));
			m_decodeSem.increment();
		}

		void QueueFlush()
		{
			std::unique_lock _l(m_decodeQueueMtx);
			m_decodeQueue.push_back(CMD_FLUSH);
			m_decodeSem.increment();
		}

		void QueueDrain()
		{
			std::unique_lock _l(m_decodeQueueMtx);
			m_decodeQueue.push_back(CMD_DRAIN);
			m_decodeSem.increment();
		}

		bool GetFrameOutputIfReady(DecodeResult& result, bool bypassPacing = false)
		{
			std::unique_lock _l(m_decodeQueueMtx);
			if(m_displayQueue.empty())
				return false;
			// OE349p23: optional absolute-grid release pacing. The game's movie
			// feed loop is serial (it feeds the next slice only after the
			// previous frame pops), so pacing must never block inside the pop
			// (mode 0 stretched the loop to ~34.9ms) and must not depend on
			// codec output timing (mode 2 inherited MediaCodec's random jitter,
			// which produced per-second 1-vsync skips that users perceived as
			// whole-movie stutter). Holding decoded frames in the display queue
			// until an absolute 29.97fps grid makes every pop instant and the
			// delivery beat perfectly regular, like the PC build.
			if (!bypassPacing && m_releasePacing.load(std::memory_order_relaxed))
			{
				using clock = std::chrono::steady_clock;
				auto now = clock::now();
				if (m_releaseGrid.time_since_epoch().count() == 0 || now > m_releaseGrid + std::chrono::milliseconds(150))
					m_releaseGrid = now; // fresh session or stall/pause recovery
				if (now < m_releaseGrid)
					return false; // frame not due yet
				m_releaseGrid += std::chrono::duration_cast<clock::duration>(std::chrono::duration<double, std::milli>(m_releaseIntervalMs));
			}
			// OE350p24: PTS-driven absolute flip-grid release pacing (vpacing mode 5).
			// This replicates the native video-player presentation algorithm that the
			// 2026-12-14 cross-comparison identified as the "silky" signature: the
			// player maps every decoded frame's own presentation timestamp onto the
			// display's vsync grid (target vsync = round(PTS * displayRate / videoRate))
			// and latches each buffer exactly at its target vsync. No independent
			// wall-clock grid (mode 4's beat drift: 33.367ms grid vs 33.366ms flip pair
			// produced a ~30s-limit-cycle of 1v/3v bursts) and no relative quota
			// (mode 1's deadline-expiry fast double-pops). The flip counter IS the
			// display grid, so cadence is drift-free 2,2,2,...,3 Bresenham with the
			// same rare single-flip corrections the native player makes.
			// Measurement (native player, SF timestats, 1176 frames): 2v=99.2%,
			// 1v=0.5%, 3v=0.17%, dropped=0.
			if (!bypassPacing && m_flipGridPacing.load(std::memory_order_relaxed))
			{
				uint32 flipNow = H264::g_movieFlipCount.load(std::memory_order_relaxed);
				double ts = m_decodedSliceArray[m_displayQueue.front()].result.timestamp; // guest PTS, milliseconds
				if (!m_flipGridInit || ts < m_flipGridStartTs - 500.0 /* new session/seek backwards */)
				{
					m_flipGridStartFlip = flipNow;
					m_flipGridStartTs = ts;
					m_flipGridInit = true;
				}
				double framesFromStart = (ts - m_flipGridStartTs) / 33.367; // 29.97fps frame period in ms
				double targetF = (double)m_flipGridStartFlip + framesFromStart * 2.001; // 2001 flips per 1000 frames
				int64_t target = (int64_t)(targetF + 0.5);
				if (target > (int64_t)flipNow + 120) // >2s ahead: decoder fell behind / stale queue, re-anchor
				{
					m_flipGridStartFlip = flipNow;
					m_flipGridStartTs = ts;
					target = (int64_t)flipNow;
				}
				if ((int64_t)flipNow + 2 < target)
				{
					// OE359: if the display is not flipping (app in the background, or a
					// game that presents the movie another way) the grid never advances;
					// release anyway instead of stalling the movie until the Execute timeout
					if (flipNow != m_flipGridLastFlip)
					{
						m_flipGridLastFlip = flipNow;
						m_flipGridLastFlipChange = std::chrono::steady_clock::now();
						return false; // frame not due on the flip grid yet
					}
					if (std::chrono::steady_clock::now() - m_flipGridLastFlipChange < std::chrono::milliseconds(100))
						return false; // frame not due on the flip grid yet
				}
				// OE350p24c: release two flips EARLY (flipNow >= target-2). The
				// game's movie feed loop wobbles +/-1 flip around the grid (2026-12-14
				// mode-5b trace: 331 feeds at 1-flip interval, 314 at 3-flip), so a
				// one-flip-early release still missed the target when the feed came
				// in late, leaving ~1.2 compensated 1v/3v pairs per second. With a
				// two-flip lead, +/-1 flip of feed jitter lands the frame exactly on
				// its grid target instead of one flip late, and the display cadence
				// stays a uniform 2,2,2,...,3. Video leads its PTS by ~33ms, which is
				// within normal A/V sync tolerance.
			}
			uint32 sliceIndex = m_displayQueue.front();
			DecodedSlice& ds = m_decodedSliceArray[sliceIndex];
			cemu_assert_debug(ds.result.isDecoded);
			std::swap(result, ds.result);
			ds.isUsed = false;
			m_displayQueue.erase(m_displayQueue.begin());
			return true;
		}

		coreinit::OSEvent& GetFrameOutputEvent()
		{
			return *m_displayQueueEvt;
		}

		// OE349p23: enable/disable absolute-grid release pacing (vpacing mode 4)
		void SetReleasePacing(bool enabled)
		{
			m_releasePacing.store(enabled, std::memory_order_relaxed);
		}

		// OE350p24: enable/disable PTS-driven flip-grid release pacing (vpacing mode 5)
		void SetFlipGridPacing(bool enabled)
		{
			if (!enabled)
				m_flipGridInit = false;
			m_flipGridPacing.store(enabled, std::memory_order_relaxed);
		}

		// OE349p17: pump available codec outputs into the backlog from the guest's
		// Execute wait loop. No-op for backends that don't need it.
		virtual void PumpOutput() {}

	// OE359: true once the backend handed its session to another backend (hardware ->
	// software fallback); the guest's Execute wait loop must stop waiting on it
	virtual bool IsAbandoned() const { return false; }

	// OE359: backends whose frames become ready independently of the game's feed loop
	// ask for a short poll interval in the Execute wait loop
	virtual bool WantsFinePoll() const { return false; }

		coreinit::OSEvent& GetFlushEvent()
		{
			return *m_flushEvt;
		}

	  protected:
		DecodedSlice& GetFreeDecodedSliceEntry()
		{
			for (auto& slice : m_decodedSliceArray)
			{
				if (!slice.isUsed)
				{
					slice.isUsed = true;
					return slice;
				}
			}
			cemu_assert_suspicious();
			return m_decodedSliceArray[0];
		}

		std::mutex m_decodeQueueMtx;
		std::vector<uint32> m_decodeQueue; // indices into m_decodedSliceArray, in order of decode input
		CounterSemaphore m_decodeSem;
		std::vector<uint32> m_displayQueue; // indices into m_decodedSliceArray, in order of frame display output
		coreinit::OSEvent* m_displayQueueEvt; // signalled when a new frame is ready for display
		coreinit::OSEvent* m_flushEvt; // signalled after flush or drain, once all queued slices are decoded

		// frame output queue
		std::mutex m_frameOutputMtx;
		std::array<DecodedSlice, 32> m_decodedSliceArray;

		// OE349p23: absolute-grid release pacing state
		std::atomic<bool> m_releasePacing{ false };
		double m_releaseIntervalMs{ 33.367 }; // 1 / 29.97fps
		std::chrono::steady_clock::time_point m_releaseGrid{}; // scheduled release time of the front display-queue frame

		// OE350p24: PTS-driven flip-grid release pacing state
		std::atomic<bool> m_flipGridPacing{ false };
		bool m_flipGridInit{ false };
		uint32 m_flipGridStartFlip{ 0 }; // flip counter when the first frame of the session was anchored
		double m_flipGridStartTs{ 0.0 }; // guest PTS (ms) of the first anchored frame
		uint32 m_flipGridLastFlip{ 0 }; // OE359: flip counter last seen by the grid check
		std::chrono::steady_clock::time_point m_flipGridLastFlipChange{}; // ...and when it last changed
	};
}