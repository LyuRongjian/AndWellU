package dev.andwellu.emulator.nativeinterface

import android.view.Surface

object NativeEmulation {
    @JvmStatic
    external fun initializeEmulation()

    @JvmStatic
    external fun setDPI(dpi: Float)


    @JvmStatic
    external fun setSurface(surface: Surface?, isMainCanvas: Boolean)

    @JvmStatic
    external fun initializeSurface(isMainCanvas: Boolean)

    @JvmStatic
    external fun clearPadSurface()

    @JvmStatic
    external fun setPadPresentationVisible(visible: Boolean)

    @JvmStatic
    external fun isPadContentActive(): Boolean

    // OE352: overlay Surface for direct movie output. The decoder renders video
    // straight into it so the compositor presents it, bypassing guest memory.
    @JvmStatic
    external fun setMovieSurface(surface: Surface?)

    // true while frames are actually being presented through the movie Surface
    @JvmStatic
    external fun isMovieDirectActive(): Boolean

    @JvmStatic
    external fun requestPadContentProbe()

    @JvmStatic
    external fun setSurfaceSize(width: Int, height: Int, isMainCanvas: Boolean)

    @JvmStatic
    external fun initializeRenderer()

    object PrepareTitleResult {
        const val SUCCESSFUL: Int = 0
        const val ERROR_GAME_BASE_FILES_NOT_FOUND: Int = 1
        const val ERROR_NO_DISC_KEY: Int = 2
        const val ERROR_NO_TITLE_TIK: Int = 3
        const val ERROR_UNKNOWN: Int = 4
    }

    @JvmStatic
    external fun prepareTitle(launchPath: String?): Int

    @JvmStatic
    external fun launchTitle()

    @JvmStatic
    external fun pauseTitle()

    @JvmStatic
    external fun resumeTitle()

    @JvmStatic
    external fun initializeSystems()

    @JvmStatic
    external fun setReplaceTVWithPadView(swapped: Boolean)

    @JvmStatic
    external fun supportsLoadingCustomDriver(): Boolean

    @JvmStatic
    external fun startDisplayVsyncDriver(): Boolean

    @JvmStatic
    external fun notifyDisplayVsync()
}
