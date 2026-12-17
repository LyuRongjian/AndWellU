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

private val ControllerSlotChoices = (0..<NativeInput.MAX_CONTROLLERS).toList()

private val EmulatedControllerChoices = listOf(
    EmulatedControllerType.DISABLED,
    EmulatedControllerType.VPAD,
    EmulatedControllerType.PRO,
    EmulatedControllerType.CLASSIC,
    EmulatedControllerType.WIIMOTE,
)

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
        BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
            if (maxWidth >= 720.dp && maxWidth > maxHeight) {
                ControllerSettingsTabletScreen(
                    navigateBack = onDismiss,
                    viewModel = viewModel,
                    navigationIconRes = R.drawable.ic_close,
                )
            } else {
                Column(modifier = Modifier.fillMaxSize()) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        IconButton(onClick = onDismiss) {
                            Icon(
                                painter = painterResource(R.drawable.ic_close),
                                contentDescription = null,
                            )
                        }
                        Text(
                            text = tr("Controller settings"),
                            fontSize = 18.sp,
                        )
                    }
                    ControllerSettingsPanel(
                        viewModel = viewModel,
                        modifier = Modifier
                            .weight(1f)
                            .fillMaxWidth(),
                    )
                }
            }
        }
    }
}

@Composable
fun ControllerSettingsPanel(
    viewModel: ControllersViewModel,
    modifier: Modifier = Modifier,
) {
    var selectedTab by rememberSaveable { mutableIntStateOf(0) }
    val tabTitles = listOf(
        tr("Connected controllers"),
        tr("Controller mapping"),
        tr("Calibration"),
    )
    val tabIcons = listOf(
        R.drawable.ic_controller,
        R.drawable.ic_tune,
        R.drawable.ic_track_changes,
    )

    Column(modifier = modifier.fillMaxSize()) {
        PrimaryTabRow(selectedTabIndex = selectedTab) {
            tabTitles.forEachIndexed { index, title ->
                Tab(
                    selected = selectedTab == index,
                    onClick = { selectedTab = index },
                    icon = {
                        Icon(
                            painter = painterResource(tabIcons[index]),
                            contentDescription = null,
                            modifier = Modifier.size(20.dp),
                        )
                    },
                    text = { Text(text = title) },
                )
            }
        }
        ControllerSettingsTabContent(
            viewModel = viewModel,
            selectedTab = selectedTab,
            modifier = Modifier
                .weight(1f)
                .fillMaxWidth(),
        )
    }
}

@Composable
fun ControllerSettingsTabContent(
    viewModel: ControllersViewModel,
    selectedTab: Int,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val controllers by viewModel.controllers.collectAsState()
    val controllerType by viewModel.controllerType.collectAsState()
    val controls by viewModel.controls.collectAsState()
    val activeController by viewModel.activeController.collectAsState()
    val buttonToBind by viewModel.buttonToBind.collectAsState()

    val snackbarHostState = remember { SnackbarHostState() }
    val coroutineScope = rememberCoroutineScope()

    var showMapAllInputsDialog by rememberSaveable { mutableStateOf(false) }
    var configuringController by remember { mutableStateOf<InputController?>(null) }

    DisposableEffect(Unit) {
        val inputManager = context.getSystemService(Context.INPUT_SERVICE) as? InputManager
        val listener = object : InputDeviceListener {
            override fun onInputDeviceChanged() {
                viewModel.refreshAvailableControllers()
            }
        }
        inputManager?.registerInputDeviceListener(listener, null)
        viewModel.refreshAvailableControllers()
        onDispose {
            inputManager?.unregisterInputDeviceListener(listener)
            viewModel.save()
        }
    }

    fun refreshControllers(onControllersAvailable: () -> Unit) {
        if (viewModel.refreshAvailableControllers()) {
            onControllersAvailable()
        } else {
            snackbarHostState.showMessage(coroutineScope, tr("No controllers available"))
        }
    }

    fun onInputClick(buttonName: String, buttonId: Int) {
        viewModel.setButtonToBind(ButtonInfo(buttonName, buttonId))
    }

    fun onInputLongClick(buttonId: Int) {
        viewModel.clearButtonMapping(buttonId)
    }

    Box(modifier = modifier.fillMaxSize()) {
        Column(modifier = Modifier.fillMaxSize()) {
            when (selectedTab) {
                0 -> ConnectedControllersTab(
                    controllers = controllers,
                    activeController = activeController,
                    onSelect = viewModel::setActiveController,
                    onConfigure = { configuringController = it },
                    onRefresh = {
                        viewModel.refreshAvailableControllers()
                    },
                )

                1 -> ControllerMappingTab(
                    controllers = controllers,
                    controllerIndex = viewModel.controllerIndex,
                    controllerType = controllerType,
                    controls = controls,
                    isControllerTypeAllowed = viewModel::isControllerTypeAllowed,
                    onSlotChanged = { viewModel.selectControllerIndex(it) },
                    onControllerTypeChanged = viewModel::setControllerType,
                    onAutoMap = {
                        refreshControllers { showMapAllInputsDialog = true }
                    },
                    onInputClick = ::onInputClick,
                    onInputLongClick = ::onInputLongClick,
                )

                2 -> ControllerCalibrationTab(
                    controllers = controllers,
                    controllerType = controllerType,
                    activeController = activeController,
                    onSelectController = viewModel::setActiveController,
                    onSetControllerSettings = viewModel::setControllerSettings,
                    onRefresh = {
                        viewModel.refreshAvailableControllers()
                    },
                )
            }
        }

        SnackbarHost(
            hostState = snackbarHostState,
            modifier = Modifier
                .align(Alignment.BottomCenter)
                .padding(16.dp),
        )
    }

    buttonToBind?.let {
        InputBindingPopup(
            buttonName = it.name,
            mapKeyEvent = { event ->
                viewModel.mapKeyEvent(event, it.id)
                viewModel.clearButtonToBind()
            },
            mapMotionEvent = { event ->
                if (viewModel.tryMapMotionEvent(event, it.id)) {
                    viewModel.clearButtonToBind()
                }
            },
            onClear = {
                viewModel.clearButtonMapping(it.id)
                viewModel.clearButtonToBind()
            },
            onDismiss = {
                viewModel.clearButtonToBind()
            },
        )
    }

    if (showMapAllInputsDialog) {
        ControllerSelectDialog(
            controllers = controllers,
            onDismissRequest = { showMapAllInputsDialog = false },
            onSelect = { viewModel.mapAllInputs(it.id) },
        )
    }

    configuringController?.let { controller ->
        val initialSlot = controllers.indexOf(controller)
            .coerceIn(ControllerSlotChoices.first(), ControllerSlotChoices.last())
        ConfigureControllerDialog(
            controller = controller,
            initialSlot = initialSlot,
            getControllerType = viewModel::getControllerTypeAt,
            isControllerTypeAllowed = viewModel::isControllerTypeAllowedForSlot,
            onDismiss = { configuringController = null },
            onApply = { slotIndex, controllerType ->
                val configured = viewModel.configureController(controller, slotIndex, controllerType)
                if (!configured) {
                    snackbarHostState.showMessage(
                        coroutineScope,
                        tr("This controller type is not available")
                    )
                }
                configured
            },
        )
    }
}

@Composable
private fun ConnectedControllersTab(
    controllers: List<InputController>,
    activeController: ActiveController?,
    onSelect: (InputController?) -> Unit,
    onConfigure: (InputController) -> Unit,
    onRefresh: () -> Unit,
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(12.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = tr("Connected controllers"),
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
            Spacer(Modifier.height(24.dp))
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
        } else {
            Text(
                text = tr("Connected: {0}", controllers.size),
                fontSize = 14.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Text(
                text = tr("Tap a controller to select it for calibration."),
                fontSize = 14.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )

            controllers.forEach { controller ->
                val selected =
                    activeController?.controller?.descriptor == controller.descriptor
                Card(
                    onClick = { onSelect(controller) },
                    colors = CardDefaults.cardColors(
                        containerColor = if (selected) {
                            MaterialTheme.colorScheme.primaryContainer
                        } else {
                            MaterialTheme.colorScheme.surfaceContainerHigh
                        },
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(16.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_controller),
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                                modifier = Modifier
                                    .padding(end = 8.dp)
                                    .size(22.dp),
                            )
                            Text(
                                text = controller.name,
                                fontSize = 18.sp,
                                fontWeight = FontWeight.Medium,
                                modifier = Modifier.weight(1f),
                            )
                            if (selected) {
                                Text(
                                    text = tr("Selected"),
                                    fontSize = 14.sp,
                                    color = MaterialTheme.colorScheme.primary,
                                )
                            }
                        }
                        Text(
                            text = controller.descriptor,
                            fontSize = 12.sp,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                            if (controller.hasMotion) {
                                Text(
                                    text = tr("Motion"),
                                    fontSize = 13.sp,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                            if (controller.hasRumble) {
                                Text(
                                    text = tr("Rumble"),
                                    fontSize = 13.sp,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                        OutlinedButton(
                            onClick = { onConfigure(controller) },
                            modifier = Modifier.align(Alignment.End),
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_swap_horiz),
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(modifier = Modifier.width(4.dp))
                            Text(tr("Set emulated type"))
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun ConfigureControllerDialog(
    controller: InputController,
    initialSlot: Int,
    getControllerType: (Int) -> Int,
    isControllerTypeAllowed: (Int, Int) -> Boolean,
    onDismiss: () -> Unit,
    onApply: (Int, Int) -> Boolean,
) {
    var slot by remember(controller.descriptor) { mutableIntStateOf(initialSlot) }
    var controllerType by remember(controller.descriptor) {
        mutableIntStateOf(
            getControllerType(initialSlot).let {
                if (it == EmulatedControllerType.DISABLED) EmulatedControllerType.VPAD else it
            }
        )
    }

    Dialog(onDismissRequest = onDismiss) {
        Card(
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
            modifier = Modifier
                .sizeIn(maxWidth = 560.dp)
                .fillMaxWidth(),
            shape = RoundedCornerShape(16.dp),
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(16.dp),
            ) {
                Text(
                    text = tr("Configure controller"),
                    fontSize = 22.sp,
                    fontWeight = FontWeight.Bold,
                )
                Text(
                    text = controller.name,
                    fontSize = 15.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(top = 4.dp, bottom = 4.dp),
                )
                SingleSelection(
                    label = tr("Controller"),
                    iconRes = R.drawable.ic_controller,
                    choice = slot,
                    choices = ControllerSlotChoices,
                    choiceToString = { tr("Controller {0}", it + 1) },
                    onChoiceChanged = { newSlot ->
                        slot = newSlot
                        val existingType = getControllerType(newSlot)
                        controllerType = if (existingType == EmulatedControllerType.DISABLED) {
                            EmulatedControllerType.VPAD
                        } else {
                            existingType
                        }
                    },
                )
                SingleSelection(
                    label = tr("Emulated controller"),
                    iconRes = R.drawable.ic_videogame_asset,
                    choice = controllerType,
                    choices = EmulatedControllerChoices,
                    choiceToString = { controllerTypeToString(it) },
                    isChoiceEnabled = { isControllerTypeAllowed(slot, it) },
                    onChoiceChanged = { controllerType = it },
                )
                if (controllerType != EmulatedControllerType.DISABLED) {
                    Text(
                        text = tr("This controller will be auto-mapped to the selected slot."),
                        fontSize = 13.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
                    )
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(top = 8.dp),
                    horizontalArrangement = Arrangement.End,
                ) {
                    TextButton(onClick = onDismiss) {
                        Icon(
                            painter = painterResource(R.drawable.ic_close),
                            contentDescription = null,
                            modifier = Modifier.size(18.dp),
                        )
                        Spacer(modifier = Modifier.width(4.dp))
                        Text(tr("Cancel"))
                    }
                    Spacer(modifier = Modifier.width(8.dp))
                    Button(
                        onClick = {
                            if (onApply(slot, controllerType)) {
                                onDismiss()
                            }
                        },
                    ) {
                        Icon(
                            painter = painterResource(R.drawable.ic_check),
                            contentDescription = null,
                            modifier = Modifier.size(18.dp),
                        )
                        Spacer(modifier = Modifier.width(4.dp))
                        Text(tr("Apply"))
                    }
                }
            }
        }
    }
}

@Composable
private fun ControllerMappingTab(
    controllers: List<InputController>,
    controllerIndex: Int,
    controllerType: Int,
    controls: Map<Int, String>,
    isControllerTypeAllowed: (Int) -> Boolean,
    onSlotChanged: (Int) -> Unit,
    onControllerTypeChanged: (Int) -> Unit,
    onAutoMap: () -> Unit,
    onInputClick: (String, Int) -> Unit,
    onInputLongClick: (Int) -> Unit,
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(12.dp),
    ) {
        SingleSelection(
            label = tr("Controller"),
            iconRes = R.drawable.ic_controller,
            choice = controllerIndex,
            choices = ControllerSlotChoices,
            choiceToString = { tr("Controller {0}", it + 1) },
            onChoiceChanged = onSlotChanged,
        )

        SingleSelection(
            label = tr("Emulated controller"),
            iconRes = R.drawable.ic_videogame_asset,
            choice = controllerType,
            choices = EmulatedControllerChoices,
            choiceToString = { controllerTypeToString(it) },
            isChoiceEnabled = isControllerTypeAllowed,
            onChoiceChanged = onControllerTypeChanged,
        )

        if (controllerType == EmulatedControllerType.DISABLED) {
            return@Column
        }

        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 8.dp, vertical = 4.dp),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Button(
                onClick = onAutoMap,
                enabled = controllers.isNotEmpty(),
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_auto_fix_high),
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(modifier = Modifier.width(4.dp))
                Text(tr("Auto map"))
            }
        }

        Text(
            text = tr("Tap a control, then press a button on the controller to bind it. Long press to clear."),
            fontSize = 13.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 4.dp),
        )

        when (controllerType) {
            EmulatedControllerType.VPAD -> VPADInputs(
                controllerIndex = controllerIndex,
                onInputClick = onInputClick,
                onInputLongClick = onInputLongClick,
                controlsMapping = controls,
            )

            EmulatedControllerType.PRO -> ProControllerInputs(
                onInputClick = onInputClick,
                onInputLongClick = onInputLongClick,
                controlsMapping = controls,
            )

            EmulatedControllerType.CLASSIC -> ClassicControllerInputs(
                onInputClick = onInputClick,
                onInputLongClick = onInputLongClick,
                controlsMapping = controls,
            )

            EmulatedControllerType.WIIMOTE -> WiimoteControllerInputs(
                onInputClick = onInputClick,
                onInputLongClick = onInputLongClick,
                controlsMapping = controls,
            )
        }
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
