package dev.andwellu.emulator.settings.inputoverlay

import androidx.datastore.core.DataStore
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import dev.andwellu.emulator.common.settings.AppSettings
import dev.andwellu.emulator.common.settings.AppSettingsStore
import dev.andwellu.emulator.common.settings.InputOverlaySettings
import dev.andwellu.emulator.common.settings.OverlayInputConfig
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.settings.input.enabledControllerSlots
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch

class InputOverlaySettingsViewModel(
    val dataStore: DataStore<AppSettings> = AppSettingsStore.dataStore
) : ViewModel() {
    val overlaySettings = dataStore.data.map { it.inputOverlaySettings }
        .stateIn(
            viewModelScope,
            SharingStarted.WhileSubscribed(5000),
            InputOverlaySettings(),
        )

    private fun updateOverlay(transform: (InputOverlaySettings) -> InputOverlaySettings) {
        viewModelScope.launch {
            dataStore.updateData {
                it.copy(
                    inputOverlaySettings = transform(it.inputOverlaySettings)
                )
            }
        }
    }

    fun setVibrateOnTouch(enabled: Boolean) = updateOverlay {
        it.copy(isVibrateOnTouchEnabled = enabled)
    }

    fun setOverlayEnabled(enabled: Boolean) = updateOverlay {
        it.copy(isOverlayEnabled = enabled)
    }

    fun setControllerIndex(index: Int) {
        // There is exactly one on-screen virtual controller: it may only be rebound
        // to an enabled emulated controller slot, never copied or created per slot.
        if (index !in 0 until NativeInput.MAX_CONTROLLERS ||
            NativeInput.isControllerDisabled(index)
        ) {
            return
        }
        updateOverlay {
            if (it.controllerIndex == index) it else it.copy(controllerIndex = index)
        }
    }

    fun ensureControllerIndexValid(preferredIndex: Int) {
        val slots = enabledControllerSlots()
        if (slots.any { it.index == preferredIndex }) {
            return
        }
        val fallback = slots.firstOrNull()?.index ?: return
        updateOverlay {
            if (it.controllerIndex == fallback) it else it.copy(controllerIndex = fallback)
        }
    }

    fun setAlpha(alpha: Int) = updateOverlay {
        it.copy(alpha = alpha)
    }

    fun setInputVisibility(input: OverlayInputConfig, visible: Boolean) = updateOverlay {
        it.copy(
            inputVisibilityMap = it.inputVisibilityMap.toMutableMap().apply {
                this[input] = visible
            }
        )
    }
}