#pragma once

#include <atomic>
#include <condition_variable>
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
	// parses coded dimensions from an SPS NAL payload (without start code)
	bool ParseSPSDimensions(uint8* data, uint32 length, uint32& widthOut, uint32& heightOut,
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

		bool GetFrameOutputIfReady(DecodeResult& result)
		{
			std::unique_lock _l(m_decodeQueueMtx);
			if(m_displayQueue.empty())
				return false;
			uint32 sliceIndex = m_displayQueue.front();
			DecodedSlice& ds = m_decodedSliceArray[sliceIndex];
			cemu_assert_debug(ds.result.isDecoded);
			std::swap(result, ds.result);
			ds.isUsed = false;
			m_displayQueue.erase(m_displayQueue.begin());
			return true;
		}

		// OE349p19: event-driven handoff. Blocks until a completed slice is available
		// (workers notify m_frameReadyCv right after pushing the display queue under
		// the same mutex) or the timeout elapses. Replaces the 10ms polling loop in
		// H264DECExecute, which quantized frame handoff to the poll grid and added
		// ~5ms per frame on average (4.4% slowdown vs the audio clock -> the game's
		// A/V sync loop periodically dropped frames = opening judder).
		bool WaitForFrameOutput(DecodeResult& result, int timeoutMs)
		{
			std::unique_lock _l(m_decodeQueueMtx);
			bool ok = m_frameReadyCv.wait_for(_l, std::chrono::milliseconds(timeoutMs),
				[&]() { return !m_displayQueue.empty(); });
			if (!ok)
				return false;
			uint32 sliceIndex = m_displayQueue.front();
			DecodedSlice& ds = m_decodedSliceArray[sliceIndex];
			std::swap(result, ds.result);
			ds.isUsed = false;
			m_displayQueue.erase(m_displayQueue.begin());
			return true;
		}

		coreinit::OSEvent& GetFrameOutputEvent()
		{
			return *m_displayQueueEvt;
		}

		// OE349p17: pump available codec outputs into the backlog from the guest's
		// Execute wait loop. No-op for backends that don't need it.
		virtual void PumpOutput() {}

		std::condition_variable m_frameReadyCv; // OE349p19: signaled with m_decodeQueueMtx held whenever the display queue changes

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
		coreinit::OSEvent* m_flushEvt; // signalled after flush operation finished and all queued slices are decoded

		// frame output queue
		std::mutex m_frameOutputMtx;
		std::array<DecodedSlice, 32> m_decodedSliceArray;
	};
}