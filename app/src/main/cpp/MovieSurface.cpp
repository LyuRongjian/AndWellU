#include "MovieSurface.h"

#include <android/native_window_jni.h>
#include <sys/system_properties.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>

namespace MovieDirect
{
	namespace
	{
		std::mutex s_surfaceMutex;
		ANativeWindow* s_surface = nullptr;
		// OE358: see MovieDirect::GetSurfaceGeneration
		std::atomic<uint64_t> s_surfaceGeneration{0};

		// Set on every rendered frame; IsActive() decays so the overlay hides itself
		// on its own when the movie stops, without needing a teardown hook in the
		// movie player (which has several exit paths, including title shutdown).
		std::atomic<int64_t> s_lastFrameMs{0};
		std::atomic<int> s_armedSessions{0};
		constexpr int64_t ACTIVE_DECAY_MS = 400;

		int64_t NowMs()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
		}
	}

	bool Enabled()
	{
		static int cached = -1;
		if (cached < 0)
		{
			char propVal[92]{};
			// OE359: direct Surface output is opt-in (debug.andwellu.moviedirect=1).
			// Measured against guest-memory delivery on the Mi 10S: the codec releases
			// frames in bursts (release intervals 1v..6v), the game's own movie texture
			// never receives a picture (so the end of a movie jumps from the overlay to
			// a stale scene), game-side fades and UI are hidden under the overlay, and
			// on Android 10/11 (Odin) a second SurfaceView breaks the main TextureView.
			cached = 0;
			if (__system_property_get("debug.andwellu.moviedirect", propVal) > 0)
			{
				cached = (std::atoi(propVal) != 0) ? 1 : 0;
			}
		}
		return cached != 0;
	}

	void SetSurface(JNIEnv* env, jobject surface)
	{
		ANativeWindow* window = nullptr;
		if (surface != nullptr)
			window = ANativeWindow_fromSurface(env, surface);
		std::lock_guard _l(s_surfaceMutex);
		if (s_surface != nullptr)
			ANativeWindow_release(s_surface);
		s_surface = window;
		// OE358: every replacement invalidates whatever codec session was bound to the
		// previous window, including the nullptr that arrives from surfaceDestroyed
		s_surfaceGeneration.fetch_add(1);
	}

	uint64_t GetSurfaceGeneration()
	{
		return s_surfaceGeneration.load();
	}

	ANativeWindow* PeekSurfaceIdentity()
	{
		std::lock_guard _l(s_surfaceMutex);
		return s_surface;
	}

	void ClearSurface()
	{
		std::lock_guard _l(s_surfaceMutex);
		if (s_surface != nullptr)
		{
			ANativeWindow_release(s_surface);
			s_surface = nullptr;
		}
	}

	ANativeWindow* AcquireSurface()
	{
		std::lock_guard _l(s_surfaceMutex);
		if (s_surface == nullptr)
			return nullptr;
		ANativeWindow_acquire(s_surface);
		return s_surface;
	}

	void NotifyFrameRendered()
	{
		s_lastFrameMs.store(NowMs());
	}

	void NotifySessionArmed()
	{
		s_armedSessions.fetch_add(1);
		// treat arming as activity so there is no dead zone between "session started"
		// and "first frame arrived"
		s_lastFrameMs.store(NowMs());
	}

	void NotifySessionDisarmed()
	{
		if (s_armedSessions.fetch_sub(1) <= 1)
			s_armedSessions.store(0);
	}

	void NotifySessionEnded()
	{
		s_armedSessions.store(0);
		s_lastFrameMs.store(0);
	}

	bool IsSessionArmed()
	{
		return s_armedSessions.load() > 0;
	}

	bool IsActive()
	{
		if (s_armedSessions.load() > 0)
			return true;
		const int64_t last = s_lastFrameMs.load();
		if (last == 0)
			return false;
		return (NowMs() - last) < ACTIVE_DECAY_MS;
	}
}

extern "C" [[maybe_unused]] JNIEXPORT void JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeEmulation_setMovieSurface(JNIEnv* env, [[maybe_unused]] jclass clazz, jobject surface)
{
	MovieDirect::SetSurface(env, surface);
}

extern "C" [[maybe_unused]] JNIEXPORT jboolean JNICALL
Java_dev_andwellu_emulator_nativeinterface_NativeEmulation_isMovieDirectActive([[maybe_unused]] JNIEnv* env, [[maybe_unused]] jclass clazz)
{
	return MovieDirect::IsActive() ? JNI_TRUE : JNI_FALSE;
}