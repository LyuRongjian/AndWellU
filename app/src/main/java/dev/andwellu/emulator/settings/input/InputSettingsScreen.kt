package dev.andwellu.emulator.settings.input

import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.lifecycle.compose.dropUnlessResumed
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.android.inputdevice.listGameControllers
import dev.andwellu.emulator.common.ui.components.Button
import dev.andwellu.emulator.common.ui.components.Header
import dev.andwellu.emulator.common.ui.components.ScreenContent
import dev.andwellu.emulator.common.ui.localization.controllerTypeToString
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.settings.inputoverlay.InputOverlaySettingsViewModel

@Composable
fun InputSettingsScreen(
    navigateBack: () -> Unit,
    goToInputOverlaySettings: () -> Unit,
    goToControllerSettings: (controllerIndex: Int) -> Unit,
    goToExternalControllerSettings: () -> Unit,
    goToHostInputSettings: () -> Unit,
    goToHotkeySettings: () -> Unit,
) {
    val overlayViewModel: InputOverlaySettingsViewModel = viewModel()
    val overlaySettings by overlayViewModel.overlaySettings.collectAsState()

    // Re-read when the input page is entered again: controller types and connected
    // gamepads can change while a detail page is open.
    val slots = remember { enabledControllerSlots() }
    val disabledSlot = remember {
        (0 until NativeInput.MAX_CONTROLLERS).firstOrNull { index ->
            NativeInput.isControllerDisabled(index)
        }
    }
    val externalControllerCount = remember { listGameControllers().size }

    val boundSlot = slots.firstOrNull { it.index == overlaySettings.controllerIndex } ?: slots.firstOrNull()
    val boundLabel = boundSlot
        ?.let { tr("Player {0} ({1})", it.index + 1, controllerTypeToString(it.type)) }
        ?: tr("No enabled controllers")
    val virtualControllerState = if (overlaySettings.isOverlayEnabled) {
        tr("Enabled")
    } else {
        tr("Disabled")
    }

    ScreenContent(
        appBarText = tr("Input settings"),
        navigateBack = navigateBack,
    ) {
        Header(tr("Input sources"))

        Button(
            label = tr("Virtual controller"),
            description = "$virtualControllerState · $boundLabel · ${tr("Only one on screen")}",
            iconRes = R.drawable.ic_touch_app,
            onClick = dropUnlessResumed { goToInputOverlaySettings() },
        )
        Button(
            label = tr("External controllers"),
            description = if (externalControllerCount > 0) {
                tr("Connected: {0}", externalControllerCount) +
                    " · " + tr("Configure mapping and calibration")
            } else {
                tr("No external controller detected")
            },
            iconRes = R.drawable.ic_controller,
            onClick = dropUnlessResumed { goToExternalControllerSettings() },
        )

        Header(tr("Controllers"))
        slots.forEach { slot ->
            val description = buildString {
                append(controllerTypeToString(slot.type))
                if (overlaySettings.controllerIndex == slot.index) {
                    append(" · ")
                    append(tr("Virtual controller"))
                }
            }
            Button(
                label = tr("Player {0}", slot.index + 1),
                iconRes = R.drawable.ic_controller,
                description = description,
                onClick = dropUnlessResumed { goToControllerSettings(slot.index) },
            )
        }
        if (disabledSlot != null) {
            Button(
                label = tr("Add controller"),
                iconRes = R.drawable.ic_add,
                description = tr("Enable another player controller"),
                onClick = dropUnlessResumed { goToControllerSettings(disabledSlot) },
            )
        }

        Header(tr("Other"))
        Button(
            label = tr("Device settings"),
            iconRes = R.drawable.ic_smartphone,
            onClick = dropUnlessResumed { goToHostInputSettings() },
        )
        Button(
            label = tr("Hotkey settings"),
            iconRes = R.drawable.ic_keyboard,
            onClick = dropUnlessResumed { goToHotkeySettings() },
        )
    }
}