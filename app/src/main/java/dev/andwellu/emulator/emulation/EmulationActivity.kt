package dev.andwellu.emulator.emulation

import android.content.Context
import android.os.Bundle
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.WindowManager
import androidx.activity.compose.setContent
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import dev.andwellu.emulator.BuildConfig
import dev.andwellu.emulator.common.android.inputevent.isFromPhysicalController
import dev.andwellu.emulator.common.input.GamepadInputSource
import dev.andwellu.emulator.common.settings.AppSettingsStore
import dev.andwellu.emulator.common.ui.components.ActivityContent
import dev.andwellu.emulator.common.ui.localization.TranslatableContent
import dev.andwellu.emulator.emulation.input.ControllerCallbacks
import dev.andwellu.emulator.emulation.input.ControllerMotionHandler
import dev.andwellu.emulator.emulation.input.DeviceControllerCallbacks
import dev.andwellu.emulator.emulation.input.DeviceMotionHandler
import dev.andwellu.emulator.emulation.input.HotkeyManager
import dev.andwellu.emulator.emulation.input.InputHandler
import dev.andwellu.emulator.emulation.input.NativeInputDeviceListener
import dev.andwellu.emulator.nativeinterface.NativeEmulation
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.launch
import kotlin.system.exitProcess

private class InputDelegateManager(context: Context) {
    private val nativeInputDeviceListener = NativeInputDeviceListener(context)
    private val controllerCallbacks = ControllerCallbacks(context)
    private val controllerMotionHandler = ControllerMotionHandler(context)
    private val deviceControllerCallbacks = DeviceControllerCallbacks(context)
    private val deviceMotionHandler = DeviceMotionHandler(context)

    fun setDeviceMotionEnabled(isListening: Boolean) =
        deviceMotionHandler.setIsListening(isListening)

    fun registerAll() {
        nativeInputDeviceListener.register()
        controllerCallbacks.register()
        controllerMotionHandler.register()
        deviceControllerCallbacks.register()
    }

    fun unregisterAll() {
        nativeInputDeviceListener.unregister()
        controllerCallbacks.unregister()
        controllerMotionHandler.unregister()
        deviceControllerCallbacks.unregister()
    }

    fun onResume(rotation: Int) {
        registerAll()
        deviceMotionHandler.setDeviceRotation(rotation)
        deviceMotionHandler.resumeListening()
    }

    fun onPause() {
        unregisterAll()
        deviceMotionHandler.pauseListening()
    }
}

class EmulationActivity : AppCompatActivity() {
    private lateinit var inputManager: InputDelegateManager
    private var processInputEvents = true

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        GamepadInputSource.emitMotion(event)

        if (GamepadInputSource.hasMotionSubscribers) {
            return true
        }

        if (processInputEvents && InputHandler.onMotionEvent(event)) {
            return true
        }

        return super.dispatchGenericMotionEvent(event)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        GamepadInputSource.emitKey(event)

        if (GamepadInputSource.hasKeySubscribers) {
            return true
        }

        HotkeyManager.onKeyEvent(event)

        if (processInputEvents && InputHandler.onKeyEvent(event)) {
            return true
        }

        if (event.keyCode == KeyEvent.KEYCODE_BUTTON_MODE && event.isFromPhysicalController()) {
            return true
        }

        return super.dispatchKeyEvent(event)
    }

    private fun getGamePath(): String {
        val extras = intent.extras
        val data = intent.data
        var launchPath: String? = null

        if (extras != null) {
            launchPath = extras.getString(EXTRA_LAUNCH_PATH)
        }

        if (launchPath == null && data != null) {
            launchPath = data.toString()
        }

        if (launchPath == null) {
            throw RuntimeException("launchPath is null")
        }

        return launchPath
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        inputManager = InputDelegateManager(this)

        setupHotkeys()

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        setFullscreen()

        if (android.os.Build.VERSION.SDK_INT <= 30) {
            // Some firmware (AYN Odin) clears HIDE_NAVIGATION/FULLSCREEN when a system bar
            // is swiped in. Re-apply immersive mode once the transient bar hides again.
            window.decorView.setOnSystemUiVisibilityChangeListener { visibility ->
                if ((visibility and android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION) == 0) {
                    window.decorView.postDelayed({
                        if (hasWindowFocus()) setFullscreen()
                    }, 800L)
                }
            }
        }

        val gamePath = getGamePath()
        val gameTitleId = intent.extras?.getString(EXTRA_GAME_TITLE_ID)

        setContent {
            TranslatableContent {
                ActivityContent {
                    EmulationScreen(
                        gamePath = gamePath,
                        gameTitleId = gameTitleId,
                        setMotionSensorEnabled = inputManager::setDeviceMotionEnabled,
                        onQuit = ::onQuit,
                        setInputListeningEnabled = { processInputEvents = it },
                    )
                }
            }
        }
    }

    override fun onPause() {
        super.onPause()

        inputManager.onPause()
    }

    private fun setupHotkeys() {
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                AppSettingsStore.dataStore.data.map { it.hotkeySettings }
                    .distinctUntilChanged()
                    .collect { HotkeyManager.setHotkeyMappings(it) }
            }
        }
    }

    private fun setFullscreen() {
        // Let the window extend under the display cutout (the curved edges of the Mi 10S
        // letterboxed the window and left a black strip beside the picture). Layouts keep the
        // surfaces inside the cutout-safe area themselves via WindowInsets.displayCutout.
        if (android.os.Build.VERSION.SDK_INT >= 28) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode =
                    android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        // OE349odin2e: on Android 10/11 the new-insets fullscreen path
        // prevents SurfaceView punch-out surface creation on some firmware
        // (AYN Odin: holder.surface.isValid stays false forever). The legacy
        // immersive path is proven working on those devices (PPSSPP).
        if (android.os.Build.VERSION.SDK_INT <= 30) {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility =
                android.view.View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                    android.view.View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                    android.view.View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    android.view.View.SYSTEM_UI_FLAG_FULLSCREEN or
                    android.view.View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
        } else {
            WindowCompat.setDecorFitsSystemWindows(window, false)
            val controller = WindowInsetsControllerCompat(window, window.decorView)
            controller.systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            controller.hide(WindowInsetsCompat.Type.systemBars())
        }
    }

    private fun onQuit() {
        finish()
        exitProcess(0)
    }

    // OE350p26: display-locked guest vsync. When the native side reports the
    // driver active (prop debug.andwellu.vsyncdriver=1), a dedicated looper
    // thread drives Choreographer frame callbacks (exactly one per real
    // display refresh) into the guest vsync, removing the 0.12Hz beat between
    // the wall-clock pacer and a 60.000Hz panel.
    private var vsyncHandlerThread: android.os.HandlerThread? = null

    private fun startDisplayVsyncDriver() {
        if (vsyncHandlerThread != null) return
        if (!NativeEmulation.startDisplayVsyncDriver()) return
        val thread = android.os.HandlerThread("AndWellUVsync")
        thread.start()
        val handler = android.os.Handler(thread.looper)
        handler.post {
            val choreographer = android.view.Choreographer.getInstance()
            val callback = object : android.view.Choreographer.FrameCallback {
                override fun doFrame(frameTimeNanos: Long) {
                    NativeEmulation.notifyDisplayVsync()
                    choreographer.postFrameCallback(this)
                }
            }
            choreographer.postFrameCallback(callback)
        }
        vsyncHandlerThread = thread
    }

    override fun onResume() {
        super.onResume()

        inputManager.onResume(display.rotation)

        startDisplayVsyncDriver()

        if (android.os.Build.VERSION.SDK_INT <= 30) {
            window.decorView.post { setFullscreen() }
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) setFullscreen()
    }

    override fun onDestroy() {
        vsyncHandlerThread?.quitSafely()
        vsyncHandlerThread = null
        super.onDestroy()
    }

    companion object {
        const val EXTRA_LAUNCH_PATH: String = BuildConfig.APPLICATION_ID + ".LaunchPath"
        const val EXTRA_GAME_TITLE_ID: String = BuildConfig.APPLICATION_ID + ".GameTitleId"
    }
}
