package dev.andwellu.emulator.settings.inputoverlay

import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.settings.OverlayInputConfig
import dev.andwellu.emulator.common.ui.components.Header
import dev.andwellu.emulator.common.ui.components.ScreenContent
import dev.andwellu.emulator.common.ui.components.SingleSelection
import dev.andwellu.emulator.common.ui.components.Slider
import dev.andwellu.emulator.common.ui.components.Toggle
import dev.andwellu.emulator.common.ui.localization.controllerTypeToString
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.settings.input.enabledControllerSlots

@Composable
fun InputOverlaySettingsScreen(
    viewModel: InputOverlaySettingsViewModel = viewModel(),
    navigateBack: () -> Unit,
) {
    val overlaySettings by viewModel.overlaySettings.collectAsState()
    val enabledSlots = remember { enabledControllerSlots() }

    LaunchedEffect(overlaySettings.controllerIndex, enabledSlots) {
        viewModel.ensureControllerIndexValid(overlaySettings.controllerIndex)
    }

    val boundIndex = enabledSlots
        .firstOrNull { it.index == overlaySettings.controllerIndex }
        ?.index
        ?: enabledSlots.firstOrNull()?.index

    @Composable
    fun VisibleInputToggle(inputName: String, input: OverlayInputConfig, iconRes: Int = R.drawable.ic_controller) {
        Toggle(
            label = inputName,
            checked = overlaySettings.inputVisibilityMap[input] ?: true,
            onCheckedChanged = { viewModel.setInputVisibility(input, it) },
            iconRes = iconRes,
        )
    }

    ScreenContent(
        appBarText = tr("Virtual controller"),
        navigateBack = navigateBack
    ) {
        Toggle(
            label = tr("Enable virtual controller"),
            iconRes = R.drawable.ic_touch_app,
            description = tr("Only one virtual controller can exist on screen"),
            checked = overlaySettings.isOverlayEnabled,
            onCheckedChanged = { viewModel.setOverlayEnabled(it) }
        )

        if (boundIndex != null) {
            SingleSelection(
                label = tr("Bind to"),
                iconRes = R.drawable.ic_controller,
                choice = boundIndex,
                choices = enabledSlots.map { it.index },
                choiceToString = {
                    tr(
                        "Player {0} ({1})",
                        it + 1,
                        controllerTypeToString(NativeInput.getControllerType(it)),
                    )
                },
                onChoiceChanged = { viewModel.setControllerIndex(it) },
            )
        } else {
            Text(
                text = tr("No enabled controllers"),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(horizontal = 16.dp, vertical = 8.dp),
            )
        }

        Toggle(
            label = tr("Vibrate"),
            iconRes = R.drawable.ic_vibration,
            description = tr("Enable vibrate on touch"),
            checked = overlaySettings.isVibrateOnTouchEnabled,
            onCheckedChanged = { viewModel.setVibrateOnTouch(it) }
        )

        Slider(
            label = tr("Inputs opacity"),
            iconRes = R.drawable.ic_opacity,
            value = overlaySettings.alpha,
            valueFrom = 0,
            steps = 16,
            valueTo = 255,
            onValueChange = { viewModel.setAlpha(it) },
            labelFormatter = { it.toString() },
        )

        Header(tr("Visible Inputs"))

        VisibleInputToggle("A", OverlayInputConfig.BUTTON_A)
        VisibleInputToggle("B", OverlayInputConfig.BUTTON_B)
        VisibleInputToggle("X", OverlayInputConfig.BUTTON_X)
        VisibleInputToggle("Y", OverlayInputConfig.BUTTON_Y)
        VisibleInputToggle("1", OverlayInputConfig.BUTTON_ONE)
        VisibleInputToggle("2", OverlayInputConfig.BUTTON_TWO)
        VisibleInputToggle("C", OverlayInputConfig.BUTTON_C)
        VisibleInputToggle("Z", OverlayInputConfig.BUTTON_Z)
        VisibleInputToggle(tr("Home"), OverlayInputConfig.BUTTON_HOME)
        VisibleInputToggle("L", OverlayInputConfig.BUTTON_L)
        VisibleInputToggle("R", OverlayInputConfig.BUTTON_R)
        VisibleInputToggle(tr("Left stick click"), OverlayInputConfig.BUTTON_L_STICK_CLICK)
        VisibleInputToggle(tr("Right stick click"), OverlayInputConfig.BUTTON_R_STICK_CLICK)
        VisibleInputToggle(tr("Plus"), OverlayInputConfig.BUTTON_PLUS)
        VisibleInputToggle(tr("Minus"), OverlayInputConfig.BUTTON_MINUS)
        VisibleInputToggle("ZL", OverlayInputConfig.BUTTON_ZL)
        VisibleInputToggle("ZR", OverlayInputConfig.BUTTON_ZR)
        VisibleInputToggle(tr("Blow mic"), OverlayInputConfig.BUTTON_BLOW_MIC)

        VisibleInputToggle(tr("Left joystick"), OverlayInputConfig.JOYSTICK_LEFT, R.drawable.ic_joystick)
        VisibleInputToggle(tr("Right joystick"), OverlayInputConfig.JOYSTICK_RIGHT, R.drawable.ic_joystick)

        VisibleInputToggle(tr("D-pad"), OverlayInputConfig.DPAD, R.drawable.ic_open_with)
    }
}