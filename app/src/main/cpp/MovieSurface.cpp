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
			cached = 1;
			if (__system_property_get("debug.andwellu.moviedirect", propVal) > 0)
			{
				cached = (std::atoi(propVal) != 0) ? 1 : 0;
			}
			else
			{
				// Android 10/11 (Odin) renders the main canvas through a TextureView and
				// has no movie overlay surface (a second SurfaceView/TextureView breaks
				// composition). Let the MediaCodec backend write decoded frames to guest
				// memory instead of direct Surface output.
				char sdkVal[8]{};
				if (__system_property_get("ro.build.version.sdk", sdkVal) > 0 &&
					std::atoi(sdkVal) <= 30)
					cached = 0;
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