package dev.andwellu.emulator.nativeinterface

import android.graphics.Rect
import android.media.Image
import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaFormat
import java.nio.ByteBuffer

/**
 * Thin synchronous wrapper around MediaCodec AVC hardware decoding.
 *
 * The emulator's H264 HLE backend feeds one access unit per call and expects the
 * decoded frame to be copied into guest memory (NV12, 256-aligned stride), so
 * MediaCodec's surface output mode is useless here — we run in ByteBuffer mode
 * and let the native backend copy from the Image planes.
 *
 * Methods return simplified codes instead of throwing; failures are reported via
 * negative values so the native backend can fall back to software decoding.
 */
class HardwareVideoDecoder private constructor(private val codec: MediaCodec) {

	companion object {
		const val RESULT_ERROR = -4
		const val RESULT_FORMAT_CHANGED = -3
		const val RESULT_TRY_AGAIN = -2

		/**
		 * Initializes the native JNI bridge (caches class + method IDs).
		 * Must be called at least once from a Java/app thread: threads attached from
		 * native code resolve classes via the system classloader and cannot find app
		 * classes, so the bridge cannot be initialized from the decode thread alone.
		 * Returns false if the native library isn't loaded yet or initialization failed.
		 */
		@JvmStatic
		external fun nativeInitBridge(): Boolean

		fun hasAVCDecoder(): Boolean {
			return try {
				val list = MediaCodecList(MediaCodecList.REGULAR_CODECS)
				list.codecInfos.any { !it.isEncoder && it.supportedTypes.contains(MediaFormat.MIMETYPE_VIDEO_AVC) }
			} catch (_: Exception) {
				false
			}
		}

		/** csd0 must contain SPS+PPS with start codes. Returns null if no hardware decoder is available or configuration fails. */
		@JvmStatic
		fun create(csd0: ByteArray, width: Int, height: Int): HardwareVideoDecoder? {
			return try {
				val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height)
				format.setByteBuffer("csd-0", ByteBuffer.wrap(csd0))
				val codec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
				codec.configure(format, null, null, 0)
				codec.start()
				HardwareVideoDecoder(codec)
			} catch (_: Exception) {
				null
			}
		}
	}

	private val bufferInfo = MediaCodec.BufferInfo()
	private val dummyCrop = Rect()
	var frameIndex = -1
		private set
	var frameWidth = 0
		private set
	var frameHeight = 0
		private set
	var framePts = 0L
		private set
	private var released = false

	/** Queue one access unit (fragmented across input buffers if needed). pts identifies the source slice. */
	fun feed(data: ByteArray, pts: Long): Boolean {
		if (released) return false
		return try {
			var offset = 0
			var retries = 0
			while (offset < data.size) {
				val index = codec.dequeueInputBuffer(10_000)
				if (index < 0) {
					// input backpressured (output buffers not yet recycled); retry with a
					// bounded budget instead of spinning forever and freezing the caller
					if (++retries > 100) return false
					continue
				}
				val buf = codec.getInputBuffer(index) ?: return false
				buf.clear()
				val chunk = minOf(buf.remaining(), data.size - offset)
				buf.put(data, offset, chunk)
				codec.queueInputBuffer(index, 0, chunk, pts, 0)
				offset += chunk
			}
			true
		} catch (_: Exception) {
			false
		}
	}

	/**
	 * Drains one output buffer (non-blocking).
	 * Returns RESULT_TRY_AGAIN / RESULT_FORMAT_CHANGED / RESULT_ERROR or the output buffer index (>= 0).
	 * On success, frameWidth/frameHeight/framePts describe the frame and renderFrame() may be called once.
	 */
	fun dequeue(): Int {
		if (released) return RESULT_ERROR
		return try {
			val index = codec.dequeueOutputBuffer(bufferInfo, 0)
			when {
				index == MediaCodec.INFO_TRY_AGAIN_LATER -> RESULT_TRY_AGAIN
				index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED -> {
					val format = codec.outputFormat
					frameWidth = format.getInteger(MediaFormat.KEY_WIDTH)
					frameHeight = format.getInteger(MediaFormat.KEY_HEIGHT)
					RESULT_FORMAT_CHANGED
				}
				index < 0 -> RESULT_ERROR
				else -> {
					val image = codec.getOutputImage(index)
					if (image == null || image.format != 0x23 /* ImageFormat.YUV_420888 */) {
						image?.close()
						codec.releaseOutputBuffer(index, false)
						RESULT_ERROR
					} else {
						frameIndex = index
						framePts = bufferInfo.presentationTimeUs
						val crop = if (image.cropRect.width() > 0 && image.cropRect.height() > 0) image.cropRect else dummyCrop
						if (crop.width() > 0) {
							frameWidth = crop.width()
							frameHeight = crop.height()
						} else {
							frameWidth = image.width
							frameHeight = image.height
						}
						frameIndex
					}
				}
			}
		} catch (_: Exception) {
			RESULT_ERROR
		}
	}

	/** Copies the frame returned by the last dequeue() into guest memory (NV12) and releases the output buffer. */
	fun renderFrame(dst: ByteBuffer, dstStride: Int, width: Int, height: Int): Boolean {
		if (released || frameIndex < 0) return false
		return try {
			val image = codec.getOutputImage(frameIndex) ?: return false
			val planes = image.planes
			val y = planes[0]
			val u = planes[1]
			val v = planes[2]
			val ok = copyYuv(
				y.buffer.slice(), y.rowStride, y.pixelStride,
				u.buffer.slice(), u.rowStride, u.pixelStride,
				v.buffer.slice(), v.rowStride, v.pixelStride,
				dst, dstStride, width, height
			)
			codec.releaseOutputBuffer(frameIndex, false)
			frameIndex = -1
			ok
		} catch (_: Exception) {
			false
		}
	}

	/** Releases the output buffer returned by the last dequeue() without copying it (for frames the native side cannot use). */
	fun dropFrame(): Boolean {
		if (released || frameIndex < 0) return false
		return try {
			codec.releaseOutputBuffer(frameIndex, false)
			frameIndex = -1
			true
		} catch (_: Exception) {
			false
		}
	}

	fun flush(): Boolean {
		if (released) return false
		return try {
			codec.flush()
			frameIndex = -1
			true
		} catch (_: Exception) {
			false
		}
	}

	fun release() {
		if (released) return
		released = true
		try {
			codec.stop()
		} catch (_: Exception) {
		}
		try {
			codec.release()
		} catch (_: Exception) {
		}
	}

	/** Copies a YUV_420888 frame into an NV12 buffer with the given stride. Returns false on unsupported layouts. */
	private external fun copyYuv(
		yBuf: ByteBuffer, yRowStride: Int, yPixelStride: Int,
		uBuf: ByteBuffer, uRowStride: Int, uPixelStride: Int,
		vBuf: ByteBuffer, vRowStride: Int, vPixelStride: Int,
		dst: ByteBuffer, dstStride: Int, width: Int, height: Int
	): Boolean
}
