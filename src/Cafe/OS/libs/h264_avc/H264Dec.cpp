#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/HW/MMU/MMU.h" // OE349p10d: read guest trampoline words
#include <chrono> // OE349p6 delivery pacing
#include <cstdlib>
#if defined(__ANDROID__)
#include <sys/system_properties.h> // OE349p12: vpacing mode property
#endif
#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Cafe/OS/libs/h264_avc/parser/H264Parser.h"
#include "Cafe/OS/libs/h264_avc/H264DecInternal.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "util/highresolutiontimer/HighResolutionTimer.h"
#include "Cafe/CafeSystem.h"

// OE349o86: fps-trace probe (declared in LattePerformanceMonitor.cpp) for the
// CG freeze: tag17 on every H264DECExecute entry (a=framesInFlight, b=recovering,
// c=bitstream length), tag18 on the 200-poll timeout path (a=waitCount).
void FPSTrace_VideoEvent(uint32 tag, uint32 a, uint32 b, uint32 c);

// OE349p8: movie-activity marker for the GX2 flip probe (see H264DecInternal.h)
std::atomic<int64_t> H264::g_movieExecuteUntilMs{ 0 };
// OE349p11: global flip counter (incremented in GX2SwapScanBuffers) used to
// align movie frame delivery to display flip boundaries
std::atomic<uint32_t> H264::g_movieFlipCount{ 0 };

#include "h264dec.h"

enum class H264DEC_STATUS : uint32
{
	SUCCESS = 0x0,
	BAD_STREAM = 0x1000000,
	INVALID_PARAM = 0x1010000,
};

namespace H264
{
	H264DecoderBackend* CreateAVCDecoder();

	// OE349o56: MediaCodec hardware decoder backend, implemented in the Android app layer. Returns nullptr on non-Android builds.
	H264DecoderBackend* CreateMCDecoderBackend();

	// replaces the backend object associated with a session handle (used when the hardware backend falls back to software)
	void ReplaceDecoderSession(uint32 handle, H264DecoderBackend* backend);

	// OE359: a movie stopped (H264DECEnd/H264DECClose); lets the direct-output overlay
	// disappear with the movie instead of lingering over the next scene
	void NotifyMovieSessionEnded();

	// parses dimensions from an SPS NAL (payload without start code)
	bool ParseSPSDimensions(uint8* data, uint32 length, uint32& widthOut, uint32& heightOut);

	bool H264_IsBotW()
	{
		// Cemuhook has a hack where it always returns a small size for H264DECMemoryRequirement (256 bytes)
		// it also outputs images pre-cropped instead of giving the game raw uncropped images
		// both of these are required to allow Breath of the Wild to playback the higher res (1080p) videos from the Switch version
		// we mirror these hacks for user convenience and because there are no downsides
		uint64 currentTitleId = CafeSystem::GetForegroundTitleId();
		if (currentTitleId == 0x00050000101c9500 || currentTitleId == 0x00050000101c9400 || currentTitleId == 0x00050000101c9300)
			return true;
		return false;
	}

	struct H264Context
	{
		struct
		{
			MEMPTR<void> ptr{ nullptr };
			uint32be length{ 0 };
			float64be timestamp;
		}BitStream;
		struct
		{
			MEMPTR<void> outputFunc{ nullptr };
			uint8be outputPerFrame{ 0 }; // default is 0
			MEMPTR<void> userMemoryParam{ nullptr };
		}Param;
		// misc
		uint32be sessionHandle;

		// decoder state
		struct
		{
			uint32 numFramesInFlight{0};
			bool isFirstBegin{true};
			bool isTryingToRecover{false};
			bool hasEnded{false};
			bool endPreservedDecoder{false};
			std::chrono::steady_clock::time_point nextDeliveryTime{}; // OE349p6: wall-clock pacing schedule (mode 0)
			uint32 lastDeliveryFlipCount = 0; // OE349p11: flip count at the last successful pop
			uint32 flipPulldownDebt = 0; // OE349p11: 2:2:2:3 pulldown accumulator (2001 flips / 1000 frames)
		}decoderState;
	};

	H264DEC_STATUS H264DECMemoryRequirement(uint32 codecProfile, uint32 codecLevel, uint32 width, uint32 height, uint32be* sizeRequirementOut)
	{
		if (H264_IsBotW())
		{
			static_assert(sizeof(H264Context) < 256);
			*sizeRequirementOut = 256;
			return H264DEC_STATUS::SUCCESS;
		}

		// note: On console this seems to check if maxWidth or maxHeight < 64 but Pikmin 3 passes 32x32 and crashes if this function fails ?
		if (width < 32 || height < 32 || width > 2800 || height > 1408 || !sizeRequirementOut || codecLevel >= 52 || (codecProfile != 66 && codecProfile != 77 && codecProfile != 100))
			return H264DEC_STATUS::INVALID_PARAM;

		uint32 workbufferSize = 0;
		if (codecLevel < 0xB)
		{
			workbufferSize = 0x18C << 10;
		}
		else if (codecLevel == 0xB)
		{
			workbufferSize = 0x384 << 10;
		}
		else if (codecLevel >= 0xC && codecLevel <= 0x14)
		{
			workbufferSize = 0x948 << 10;
		}
		else if (codecLevel == 0x15)
		{
			workbufferSize = 0x1290 << 10;
		}
		else if (codecLevel >= 0x16 && codecLevel <= 0x1E)
		{
			workbufferSize = 0x1FA4 << 10;
		}
		else if (codecLevel == 0x1F)
		{
			workbufferSize = 0x4650 << 10;
		}
		else if (codecLevel == 0x20)
		{
			workbufferSize = 0x1400000;
		}
		else if (codecLevel >= 0x21 && codecLevel <= 0x29)
		{
			workbufferSize = 0x8000 << 10;
		}
		else if (codecLevel == 0x2A)
		{
			workbufferSize = 0x2200000;
		}
		else if (codecLevel >= 0x2B && codecLevel <= 0x32)
		{
			workbufferSize = 0x1AF40 << 10;
		}
		else if (codecLevel >= 0x33)
		{
			workbufferSize = 0x2D000 << 10;
		}
		workbufferSize += 0x447;
		*sizeRequirementOut = workbufferSize;
		return H264DEC_STATUS::SUCCESS;
	}

	uint32 H264DECCheckMemSegmentation(MPTR memory, uint32 size)
	{
		// return 0 for valid, 1 for invalid
		// currently we allow any range
		return 0;
	}

	H264DEC_STATUS H264DECFindDecstartpoint(uint8* ptr, uint32 length, uint32be* offsetOut)
	{
		if (!ptr || length < 4 || !offsetOut)
			return H264DEC_STATUS::INVALID_PARAM;
		for (uint32 i = 0; i < length - 4; ++i)
		{
			uint8 b = ptr[i];
			if (b != 0)
				continue;

			b = ptr[i + 1];
			if (b != 0)
				continue;

			b = ptr[i + 2];
			if (b != 1)
				continue;

			b = ptr[i + 3];
			b &= 0x9F;
			if (b != 7) // check for NAL type SPS
				continue;

			if (i > 0)
				*offsetOut = i - 1;
			else
				*offsetOut = 0;

			return H264DEC_STATUS::SUCCESS;
		}
		return H264DEC_STATUS::BAD_STREAM;
	}

	H264DEC_STATUS H264DECFindIdrpoint(uint8* ptr, uint32 length, uint32be* offsetOut)
	{
		if (!ptr || length < 4 || !offsetOut)
			return H264DEC_STATUS::INVALID_PARAM;

		for (uint32 i = 0; i < length - 4; ++i)
		{
			uint8 b = ptr[i];
			if (b != 0)
				continue;

			b = ptr[i + 1];
			if (b != 0)
				continue;

			b = ptr[i + 2];
			if (b != 1)
				continue;

			b = ptr[i + 3];
			b &= 0x9F;
			if (b != 5 && b != 7 && b != 8) // check for NAL type IDR slice, but also accept SPS or PPS slices
				continue;

			if (i > 0)
				*offsetOut = i - 1;
			else
				*offsetOut = 0;

			return H264DEC_STATUS::SUCCESS;
		}
		return H264DEC_STATUS::BAD_STREAM;
	}

	struct H264Dec_SeqParameterSet
	{
		// for now this contains only the fields we care about
		uint32 pic_width_in_luma_samples{};
		uint32 pic_height_in_map_units_x16{};
		uint32 chroma_format_idc{1};
		uint8 frame_mbs_only_flag{};
		// raw SPS frame-cropping offsets (2 luma pixels per unit for 4:2:0
		// progressive); passed through to the guest like the software decoder does
		uint32 crop_left_offset{};
		uint32 crop_right_offset{};
		uint32 crop_top_offset{};
		uint32 crop_bottom_offset{};
	};

	void H264Dec_parseScalingList(RBSPInputBitstream& stream, sint32 size)
	{
		sint32 lastScale = 8;
		sint32 nextScale = 8;
		for (sint32 i = 0; i < size; i++)
		{
			if (nextScale != 0)
			{
				sint32 deltaScale = stream.readSV_E();
				nextScale = (lastScale + deltaScale + 256) % 256;
			}
			if (nextScale != 0)
				lastScale = nextScale;
		}
	}

	bool H264Dec_parseSequencePS(RBSPInputBitstream& stream, H264Dec_SeqParameterSet& ps)
	{
		ps = {};
		ps.chroma_format_idc = 1; // baseline/main profiles are 4:2:0 by definition
		uint32 profileIdc = stream.readBits<8>();
		if (profileIdc != 66 && profileIdc != 77 && profileIdc != 100)
			return false;
		stream.readBits<8>(); // constraint_set flags
		stream.readBits<8>(); // level_idc
		uint32 seqParameterSetId = stream.readUV_E();
		if (seqParameterSetId >= 32)
			return false;
		if (profileIdc == 100)
		{
			uint32 chromaFormatIdc = stream.readUV_E();
			if (chromaFormatIdc > 1)
				return false;
			ps.chroma_format_idc = chromaFormatIdc;
			stream.readUV_E(); // bit_depth_luma_minus8
			stream.readUV_E(); // bit_depth_chroma_minus8
			stream.readBit(); // qpprime_y_zero_transform_bypass_flag
			if (stream.readBit()) // seq_scaling_matrix_present_flag
			{
				for (sint32 i = 0; i < 8; i++)
				{
					if (stream.readBit())
						H264Dec_parseScalingList(stream, i < 6 ? 16 : 64);
				}
			}
		}
		uint32 log2MaxFrameNumMinus4 = stream.readUV_E();
		if (log2MaxFrameNumMinus4 > 12)
			return false;
		uint32 picOrderCntType = stream.readUV_E();
		if (picOrderCntType > 2)
			return false;
		if (picOrderCntType == 0)
		{
			uint32 log2MaxPicOrderCntLsbMinus4 = stream.readUV_E();
			if (log2MaxPicOrderCntLsbMinus4 > 12)
				return false;
		}
		else if (picOrderCntType == 1)
		{
			stream.readBit(); // delta_pic_order_always_zero_flag
			stream.readSV_E(); // offset_for_non_ref_pic
			stream.readSV_E(); // offset_for_top_to_bottom_field
			uint32 numRefFramesInPicOrderCntCycle = stream.readUV_E();
			if (numRefFramesInPicOrderCntCycle > 0xFF)
				return false;
			for (uint32 i = 0; i < numRefFramesInPicOrderCntCycle; i++)
				stream.readSV_E();
		}
		uint32 maxNumRefFrames = stream.readUV_E();
		if (maxNumRefFrames > 16)
			return false;
		stream.readBit(); // gaps_in_frame_num_value_allowed_flag
		uint32 picWidthInMbsMinus1 = stream.readUV_E();
		uint32 width = 16 * (picWidthInMbsMinus1 + 1);
		if ((width & 0xFFF0) < 0x10)
			return false;
		uint32 picHeightInMapUnitsMinus1 = stream.readUV_E();
		uint32 heightInMapUnitsX16 = 16 * (picHeightInMapUnitsMinus1 + 1);
		if ((heightInMapUnitsX16 & 0xFFF0) < 0x10)
			return false;
		ps.pic_width_in_luma_samples = width;
		ps.pic_height_in_map_units_x16 = heightInMapUnitsX16;
		ps.frame_mbs_only_flag = stream.readBit();
		if (!ps.frame_mbs_only_flag)
			stream.readBit(); // mb_adaptive_frame_field_flag
		stream.readBit(); // direct_8x8_inference_flag
		if (stream.readBit()) // frame_cropping_flag
		{
			ps.crop_left_offset = stream.readUV_E(); // frame_crop_left_offset
			ps.crop_right_offset = stream.readUV_E(); // frame_crop_right_offset
			ps.crop_top_offset = stream.readUV_E(); // frame_crop_top_offset
			ps.crop_bottom_offset = stream.readUV_E(); // frame_crop_bottom_offset
		}
		stream.readBit(); // vui_parameters_present_flag
		// vui parsing unnecessary as we currently dont need any of the fields
		return true;
	}

	H264DEC_STATUS H264DECGetImageSize(uint8* stream, sint32 streamSize, sint32 offset, uint32be* outputWidth, uint32be* outputHeight)
	{
		if (!stream || streamSize < 4 || offset < 0 || !outputWidth || !outputHeight || offset >= streamSize)
			return H264DEC_STATUS::INVALID_PARAM;
		if ( (offset+4) >= streamSize )
			return H264DEC_STATUS::INVALID_PARAM;
		uint8* cur = stream + offset;
		uint8* end = stream + streamSize;
		while (cur < end-2)
		{
			// check for start code
			if(*cur != 1)
			{
				cur++;
				continue;
			}
			// check if this is a valid NAL header
			if(cur[-2] != 0 || cur[-1] != 0 || cur[0] != 1) // if offset is < 2, this will read out of bounds. The console implementation has this behavior too so we have to replicate this bug
			{
				cur++;
				continue;
			}
			uint8 nalHeader = cur[1];
			if((nalHeader & 0x1F) != 7)
			{
				cur++;
				continue;
			}
			uint8* spsStart = cur + 2;
			uint32 spsLength = (uint32)(end - spsStart);
			H264Dec_SeqParameterSet psp;
			RBSPInputBitstream rbspStream(spsStart, spsLength, false);
			bool r = H264Dec_parseSequencePS(rbspStream, psp);
			if(!r)
			{
				cemuLog_log(LogType::Force, "H264DECGetImageSize: Invalid SPS data");
				cemu_assert_suspicious(); // should not happen
				return H264DEC_STATUS::BAD_STREAM;
			}
			*outputWidth = psp.pic_width_in_luma_samples;
			*outputHeight = psp.pic_height_in_map_units_x16;
			if (!psp.frame_mbs_only_flag)
				*outputHeight *= 2;
			if (!*outputHeight || !*outputWidth)
				return H264DEC_STATUS::BAD_STREAM;
			// BotW 1080p video support
			if (H264_IsBotW() && *outputWidth == 1920 && *outputHeight == 1088)
				*outputHeight = 1080;
			return H264DEC_STATUS::SUCCESS;
		}
		return H264DEC_STATUS::BAD_STREAM;
	}

	uint32 H264DECInitParam(uint32 workMemorySize, void* workMemory)
	{
		H264Context* ctx = (H264Context*)workMemory;
		*ctx = {};
		return 0;
	}

	std::unordered_map<uint32, H264DecoderBackend*> sDecoderSessions;
	std::mutex sDecoderSessionsMutex;
	std::atomic_uint32_t sCurrentSessionHandle{ 1 };

	H264DecoderBackend* CreateAVCDecoder();

// OE349o35: h264 decode activity diagnostics
#include <atomic>
namespace o35 {
	std::atomic<uint32> g_setBitCalls{0};
	std::atomic<uint32> g_frameOutCalls{0};
	std::atomic<uint32> g_decCalls{0};
	static uint32 s_setBitLogged = 0;
	static uint32 s_frameOutLogged = 0;
	static uint32 s_decLogged = 0;
	void LogSetBit(uint32 len, double ts) {
		g_setBitCalls.fetch_add(1);
		uint32 total = g_setBitCalls.load();
		if (total <= 8 || total - s_setBitLogged >= 300) {
			s_setBitLogged = total;
			cemuLog_log(LogType::Force, "H264o35: setBitstream len={} ts={:.3f} total={}", len, ts, total);
		}
	}
	void LogFrameOut(uint32 w, uint32 h, uint32 ptr) {
		g_frameOutCalls.fetch_add(1);
		uint32 total = g_frameOutCalls.load();
		if (total <= 8 || total - s_frameOutLogged >= 150) {
			s_frameOutLogged = total;
			cemuLog_log(LogType::Force, "H264o35: frameOut {}x{} ptr={:08x} total={}", w, h, ptr, total);
		}
	}
	void LogDec(uint32 status) {
		g_decCalls.fetch_add(1);
		uint32 total = g_decCalls.load();
		if (total <= 8 || total - s_decLogged >= 300) {
			s_decLogged = total;
			cemuLog_log(LogType::Force, "H264o35: decodeCall status=0x{:08x} total={}", status, total);
		}
	}
}


	// OE349o56: helper for the MediaCodec backend — extract coded dimensions,
	// visible (post-crop) dimensions and raw frame-cropping offsets from an SPS
	bool ParseSPSDimensions(uint8* data, uint32 length, uint32& widthOut, uint32& heightOut,
		uint32& visibleWidthOut, uint32& visibleHeightOut,
		uint32& cropTopOut, uint32& cropBottomOut, uint32& cropLeftOut, uint32& cropRightOut)
	{
		H264Dec_SeqParameterSet psp;
		RBSPInputBitstream rbspStream(data, length, false);
		if (!H264Dec_parseSequencePS(rbspStream, psp))
			return false;
		widthOut = psp.pic_width_in_luma_samples;
		heightOut = psp.pic_height_in_map_units_x16;
		if (!psp.frame_mbs_only_flag)
			heightOut *= 2;
		cropTopOut = psp.crop_top_offset;
		cropBottomOut = psp.crop_bottom_offset;
		cropLeftOut = psp.crop_left_offset;
		cropRightOut = psp.crop_right_offset;
		// H.264 7.4.2.1.1: crop offsets are in CropUnitX/CropUnitY samples. The parser
		// accepts only monochrome and 4:2:0 here, so the units are known exactly.
		uint32 cropUnitX;
		uint32 cropUnitY;
		if (psp.chroma_format_idc == 0)
		{
			cropUnitX = 1;
			cropUnitY = 2 - psp.frame_mbs_only_flag;
		}
		else
		{
			cropUnitX = 2;
			cropUnitY = 2 * (2 - psp.frame_mbs_only_flag);
		}
		const uint32 cropWidth = (psp.crop_left_offset + psp.crop_right_offset) * cropUnitX;
		const uint32 cropHeight = (psp.crop_top_offset + psp.crop_bottom_offset) * cropUnitY;
		visibleWidthOut = widthOut > cropWidth ? widthOut - cropWidth : widthOut;
		visibleHeightOut = heightOut > cropHeight ? heightOut - cropHeight : heightOut;
		return widthOut > 0 && heightOut > 0;
	}

	// OE349o56: swap a session's backend (hardware backend falls back to software)
	void ReplaceDecoderSession(uint32 handle, H264DecoderBackend* backend)
	{
		std::unique_lock _lock(sDecoderSessionsMutex);
		auto it = sDecoderSessions.find(handle);
		if (it != sDecoderSessions.end())
			it->second = backend;
	}

	static H264DecoderBackend* _CreateDecoderSession(uint32& handleOut)
	{
		std::unique_lock _lock(sDecoderSessionsMutex);
		handleOut = sCurrentSessionHandle.fetch_add(1);
		H264DecoderBackend* session = CreateAVCDecoder();
		session->SetSessionHandle(handleOut);
		sDecoderSessions.try_emplace(handleOut, session);
		return session;
	}

	static H264DecoderBackend* _AcquireDecoderSession(uint32 handle)
	{
		std::unique_lock _lock(sDecoderSessionsMutex);
		auto it = sDecoderSessions.find(handle);
		if (it == sDecoderSessions.end())
			return nullptr;
		H264DecoderBackend* session = it->second;
		if (sDecoderSessions.size() >= 5)
		{
			cemuLog_log(LogType::Force, "H264: Warning - more than 5 active sessions");
			cemu_assert_suspicious();
		}
		return session;
	}

	static void _ReleaseDecoderSession(H264DecoderBackend* session)
	{
		std::unique_lock _lock(sDecoderSessionsMutex);

	}

	static void _DestroyDecoderSession(uint32 handle)
	{
		std::unique_lock _lock(sDecoderSessionsMutex);
		auto it = sDecoderSessions.find(handle);
		if (it == sDecoderSessions.end())
			return;
		H264DecoderBackend* session = it->second;
		delete session;
		sDecoderSessions.erase(it);
	}

	uint32 H264DECOpen(void* workMemory)
	{
		cemuLog_log(LogType::Force, "H264DECOpen(): creating decoder session");
		H264Context* ctx = (H264Context*)workMemory;
		uint32 sessionHandle;
		_CreateDecoderSession(sessionHandle);
		ctx->sessionHandle = sessionHandle;
		cemuLog_log(LogType::Force, "H264DECOpen(): session {} created", sessionHandle);
		return 0;
	}

	void H264DoFrameOutputCallback(H264Context* ctx, H264DecoderBackend::DecodeResult& decodeResult);

	static bool UseLegacyH264Resume()
	{
#if defined(__ANDROID__)
		char propVal[PROP_VALUE_MAX]{};
		return __system_property_get("debug.andwellu.h264resume", propVal) > 0 && atoi(propVal) != 0;
#else
		return false;
#endif
	}

	static void H264DrainOutput(H264Context* ctx, H264DecoderBackend* session, bool bypassPacing)
	{
		H264DecoderBackend::DecodeResult decodeResult;
		while (session->GetFrameOutputIfReady(decodeResult, bypassPacing))
		{
			H264DoFrameOutputCallback(ctx, decodeResult);
			if (ctx->decoderState.numFramesInFlight > 0)
				ctx->decoderState.numFramesInFlight--;
		}
	}

	uint32 H264DECClose(void* workMemory)
	{
		cemuLog_log(LogType::Force, "H264DECClose()");
#if defined(__ANDROID__)
		NotifyMovieSessionEnded();
#endif
		if (workMemory)
		{
			H264Context* ctx = (H264Context*)workMemory;
			H264DecoderBackend* session = _AcquireDecoderSession(ctx->sessionHandle);
			if (session && ctx->decoderState.endPreservedDecoder)
			{
				// 真正关闭时才释放 DPB，并回调 End 时仍在等待重排的片尾帧。
				coreinit::OSEvent* flushEvt = &session->GetFlushEvent();
				coreinit::OSResetEvent(flushEvt);
				session->QueueFlush();
				coreinit::OSWaitEvent(flushEvt);
				H264DrainOutput(ctx, session, true);
				if (ctx->decoderState.numFramesInFlight != 0)
					cemuLog_log(LogType::Force, "H264DECClose(): {} frames still in flight after final flush", (uint32)ctx->decoderState.numFramesInFlight);
				ctx->decoderState.endPreservedDecoder = false;
			}
			if (session)
				_ReleaseDecoderSession(session);
			_DestroyDecoderSession(ctx->sessionHandle);
		}
		return 0;
	}

	uint32 H264DECBegin(void* workMemory)
	{
		H264Context* ctx = (H264Context*)workMemory;
		H264DecoderBackend* session = _AcquireDecoderSession(ctx->sessionHandle);
		if (!session)
		{
			cemuLog_log(LogType::Force, "H264DECBegin(): Invalid session");
			return 0;
		}
		if (ctx->decoderState.isFirstBegin)
		{
			session->Init(ctx->Param.outputPerFrame == 0);
			ctx->decoderState.isFirstBegin = false;
			cemuLog_log(LogType::Force, "H264DECBegin(): first begin (buffered={})", ctx->Param.outputPerFrame == 0);
		}
		else
		{
			// 只有 DPB 确实保留时才能续解；属性为 1 时恢复旧的等待 IDR 行为。
			ctx->decoderState.isTryingToRecover = UseLegacyH264Resume() || !session->CanResumeWithoutFlush()
				|| (ctx->decoderState.hasEnded && !ctx->decoderState.endPreservedDecoder);
			ctx->decoderState.hasEnded = false;
			ctx->decoderState.endPreservedDecoder = false;
			cemuLog_log(LogType::Force, "H264DECBegin(): resume");
		}
		//ctx->decoderState.numFramesInFlight = 0;
		_ReleaseDecoderSession(session);
		return 0;
	}

	H264DEC_STATUS H264DECEnd(void* workMemory)
	{
		H264Context* ctx = (H264Context*)workMemory;
		H264DecoderBackend* session = _AcquireDecoderSession(ctx->sessionHandle);
		if (!session)
		{
			cemuLog_log(LogType::Force, "H264DECEnd(): Invalid session");
			return H264DEC_STATUS::SUCCESS;
		}
		coreinit::OSEvent* flushEvt = &session->GetFlushEvent();
		coreinit::OSResetEvent(flushEvt);
		const bool preserveDecoder = session->CanResumeWithoutFlush() && !UseLegacyH264Resume();
		if (preserveDecoder)
			session->QueueDrain();
		else
			session->QueueFlush();
		coreinit::OSWaitEvent(flushEvt);
		H264DrainOutput(ctx, session, preserveDecoder);
		ctx->decoderState.hasEnded = true;
		ctx->decoderState.endPreservedDecoder = preserveDecoder;
		cemuLog_log(LogType::Force, "H264DECEnd(): {}, {} frames still in flight", preserveDecoder ? "drained" : "flushed", (uint32)ctx->decoderState.numFramesInFlight);
#if defined(__ANDROID__)
		NotifyMovieSessionEnded();
#endif
		if (!preserveDecoder)
			cemu_assert_debug(ctx->decoderState.numFramesInFlight == 0);
		_ReleaseDecoderSession(session);
		// does not destroy decoder session, keeps it mostly intact so playback can resume after the next H264DECBegin call (potentially at a different location in the stream)
		return H264DEC_STATUS::SUCCESS;
	}

	H264DEC_STATUS H264DECSetParam_FPTR_OUTPUT(H264Context* ctx, void* outputFunc)
	{
		ctx->Param.outputFunc = outputFunc;
		return H264DEC_STATUS::SUCCESS;
	}

	H264DEC_STATUS H264DECSetParam_OUTPUT_PER_FRAME(H264Context* ctx, uint32 outputPerFrame)
	{
		ctx->Param.outputPerFrame = outputPerFrame != 0 ? 1 : 0;
		return H264DEC_STATUS::SUCCESS;
	}

	H264DEC_STATUS H264DECSetParam_USER_MEMORY(H264Context* ctx, MEMPTR<void*>* userMemoryParamPtr)
	{
		ctx->Param.userMemoryParam = *userMemoryParamPtr;
		return H264DEC_STATUS::SUCCESS;
	}

	H264DEC_STATUS H264DECSetParam(H264Context* ctx, uint32 paramId, void* paramValue)
	{
		const uint32 PARAMID_FPTR_OUTPUT = 0x1;
		const uint32 PARAMID_OUTPUT_PER_FRAME = 0x20000002;
		const uint32 PARAMID_USER_MEMORY = 0x70000001;
		const uint32 PARAMID_UKN = 0x20000030;

		if (paramId == PARAMID_FPTR_OUTPUT)
		{
			ctx->Param.outputFunc = paramValue;
		}
		else if (paramId == PARAMID_USER_MEMORY)
		{
			ctx->Param.userMemoryParam = paramValue;
		}
		else if (paramId == PARAMID_OUTPUT_PER_FRAME)
		{
			ctx->Param.outputPerFrame = *(uint8be*)paramValue != 0;
		}
		else if (paramId == PARAMID_UKN)
		{
			// unknown purpose, seen in MK8. paramValue points to a bool
		}
		else
		{
			cemuLog_log(LogType::Force, "h264Export_H264DECSetParam(): Unsupported parameterId 0x{:08x}\n", paramId);
			cemu_assert_unimplemented();
		}
		return H264DEC_STATUS::SUCCESS;
	}

	uint32 H264DECSetBitstream(void* workMemory, void* ptr, uint32 length, double timestamp)
	{
	o35::LogSetBit(length, timestamp);
		H264Context* ctx = (H264Context*)workMemory;
		ctx->BitStream.ptr = ptr;
		ctx->BitStream.length = length;
		ctx->BitStream.timestamp = timestamp;
		return 0;
	}

	struct H264DECFrameOutput
	{
		/* +0x00 */ uint32be result;
		/* +0x04 */ uint32be padding04;
		/* +0x08 */ betype<double> timestamp;
		/* +0x10 */ uint32be frameWidth;
		/* +0x14 */ uint32be frameHeight;
		/* +0x18 */ uint32be bytesPerRow;
		/* +0x1C */ uint32be cropEnable;
		/* +0x20 */ uint32be cropTop;
		/* +0x24 */ uint32be cropBottom;
		/* +0x28 */ uint32be cropLeft;
		/* +0x2C */ uint32be cropRight;

		/* +0x30 */ uint32be ukn30;
		/* +0x34 */ uint32be ukn34;
		/* +0x38 */ uint32be ukn38;
		/* +0x3C */ uint32be ukn3C;
		/* +0x40 */ uint32be ukn40;

		/* +0x44 */ MEMPTR<uint8> imagePtr;

		/* +0x48 */ uint32 vuiEnable;
		/* +0x4C */ MPTR   vuiPtr;
		/* +0x50 */ sint32 unused[10];
	};

	struct H264OutputCBStruct
	{
		uint32be frameCount;
		MEMPTR<MEMPTR<H264DECFrameOutput>> resultArray;
		uint32be userParam;
	};

	static_assert(sizeof(H264OutputCBStruct) == 12);

	void H264DoFrameOutputCallback(H264Context* ctx, H264DecoderBackend::DecodeResult& decodeResult)
	{
	o35::LogFrameOut((uint32)decodeResult.frameWidth, (uint32)decodeResult.frameHeight, (uint32)(uintptr_t)decodeResult.imageOutput);
		// OE349p10: poll the game's movie stream gate flags. userMemoryParam is the
		// user param passed to the frame-output callback, which the MH3G loader
		// loop analysis identified as the stream context (gate flag at +0x30A,
		// decoder result at +0x35C). Correlate with recorded screen stalls.
		{
			uint32 up = ctx->Param.userMemoryParam.GetBEValue();
			if (up >= 0x10000000 && up < 0x7F000000)
			{
				uint8 gateA = *(uint8*)(memory_getPointerFromVirtualOffset(up + 0x30A));
				uint32 resultC = memory_readU32(up + 0x35C);
				uint32 decInst = memory_readU32(up + 0x348);
				FPSTrace_VideoEvent(26, gateA, resultC, decInst & 0xFFFF);
			}
		}
		sint32 outputFrameCount = 1;

		cemu_assert(outputFrameCount < 8);

		StackAllocator<MEMPTR<void>, 8> stack_resultPtrArray;
		StackAllocator<H264DECFrameOutput, 8> stack_decodedFrameResult;

		for (sint32 i = 0; i < outputFrameCount; i++)
			stack_resultPtrArray[i] = &stack_decodedFrameResult + i;

		H264DECFrameOutput* frameOutput = &stack_decodedFrameResult + 0;
		memset(frameOutput, 0x00, sizeof(H264DECFrameOutput));
		frameOutput->imagePtr = (uint8*)decodeResult.imageOutput;
		frameOutput->result = 100;
		frameOutput->timestamp = decodeResult.timestamp;
		frameOutput->frameWidth = decodeResult.frameWidth;
		frameOutput->frameHeight = decodeResult.frameHeight;
		frameOutput->bytesPerRow = decodeResult.bytesPerRow;
		frameOutput->cropEnable = decodeResult.cropEnable;
		frameOutput->cropTop = decodeResult.cropTop;
		frameOutput->cropBottom = decodeResult.cropBottom;
		frameOutput->cropLeft = decodeResult.cropLeft;
		frameOutput->cropRight = decodeResult.cropRight;

		StackAllocator<H264OutputCBStruct> stack_fptrOutputData;
		stack_fptrOutputData->frameCount = outputFrameCount;
		stack_fptrOutputData->resultArray = (MEMPTR<H264DECFrameOutput>*)stack_resultPtrArray.GetPointer();
		stack_fptrOutputData->userParam = ctx->Param.userMemoryParam.GetBEValue();

		// FPTR callback
		if (!ctx->Param.outputFunc.IsNull())
		{
			cemuLog_log(LogType::H264, "H264: Outputting frame via callback. Timestamp: {} Buffer 0x{:08x} UserParam 0x{:08x}", (double)decodeResult.timestamp, (uint32)frameOutput->imagePtr.GetMPTR(), ctx->Param.userMemoryParam.GetMPTR());
			PPCCoreCallback(ctx->Param.outputFunc.GetMPTR(), stack_fptrOutputData.GetMPTR());
		}
	}

	// find the first framedata slice (if there is any) and check if the type is idr
	bool IsIDRSlice(uint8* streamData, sint32 length)
	{
		NALInputBitstream nalStream(streamData, length);
		RBSPInputBitstream rbspStream;
		while (nalStream.getNextRBSP(rbspStream))
		{
			// parse NAL header
			uint8 nalHeaderByte = rbspStream.readU8();
			if ((nalHeaderByte & 0x80) == 0)
			{
				uint8 nal_unit_type = (nalHeaderByte >> 0) & 0x1f;
				if (nal_unit_type == 1) // non-idr
					return false;
				else if (nal_unit_type == 5) // idr
					return true;
			}
			else
			{
				cemu_assert_suspicious();
				return false; // corrupted stream?
			}
		}
		return false;
	}

	uint32 H264DECExecute(void* workMemory, void* imageOutput)
	{
		cemuLog_log(LogType::H264, "H264DECExecute(): [BEGIN]");
		o35::LogDec(0);
		BenchmarkTimer bt;
		bt.Start();
		H264Context* ctx = (H264Context*)workMemory;
		H264DecoderBackend* session = _AcquireDecoderSession(ctx->sessionHandle);
		if (!session)
		{
			cemuLog_log(LogType::Force, "H264DECExecute(): Invalid session");
			return 0;
		}
		// if in recovery mode then return an error until we reach a IDR frame
		if (ctx->decoderState.isTryingToRecover)
		{
			bool isIDR = IsIDRSlice((uint8*)ctx->BitStream.ptr.GetPtr(), ctx->BitStream.length);
			if (isIDR)
			{
				ctx->decoderState.isTryingToRecover = false;
				FPSTrace_VideoEvent(19, 1, 0, ctx->BitStream.length); // IDR ends recovery
			}
			else
			{
				FPSTrace_VideoEvent(19, 0, 0x400, ctx->BitStream.length); // still recovering, dropping frame
				return 0x400; // error (figure out exact error code. Bit 0x80 indicates presence of frame?)
			}
		}
		// feed data to backend
		FPSTrace_VideoEvent(17, ctx->decoderState.numFramesInFlight, ctx->decoderState.isTryingToRecover ? 1 : 0, ctx->BitStream.length);
		// OE349p8: mark movie session active for the GX2 flip probe
		H264::g_movieExecuteUntilMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 3000, std::memory_order_relaxed);
		// OE349p10d: one-shot — resolve the two unresolved HLE trampolines the movie
		// loader calls in its poll loop (0x295DD60: bl 0x2A007F8 / bl 0x2A00B64),
		// plus the names of the HLE table around the gate-setter (idx 0x1AD).
		static bool s_p10dDone = false;
		if (!s_p10dDone)
		{
			s_p10dDone = true;
			for (uint32 stubAddr : {0x3A007F8u, 0x3A00B64u, 0x3A05510u})
			{
				uint32 w = memory_readU32(stubAddr);
				uint32 idx = w & 0x03FFFFFF;
				cemuLog_log(LogType::Force, "OE349p10d: stub {:08x} = {:08x} idx {:x} = {}", stubAddr, w, idx, osLib_getHleName((sint32)idx));
				for (uint32 n = idx >= 4 ? idx - 4 : 0; n <= idx + 4; n++)
					cemuLog_log(LogType::Force, "OE349p10d: hle {:x} = {}", n, osLib_getHleName((sint32)n));
			}
		}
		session->QueueForDecode((uint8*)ctx->BitStream.ptr.GetPtr(), ctx->BitStream.length, ctx->BitStream.timestamp, imageOutput);
		ctx->decoderState.numFramesInFlight++;
		// OE349p21: per-call cadence probe — game-side Execute entry time + guest PTS
		FPSTrace_VideoEvent(30, H264::g_movieFlipCount.load(std::memory_order_relaxed),
			(uint32)(ctx->BitStream.timestamp * 1000.0), 0);
		// H264DECExecute is synchronous and will return a frame after either every call (non-buffered) or after 6 calls (buffered)
		// normally frame decoding happens only during H264DECExecute, but in order to hide the latency of our CPU decoder we will decode asynchronously in buffered mode
		uint32 numFramesToBuffer = (ctx->Param.outputPerFrame == 0) ? 5 : 0;
		if(ctx->decoderState.numFramesInFlight > numFramesToBuffer)
		{
			ctx->decoderState.numFramesInFlight--;
			H264DecoderBackend::DecodeResult decodeResult;
			sint32 waitCount = 0;
			while(true)
			{
				// OE349p12: selectable movie frame pacing, mode via system property
				// debug.andwellu.vpacing (read per pop, cheap):
				//   0 = wall-clock 33ms slots (OE349p6, DEFAULT — known good overall,
				//       residual opening judder from flip-phase rotation)
				//   1 = flip-locked 2:2:2:3 pulldown (OE349p11 — perfect cadence theory,
				//       but real-device A/B showed whole-movie judder, likely because
				//       the rigid quota defeats the game's own catch-up pacing)
				//   2 = no pacing at all (diagnostic)
				//   3 = wall-clock 33ms slots + pop aligned to a fresh flip boundary
				//       (no rigid quota, catch-up preserved; removes mid-flip pops
				//       that land one flip late = opening judder)
				//   4 = absolute-grid release pacing (OE349p23): frames are held in
				//       the backend display queue until an absolute 29.97fps grid;
				//       pops are instant and perfectly regular (see
				//       H264DecInternal.h GetFrameOutputIfReady). Pacing lives
				//       outside the game's serial feed loop entirely.
				// OE349p22: default changed 0 -> 2. Probe evidence (fps_trace tag=30/31,
				// 2026-12-13, MH3G boot CG fish segment): the game's movie feed loop is
				// SERIAL — it feeds the next slice only after the previous frame pops.
				// Mode 0's 33ms wall-clock hold therefore sits inside that loop and
				// stretches the delivery period from 33.4ms to ~34.9ms (CALL rate
				// 28.7/s, pop flip intervals 2,2,2,2,3 with 10% late 3v gaps = judder).
				// OE349p22 VERDICT (user, 2026-12-14): mode 2 was perceptually WORSE
				// than mode 0 — "was juddering only at the start, now the whole movie
				// judders". Probe data was clean (30.0/s, 2v=94%) but pop wallclock
				// inherited MediaCodec output jitter (11-51ms spread; ~1.3 1v skips/s):
				// random jitter reads as whole-movie stutter, while mode 0's regular
				// (if slow) beat only juddered while the opening phase settled.
				// OE349p23: mode 4 releases frames on an absolute grid — 29.97fps
				// exact rate AND zero jitter, without stretching the game loop.
				// OE359: on-demand pop. The game's movie loop is serial and paced by our
			// deliveries, so this runs the video at the stream's own frame rate (30.1/s
			// for MH3G's 30fps movie, 29.99/s with software decoding). Flip-grid release
			// (mode 5) gives a more uniform 2-flip cadence but caps the video at half the
			// display flip rate (29.7/s measured, ~1% slow against the audio clock), so it
			// stays opt-in via debug.andwellu.vpacing.
			int vpacingMode = 2;
#if defined(__ANDROID__)
				{
					char pv[PROP_VALUE_MAX]{};
					if (__system_property_get("debug.andwellu.vpacing", pv) > 0)
						vpacingMode = atoi(pv);
				}
#endif
				// OE349p23: grid release pacing lives in the backend's pop path
				// (H264DecInternal.h GetFrameOutputIfReady) — the game thread
				// never blocks; it polls at a finer rate below.
				// OE350p24: mode 5 = PTS-driven absolute flip-grid release (see
				// H264DecInternal.h GetFrameOutputIfReady). Every decoded frame's
				// guest PTS is mapped onto the flip counter grid
				// (target = start + round(frames * 2001/1000)) and the frame is
				// released exactly when the flip counter reaches its target. This
				// replicates the native video player's presentation algorithm, whose
				// measured signature (SF timestats) is 99.2% 2v / 0.5% 1v vs ~91%
				// 2v for every previous pacing mode.
				session->SetReleasePacing(vpacingMode == 4);
				session->SetFlipGridPacing(vpacingMode == 5);
				if (vpacingMode == 0)
				{
					// OE349p6: wall-clock pacing. The game presents every delivered
					// frame immediately; 33ms slots spread delivery evenly.
					using clock = std::chrono::steady_clock;
					auto& nextT = ctx->decoderState.nextDeliveryTime;
					const auto frameTime = std::chrono::milliseconds(33);
					auto now = clock::now();
					if (nextT.time_since_epoch().count() != 0)
					{
						if (now >= nextT + frameTime)
							nextT = now; // fell behind (pause/stall): restart pacing
						else if (now < nextT)
						{
							while (clock::now() < nextT)
								coreinit::OSSleepTicks(coreinit::EspressoTime::GetTimerClock() / 300); // ~3.3ms
						}
					}
				}
				if(session->GetFrameOutputIfReady(decodeResult))
				{
					// OE349p21: per-pop cadence probe — pop wallclock vs flip grid
					FPSTrace_VideoEvent(31, H264::g_movieFlipCount.load(std::memory_order_relaxed), 0, 0);
					if (vpacingMode == 1)
					{
						// OE349p11: flip-locked pulldown, applied at pop time. Hold the
						// decoded frame until the game has flipped through an exact
						// pulldown quota (2001 flips / 1000 frames = exactly 29.97fps in
						// 60Hz flip units, drift-free), popping right after a fresh flip.
						// Bounded by a 150ms stall fallback if flips stop advancing.
						using clock = std::chrono::steady_clock;
						uint32& lastFlip = ctx->decoderState.lastDeliveryFlipCount;
						uint32& debt = ctx->decoderState.flipPulldownDebt;
						debt += 2001;
						uint32 need = debt / 1000;
						debt %= 1000;
						uint32 target = lastFlip + need;
						const auto deadline = clock::now() + std::chrono::milliseconds(150);
						while (lastFlip != 0 && H264::g_movieFlipCount.load(std::memory_order_relaxed) < target && clock::now() < deadline)
							coreinit::OSSleepTicks(coreinit::EspressoTime::GetTimerClock() / 300); // ~3.3ms
						lastFlip = H264::g_movieFlipCount.load(std::memory_order_relaxed);
					}
					else if (vpacingMode == 3)
					{
						// OE349p13: flip-boundary-aligned pop on top of the wall-clock
						// schedule. No quota/accumulator: if we are behind schedule the
						// frame pops as soon as a flip passes (catch-up intact); only
						// pops that would land mid-flip wait for the next boundary.
						// Bounded by 100ms in case flips stall.
						using clock = std::chrono::steady_clock;
						uint32& lastFlip = ctx->decoderState.lastDeliveryFlipCount;
						uint32 flipsNow = H264::g_movieFlipCount.load(std::memory_order_relaxed);
						if (lastFlip != 0 && flipsNow == lastFlip)
						{
							const auto deadline = clock::now() + std::chrono::milliseconds(100);
							while (H264::g_movieFlipCount.load(std::memory_order_relaxed) == lastFlip && clock::now() < deadline)
								coreinit::OSSleepTicks(coreinit::EspressoTime::GetTimerClock() / 300); // ~3.3ms
						}
						lastFlip = H264::g_movieFlipCount.load(std::memory_order_relaxed);
					}
					// NOTE: the callback must fire for every Execute in non-buffered
					// mode — the game's video player advances on callback count, so
					// skipping it stalls playback. Slices completed without a frame
					// carry a cleared (black) buffer instead of garbage.
					H264DoFrameOutputCallback(ctx, decodeResult);
					// OE349p9b: decoded frame output buffer ptr (low16) for compositor correlation (tag25)
					FPSTrace_VideoEvent(25, (uint32)(((uintptr_t)decodeResult.imageOutput) & 0xFFFF), 0, 0);
					if (vpacingMode == 0)
					{
						// mode 0 bookkeeping: advance the schedule by one slot
						using clock = std::chrono::steady_clock;
						auto& nextT = ctx->decoderState.nextDeliveryTime;
						auto now = clock::now();
						if (nextT.time_since_epoch().count() == 0 || now >= nextT)
							nextT = now + std::chrono::milliseconds(33);
						else
							nextT += std::chrono::milliseconds(33);
					}
					break;
				}
				// OE349o56: bounded wait. A healthy backend answers within milliseconds; if it
				// never does (e.g. the session was replaced by the hardware->software fallback
				// while we were waiting) return an error instead of hanging forever. The game
				// already handles the 0x400 error path (recovery via next IDR frame).
				// OE349p23: mode 4 polls at ~3.3ms so grid-due pops land without
				// quantization jitter (10ms polls would smear pops by up to 10ms
				// back onto the screen); scale the timeout limit accordingly.
				const bool finePoll = (vpacingMode == 4 || vpacingMode == 5) || session->WantsFinePoll();
				if (++waitCount > (finePoll ? 600 : 200))
				{
					cemuLog_log(LogType::Force, "H264DECExecute(): frame output timeout, returning error to guest");
					FPSTrace_VideoEvent(18, waitCount, 0x400, ctx->decoderState.numFramesInFlight);
					return 0x400;
				}
				coreinit::OSSleepTicks(coreinit::EspressoTime::GetTimerClock() / (finePoll ? 300 : 100)); // ~3.3ms / 10ms
				// OE349p17: pump codec outputs while waiting. MediaCodec output readiness
				// fluctuates (0-70ms); draining only in the slice worker left frames
				// unreleased until the next slice, so the pacing metronome frequently
				// popped from an empty backlog (33/40ms cadence wobble -> visible judder)
				session->PumpOutput();
				// OE359: the backend gave up while we were waiting (hardware -> software
				// fallback); return the error the game's recovery path expects instead of
				// timing out on a backend that will never answer
				if (session->IsAbandoned())
				{
					cemuLog_log(LogType::Force, "H264DECExecute(): backend replaced while waiting, returning error to guest");
					FPSTrace_VideoEvent(18, waitCount, 0x401, ctx->decoderState.numFramesInFlight);
					return 0x400;
				}
			}
		}
		_ReleaseDecoderSession(session);
		bt.Stop();
		double callTime = bt.GetElapsedMilliseconds();
		cemuLog_log(LogType::H264, "H264Bench | H264DECExecute took {}ms", callTime);
		return 0x80 | 100;
	}

	H264DEC_STATUS H264DECCheckDecunitLength(void* workMemory, uint8* data, uint32 maxLength, uint32 offset, uint32be* unitLengthOut)
	{
		// todo: our implementation for this currently doesn't parse slice headers and instead assumes that each frame is encoded into a single NAL slice. For all known cases this is sufficient but it doesn't match console behavior for cases where frames are split into multiple NALs
		if (offset >= maxLength || maxLength < 4)
		{
			return H264DEC_STATUS::INVALID_PARAM;
		}

		data += offset;
		maxLength -= offset;

		NALInputBitstream nalStream(data, maxLength);

		if (nalStream.hasError())
		{
			cemu_assert_debug(false);
			return H264DEC_STATUS::BAD_STREAM;
		}

		// search for start code
		sint32 startCodeOffset = 0;
		bool hasStartcode = false;
		while (startCodeOffset < (sint32)(maxLength - 3))
		{
			if (data[startCodeOffset + 0] == 0x00 && data[startCodeOffset + 1] == 0x00 && data[startCodeOffset + 2] == 0x01)
			{
				hasStartcode = true;
				break;
			}
			startCodeOffset++;
		}
		if (hasStartcode == false)
			return H264DEC_STATUS::BAD_STREAM;
		data += startCodeOffset;
		maxLength -= startCodeOffset;

		// parse NAL data
		while (true)
		{
			if (nalStream.isEndOfStream())
				break;
			RBSPInputBitstream rbspStream;
			if (nalStream.getNextRBSP(rbspStream, true) == false)
				break;

			sint32 streamSubOffset = (sint32)(rbspStream.getBasePtr() - data);
			sint32 streamSubLength = rbspStream.getBaseLength();

			// parse NAL header
			uint8 nalHeaderByte = rbspStream.readU8();
			if ((nalHeaderByte & 0x80) != 0)
			{
				// MSB must be zero
				cemu_assert_debug(false);
				continue;
			}
			uint8 nal_ref_idc = (nalHeaderByte >> 5) & 0x3;
			uint8 nal_unit_type = (nalHeaderByte >> 0) & 0x1f;
			if (nal_unit_type == 14 || nal_unit_type == 20 || nal_unit_type == 21)
			{
				cemu_assert_debug(false);
				continue;
			}
			switch (nal_unit_type)
			{
			case 1:
			case 5:
			{
				*unitLengthOut = (sint32)((rbspStream.getBasePtr() + rbspStream.getBaseLength()) - data) + startCodeOffset;
				return H264DEC_STATUS::SUCCESS;
			}
			case 6:
				// SEI
				break;
			case 7:
				// SPS
				break;
			case 8:
				// PPS
				break;
			case 9:
				// access unit delimiter
				break;
			case 10:
				// end of sequence
				break;
			default:
				cemuLog_logDebug(LogType::Force, "Unsupported NAL unit type {}", nal_unit_type);
				cemu_assert_unimplemented();
				// todo
				break;
			}
		}
		return H264DEC_STATUS::BAD_STREAM;
	}

	class : public COSModule
	{
		public:
		std::string_view GetName() override
		{
			return "h264";
		}

		void RPLMapped() override
		{
			sCurrentSessionHandle = 1;
			cafeExportRegister("h264", H264DECCheckMemSegmentation, LogType::H264);
			cafeExportRegister("h264", H264DECMemoryRequirement, LogType::H264);
			cafeExportRegister("h264", H264DECFindDecstartpoint, LogType::H264);
			cafeExportRegister("h264", H264DECFindIdrpoint, LogType::H264);
			cafeExportRegister("h264", H264DECGetImageSize, LogType::H264);

			cafeExportRegister("h264", H264DECInitParam, LogType::H264);
			cafeExportRegister("h264", H264DECOpen, LogType::H264);
			cafeExportRegister("h264", H264DECClose, LogType::H264);
			cafeExportRegister("h264", H264DECBegin, LogType::H264);
			cafeExportRegister("h264", H264DECEnd, LogType::H264);

			cafeExportRegister("h264", H264DECSetParam_FPTR_OUTPUT, LogType::H264);
			cafeExportRegister("h264", H264DECSetParam_OUTPUT_PER_FRAME, LogType::H264);
			cafeExportRegister("h264", H264DECSetParam_USER_MEMORY, LogType::H264);
			cafeExportRegister("h264", H264DECSetParam, LogType::H264);

			cafeExportRegister("h264", H264DECSetBitstream, LogType::H264);
			cafeExportRegister("h264", H264DECExecute, LogType::H264);

			cafeExportRegister("h264", H264DECCheckDecunitLength, LogType::H264);
		};

		void RPLUnmapped() override
		{
			for (auto& session : sDecoderSessions)
				delete session.second;
			sDecoderSessions.clear();
		}
	}s_COSh264Module;

	COSModule* GetModule()
	{
		return &s_COSh264Module;
	}
}
