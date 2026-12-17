package dev.andwellu.emulator.common.input

import android.view.KeyEvent
import android.view.MotionEvent
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.merge

object GamepadInputSource {
    data class MotionSnapshot(
        val source: Int,
        val deviceDescriptor: String?,
        val deviceName: String?,
        val deviceIsVirtual: Boolean,
        val axisValues: Map<Int, Float>,
    ) {
        fun getAxisValue(axis: Int): Float = axisValues[axis] ?: 0f
    }

    private val _motionEvents = MutableSharedFlow<InputEvent.Motion>(extraBufferCapacity = 64)
    val motionEvent = _motionEvents.asSharedFlow()
    val hasMotionSubscribers: Boolean
        get() = _motionEvents.subscriptionCount.value > 0

    private val _keyEvents = MutableSharedFlow<InputEvent.Key>(extraBufferCapacity = 64)
    val keyEvents = _keyEvents.asSharedFlow()
    val hasKeySubscribers: Boolean
        get() = _keyEvents.subscriptionCount.value > 0

    val events = merge(_motionEvents, _keyEvents)

    sealed class InputEvent {
        data class Motion(val snapshot: MotionSnapshot) : InputEvent()
        data class Key(val keyEvent: KeyEvent) : InputEvent()
    }

    fun emitMotion(event: MotionEvent) {
        val device = event.device
        val axisValues = buildMap {
            device?.motionRanges?.forEach { range ->
                val value = event.getAxisValue(range.axis)
                if (value != 0f) put(range.axis, value)
            }
        }
        val snapshot = MotionSnapshot(
            source = event.source,
            deviceDescriptor = device?.descriptor,
            deviceName = device?.name,
            deviceIsVirtual = device?.isVirtual ?: true,
            axisValues = axisValues,
        )
        _motionEvents.tryEmit(InputEvent.Motion(snapshot))
    }

    fun emitKey(event: KeyEvent) {
        _keyEvents.tryEmit(InputEvent.Key(event))
    }
}
