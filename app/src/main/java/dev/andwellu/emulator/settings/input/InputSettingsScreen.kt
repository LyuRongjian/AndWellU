package dev.andwellu.emulator.settings.input

import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.lifecycle.compose.dropUnlessResumed
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.Button
import dev.andwellu.emulator.common.ui.components.ScreenContent
import dev.andwellu.emulator.common.ui.localization.controllerTypeToString
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeInput

@Composable
fun InputSettingsScreen(
    navigateBack: () -> Unit,
    goToInputOverlaySettings: () -> Unit,
    goToControllerSettings: (controllerIndex: Int) -> Unit,
    goToHostInputSettings: () -> Unit,
    goToHotkeySettings: () -> Unit,
) {
    val controllers = remember {
        (0..<NativeInput.MAX_CONTROLLERS).map { it to NativeInput.getControllerType(it) }
    }
    ScreenContent(
        appBarText = tr("Input settings"),
        navigateBack = navigateBack,
    ) {
        Button(
            label = tr("Input overlay settings"),
            iconRes = R.drawable.ic_touch_app,
            onClick = dropUnlessResumed { goToInputOverlaySettings() },
        )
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
        controllers.forEach { (controllerIndex, controllerEmulatedType) ->
            Button(
                label = tr("Controller {0}", controllerIndex + 1),
                iconRes = R.drawable.ic_controller,
                description = tr(
                    "Emulated controller: {0}",
                    controllerTypeToString(controllerEmulatedType),
                ),
                onClick = dropUnlessResumed { goToControllerSettings(controllerIndex) },
            )
        }
    }
}

