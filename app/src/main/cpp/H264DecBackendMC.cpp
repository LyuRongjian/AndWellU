#include "Cafe/OS/libs/h264_avc/H264DecInternal.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "JNIUtils.h"
#include "Cemu/Logging/CemuLogging.h"

#include <sys/system_properties.h>
#include <jni.h>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <thread>
#include <deque>
#include <algorithm>
#include <string>
#include <cstdio>

// OE349o56: MediaCodec hardware AVC decoder backend.
//
// The game's H264 HLE contract requires decoded frames in guest memory (NV12,
// 256-aligned stride), so MediaCodec must run in ByteBuffer mode and we copy from
// the Image planes (see HardwareVideoDecoder.kt). The backend shares the same
// asynchronous session model as the software backend: QueueForDecode enqueues,
// a decode thread drives MediaCodec and pushes display-ready results.
//
// Fallback: if the device has no usable AVC hardware decoder, or output turns out
// to be permanently unusable, the backend creates the software backend and swaps
// itself out of the session map (the leaked backend object is intentional and rare).

namespace H264
{
	// JNI bridge to dev.andwellu.emulator.nativeinterface.HardwareVideoDecoder
	class MCJni
	{
	  public:
		static bool Init()
		{
			std::unique_lock _l(s_mutex);
			if (s_initialized)
				return true;
			JNIEnv* env = JNIUtils::GetEnv();
			try
			{
				s_class = new JNIUtils::Scopedjclass("dev/andwellu/emulator/nativeinterface/HardwareVideoDecoder");
				// FindClass on threads attached from native code fails with a pending
				// Java exception (system classloader); clear it instead of aborting later.
				if (env->ExceptionCheck())
				{
					env->ExceptionClear();
					return false;
				}
				jclass cls = **s_class;
				s_m_create = env->GetStaticMethodID(cls, "create", "([BII)Ldev/andwellu/emulator/nativeinterface/HardwareVideoDecoder;");
				s_m_feed = env->GetMethodID(cls, "feed", "([BJ)Z");
				s_m_dequeue = env->GetMethodID(cls, "dequeue", "()I");
				s_m_renderFrame = env->GetMethodID(cls, "renderFrame", "(Ljava/nio/ByteBuffer;III)Z");
				s_m_dropFrame = env->GetMethodID(cls, "dropFrame", "()Z");
				s_m_flush = env->GetMethodID(cls, "flush", "()Z");
				s_m_release = env->GetMethodID(cls, "release", "()V");
				s_f_frameIndex = env->GetFieldID(cls, "frameIndex", "I");
				s_f_frameWidth = env->GetFieldID(cls, "frameWidth", "I");
				s_f_frameHeight = env->GetFieldID(cls, "frameHeight", "I");
				s_f_framePts = env->GetFieldID(cls, "framePts", "J");
				s_initialized = s_m_create && s_m_feed && s_m_dequeue && s_m_renderFrame && s_m_dropFrame && s_m_flush && s_m_release && s_f_frameIndex && s_f_frameWidth && s_f_frameHeight && s_f_framePts;
				if (env->ExceptionCheck())
				{
					env->ExceptionClear();
					s_initialized = false;
				}
				return s_initialized;
			}
			catch (...)
			{
				return false;
			}
		}

		// creates the Java decoder, returns a global ref or nullptr
		static bool IsInitialized() { return s_initialized; }

		static jobject Create(JNIEnv* env, const uint8* csd, uint32 csdLen, uint32 width, uint32 height)
		{
			jbyteArray arr = env->NewByteArray(csdLen);
			env->SetByteArrayRegion(arr, 0, csdLen, (const jbyte*)csd);
			jobject local = env->CallStaticObjectMethod(**s_class, s_m_create, arr, (jint)width, (jint)height);
			env->DeleteLocalRef(arr);
			jobject result = nullptr;
			if (local && !env->ExceptionCheck())
				result = env->NewGlobalRef(local);
			if (local)
				env->DeleteLocalRef(local);
			return result;
		}

		static bool Feed(JNIEnv* env, jobject obj, const uint8* data, uint32 len, jlong pts)
		{
			jbyteArray arr = env->NewByteArray(len);
			env->SetByteArrayRegion(arr, 0, len, (const jbyte*)data);
			jboolean r = env->CallBooleanMethod(obj, s_m_feed, arr, pts);
			env->DeleteLocalRef(arr);
			return r;
		}

		static jint Dequeue(JNIEnv* env, jobject obj) { return env->CallIntMethod(obj, s_m_dequeue); }

		static bool RenderFrame(JNIEnv* env, jobject obj, void* dst, uint32 dstStride, uint32 width, uint32 height)
		{
			jobject dstBuf = env->NewDirectByteBuffer(dst, dstStride * height * 3 / 2);
			jboolean r = env->CallBooleanMethod(obj, s_m_renderFrame, dstBuf, (jint)dstStride, (jint)width, (jint)height);
			env->DeleteLocalRef(dstBuf);
			return r;
		}

		static void Flush(JNIEnv* env, jobject obj) { env->CallVoidMethod(obj, s_m_flush); }

		static void Release(JNIEnv* env, jobject obj) { env->CallVoidMethod(obj, s_m_release); }

		static jint GetFrameIndex(JNIEnv* env, jobject obj) { return env->GetIntField(obj, s_f_frameIndex); }
		static jint GetFrameWidth(JNIEnv* env, jobject obj) { return env->GetIntField(obj, s_f_frameWidth); }
		static jint GetFrameHeight(JNIEnv* env, jobject obj) { return env->GetIntField(obj, s_f_frameHeight); }
		static jlong GetFramePts(JNIEnv* env, jobject obj) { return env->GetLongField(obj, s_f_framePts); }
		// releases the output buffer of the last dequeued frame without copying it
		static void DropFrame(JNIEnv* env, jobject obj)
		{
			env->CallBooleanMethod(obj, s_m_dropFrame);
			if (env->ExceptionCheck())
				env->ExceptionClear();
		}

	  private:
		static inline JNIUtils::Scopedjclass* s_class = nullptr;
		static inline jmethodID s_m_create = nullptr;
		static inline jmethodID s_m_feed = nullptr;
		static inline jmethodID s_m_dequeue = nullptr;
		static inline jmethodID s_m_renderFrame = nullptr;
		static inline jmethodID s_m_dropFrame = nullptr;
		static inline jmethodID s_m_flush = nullptr;
		static inline jmethodID s_m_release = nullptr;
		static inline jfieldID s_f_frameIndex = nullptr;
		static inline jfieldID s_f_frameWidth = nullptr;
		static inline jfieldID s_f_frameHeight = nullptr;
		static inline jfieldID s_f_framePts = nullptr;
		static inline std::mutex s_mutex;
		static inline bool s_initialized = false;
	};

	// Called from Kotlin (a Java thread) early in the app lifecycle: caches the JNI
	// class/method IDs so that decode threads attached from native code can use them.
	// Exported under BOTH symbols ART may resolve for the companion @JvmStatic
	// external fun: the outer-class static and the $Companion instance form.
	extern "C" JNIEXPORT jboolean JNICALL
	Java_dev_andwellu_emulator_nativeinterface_HardwareVideoDecoder_nativeInitBridge(JNIEnv* env, jclass)
	{
		return MCJni::Init();
	}

	extern "C" JNIEXPORT jboolean JNICALL
	Java_dev_andwellu_emulator_nativeinterface_HardwareVideoDecoder_00024Companion_nativeInitBridge(JNIEnv* env, jobject)
	{
		return MCJni::Init();
	}

	// JNI implementation of HardwareVideoDecoder.copyYuv (YUV_420888 planes -> NV12)
	extern "C" JNIEXPORT jboolean JNICALL
	Java_dev_andwellu_emulator_nativeinterface_HardwareVideoDecoder_copyYuv(
		JNIEnv* env, jobject thiz,
		jobject yBuf, jint yRowStride, jint yPixelStride,
		jobject uBuf, jint uRowStride, jint uPixelStride,
		jobject vBuf, jint vRowStride, jint vPixelStride,
		jobject dstBuf, jint dstStride, jint width, jint height)
	{
		auto getAddr = [&](jobject buf) -> uint8* {
			uint8* p = (uint8*)env->GetDirectBufferAddress(buf);
			return p;
		};
		uint8* y = getAddr(yBuf);
		uint8* u = getAddr(uBuf);
		uint8* v = getAddr(vBuf);
		uint8* dst = getAddr(dstBuf);
		if (!y || !u || !v || !dst || width <= 0 || height <= 0)
			return false;
		uint32 uvHeight = (uint32)(height / 2);
		// Y plane
		for (sint32 row = 0; row < height; row++)
			memcpy(dst + (size_t)row * dstStride, y + (size_t)row * yRowStride, width);
		// UV plane(s)
		uint8* dstUv = dst + (size_t)dstStride * height;
		if (uPixelStride == 2 && vPixelStride == 2)
		{
			// interleaved UV (NV12-like): a row of `width` bytes starting at U covers U,V pairs
			for (uint32 row = 0; row < uvHeight; row++)
				memcpy(dstUv + (size_t)row * dstStride, u + (size_t)row * uRowStride, width);
		}
		else if (uPixelStride == 1 && vPixelStride == 1)
		{
			// planar I420: interleave U and V
			for (uint32 row = 0; row < uvHeight; row++)
			{
				const uint8* uRow = u + (size_t)row * uRowStride;
				const uint8* vRow = v + (size_t)row * vRowStride;
				uint8* dstRow = dstUv + (size_t)row * dstStride;
				for (sint32 x = 0; x < width / 2; x++)
				{
					dstRow[x * 2] = uRow[x];
					dstRow[x * 2 + 1] = vRow[x];
				}
			}
		}
		else
		{
			return false;
		}
		return true;
	}

	class H264MCDecoder : public H264DecoderBackend
	{
		static constexpr int RESULT_TRY_AGAIN = -2;
		static constexpr int RESULT_FORMAT_CHANGED = -3;
		static constexpr int RESULT_ERROR = -4;

	  public:
		H264MCDecoder()
		{
			// NOTE: never run MCJni::Init() here. The backend is created on a guest thread
			// (H264DECOpen) whose stack is only ~20KB (OSCreateThreadInternal2 size=0x5000);
			// JVM attach + FindClass + method lookups overflow it (stack corruption with
			// random victim threads). Do all JNI work on m_decoderThread instead.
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

		bool IsFailed() const { return m_initFailed; }

		void Init(bool isBufferedMode)
		{
			m_isBufferedMode = isBufferedMode;
		}

	  private:
		void DestroyCodec()
		{
			if (!m_javaDecoder)
				return;
			JNIEnv* env = JNIUtils::GetEnv();
			MCJni::Release(env, m_javaDecoder);
			env->DeleteGlobalRef(m_javaDecoder);
			m_javaDecoder = nullptr;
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

		bool TryCreateCodec()
		{
			if (m_javaDecoder)
				return true;
			if (m_sps.empty() || m_pps.empty())
				return false;
			// csd-0 = SPS + PPS with start codes
			m_csd.clear();
			m_csd.insert(m_csd.end(), {0, 0, 0, 1});
			m_csd.insert(m_csd.end(), m_sps.begin(), m_sps.end());
			m_csd.insert(m_csd.end(), {0, 0, 0, 1});
			m_csd.insert(m_csd.end(), m_pps.begin(), m_pps.end());
			uint32 spsWidth = 0, spsHeight = 0;
			if (!ParseSPSDimensions((uint8*)m_sps.data() + 1, (uint32)m_sps.size() - 1, spsWidth, spsHeight))
			{
				cemuLog_log(LogType::Force, "H264MC: failed to parse SPS dimensions");
				return false;
			}
			JNIEnv* env = JNIUtils::GetEnv();
			m_javaDecoder = MCJni::Create(env, m_csd.data(), (uint32)m_csd.size(), (uint32)spsWidth, (uint32)spsHeight);
			if (!m_javaDecoder)
			{
				cemuLog_log(LogType::Force, "H264MC: MediaCodec init failed ({}x{})", spsWidth, spsHeight);
				return false;
			}
			cemuLog_log(LogType::Force, "H264MC: MediaCodec session started ({}x{}, buffered={})", spsWidth, spsHeight, m_isBufferedMode);
			return true;
		}

		void DecodeMC(DecodedSlice& decodedSlice)
		{
			if (m_initFailed)
			{
				// hardware path is unusable (JNI bridge failed to initialize)
				fallbackToSoftware(decodedSlice);
				return;
			}
			const uint8* data = decodedSlice.dataToDecode.m_data;
			uint32 len = decodedSlice.dataToDecode.m_length;
			bool hasIDR = ExtractNalUnits(data, len);
			if (!m_javaDecoder)
			{
				if (!TryCreateCodec())
				{
					// drop data until we have SPS/PPS + IDR to start a clean session
					if (hasIDR)
					{
						// IDR present but codec creation failed -> hardware is unusable
						fallbackToSoftware(decodedSlice);
						return;
					}
					std::unique_lock _l(m_decodeQueueMtx);
					decodedSlice.result.isDecoded = true;
					decodedSlice.result.hasFrame = false;
					coreinit::OSSignalEvent(m_displayQueueEvt);
					return;
				}
			}
			JNIEnv* env = JNIUtils::GetEnv();
			auto sliceIndex = std::distance(m_decodedSliceArray.data(), &decodedSlice);
			if (!MCJni::Feed(env, m_javaDecoder, data, len, sliceIndex))
			{
				cemuLog_log(LogType::Force, "H264MC: feed failed, falling back to software");
				fallbackToSoftware(decodedSlice);
				return;
			}
			// this slice is the delivery target for the oldest backlog frame
			// drain all available outputs. Hardware decoders emit frames with a fixed
			// pipeline latency, so frames arrive while a different slice than their
			// producer is being processed. We copy every produced frame into an
			// internal backlog (freeing the MediaCodec output buffer immediately to
			// avoid stalling the codec) and deliver the oldest backlog frame to each
			// incoming slice. The video content is shifted by a constant pipeline
			// depth which is invisible for playback, and every Execute call gets a
			// timely result instead of triggering the guest's decoder recovery path.
			while (true)
			{
				jint r = MCJni::Dequeue(env, m_javaDecoder);
				if (r == RESULT_TRY_AGAIN)
					break;
				if (r == RESULT_FORMAT_CHANGED)
					continue;
				if (r == RESULT_ERROR)
				{
					m_errorCount++;
					cemuLog_log(LogType::Force, "H264MC: dequeue error ({} total)", m_errorCount);
					if (m_errorCount >= 30)
					{
						fallbackToSoftware(decodedSlice);
						return;
					}
					continue;
				}
				m_errorCount = 0;
				uint32 frameWidth = (uint32)MCJni::GetFrameWidth(env, m_javaDecoder);
				uint32 frameHeight = (uint32)MCJni::GetFrameHeight(env, m_javaDecoder);
				if (frameWidth == 0 || frameHeight == 0)
				{
					cemuLog_log(LogType::Force, "H264MC: dropping unusable frame w={} h={}", frameWidth, frameHeight);
					MCJni::DropFrame(env, m_javaDecoder);
					continue;
				}
				uint32 bytesPerRow = (frameWidth + 0xFF) & ~0xFF;
				// copy the frame into the backlog; renderFrame() releases the codec's
				// output buffer in the process so the codec keeps consuming input
				std::vector<uint8> frame((size_t)bytesPerRow * frameHeight * 3 / 2);
				if (!MCJni::RenderFrame(env, m_javaDecoder, frame.data(), bytesPerRow, frameWidth, frameHeight))
				{
					m_errorCount++;
					cemuLog_log(LogType::Force, "H264MC: renderFrame failed ({} total)", m_errorCount);
					if (m_errorCount >= 30)
					{
						fallbackToSoftware(decodedSlice);
						return;
					}
					continue;
				}
				{
					std::unique_lock _l(m_decodeQueueMtx);
					m_backlogStride = bytesPerRow;
					m_backlogWidth = frameWidth;
					m_backlogHeight = frameHeight;
					m_frameBacklog.emplace_back(std::move(frame));
					if (m_frameBacklog.size() > 6)
						m_frameBacklog.pop_front(); // consumer stalled; keep the freshest frames
				}
			}
			// deliver the oldest backlog frame to this slice, or complete it without
			// a frame (pipeline warm-up). The guest still receives a success code in
			// both cases (the callback shows the previous image buffer when empty),
			// so it never enters its decoder recovery path; frames catch up on
			// subsequent Execute calls.
			{
				std::vector<uint8> frame;
				uint32 stride = 0, width = 0, height = 0;
				{
					std::unique_lock _l(m_decodeQueueMtx);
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
					std::memcpy(decodedSlice.result.imageOutput, frame.data(), frame.size());
					std::unique_lock _l(m_decodeQueueMtx);
					decodedSlice.result.isDecoded = true;
					decodedSlice.result.hasFrame = true;
					decodedSlice.result.frameWidth = width;
					decodedSlice.result.frameHeight = height;
					decodedSlice.result.bytesPerRow = stride;
					decodedSlice.result.cropEnable = false;
					decodedSlice.result.cropTop = 0;
					decodedSlice.result.cropBottom = 0;
					decodedSlice.result.cropLeft = 0;
					decodedSlice.result.cropRight = 0;
					m_displayQueue.push_back((uint32)sliceIndex);
					_l.unlock();
					coreinit::OSSignalEvent(m_displayQueueEvt);
				}
				else
				{
					std::unique_lock _l(m_decodeQueueMtx);
					decodedSlice.result.isDecoded = true;
					decodedSlice.result.hasFrame = false;
					m_displayQueue.push_back((uint32)sliceIndex);
					_l.unlock();
					coreinit::OSSignalEvent(m_displayQueueEvt);
				}
			}
		}

		void FlushMC()
		{
			if (m_javaDecoder)
			{
				JNIEnv* env = JNIUtils::GetEnv();
				MCJni::Flush(env, m_javaDecoder);
			}
			std::unique_lock _l(m_decodeQueueMtx);
			for (auto& slice : m_decodedSliceArray)
				slice.isUsed = false;
			m_displayQueue.clear();
			m_frameBacklog.clear();
		}

		void DecoderThread()
		{
			// JNI bridge init must happen on this thread (large stack), not on guest threads
			if (!MCJni::Init())
			{
				cemuLog_log(LogType::Force, "H264MC: JNI bridge unavailable");
				m_initFailed = true;
			}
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

		jobject m_javaDecoder = nullptr;
		uint32 m_sessionHandle = 0;
		bool m_isBufferedMode = false;
		bool m_initFailed = false;
		bool m_detached = false;
		bool m_fallbackDone = false;
		sint32 m_errorCount = 0;
		std::vector<uint8> m_sps;
		std::vector<uint8> m_pps;
		// decoded NV12 frames awaiting delivery; hardware decoders emit frames with
		// a pipeline delay so the frame for the current Execute call is always a few
		// access units old (constant shift, invisible for video playback)
		std::deque<std::vector<uint8>> m_frameBacklog;
		uint32 m_backlogStride = 0;
		uint32 m_backlogWidth = 0;
		uint32 m_backlogHeight = 0;
		std::vector<uint8> m_csd;
		std::thread m_decoderThread;
		std::atomic_bool m_threadShouldExit{false};
	};

	H264DecoderBackend* CreateMCDecoderBackend()
	{
		cemuLog_log(LogType::Force, "H264MC: creating backend (JNI bridge initialized={})", MCJni::IsInitialized());
		H264MCDecoder* backend = new H264MCDecoder();
		if (backend->IsFailed())
		{
			delete backend;
			return nullptr;
		}
		return backend;
	}
};
