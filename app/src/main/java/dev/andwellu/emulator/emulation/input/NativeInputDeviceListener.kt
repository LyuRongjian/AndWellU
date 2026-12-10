package dev.andwellu.emulator.emulation.input

import android.content.Context
import android.hardware.input.InputManager
import dev.andwellu.emulator.common.android.inputdevice.listGameControllers
import dev.andwellu.emulator.common.android.inputdevice.toControllerInfo
import dev.andwellu.emulator.common.input.InputDeviceListener
import dev.andwellu.emulator.nativeinterface.NativeInput

class NativeInputDeviceListener(private val context: Context) {
    private val inputManager
        get() = context.getSystemService(Context.INPUT_SERVICE) as InputManager?

    private fun refreshControllers() {
        val gameControllerInfos = listGameControllers()
            .map { it.toControllerInfo() }
            .toTypedArray()

        NativeInput.setControllers(gameControllerInfos)
    }

    private val listener = object : InputDeviceListener {
        override fun onInputDeviceChanged() = refreshControllers()
    }

    fun register() {
        inputManager?.registerInputDeviceListener(listener, null)
        refreshControllers()
    }

    fun unregister() {
        inputManager?.unregisterInputDeviceListener(listener)
    }
}