package dev.andwellu.emulator.settings.input.controller

import android.view.KeyEvent
import android.view.MotionEvent
import kotlin.math.abs

private const val INPUT_AXIS_THRESHOLD = 0.33f

internal val TRACKED_MOTION_AXES = intArrayOf(
    MotionEvent.AXIS_X,
    MotionEvent.AXIS_Y,
    MotionEvent.AXIS_Z,
    MotionEvent.AXIS_RX,
    MotionEvent.AXIS_RY,
    MotionEvent.AXIS_RZ,
    MotionEvent.AXIS_LTRIGGER,
    MotionEvent.AXIS_RTRIGGER,
    MotionEvent.AXIS_GAS,
    MotionEvent.AXIS_BRAKE,
    MotionEvent.AXIS_HAT_X,
    MotionEvent.AXIS_HAT_Y,
)

internal fun physicalInputNameForKeyCode(keyCode: Int): String? = when (keyCode) {
    KeyEvent.KEYCODE_BUTTON_A -> "Button A"
    KeyEvent.KEYCODE_BUTTON_B -> "Button B"
    KeyEvent.KEYCODE_BUTTON_C -> "Button C"
    KeyEvent.KEYCODE_BUTTON_X -> "Button X"
    KeyEvent.KEYCODE_BUTTON_Y -> "Button Y"
    KeyEvent.KEYCODE_BUTTON_Z -> "Button Z"
    KeyEvent.KEYCODE_BUTTON_L1 -> "Button L1"
    KeyEvent.KEYCODE_BUTTON_R1 -> "Button R1"
    KeyEvent.KEYCODE_BUTTON_L2 -> "Button L2"
    KeyEvent.KEYCODE_BUTTON_R2 -> "Button R2"
    KeyEvent.KEYCODE_BUTTON_THUMBL -> "Button ThumbL"
    KeyEvent.KEYCODE_BUTTON_THUMBR -> "Button ThumbR"
    KeyEvent.KEYCODE_BUTTON_START -> "Button Start"
    KeyEvent.KEYCODE_BUTTON_SELECT -> "Button Select"
    KeyEvent.KEYCODE_BUTTON_MODE -> "Button Mode"
    KeyEvent.KEYCODE_BUTTON_1 -> "Button 1"
    KeyEvent.KEYCODE_BUTTON_2 -> "Button 2"
    KeyEvent.KEYCODE_BUTTON_3 -> "Button 3"
    KeyEvent.KEYCODE_BUTTON_4 -> "Button 4"
    KeyEvent.KEYCODE_BUTTON_5 -> "Button 5"
    KeyEvent.KEYCODE_BUTTON_6 -> "Button 6"
    KeyEvent.KEYCODE_BUTTON_7 -> "Button 7"
    KeyEvent.KEYCODE_BUTTON_8 -> "Button 8"
    KeyEvent.KEYCODE_BUTTON_9 -> "Button 9"
    KeyEvent.KEYCODE_BUTTON_10 -> "Button 10"
    KeyEvent.KEYCODE_BUTTON_11 -> "Button 11"
    KeyEvent.KEYCODE_BUTTON_12 -> "Button 12"
    KeyEvent.KEYCODE_BUTTON_13 -> "Button 13"
    KeyEvent.KEYCODE_BUTTON_14 -> "Button 14"
    KeyEvent.KEYCODE_BUTTON_15 -> "Button 15"
    KeyEvent.KEYCODE_BUTTON_16 -> "Button 16"
    // Native ControllerBase::get_button_name() falls back to "Button {keyCode}" for
    // Android DPAD key codes (19-22), so match that name for preview highlighting.
    KeyEvent.KEYCODE_DPAD_UP -> "Button 19"
    KeyEvent.KEYCODE_DPAD_DOWN -> "Button 20"
    KeyEvent.KEYCODE_DPAD_LEFT -> "Button 21"
    KeyEvent.KEYCODE_DPAD_RIGHT -> "Button 22"
    else -> null
}

internal fun activeInputNamesForAxes(axisValues: Map<Int, Float>): Set<String> {
    val names = mutableSetOf<String>()

    fun addBipolar(axis: Int, positiveName: String, negativeName: String) {
        val value = axisValues[axis] ?: return
        if (abs(value) <= INPUT_AXIS_THRESHOLD) return
        names += if (value > 0f) positiveName else negativeName
    }

    addBipolar(MotionEvent.AXIS_X, "X-Axis+", "X-Axis-")
    addBipolar(MotionEvent.AXIS_Y, "Y-Axis+", "Y-Axis-")
    addBipolar(MotionEvent.AXIS_RX, "X-Rotation+", "X-Rotation-")
    addBipolar(MotionEvent.AXIS_Z, "X-Rotation+", "X-Rotation-")
    addBipolar(MotionEvent.AXIS_RY, "Y-Rotation+", "Y-Rotation-")
    addBipolar(MotionEvent.AXIS_RZ, "Y-Rotation+", "Y-Rotation-")
    addBipolar(MotionEvent.AXIS_HAT_X, "DPAD-Right", "DPAD-Left")
    addBipolar(MotionEvent.AXIS_HAT_Y, "DPAD-Down", "DPAD-Up")

    val leftTrigger = maxOf(
        axisValues[MotionEvent.AXIS_LTRIGGER] ?: 0f,
        axisValues[MotionEvent.AXIS_BRAKE] ?: 0f,
    )
    if (leftTrigger > INPUT_AXIS_THRESHOLD) names += "X-Trigger+"
    val rightTrigger = maxOf(
        axisValues[MotionEvent.AXIS_RTRIGGER] ?: 0f,
        axisValues[MotionEvent.AXIS_GAS] ?: 0f,
    )
    if (rightTrigger > INPUT_AXIS_THRESHOLD) names += "Y-Trigger+"

    return names
}

internal fun leftStickVector(axisValues: Map<Int, Float>): StickVector = StickVector(
    x = (axisValues[MotionEvent.AXIS_X] ?: 0f).coerceIn(-1f, 1f),
    y = (axisValues[MotionEvent.AXIS_Y] ?: 0f).coerceIn(-1f, 1f),
)

internal fun rightStickVector(axisValues: Map<Int, Float>): StickVector {
    val rx = axisValues[MotionEvent.AXIS_RX] ?: 0f
    val z = axisValues[MotionEvent.AXIS_Z] ?: 0f
    val ry = axisValues[MotionEvent.AXIS_RY] ?: 0f
    val rz = axisValues[MotionEvent.AXIS_RZ] ?: 0f
    return StickVector(
        x = (if (abs(rx) >= abs(z)) rx else z).coerceIn(-1f, 1f),
        y = (if (abs(ry) >= abs(rz)) ry else rz).coerceIn(-1f, 1f),
    )
}