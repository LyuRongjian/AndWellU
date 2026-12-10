package dev.andwellu.emulator.settings.input.hotkeys

import androidx.datastore.core.DataStore
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import dev.andwellu.emulator.common.settings.AppSettings
import dev.andwellu.emulator.common.settings.AppSettingsStore
import dev.andwellu.emulator.common.settings.HotkeyAction
import dev.andwellu.emulator.common.settings.HotkeyCombo
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch

class HotkeyViewModel(
    private val dataStore: DataStore<AppSettings> = AppSettingsStore.dataStore
) : ViewModel() {
    val hotkeys = dataStore.data.map { it.hotkeySettings }.stateIn(
        viewModelScope,
        SharingStarted.WhileSubscribed(5000),
        emptyMap(),
    )

    fun setHotkeyMapping(action: HotkeyAction, combo: HotkeyCombo) = viewModelScope.launch {
        dataStore.updateData {
            it.copy(hotkeySettings = it.hotkeySettings.toMutableMap().apply { set(action, combo) })
        }
    }

    fun clearHotkeyMapping(action: HotkeyAction) = viewModelScope.launch {
        dataStore.updateData {
            it.copy(hotkeySettings = it.hotkeySettings.toMutableMap().apply { this.remove(action) })
        }
    }
}