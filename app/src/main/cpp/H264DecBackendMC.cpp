#include "MovieSurface.h"
#include "Cafe/OS/libs/h264_avc/H264DecInternal.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "Cemu/Logging/CemuLogging.h"
#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"

#include <sys/system_properties.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <media/NdkMediaError.h>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <thread>
#include <chrono>
#include <deque>
#include <algorithm>
#include <string>
#include <cstdio>

// OE349o57: MediaCodec hardware AVC decoder backend (pure NDK implementation).
//
// Previous revision drove MediaCodec through a Java wrapper (HardwareVideoDecoder.kt)
// over JNI. That design required attaching the decode thread to the JVM and left the
// process vulnerable to ART aborts on the decode thread (observed as SIGABRT on
// "Thread-10" right after cutscene playback finished, with no guest involvement).
// This revision uses the NDK synchronous API (libmediandk) exclusively: no JNI, no
// JVM attachment, no Java exceptions. The decoding contract is unchanged:
//
// - QueueForDecode enqueues one access unit per slice; a decode thread drives
//   AMediaCodec in ByteBuffer mode and copies NV12 frames into guest memory.
// - Hardware decoders emit frames with a fixed pipeline latency, so every produced
//   frame is copied into an internal backlog (freeing the codec output buffer
//   immediately to keep the codec consuming input) and each incoming slice is
//   completed with the oldest backlog frame. Playback is shifted by a constant
//   pipeline depth which is invisible for cutscenes.
// - During pipeline warm-up (no frame available yet) the slice is completed with a
//   black frame and correct metadata: the callback must fire for every Execute in
//   non-buffered mode (the game's player advances on callback count) and the guest
//   must never see an uninitialized (green) buffer.
// - Display cropping from the SPS is passed through to the guest like the software
//   decoder does (coded size delivered, e.g. 1920x1088 with 1080 visible).
//
// Fallback: if the device has no usable AVC hardware decoder, or output turns out
// to be permanently unusable, the backend creates the software backend and swaps
// itself out of the session map (the leaked backend object is intentional and rare).

namespace H264
{
	// OE349o56: backlog diagnostics (rate-limited) — backlog depth after each drain
	// pass and underrun count (warm-up/black deliveries) for stutter investigation
	namespace o56 {
		std::atomic<uint32> g_backlogLogged{0};
		void LogBacklog(uint32 depth, uint32 underruns)
		{
			uint32 total = g_backlogLogged.fetch_add(1) + 1;
			if (total <= 20 || total % 10 == 1)
				cemuLog_log(LogType::Force, "H264o56: backlog={} events={} probe={}", depth, underruns, total);
		}
	}

	// OE350p27: delivery gate.
	//
	// Measured on device (MH3G opening CG, hardware decode): the guest pulls movie
	// frames in bursts - two deliveries 5-6ms apart, then 50-70ms of nothing - while
	// the per-second count is exactly 30 and the codec never starves. On a 60Hz panel
	// that presents the first frame for 3 refreshes and the second for 0-1, which is
	// the reported "stutters for the first ten seconds, then settles" judder: the
	// per-second totals look perfect, the per-frame spacing does not.
	//
	// When the backlog holds a spare frame, hold the second frame of a burst back so
	// consecutive deliveries are spaced by one content period instead of being handed
	// out in pairs. Cost is at most one frame period of extra pipeline latency (invisible
	// for cutscenes); nothing is dropped. debug.andwellu.delivgate=0 disables it.
	static const int64_t WY_DELIV_GATE_MIN_US = 30000; // one 30fps content period

	// OE352: minimum distance between "we decide to show this frame" and the time the
	// compositor is asked to present it. Roughly one refresh, so a frame produced on
	// the edge of a vsync does not miss it and get shown a refresh late.
	static const int64_t WY_PRESENT_MIN_LEAD_NS = 12000000LL; // 12ms

	// OE356: how late a frame may be before the presentation clock is re-anchored instead of
	// the frame simply being shown late. One and a half 30fps content periods: below this the
	// frame is imperceptibly late and clamping keeps the timeline intact; above it, frames are
	// really backing up and the base has to move.
	static const int64_t WY_REANCHOR_THRESHOLD_NS = 50000000LL; // 50ms

	// OE356: extra lead applied only when the first frame of a movie session is scheduled.
	// The guest's own movie loop polls in ~66ms bursts, so an early cutscene frame can reach
	// the codec >100ms after the time it should be on screen (measured: PTS 733ms arrived
	// 127ms late). With a 12ms lead that produced exactly one re-anchor per cutscene, and the
	// re-anchor holds the previous picture until the late frame is released - which is what
	// the eye reads as "the CG stutters once at the start". Widening the start lead soaks
	// that up. Cost: the video runs that much behind the audio.
	// debug.andwellu.preslead=<ms> (0..400) tunes it; default matches the old 12ms.
	static int64_t WyPresentStartLeadNs()
	{
		static int64_t cached = -1;
		if (cached < 0)
		{
			cached = WY_PRESENT_MIN_LEAD_NS;
			char propVal[92]{};
			if (__system_property_get("debug.andwellu.preslead", propVal) > 0)
			{
				const int ms = std::atoi(propVal);
				if (ms >= 0 && ms <= 400)
					cached = (int64_t)ms * 1000000LL;
			}
		}
		return cached;
	}

	static bool WyDelivGateEnabled()
	{
		static int cached = -1;
		if (cached < 0)
		{
			char propVal[92]{};
			cached = 1;
			if (__system_property_get("debug.andwellu.delivgate", propVal) > 0)
				cached = (std::atoi(propVal) != 0) ? 1 : 0;
		}
		return cached != 0;
	}

	static int64_t WySteadyClockUs()
	{
		return std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	static int64_t WySteadyClockNs()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	class H264MCDecoder : public H264DecoderBackend
	{
		static constexpr int RESULT_TRY_AGAIN = -2;
		static constexpr int RESULT_FORMAT_CHANGED = -3;
		static constexpr int RESULT_ERROR = -4;

	  public:
		H264MCDecoder()
		{
			// all codec work happens on this thread; guest threads never touch AMediaCodec
			m_decoderThread = std::thread(&H264MCDecoder::DecoderThread, this);
		}

		~H264MCDecoder() override
		{
			// if we replaced ourselves via the fallback path the thread has already exited
			if (m_detached)
				return;

			m_threadShouldExit = true;
			m_decodeSem.increment();
			if (m_decoderThread.joinable())
				m_decoderThread.join();
			DestroyCodec();
		}


		void SetSessionHandle(uint32 handle) override { m_sessionHandle = handle; }

		// OE349p17: let the guest's Execute wait loop pump codec outputs between slices.
		// MediaCodec output readiness fluctuates (0-70ms pipeline latency); draining only
		// inside the worker (slice-driven) left finished frames unreleased until the next
		// slice arrived, starving the delivery metronome. The mutex makes codec access
		// safe from both the decoder thread and guest threads.
		void PumpOutput() override
		{

			// OE352 probe: if the guest ever waits on our codec lock while the decoder
			// thread is inside a long input-backpressure spin, this shows up as a stall in
			// the guest's own timeline. tag=28 a=wait ms.
			const auto t0 = std::chrono::steady_clock::now();
			{
				std::unique_lock probeLock(m_codecMtx, std::try_to_lock);
				if (!probeLock.owns_lock())
				{
					probeLock.lock();
					const int64_t waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - t0).count();
					if (waitedMs >= 20)
						FPSTrace_VideoEvent(28, (uint32)waitedMs, 0, 0);
				}
			}
			DrainAvailableOutputs();
		}

		bool IsFailed() const { return m_initFailed; }

		void Init(bool isBufferedMode)
		{
			m_isBufferedMode = isBufferedMode;
		}

	  private:
		void DestroyCodec(bool keepOverlayArmed = false)
		{
			// OE353: swap the handles out under the lock, then tear the codec down
			// outside it. AMediaCodec_stop/delete take tens of milliseconds, and the
			// guest's PumpOutput blocks on this mutex from inside its Execute wait loop,
			// so holding it across the teardown freezes the whole emulator for that long.
			AMediaCodec* codec = nullptr;
			AMediaFormat* format = nullptr;
			ANativeWindow* surfaceWindow = nullptr;
			{
				std::lock_guard _codecLock(m_codecMtx);
				codec = m_codec;
				m_codec = nullptr;
				format = m_format;
				m_format = nullptr;
				surfaceWindow = m_surfaceWindow;
				m_surfaceWindow = nullptr;
				m_surfaceMode = false;
			}
			// OE358: a rebuild has to keep the overlay mounted. Disarming it here made the UI
			// hide the SurfaceView, which destroyed the Surface, which looked like another
			// surface change -- the session was then rebuilt once per second forever.
			if (m_movieArmed && !keepOverlayArmed)
			{
				m_movieArmed = false;
				MovieDirect::NotifySessionDisarmed();
			}
			if (surfaceWindow) // OE352: the codec never owned this reference
				ANativeWindow_release(surfaceWindow);
			if (codec)
			{
				AMediaCodec_stop(codec);
				AMediaCodec_delete(codec);
			}
			if (format)
				AMediaFormat_delete(format);
		}

		void fallbackToSoftware(DecodedSlice& currentSlice)
		{
			if (m_fallbackDone)
				return;
			m_fallbackDone = true;
			cemuLog_log(LogType::Force, "H264MC: falling back to software decoder (session {})", m_sessionHandle);
			H264DecoderBackend* swBackend = CreateSWDecoderBackend();
			swBackend->SetSessionHandle(m_sessionHandle);
			swBackend->Init(m_isBufferedMode);
			// re-feed the current access unit so decoding resumes as seamlessly as possible
			swBackend->QueueForDecode(currentSlice.dataToDecode.m_data, currentSlice.dataToDecode.m_length,
				currentSlice.result.timestamp, currentSlice.result.imageOutput);
			ReplaceDecoderSession(m_sessionHandle, swBackend);
			// wake the game thread if it is waiting for a frame from us; the bounded wait in
			// H264DECExecute prevents it from hanging on our now-abandoned event
			coreinit::OSSignalEvent(m_displayQueueEvt);
			coreinit::OSSignalEvent(m_flushEvt);
			// exit the thread without touching our state further; this object leaks (rare, one per fallback)
			m_detached = true;
			m_threadShouldExit = true;
		}

		bool ExtractNalUnits(const uint8* data, uint32 len)
		{
			// scan for start codes, remember SPS/PPS payloads and detect IDR
			bool hasIDR = false;
			uint32 i = 0;
			std::vector<uint8> currentNal;
			bool inNal = false;
			uint32 zeros = 0;
			auto endNal = [&]()
			{
				if (inNal && currentNal.size() >= 2)
				{
					uint8 nalType = currentNal[0] & 0x1F;
					if (nalType == 7)
					{
						// SPS: store payload incl. NAL header
						if (m_sps.empty())
							m_sps.assign(currentNal.begin(), currentNal.end());
					}
					else if (nalType == 8)
					{
						if (m_pps.empty())
							m_pps.assign(currentNal.begin(), currentNal.end());
					}
					else if (nalType == 5)
					{
						hasIDR = true;
					}
				}
				inNal = false;
				currentNal.clear();
			};
			while (i < len)
			{
				uint8 b = data[i];
				if (b == 0)
				{
					// count consecutive zeros first; they may belong to a start code
					zeros++;
					i++;
					continue;
				}
				if (b == 1 && zeros >= 2)
				{
					// start code found -> previous NAL ends, begin new one
					endNal();
					zeros = 0;
					i++;
					continue;
				}
				if (zeros > 0 && inNal)
				{
					// the pending zeros belong to the NAL payload (not a start code)
					currentNal.insert(currentNal.end(), zeros, 0);
				}
				zeros = 0;
				if (!inNal)
				{
					// first payload byte is the NAL header
					inNal = true;
					currentNal.clear();
				}
				currentNal.push_back(b);
				i++;
			}
			endNal();
			return hasIDR;
		}

		// parses guest frame geometry from the stored SPS as soon as it is available.
		// This must not depend on codec creation: slices arriving before the codec is
		// up still need correct warm-up metadata (see DecodeMC's early-return path).
		bool UpdateGuestGeometry()
		{
			if (m_guestFrameWidth != 0)
				return true; // already computed
			if (m_sps.empty())
				return false;
			uint32 spsWidth = 0, spsHeight = 0;
			uint32 spsCropTop = 0, spsCropBottom = 0, spsCropLeft = 0, spsCropRight = 0;
			if (!ParseSPSDimensions((uint8*)m_sps.data() + 1, (uint32)m_sps.size() - 1, spsWidth, spsHeight,
				spsCropTop, spsCropBottom, spsCropLeft, spsCropRight))
			{
				return false;
			}
			m_cropTop = spsCropTop;
			m_cropBottom = spsCropBottom;
			m_cropLeft = spsCropLeft;
			m_cropRight = spsCropRight;
			// guest frame buffer geometry (NV12, 256-aligned stride)
			m_guestFrameWidth = spsWidth;
			m_guestFrameHeight = spsHeight;
			m_guestFrameStride = (spsWidth + 0xFF) & ~0xFF;
			m_guestFrameSize = (size_t)m_guestFrameStride * spsHeight * 3 / 2;
			return true;
		}

		// fills a guest NV12 buffer with proper video-range black. A plain memset(0)
		// renders GREEN (Y=0, U=V=0) — the source of the green flash at playback
		// start. Correct black is Y=16 (studio range) with neutral chroma U=V=128.
		void FillBlackFrame(void* dst)
		{
			if (!dst || m_guestFrameSize == 0)
				return;
			uint8* p = (uint8*)dst;
			size_t ySize = (size_t)m_guestFrameStride * m_guestFrameHeight;
			memset(p, 0x10, ySize);                // Y = 16
			memset(p + ySize, 0x80, m_guestFrameSize - ySize); // UV = 128
		}

		bool TryCreateCodec()
		{
			// OE353: this used to hold m_codecMtx across create + configure + start.
			// AMediaCodec_start alone takes 50-80ms, and the guest thread enters
			// PumpOutput (which takes the same mutex) from inside its Execute wait loop,
			// so that turned into a full 80ms freeze of the emulated machine at the start
			// of every cutscene - the last visible hitch once presentation was fixed.
			// The codec is built entirely on a local handle and published under the lock,
			// so readers never see a half-configured codec.
			if (m_codec) // only the decoder thread writes this, so a plain read is enough here
				return true;
			if (m_codecCreating.exchange(true))
				return false; // another pass is already building it
			struct CreatingGuard
			{
				std::atomic_bool& flag;
				~CreatingGuard() { flag.store(false); }
			} creatingGuard{m_codecCreating};
			if (m_sps.empty() || m_pps.empty())
				return false;
			if (!UpdateGuestGeometry())
			{
				cemuLog_log(LogType::Force, "H264MC: failed to parse SPS dimensions");
				return false;
			}
			uint32 spsWidth = m_guestFrameWidth;
			uint32 spsHeight = m_guestFrameHeight;
			// csd-0 = SPS + PPS with start codes
			m_csd.clear();
			m_csd.insert(m_csd.end(), {0, 0, 0, 1});
			m_csd.insert(m_csd.end(), m_sps.begin(), m_sps.end());
			m_csd.insert(m_csd.end(), {0, 0, 0, 1});
			m_csd.insert(m_csd.end(), m_pps.begin(), m_pps.end());

			AMediaFormat* format = AMediaFormat_new();
			AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
			AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, (int32_t)spsWidth);
			AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)spsHeight);
			AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 256 * 1024);
			AMediaFormat_setBuffer(format, "csd-0", m_csd.data(), (size_t)m_csd.size());

			// OE349p18b: build entirely on a local handle. m_codec stays nullptr until the
			// codec is started, so concurrent PumpOutput from the guest Execute wait loop
			// (which runs during the boot self-test before any slice exists) can never
			// touch a codec that is still configuring (SIGSEGV inside libmediandk).
			// OE352: only full-screen movie content is routed to the overlay surface.
			// Small videos are frequently used as in-world textures (a screen in the
			// level, a HUD panel, a picture-in-picture); those must keep going through
			// guest memory or they would cover the whole screen with the wrong image.
			// Every full-screen pre-rendered movie we have seen (MH3G's CGs included)
			// is 1280x720 or larger, so the size gate is a cheap and safe discriminator.
			ANativeWindow* surfaceWindow = nullptr;
			bool wantSurface = MovieDirect::Enabled() && spsWidth >= 1280 && spsHeight >= 720;
			if (wantSurface)
			{
				surfaceWindow = MovieDirect::AcquireSurface();
				if (surfaceWindow == nullptr)
					cemuLog_log(LogType::Force, "H264MC: movie surface requested but overlay Surface is not up yet");
			}

			AMediaCodec* codec = AMediaCodec_createDecoderByType("video/avc");
			if (!codec)
			{
				cemuLog_log(LogType::Force, "H264MC: AMediaCodec_createDecoderByType failed");
				if (surfaceWindow)
					ANativeWindow_release(surfaceWindow);
				AMediaFormat_delete(format);
				return false;
			}
			media_status_t st = AMediaCodec_configure(codec, format, surfaceWindow, nullptr, 0);
			if (st != AMEDIA_OK && surfaceWindow)
			{
				// some vendor codecs refuse a surface for profiles they only decode
				// into memory; fall back to the ByteBuffer path instead of failing
				cemuLog_log(LogType::Force, "H264MC: configure with surface failed ({}), using memory output", (int)st);
				ANativeWindow_release(surfaceWindow);
				surfaceWindow = nullptr;
				st = AMediaCodec_configure(codec, format, nullptr, nullptr, 0);
			}
			if (st != AMEDIA_OK)
			{
				cemuLog_log(LogType::Force, "H264MC: configure failed ({})", (int)st);
				AMediaCodec_delete(codec);
				AMediaFormat_delete(format);
				return false;
			}
			st = AMediaCodec_start(codec);
			if (st != AMEDIA_OK)
			{
				cemuLog_log(LogType::Force, "H264MC: start failed ({})", (int)st);
				if (surfaceWindow)
					ANativeWindow_release(surfaceWindow);
				AMediaCodec_delete(codec);
				AMediaFormat_delete(format);
				return false;
			}
			m_format = format;
			m_surfaceWindow = surfaceWindow;
			m_surfaceMode = (surfaceWindow != nullptr);
			// OE358: remember which overlay Surface this session is bound to
			m_surfaceGen = MovieDirect::GetSurfaceGeneration();
			m_presentBaseNs = 0;
			m_presentPts0Us = 0;
			if (m_surfaceMode)
			{
				// reveal the overlay now, while the codec is still warming up, so the
				// first frames are not drawn into a one-pixel surface and lost
				if (!m_movieArmed)
				{
					MovieDirect::NotifySessionArmed();
					m_movieArmed = true;
				}
			}
			{
				// publish: only now does the guest's PumpOutput see a usable codec
				std::lock_guard _codecLock(m_codecMtx);
				m_codec = codec;
			}
			cemuLog_log(LogType::Force, "H264MC: MediaCodec session started ({}x{}, buffered={}, surface={})", spsWidth, spsHeight, m_isBufferedMode, m_surfaceMode);
			return true;
		}

		// parses the codec output layout from the output format. In ByteBuffer mode the
		// NDK hands us a raw buffer without plane descriptors, so the vendor-specific
		// stride/slice-height/color-format keys are the only reliable source of geometry.
		bool QueryOutputFormat()
		{
			AMediaFormat* fmt = AMediaCodec_getOutputFormat(m_codec);
			if (!fmt)
				return false;
			int32_t stride = 0, sliceHeight = 0, colorFormat = 0;
			AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_STRIDE, &stride);
			AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &sliceHeight);
			AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &colorFormat);
			AMediaFormat_delete(fmt);
			// vendor fallbacks: some decoders omit the keys; assume sane aligned defaults
			if (stride <= 0)
				stride = (m_guestFrameWidth + 0xF) & ~0xF;
			if (sliceHeight <= 0)
				sliceHeight = (m_guestFrameHeight + 0xF) & ~0xF;
			if (stride < (int32_t)m_guestFrameWidth || sliceHeight < (int32_t)m_guestFrameHeight)
			{
				cemuLog_log(LogType::Force, "H264MC: bogus output geometry stride={} sliceHeight={}", stride, sliceHeight);
				return false;
			}
			m_outStride = (uint32)stride;
			m_outSliceHeight = (uint32)sliceHeight;
			// 19 = OMX_COLOR_FormatYUV420Planar (I420), 21 = YUV420SemiPlanar (NV12).
			// Most hardware decoders emit semi-planar; treat unknown formats as NV12
			// but remember the choice so planar layouts get interleaved on copy.
			m_outPlanar = (colorFormat == 19);
			cemuLog_log(LogType::Force, "H264MC: output format stride={} sliceHeight={} colorFormat={} planar={}", stride, sliceHeight, colorFormat, m_outPlanar);
			return true;
		}

		// copies one raw codec output buffer (I420 or NV12 with vendor stride) into an NV12 guest buffer
		bool CopyOutputToNV12(const uint8* src, size_t srcSize, uint8* dst, uint32 dstStride, uint32 width, uint32 height)
		{
			uint32 stride = m_outStride;
			uint32 sliceHeight = m_outSliceHeight;
			size_t needed = (size_t)stride * sliceHeight * 3 / 2;
			if (srcSize < needed || width == 0 || height == 0)
				return false;
			uint32 uvHeight = height / 2;
			uint32 uvWidth = width / 2;
			// Y plane
			for (uint32 row = 0; row < height; row++)
				memcpy(dst + (size_t)row * dstStride, src + (size_t)row * stride, width);
			// chroma planes -> interleaved NV12
			uint8* dstUv = dst + (size_t)dstStride * height;
			const uint8* chroma = src + (size_t)stride * sliceHeight;
			if (!m_outPlanar)
			{
				// semi-planar NV12: the UV plane has the SAME row pitch as the Y plane
				// (stride bytes per row = width/2 interleaved U/V pairs), per the NV12
				// fourcc definition. Using stride/2 here shifts every chroma row and
				// produces severe color distortion / chroma smearing.
				for (uint32 row = 0; row < uvHeight; row++)
					memcpy(dstUv + (size_t)row * dstStride, chroma + (size_t)row * stride, width);
			}
			else
			{
				// planar I420: separate U and V planes with half-stride rows
				uint32 uvStride = stride / 2;
				const uint8* uSrc = chroma;
				const uint8* vSrc = uSrc + (size_t)uvStride * (sliceHeight / 2);
				for (uint32 row = 0; row < uvHeight; row++)
				{
					const uint8* uRow = uSrc + (size_t)row * uvStride;
					const uint8* vRow = vSrc + (size_t)row * uvStride;
					uint8* dstRow = dstUv + (size_t)row * dstStride;
					for (uint32 x = 0; x < uvWidth; x++)
					{
						dstRow[x * 2] = uRow[x];
						dstRow[x * 2 + 1] = vRow[x];
					}
				}
			}
			return true;
		}

		// OE358: completes the current slice callback without a picture, with a black guest
		// buffer and valid metadata. The callback contract (1:1 in non-buffered mode) still
		// holds and the guest must never see garbage -- that was the green-flash bug.
		void CompleteWithoutFrame(DecodedSlice& decodedSlice)
		{
			FillBlackFrame(decodedSlice.result.imageOutput);
			std::unique_lock _l(m_decodeQueueMtx);
			decodedSlice.result.isDecoded = true;
			decodedSlice.result.hasFrame = false;
			decodedSlice.result.frameWidth = (sint32)m_guestFrameWidth;
			decodedSlice.result.frameHeight = (sint32)m_guestFrameHeight;
			decodedSlice.result.bytesPerRow = m_guestFrameStride;
			decodedSlice.result.cropEnable = (m_cropTop | m_cropBottom | m_cropLeft | m_cropRight) != 0;
			decodedSlice.result.cropTop = m_cropTop;
			decodedSlice.result.cropBottom = m_cropBottom;
			decodedSlice.result.cropLeft = m_cropLeft;
			decodedSlice.result.cropRight = m_cropRight;
			m_displayQueue.push_back((uint32)std::distance(m_decodedSliceArray.data(), &decodedSlice));
			_l.unlock();
			coreinit::OSSignalEvent(m_displayQueueEvt);
		}

		void DecodeMC(DecodedSlice& decodedSlice)
		{
			if (m_initFailed)
			{
				// hardware path is unusable (codec creation failed early)
				fallbackToSoftware(decodedSlice);
				return;
			}
			// OE358: the overlay Surface was replaced or destroyed (app backgrounded) since
			// this session was built. A MediaCodec session is bound to the window it was
			// configured with: after that window dies the codec renders where nothing is
			// composited (the compositor shows an untouched buffer -- the green screen) and
			// stops returning output, which leaves the guest waiting for frames forever.
			// Drop the session; the block below rebuilds it on the Surface that exists now.
			if (m_codec && m_surfaceMode && MovieDirect::PeekSurfaceIdentity() != m_surfaceWindow)
			{
				cemuLog_log(LogType::Force, "H264MC: overlay Surface changed, rebuilding session");
				DestroyCodec(true);
				m_presentBaseNs = 0;
				m_presentPts0Us = 0;
				{
					std::lock_guard _l(m_decodeQueueMtx);
					m_frameBacklog.clear();
					m_displayQueue.clear();
				}
			}
			const uint8* data = decodedSlice.dataToDecode.m_data;
			uint32 len = decodedSlice.dataToDecode.m_length;
			bool hasIDR = ExtractNalUnits(data, len);
			// geometry must be available before any slice completes so every warm-up
			// callback can describe (and black-fill) the guest buffer correctly
			UpdateGuestGeometry();
			if (!m_codec)
			{
				// OE358: restarting a surface session mid-GOP means the codec has no reference
				// frame to predict from, and the picture comes out as garbage (green). Wait for
				// the next IDR instead, completing callbacks with black frames meanwhile. This
				// only applies once SPS/PPS are known, i.e. never to the very first access unit.
				if (!hasIDR && !m_sps.empty() && !m_pps.empty())
				{
					CompleteWithoutFrame(decodedSlice);
					return;
				}
				if (!TryCreateCodec())
				{
					// drop data until we have SPS/PPS + IDR to start a clean session
					if (hasIDR && m_sps.size() > 2)
					{
						// IDR present but codec creation failed -> hardware is unusable
						fallbackToSoftware(decodedSlice);
						return;
					}
					// complete without a frame but with a proper black buffer and valid
					// metadata — the callback contract (1:1 in non-buffered mode) still
					// holds and the guest must never see garbage (green flash)
					FillBlackFrame(decodedSlice.result.imageOutput);
					std::unique_lock _l(m_decodeQueueMtx);
					decodedSlice.result.isDecoded = true;
					decodedSlice.result.hasFrame = false;
					decodedSlice.result.frameWidth = (sint32)m_guestFrameWidth;
					decodedSlice.result.frameHeight = (sint32)m_guestFrameHeight;
					decodedSlice.result.bytesPerRow = m_guestFrameStride;
					decodedSlice.result.cropEnable = (m_cropTop | m_cropBottom | m_cropLeft | m_cropRight) != 0;
					decodedSlice.result.cropTop = m_cropTop;
					decodedSlice.result.cropBottom = m_cropBottom;
					decodedSlice.result.cropLeft = m_cropLeft;
					decodedSlice.result.cropRight = m_cropRight;
					m_displayQueue.push_back((uint32)std::distance(m_decodedSliceArray.data(), &decodedSlice));
					_l.unlock();
					coreinit::OSSignalEvent(m_displayQueueEvt);
					return;
				}
			}
			auto sliceIndex = std::distance(m_decodedSliceArray.data(), &decodedSlice);
			// OE349p17: recycle any outputs produced by earlier slices BEFORE feeding the
			// next access unit. MediaCodec only returns input buffers when the consumer
			// releases outputs, so feeding with a full input pool blocks in
			// dequeueInputBuffer while finished frames sit unreleased -- the source of the
			// burst/drought output cadence (70-80ms droughts followed by 0ms double-push).
			DrainAvailableOutputs();
			if (m_errorCount.load() >= 30)
			{
				fallbackToSoftware(decodedSlice);
				return;
			}
			// feed the access unit (fragmented across input buffers if needed)
			// OE352: pass the guest's own presentation timestamp through the codec instead
			// of the slice index. In surface mode the release time is scheduled from it, so
			// presentation ends up locked to the clock the game uses for its audio.
			const int64_t feedPtsUs = (int64_t)(decodedSlice.result.timestamp * 1000.0);
			if (!FeedCodec(data, len, feedPtsUs))
			{
				cemuLog_log(LogType::Force, "H264MC: feed failed, falling back to software");
				fallbackToSoftware(decodedSlice);
				return;
			}
			// drain all available outputs into the backlog. Hardware decoders emit frames
			// with a fixed pipeline latency, so frames arrive while a different slice than
			// their producer is being processed. We copy every produced frame into an
			// internal backlog (freeing the MediaCodec output buffer immediately to avoid
			// stalling the codec) and deliver the oldest backlog frame to each incoming
			// slice. See file header for the delivery contract.
			DrainAvailableOutputs();
			if (m_errorCount.load() >= 30)
			{
				fallbackToSoftware(decodedSlice);
				return;
			}
			// deliver the oldest backlog frame to this slice, or complete it without
			// a frame (pipeline warm-up). The guest still receives a success code in
			// both cases (the callback shows the previous image buffer when empty),
			// so it never enters its decoder recovery path; frames catch up on
			// subsequent Execute calls.
			DeliverResult(decodedSlice, (uint32)sliceIndex);
		}

		// OE349p17: recycle available codec output buffers into the backlog without
		// touching slice completion. MediaCodec input buffers are only returned when
		// the consumer releases outputs, so a full input pool (dequeueInput
		// TRY_AGAIN_LATER) must be resolved by draining outputs, not by blocking on
		// the input pool. Also callable from FeedCodec's backpressure path (caller
		// holds m_codecMtx) and from PumpOutput (guest thread, takes the lock).
		void DrainAvailableOutputs()
		{
			std::lock_guard _codecLock(m_codecMtx);
			DrainOutputsLocked();
		}

		void DrainOutputsLocked()
		{
			if (!m_codec) // OE349p18b: PumpOutput can run before the worker created the codec (boot self-test)
				return;
			while (true)
			{
				AMediaCodecBufferInfo info{};
				ssize_t outIdx = AMediaCodec_dequeueOutputBuffer(m_codec, &info, 0);
				if (outIdx == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
					break;
				if (outIdx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED)
				{
					if (!QueryOutputFormat())
					{
						m_errorCount.fetch_add(1);
						cemuLog_log(LogType::Force, "H264MC: output format unusable ({} total)", m_errorCount.load());
					}
					continue;
				}
				if (outIdx < 0)
				{
					m_errorCount.fetch_add(1);
					cemuLog_log(LogType::Force, "H264MC: dequeue error ({}) idx={}", m_errorCount.load(), (int)outIdx);
					continue;
				}
				m_errorCount.store(0);
				if (m_surfaceMode)
				{
					// OE352: the codec renders straight into the overlay Surface, so there is
					// no buffer to copy. What matters here is *when* the buffer reaches the
					// compositor: releasing two frames in the same refresh makes the first one
					// visible for a single refresh and the second for the rest, which is exactly
					// the 3v/1v judder measured in the memory path. Scheduling each release at
					// its own timestamp lets SurfaceFlinger pick them up one content period
					// apart, so every frame gets the same number of refreshes.
					const int64_t ptsUs = (int64_t)info.presentationTimeUs;
					const int64_t nowNs = WySteadyClockNs();
					if (info.size == 0)
					{
						// codec configuration payload, not a picture
						AMediaCodec_releaseOutputBuffer(m_codec, (size_t)outIdx, false);
						continue;
					}
					if (m_presentBaseNs == 0)
					{
						m_presentPts0Us = ptsUs;
						// OE356: start lead, wide enough to absorb the guest's bursty movie
						// polling at the start of a cutscene (see WyPresentStartLeadNs)
						m_presentBaseNs = nowNs + WyPresentStartLeadNs();
					}
					int64_t targetNs = m_presentBaseNs + (ptsUs - m_presentPts0Us) * 1000LL;
					// OE356: a frame that is only slightly late is shown as soon as possible and
					// the timeline is left alone. Re-anchoring on any lateness at all meant one
					// 17-50ms hiccup in the guest's movie feeding froze the picture for the whole
					// delay (measured: PTS 733ms, 127ms late, single visible freeze at CG start).
					// Only a real miss (more than one and a half content periods) re-anchors the
					// clock; that is the case where frames are genuinely backing up.
					// Re-anchoring rather than accumulating is still what keeps the base from
					// drifting against the audio clock.
					if (targetNs < nowNs + WY_PRESENT_MIN_LEAD_NS)
					{
						const int64_t lateNs = nowNs - targetNs;
						if (lateNs < WY_REANCHOR_THRESHOLD_NS)
						{
							FPSTrace_VideoEvent(37, (uint32)(ptsUs & 0xFFFFFFFF), (uint32)(lateNs / 1000000), 0);
							targetNs = nowNs + WY_PRESENT_MIN_LEAD_NS;
						}
						else
						{
							if (m_presentBaseNs != 0 && targetNs < nowNs)
								FPSTrace_VideoEvent(1, (uint32)(ptsUs & 0xFFFFFFFF), (uint32)(lateNs / 1000000), 2);
							m_presentBaseNs = nowNs + WY_PRESENT_MIN_LEAD_NS - (ptsUs - m_presentPts0Us) * 1000LL;
							targetNs = nowNs + WY_PRESENT_MIN_LEAD_NS;
						}
					}
					else if (targetNs > nowNs + 250000000LL)
					{
						// stream timestamp jumped forward (loop, seek); do not schedule the
						// frame a quarter second out or the overlay would look frozen
						m_presentBaseNs = nowNs + WY_PRESENT_MIN_LEAD_NS - (ptsUs - m_presentPts0Us) * 1000LL;
						targetNs = nowNs + WY_PRESENT_MIN_LEAD_NS;
					}
					AMediaCodec_releaseOutputBufferAtTime(m_codec, (size_t)outIdx, targetNs);
					// OE349o86 probe, extended: c=1 marks a surface-presented frame
					FPSTrace_VideoEvent(1, (uint32)(ptsUs & 0xFFFFFFFF), 0, 1);
					MovieDirect::NotifyFrameRendered();
					continue;
				}
				size_t outSize = 0;
				uint8* outBuf = AMediaCodec_getOutputBuffer(m_codec, (size_t)outIdx, &outSize);
				uint32 frameWidth = m_guestFrameWidth;
				uint32 frameHeight = m_guestFrameHeight;
				uint32 bytesPerRow = m_guestFrameStride;
				std::vector<uint8> frame;
				if (outBuf && outSize > 0 && m_outStride > 0)
				{
					frame.resize((size_t)bytesPerRow * frameHeight * 3 / 2);
					if (!CopyOutputToNV12(outBuf + info.offset, outSize, frame.data(), bytesPerRow, frameWidth, frameHeight))
					{
						cemuLog_log(LogType::Force, "H264MC: output copy failed ({}x{})", frameWidth, frameHeight);
						frame.clear();
					}
				}
				AMediaCodec_releaseOutputBuffer(m_codec, (size_t)outIdx, false);
				if (!frame.empty())
				{
					// OE349o86: probe - codec produced a frame (a=pts low32, b=backlog size after push)
					FPSTrace_VideoEvent(1, (uint32)(info.presentationTimeUs & 0xFFFFFFFF), (uint32)(m_frameBacklog.size() + 1), 0);
					std::unique_lock _l(m_decodeQueueMtx);
					m_backlogStride = bytesPerRow;
					m_backlogWidth = frameWidth;
					m_backlogHeight = frameHeight;
					m_frameBacklog.emplace_back(std::move(frame));
					if (m_frameBacklog.size() > 6)
					{
						m_frameBacklog.pop_front(); // consumer stalled; keep the freshest frames
						m_dropCount.fetch_add(1);
						o56::LogBacklog(6, m_dropCount.load());
					}
				}
			}
		}

		bool FeedCodec(const uint8* data, uint32 len, int64_t pts)
		{
			std::lock_guard _codecLock(m_codecMtx); // OE349p17: codec access is now shared with PumpOutput
			uint32 offset = 0;
			int retries = 0;
			while (offset < len)
			{
				ssize_t inIdx = AMediaCodec_dequeueInputBuffer(m_codec, 2000 /*us*/);
				if (inIdx == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
				{
					// OE349p17: input backpressure means output buffers were not recycled;
					// drain outputs to free the codec pipeline instead of burning the
					// full 10ms dequeueInput wait per retry
					if (++retries == 10)
						FPSTrace_VideoEvent(27, 10, 0, 0); // OE352 probe: backpressure spin
					DrainOutputsLocked();
					if (retries > 100)
						return false;
					continue;
				}
				if (inIdx < 0)
					return false;
				size_t capacity = 0;
				uint8* buf = AMediaCodec_getInputBuffer(m_codec, (size_t)inIdx, &capacity);
				if (!buf || capacity == 0)
					return false;
				uint32 chunk = std::min<uint32>((uint32)capacity, len - offset);
				memcpy(buf, data + offset, chunk);
				media_status_t st = AMediaCodec_queueInputBuffer(m_codec, (size_t)inIdx, 0, chunk, pts, 0);
				if (st != AMEDIA_OK)
					return false;
				offset += chunk;
			}
			return true;
		}

		void DeliverResult(DecodedSlice& decodedSlice, uint32 sliceIndex)
		{
			// OE352: in surface mode the picture never enters guest memory. The player
			// still needs its callback once per Execute (it advances on the callback and
			// would otherwise enter its recovery path), so the slice is completed as if a
			// frame had been delivered, but nothing is copied and the guest buffer keeps
			// its previous contents -- irrelevant while the overlay covers the screen.
			if (m_surfaceMode)
			{
				std::unique_lock _l(m_decodeQueueMtx);
				decodedSlice.result.isDecoded = true;
				decodedSlice.result.hasFrame = true;
				decodedSlice.result.frameWidth = (sint32)m_guestFrameWidth;
				decodedSlice.result.frameHeight = (sint32)m_guestFrameHeight;
				decodedSlice.result.bytesPerRow = m_guestFrameStride;
				decodedSlice.result.cropEnable = (m_cropTop | m_cropBottom | m_cropLeft | m_cropRight) != 0;
				decodedSlice.result.cropTop = m_cropTop;
				decodedSlice.result.cropBottom = m_cropBottom;
				decodedSlice.result.cropLeft = m_cropLeft;
				decodedSlice.result.cropRight = m_cropRight;
				m_displayQueue.push_back(sliceIndex);
				_l.unlock();
				coreinit::OSSignalEvent(m_displayQueueEvt);
				return;
			}
			// OE350p27: spread burst deliveries (see WyDelivGateEnabled). Only acts when a
			// spare frame is already buffered, so it can never turn into a starvation path.
			if (decodedSlice.result.imageOutput != nullptr && WyDelivGateEnabled())
			{
				size_t pending = 0;
				{
					std::lock_guard _l(m_decodeQueueMtx);
					pending = m_frameBacklog.size();
				}
				if (pending >= 2 && m_lastDeliverUs != 0)
				{
					const int64_t sinceUs = WySteadyClockUs() - m_lastDeliverUs;
					if (sinceUs >= 0 && sinceUs < WY_DELIV_GATE_MIN_US)
					{
						const int64_t waitUs = WY_DELIV_GATE_MIN_US - sinceUs;
						std::this_thread::sleep_for(std::chrono::microseconds(waitUs));
						FPSTrace_VideoEvent(5, (uint32)(waitUs / 1000), (uint32)pending, 0);
					}
				}
			}
			std::vector<uint8> frame;
			uint32 stride = 0, width = 0, height = 0;
			size_t backlogDepth = 0;
			{
				std::unique_lock _l(m_decodeQueueMtx);
				backlogDepth = m_frameBacklog.size();
				if (!m_frameBacklog.empty() && decodedSlice.result.imageOutput != nullptr)
				{
					frame = std::move(m_frameBacklog.front());
					m_frameBacklog.pop_front();
					stride = m_backlogStride;
					width = m_backlogWidth;
					height = m_backlogHeight;
				}
			}
			if (!frame.empty())
			{
				// backlog frames are already in the guest's expected NV12 layout
				// OE349o86: probe - frame delivered to guest (a=backlog depth before, b=depth after)
				FPSTrace_VideoEvent(2, (uint32)backlogDepth, (uint32)(backlogDepth > 0 ? backlogDepth - 1 : 0), 0);
				m_lastDeliverUs = WySteadyClockUs(); // OE350p27: delivery gate reference point
				std::memcpy(decodedSlice.result.imageOutput, frame.data(), frame.size());
				std::unique_lock _l(m_decodeQueueMtx);
				decodedSlice.result.isDecoded = true;
				decodedSlice.result.hasFrame = true;
				decodedSlice.result.frameWidth = (sint32)width;
				decodedSlice.result.frameHeight = (sint32)height;
				decodedSlice.result.bytesPerRow = stride;
				// pass the stream's display cropping through to the guest like the
				// software decoder does (coded size is delivered, display size may
				// be smaller, e.g. 1920x1080 cropped from 1920x1088)
				decodedSlice.result.cropEnable = (m_cropTop | m_cropBottom | m_cropLeft | m_cropRight) != 0;
				decodedSlice.result.cropTop = m_cropTop;
				decodedSlice.result.cropBottom = m_cropBottom;
				decodedSlice.result.cropLeft = m_cropLeft;
				decodedSlice.result.cropRight = m_cropRight;
				m_displayQueue.push_back(sliceIndex);
				_l.unlock();
				coreinit::OSSignalEvent(m_displayQueueEvt);
			}
			else
			{
				// pipeline warm-up: complete without a frame but still fill the
				// guest's buffer with proper video-range black (Y=16, UV=128 — a
				// plain memset(0) renders GREEN) and report correct metadata — the
				// callback always fires (the game's player advances on callback
				// count) and must never show an uninitialized (green) buffer
				m_underrunCount.fetch_add(1);
				o56::LogBacklog((uint32)backlogDepth, m_underrunCount.load());
				// OE349o86: probe - guest Execute starved (no backlog frame)
				FPSTrace_VideoEvent(3, (uint32)backlogDepth, 0, 0);
				FillBlackFrame(decodedSlice.result.imageOutput);
				std::unique_lock _l(m_decodeQueueMtx);
				decodedSlice.result.isDecoded = true;
				decodedSlice.result.hasFrame = false;
				decodedSlice.result.frameWidth = (sint32)m_guestFrameWidth;
				decodedSlice.result.frameHeight = (sint32)m_guestFrameHeight;
				decodedSlice.result.bytesPerRow = m_guestFrameStride;
				decodedSlice.result.cropEnable = (m_cropTop | m_cropBottom | m_cropLeft | m_cropRight) != 0;
				decodedSlice.result.cropTop = m_cropTop;
				decodedSlice.result.cropBottom = m_cropBottom;
				decodedSlice.result.cropLeft = m_cropLeft;
				decodedSlice.result.cropRight = m_cropRight;
				m_displayQueue.push_back(sliceIndex);
				_l.unlock();
				coreinit::OSSignalEvent(m_displayQueueEvt);
			}
		}

		void FlushMC()
		{
			{
				std::lock_guard _codecLock(m_codecMtx); // OE349p18b: PumpOutput may drain concurrently
				if (m_codec)
				{
					AMediaCodec_flush(m_codec);
				}
			}
			std::unique_lock _l(m_decodeQueueMtx);
			for (auto& slice : m_decodedSliceArray)
				slice.isUsed = false;
			m_displayQueue.clear();
			m_frameBacklog.clear();
		}

		void DecoderThread()
		{
			while (!m_threadShouldExit)
			{
				m_decodeSem.decrementWithWait();
				if (m_threadShouldExit)
					break;
				std::unique_lock _l(m_decodeQueueMtx);
				if (m_decodeQueue.empty())
					continue;
				uint32 decodeIndex = m_decodeQueue.front();
				m_decodeQueue.erase(m_decodeQueue.begin());
				_l.unlock();
				if (decodeIndex == CMD_FLUSH)
				{
					FlushMC();
					coreinit::OSSignalEvent(m_flushEvt);
				}
				else
				{
					auto& decodedSlice = m_decodedSliceArray[decodeIndex];
					DecodeMC(decodedSlice);
				}
			}
		}

		AMediaCodec* m_codec = nullptr;
		std::atomic_bool m_codecCreating{false}; // OE353: codec being built without the lock
		std::mutex m_codecMtx; // OE349p17: guards m_codec against decoder thread + guest PumpOutput
		// OE352: overlay Surface output (see MovieSurface.h). When set, the codec renders
		// into it and guest memory is bypassed entirely.
		ANativeWindow* m_surfaceWindow = nullptr;
		bool m_surfaceMode = false;
		// OE358: overlay Surface generation this session was built against
		uint64_t m_surfaceGen = 0;
		bool m_movieArmed = false;
		int64_t m_presentBaseNs = 0;
		int64_t m_presentPts0Us = 0;
		int64_t m_lastDeliverUs = 0; // OE350p27: last frame handed to the guest (delivery gate)
		AMediaFormat* m_format = nullptr;
		// codec output geometry (from the output format; NV12 unless the vendor codec is planar)
		uint32 m_outStride = 0;
		uint32 m_outSliceHeight = 0;
		bool m_outPlanar = false;
		uint32 m_sessionHandle = 0;
		bool m_isBufferedMode = false;
		bool m_initFailed = false;
		bool m_detached = false;
		bool m_fallbackDone = false;
		std::atomic<sint32> m_errorCount{0};
		std::vector<uint8> m_sps;
		std::vector<uint8> m_pps;
		// decoded NV12 frames awaiting delivery; hardware decoders emit frames with
		// a pipeline delay so the frame for the current Execute call is always a few
		// access units old (constant shift, invisible for video playback)
		std::deque<std::vector<uint8>> m_frameBacklog;
		uint32 m_backlogStride = 0;
		uint32 m_backlogWidth = 0;
		uint32 m_backlogHeight = 0;
		// display cropping from the SPS (raw offsets, passed through to the guest)
		uint32 m_cropTop = 0;
		uint32 m_cropBottom = 0;
		uint32 m_cropLeft = 0;
		uint32 m_cropRight = 0;
		// guest frame buffer geometry for warm-up black frames
		uint32 m_guestFrameWidth = 0;
		uint32 m_guestFrameHeight = 0;
		uint32 m_guestFrameStride = 0;
		size_t m_guestFrameSize = 0;
		std::vector<uint8> m_csd;
		std::atomic<uint32> m_underrunCount{0};
		std::atomic<uint32> m_dropCount{0};
		std::thread m_decoderThread;


		std::atomic_bool m_threadShouldExit{false};
	};

	H264DecoderBackend* CreateMCDecoderBackend()
	{
		H264MCDecoder* backend = new H264MCDecoder();
		if (backend->IsFailed())
		{
			delete backend;
			return nullptr;
		}
		return backend;
	}
};
