package dev.andwellu.emulator.common.android.inputevent

import android.view.InputDevice
import android.view.InputEvent
import dev.andwellu.emulator.common.input.GamepadInputSource

fun InputEvent.isFromPhysicalController(): Boolean {
    if (deviceId < 0 || device == null || device.isVirtual) {
        return false
    }

    return source and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD
            || source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK
            || source and InputDevice.SOURCE_DPAD == InputDevice.SOURCE_DPAD
}

fun GamepadInputSource.MotionSnapshot.isFromPhysicalController(): Boolean {
    if (deviceIsVirtual || deviceDescriptor == null) {
        return false
    }

    return source and InputDevice.SOURCE_GAMEPAD == InputDevice.SOURCE_GAMEPAD
            || source and InputDevice.SOURCE_JOYSTICK == InputDevice.SOURCE_JOYSTICK
            || source and InputDevice.SOURCE_DPAD == InputDevice.SOURCE_DPAD
}
