package dev.andwellu.emulator.settings

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.lifecycle.viewmodel.MutableCreationExtras
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.LocalHideScreenBackButton
import dev.andwellu.emulator.common.ui.components.TabletSidebarEntry
import dev.andwellu.emulator.common.ui.components.TabletTwoPaneLayout
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.settings.account.AccountSettingsScreen
import dev.andwellu.emulator.settings.audio.AudioSettingsScreen
import dev.andwellu.emulator.settings.customdrivers.CustomDriversScreen
import dev.andwellu.emulator.settings.emulatedusbdevices.EmulatedUSBDevicesSettingsScreen
import dev.andwellu.emulator.settings.gamespath.GamePathsScreen
import dev.andwellu.emulator.settings.general.GeneralSettingsScreen
import dev.andwellu.emulator.settings.graphics.GraphicsSettingsScreen
import dev.andwellu.emulator.settings.input.InputSettingsScreen
import dev.andwellu.emulator.settings.input.controller.ControllerInputSettingsScreen
import dev.andwellu.emulator.settings.input.controller.ControllersViewModel
import dev.andwellu.emulator.settings.input.device.DeviceInputSettingsScreen
import dev.andwellu.emulator.settings.input.hotkeys.HotkeySettingsScreen
import dev.andwellu.emulator.settings.inputoverlay.InputOverlaySettingsScreen
import dev.andwellu.emulator.settings.overlay.OverlaySettingsScreen

private const val DETAIL_GAME_PATHS = "game_paths"
private const val DETAIL_CUSTOM_DRIVERS = "custom_drivers"
private const val DETAIL_INPUT_OVERLAY = "input_overlay"
private const val DETAIL_DEVICE_INPUT = "device_input"
private const val DETAIL_HOTKEYS = "hotkeys"
private const val DETAIL_CONTROLLER_PREFIX = "controller:"

private enum class SettingsCategory(val titleKey: String, val iconRes: Int) {
    General("General settings", R.drawable.ic_tune),
    Input("Input settings", R.drawable.ic_controller),
    Graphics("Graphics settings", R.drawable.ic_palette),
    Audio("Audio settings", R.drawable.ic_volume_up),
    Overlay("Overlay settings", R.drawable.ic_layers),
    Usb("Emulated USB Devices", R.drawable.ic_usb),
    Account("Account settings", R.drawable.ic_account_circle),
}

@Composable
fun SettingsTabletScreen(
    navigateBack: () -> Unit,
    goToControllerSettingsScreen: () -> Unit,
) {
    var selectedCategory by rememberSaveable { mutableStateOf(SettingsCategory.General) }
    var detail by rememberSaveable { mutableStateOf("") }

    BackHandler(enabled = detail.isNotEmpty()) {
        detail = ""
    }

    TabletTwoPaneLayout(
        title = tr("Settings"),
        onBack = navigateBack,
        entries = SettingsCategory.entries.map {
            TabletSidebarEntry(iconRes = it.iconRes, label = tr(it.titleKey))
        },
        selectedIndex = selectedCategory.ordinal,
        onSelect = { index ->
            val category = SettingsCategory.entries[index]
            if (category != selectedCategory) {
                selectedCategory = category
                detail = ""
            }
        },
        modifier = Modifier.fillMaxSize(),
    ) {
        SettingsDetailPane(
            category = selectedCategory,
            detail = detail,
            onDetailChange = { detail = it },
            goToControllerSettingsScreen = goToControllerSettingsScreen,
        )
    }
}

@Composable
private fun SettingsDetailPane(
    category: SettingsCategory,
    detail: String,
    onDetailChange: (String) -> Unit,
    goToControllerSettingsScreen: () -> Unit,
) {
    val navigateBackToCategory = { onDetailChange("") }

    if (detail.isEmpty()) {
        CompositionLocalProvider(LocalHideScreenBackButton provides true) {
            when (category) {
                SettingsCategory.General -> GeneralSettingsScreen(
                    navigateBack = {},
                    goToGamePathsSettings = { onDetailChange(DETAIL_GAME_PATHS) },
                )

                SettingsCategory.Input -> InputSettingsScreen(
                    navigateBack = {},
                    goToInputOverlaySettings = { onDetailChange(DETAIL_INPUT_OVERLAY) },
                    goToControllerSettings = { index ->
                        onDetailChange("$DETAIL_CONTROLLER_PREFIX$index")
                    },
                    goToExternalControllerSettings = goToControllerSettingsScreen,
                    goToHostInputSettings = { onDetailChange(DETAIL_DEVICE_INPUT) },
                    goToHotkeySettings = { onDetailChange(DETAIL_HOTKEYS) },
                )

                SettingsCategory.Graphics -> GraphicsSettingsScreen(
                    navigateBack = {},
                    goToCustomDriversSettings = { onDetailChange(DETAIL_CUSTOM_DRIVERS) },
                )

                SettingsCategory.Audio -> AudioSettingsScreen(navigateBack = {})
                SettingsCategory.Overlay -> OverlaySettingsScreen(navigateBack = {})
                SettingsCategory.Usb -> EmulatedUSBDevicesSettingsScreen(navigateBack = {})
                SettingsCategory.Account -> AccountSettingsScreen(navigateBack = {})
            }
        }
        return
    }

    when {
        detail == DETAIL_GAME_PATHS -> GamePathsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_CUSTOM_DRIVERS -> CustomDriversScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_INPUT_OVERLAY -> InputOverlaySettingsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_DEVICE_INPUT -> DeviceInputSettingsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail == DETAIL_HOTKEYS -> HotkeySettingsScreen(
            navigateBack = navigateBackToCategory,
        )

        detail.startsWith(DETAIL_CONTROLLER_PREFIX) -> {
            val controllerIndex = detail.removePrefix(DETAIL_CONTROLLER_PREFIX).toIntOrNull()
            if (controllerIndex != null) {
                val extras = remember(controllerIndex) {
                    MutableCreationExtras().apply {
                        set(ControllersViewModel.CONTROLLER_INDEX_KEY, controllerIndex)
                    }
                }
                ControllerInputSettingsScreen(
                    navigateBack = navigateBackToCategory,
                    controllerIndex = controllerIndex,
                    viewModel = viewModel(
                        key = "tablet_controller_settings_$controllerIndex",
                        factory = ControllersViewModel.Factory,
                        extras = extras,
                    ),
                )
            }
        }

        else -> Unit
    }
}