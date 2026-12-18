package dev.andwellu.emulator.settings.input

import dev.andwellu.emulator.nativeinterface.NativeInput

data class ControllerSlot(
    val index: Int,
    val type: Int,
)

/**
 * Controllers that are actually enabled for the emulated console. Slots that are
 * disabled (or have no emulated controller yet) are storage capacity only and must
 * not be exposed as normal players in the settings UI.
 */
fun enabledControllerSlots(): List<ControllerSlot> =
    (0 until NativeInput.MAX_CONTROLLERS).mapNotNull { index ->
        val type = NativeInput.getControllerType(index)
        if (type == NativeInput.EmulatedControllerType.DISABLED) {
            null
        } else {
            ControllerSlot(index, type)
        }
    }

fun firstEnabledControllerIndex(preferred: Int? = null): Int {
    val slots = enabledControllerSlots()
    if (preferred != null && slots.any { it.index == preferred }) {
        return preferred
    }
    return slots.firstOrNull()?.index ?: 0
}