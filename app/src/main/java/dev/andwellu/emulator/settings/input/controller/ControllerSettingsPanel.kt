package dev.andwellu.emulator.settings.input.controller

import android.content.Context
import android.hardware.input.InputManager
import android.os.VibrationEffect
import android.view.InputDevice
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.sizeIn
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.PrimaryTabRow
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Tab
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.util.fastRoundToInt
import androidx.compose.ui.window.Dialog
import androidx.lifecycle.viewmodel.MutableCreationExtras
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.android.inputdevice.tryUseVibrator
import dev.andwellu.emulator.common.input.InputDeviceListener
import dev.andwellu.emulator.common.ui.components.Header
import dev.andwellu.emulator.common.ui.components.SingleSelection
import dev.andwellu.emulator.common.ui.components.Slider
import dev.andwellu.emulator.common.ui.components.Toggle
import dev.andwellu.emulator.common.ui.extensions.showMessage
import dev.andwellu.emulator.common.ui.localization.controllerTypeToString
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.nativeinterface.NativeInput.EmulatedControllerType
import dev.andwellu.emulator.settings.input.controller.emulatedcontroller.ClassicControllerInputs
import dev.andwellu.emulator.settings.input.controller.emulatedcontroller.ProControllerInputs
import dev.andwellu.emulator.settings.input.controller.emulatedcontroller.VPADInputs
import dev.andwellu.emulator.settings.input.controller.emulatedcontroller.WiimoteControllerInputs

@Composable
fun ControllerSettingsOverlay(
    onDismiss: () -> Unit,
    viewModel: ControllersViewModel = viewModel(
        key = "in_game_controller_settings",
        factory = ControllersViewModel.Factory,
        extras = MutableCreationExtras().apply {
            set(ControllersViewModel.CONTROLLER_INDEX_KEY, 0)
        },
    ),
) {
    BackHandler(onBack = onDismiss)

    Surface(
        modifier = Modifier.fillMaxSize(),
        color = MaterialTheme.colorScheme.surface,
    ) {
        // OE361: the app is locked to landscape, so the two-pane layout is the only one
        ControllerSettingsTabletScreen(
            navigateBack = onDismiss,
            viewModel = viewModel,
            navigationIconRes = R.drawable.ic_close,
        )
    }
}

@Composable
internal fun ControllerCalibrationTab(
    controllers: List<InputController>,
    controllerType: Int,
    activeController: ActiveController?,
    onSelectController: (InputController?) -> Unit,
    onSetControllerSettings: (InputController, NativeInput.ControllerSettings) -> Unit,
    onRefresh: () -> Unit,
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(12.dp),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = tr("Calibration"),
                fontSize = 20.sp,
                fontWeight = FontWeight.Bold,
                modifier = Modifier.weight(1f),
            )
            OutlinedButton(onClick = onRefresh) {
                Icon(
                    painter = painterResource(R.drawable.ic_refresh),
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(modifier = Modifier.width(4.dp))
                Text(tr("Refresh"))
            }
        }

        if (controllers.isEmpty()) {
            Spacer(Modifier.height(16.dp))
            Text(
                text = tr("No controllers connected"),
                fontSize = 18.sp,
                fontWeight = FontWeight.Medium,
            )
            Text(
                text = tr("Connect a controller via Bluetooth or USB, then tap Refresh."),
                fontSize = 14.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            return@Column
        }

        SingleSelection(
            label = tr("Controller"),
            iconRes = R.drawable.ic_controller,
            choice = activeController?.controller,
            choices = controllers,
            choiceToString = { it?.name ?: "" },
            onChoiceChanged = { onSelectController(it) },
        )

        val active = activeController ?: return@Column
        val controller = active.controller
        val settings = active.settings

        fun updateSettings(newSettings: NativeInput.ControllerSettings) {
            onSetControllerSettings(controller, newSettings)
        }

        Text(
            text = tr("Tap a controller above, then tune its deadzone and range so that sticks and triggers center correctly."),
            fontSize = 13.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
        )

        AxisGroup(
            label = tr("Left stick"),
            values = settings.axis,
            onValuesChanged = { updateSettings(settings.copy(axis = it)) },
        )
        AxisGroup(
            label = tr("Right stick"),
            values = settings.rotation,
            onValuesChanged = { updateSettings(settings.copy(rotation = it)) },
        )
        AxisGroup(
            label = tr("Triggers"),
            values = settings.trigger,
            onValuesChanged = { updateSettings(settings.copy(trigger = it)) },
        )

        TextButton(
            onClick = {
                updateSettings(NativeInput.ControllerSettings())
            },
            modifier = Modifier.padding(horizontal = 8.dp),
        ) {
            Icon(
                painter = painterResource(R.drawable.ic_restart_alt),
                contentDescription = null,
                modifier = Modifier.size(18.dp),
            )
            Spacer(modifier = Modifier.width(4.dp))
            Text(tr("Restore default calibration"))
        }

        Header(tr("Other"))
        Toggle(
            label = tr("Use motion"),
            iconRes = R.drawable.ic_screen_rotation,
            checked = settings.motion &&
                controllerType == EmulatedControllerType.VPAD &&
                controller.hasMotion,
            onCheckedChanged = { updateSettings(settings.copy(motion = it)) },
            enabled = controllerType == EmulatedControllerType.VPAD && controller.hasMotion,
            description = when {
                controllerType != EmulatedControllerType.VPAD -> tr("Requires Wii U GamePad")
                !controller.hasMotion -> tr("Controller has no motion sensors")
                else -> null
            },
        )

        Slider(
            label = tr("Rumble"),
            iconRes = R.drawable.ic_vibration,
            enabled = controller.hasRumble,
            value = (settings.rumble * 100f).fastRoundToInt(),
            valueFrom = 0,
            steps = 19,
            valueTo = 100,
            labelFormatter = { "$it%" },
            onValueChange = {
                val rumble = it / 100f
                updateSettings(settings.copy(rumble = rumble))

                val amplitude = (255 * rumble).toInt()
                InputDevice.getDevice(controller.id)?.tryUseVibrator {
                    cancel()
                    if (amplitude in 1..255) {
                        vibrate(VibrationEffect.createOneShot(500L, amplitude))
                    }
                }
            },
        )
    }
}
