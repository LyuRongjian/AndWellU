#pragma once

#include <jni.h>
#include <android/native_window.h>
#include <cstdint>

// OE352: movie direct-output channel.
//
// The emulator's normal presentation path for video is long: the decoder writes
// NV12 into guest memory, the game copies that into a GX2 texture, the texture is
// uploaded, drawn into the scan buffer and finally flipped. Every stage adds a
// frame of latency and its own phase jitter, and none of it is observable in the
// per-second counters that kept reading "30 fps" while the picture stuttered.
//
// The Android system player plays the very same file smoothly because it goes
// decoder -> Surface -> compositor and nothing else. This module holds that
// second path: the UI creates an overlay SurfaceView, hands its Surface here, and
// the MediaCodec backend is configured to render straight into it. The overlay is
// composited on top of the emulator's own surface, so the video is presented by
// SurfaceFlinger at a time we schedule, independently of the flip loop.
namespace MovieDirect
{
	// debug.andwellu.moviedirect (default 0, OE359). 1 routes full-screen movies to the
	// overlay Surface; the default keeps frames going through guest memory exactly as
	// the software decoder does.
	bool Enabled();

	// Called from the UI thread with the overlay Surface, or with nullptr when the
	// overlay goes away. Keeps its own ANativeWindow reference.
	void SetSurface(JNIEnv* env, jobject surface);
	void ClearSurface();

	// OE358: bumped every time the overlay Surface is replaced or lost. A MediaCodec
	// session is bound to the window it was configured with, so after the UI destroys
	// its SurfaceView (app backgrounded) the codec keeps rendering into a dead window:
	// nothing reaches the screen (green == the compositor got an untouched buffer) and
	// no output ever comes back, which hangs the guest waiting for frames. The decode
	// backend compares this against the value it saw when it built the codec and tears
	// the session down for a clean rebuild on the new Surface.
	uint64_t GetSurfaceGeneration();

	// OE358: the raw window the overlay currently holds, for identity comparison only.
	// Never hand this to AMediaCodec -- use AcquireSurface() (which returns a reference)
	// for anything that wants to keep it.
	ANativeWindow* PeekSurfaceIdentity();

	// Returns a new reference that the caller must release with
	// ANativeWindow_release, or nullptr when no overlay Surface is available.
	ANativeWindow* AcquireSurface();

	// Called by the decode backend for every frame it presents through the
	// surface. Drives IsActive() so the UI knows when to reveal the overlay.
	void NotifyFrameRendered();

	// Marks the start/end of a movie that is decoding into the surface. The overlay
	// has to be on screen *before* the first frame is rendered: frames drawn into a
	// one-pixel surface are simply lost, and the picture then jumps forward when the
	// overlay finally expands (the single hitch at the start of a cutscene).
	void NotifySessionArmed();
	void NotifySessionDisarmed();
	// OE359: the movie stopped (H264DECEnd/Close). Drops the armed state so the overlay
	// leaves with the picture instead of staying up until the codec is destroyed.
	void NotifySessionEnded();
	bool IsSessionArmed();
	bool IsActive();
}