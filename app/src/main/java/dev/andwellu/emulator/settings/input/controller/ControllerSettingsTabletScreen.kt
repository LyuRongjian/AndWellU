@file:OptIn(ExperimentalFoundationApi::class)

package dev.andwellu.emulator.settings.input.controller

import android.content.Context
import android.hardware.input.InputManager
import android.view.KeyEvent
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.VerticalDivider
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.android.inputevent.isFromPhysicalController
import dev.andwellu.emulator.common.input.GamepadInputSource
import dev.andwellu.emulator.common.input.InputDeviceListener
import dev.andwellu.emulator.common.ui.extensions.showMessage
import dev.andwellu.emulator.common.ui.localization.controllerTypeToString
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.nativeinterface.NativeInput.EmulatedControllerType
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.launch
import kotlin.math.abs
import kotlin.math.roundToInt

private val TabletControllerTypePages = listOf(
    EmulatedControllerType.VPAD,
    EmulatedControllerType.PRO,
    EmulatedControllerType.CLASSIC,
    EmulatedControllerType.WIIMOTE,
    EmulatedControllerType.DISABLED,
)

@Composable
fun ControllerSettingsTabletScreen(
    navigateBack: () -> Unit,
    viewModel: ControllersViewModel,
    navigationIconRes: Int = R.drawable.ic_arrow_back,
) {
    val context = LocalContext.current
    val controllers by viewModel.controllers.collectAsState()
    val controllerType by viewModel.controllerType.collectAsState()
    val controls by viewModel.controls.collectAsState()
    val activeController by viewModel.activeController.collectAsState()
    val buttonToBind by viewModel.buttonToBind.collectAsState()
    val controllerIndex by viewModel.controllerIndexFlow.collectAsState()

    val snackbarHostState = remember { SnackbarHostState() }
    val coroutineScope = rememberCoroutineScope()

    var pressedInputNames by remember { mutableStateOf<Set<String>>(emptySet()) }
    var axisValues by remember { mutableStateOf<Map<Int, Float>>(emptyMap()) }
    var showCalibrationDialog by remember { mutableStateOf(false) }

    val selectedController = controllers.getOrNull(controllerIndex)
        ?: activeController?.controller
    val selectedDescriptor by rememberUpdatedState(selectedController?.descriptor)
    val pendingBinding by rememberUpdatedState(buttonToBind)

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

    LaunchedEffect(selectedController?.descriptor) {
        pressedInputNames = emptySet()
        axisValues = emptyMap()
    }

    LaunchedEffect(selectedController?.descriptor, controllerType) {
        val controller = selectedController ?: return@LaunchedEffect
        if (controllerType != EmulatedControllerType.DISABLED &&
            viewModel.controls.value.isEmpty()
        ) {
            viewModel.mapAllInputs(controller.id)
        }
    }

    LaunchedEffect(Unit) {
        GamepadInputSource.events.collect { event ->
            when (event) {
                is GamepadInputSource.InputEvent.Key -> {
                    val keyEvent = event.keyEvent
                    if (!keyEvent.isFromPhysicalController()) return@collect
                    val descriptor = keyEvent.device?.descriptor
                    if (selectedDescriptor != null && descriptor != selectedDescriptor) {
                        return@collect
                    }
                    val name = physicalInputNameForKeyCode(keyEvent.keyCode)
                    when (keyEvent.action) {
                        KeyEvent.ACTION_DOWN -> {
                            if (name != null) {
                                pressedInputNames = pressedInputNames + name
                            }
                            val pending = pendingBinding
                            if (pending != null && keyEvent.repeatCount == 0) {
                                viewModel.mapKeyEvent(keyEvent, pending.id)
                                viewModel.clearButtonToBind()
                            }
                        }

                        KeyEvent.ACTION_UP -> {
                            if (name != null) {
                                pressedInputNames = pressedInputNames - name
                            }
                        }
                    }
                }

                is GamepadInputSource.InputEvent.Motion -> {
                    val motionSnapshot = event.snapshot
                    if (!motionSnapshot.isFromPhysicalController()) return@collect
                    if (selectedDescriptor != null &&
                        motionSnapshot.deviceDescriptor != selectedDescriptor
                    ) {
                        return@collect
                    }
                    val updatedAxes = buildMap {
                        TRACKED_MOTION_AXES.forEach { axis ->
                            val value = motionSnapshot.getAxisValue(axis)
                            if (abs(value) > 0.001f) put(axis, value)
                        }
                    }
                    axisValues = updatedAxes
                    val pending = pendingBinding
                    if (pending != null && viewModel.tryMapMotionEvent(motionSnapshot, pending.id)) {
                        viewModel.clearButtonToBind()
                    }
                }
            }
        }
    }

    val activeInputNames = remember(pressedInputNames, axisValues) {
        pressedInputNames + activeInputNamesForAxes(axisValues)
    }
    val leftStick = remember(axisValues) { leftStickVector(axisValues) }
    val rightStick = remember(axisValues) { rightStickVector(axisValues) }

    val initialPage = remember {
        TabletControllerTypePages.indexOf(viewModel.controllerType.value)
            .coerceAtLeast(0)
    }
    val pagerState = rememberPagerState(
        initialPage = initialPage,
        pageCount = { TabletControllerTypePages.size },
    )
    val pagerScope = rememberCoroutineScope()

    LaunchedEffect(controllerType) {
        val targetPage = TabletControllerTypePages.indexOf(controllerType)
        if (targetPage >= 0 && targetPage != pagerState.currentPage) {
            pagerState.scrollToPage(targetPage)
        }
    }

    LaunchedEffect(pagerState) {
        snapshotFlow { pagerState.settledPage }
            .distinctUntilChanged()
            .collect { page ->
                val targetType = TabletControllerTypePages[page]
                val currentType = viewModel.controllerType.value
                if (targetType != currentType) {
                    if (!viewModel.isControllerTypeAllowed(targetType)) {
                        snackbarHostState.showMessage(
                            coroutineScope,
                            tr("This controller type is not available"),
                        )
                        val fallbackPage = TabletControllerTypePages.indexOf(currentType)
                            .coerceAtLeast(0)
                        pagerScope.launch {
                            pagerState.animateScrollToPage(fallbackPage)
                        }
                    } else {
                        viewModel.setControllerType(targetType)
                    }
                }
            }
    }

    BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
        val sidebarWidth = (maxWidth * 0.31f).coerceIn(250.dp, 330.dp)

        Row(modifier = Modifier.fillMaxSize()) {
            Surface(
                color = MaterialTheme.colorScheme.surfaceContainer,
                modifier = Modifier
                    .width(sidebarWidth)
                    .fillMaxHeight(),
            ) {
                Column(modifier = Modifier.fillMaxSize()) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(64.dp)
                            .padding(start = 4.dp, end = 4.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        IconButton(onClick = navigateBack) {
                            Icon(
                                painter = painterResource(navigationIconRes),
                                contentDescription = null,
                            )
                        }
                        Spacer(Modifier.width(4.dp))
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                text = tr("Controller settings"),
                                fontSize = 20.sp,
                                fontWeight = FontWeight.Bold,
                                color = MaterialTheme.colorScheme.onSurface,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = tr("Connected: {0}", controllers.size),
                                fontSize = 12.sp,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                        IconButton(onClick = {
                            viewModel.refreshAvailableControllers()
                        }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_refresh),
                                contentDescription = null,
                            )
                        }
                    }

                    if (controllers.isEmpty()) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 20.dp, vertical = 32.dp),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_controller),
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.size(40.dp),
                            )
                            Text(
                                text = tr("No controllers connected"),
                                fontSize = 16.sp,
                                fontWeight = FontWeight.Medium,
                                textAlign = TextAlign.Center,
                            )
                            Text(
                                text = tr("Connect a controller via Bluetooth or USB, then tap Refresh."),
                                fontSize = 13.sp,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                textAlign = TextAlign.Center,
                            )
                        }
                    } else {
                        LazyColumn(
                            modifier = Modifier.fillMaxSize(),
                            contentPadding = androidx.compose.foundation.layout.PaddingValues(
                                horizontal = 10.dp,
                                vertical = 6.dp,
                            ),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            items(items = controllers, key = { it.descriptor }) { controller ->
                                val slot = controllers.indexOf(controller)
                                    .coerceIn(0, NativeInput.MAX_CONTROLLERS - 1)
                                ControllerSidebarItem(
                                    controller = controller,
                                    slotIndex = slot,
                                    selected = controller.descriptor == selectedController?.descriptor,
                                    onClick = {
                                        viewModel.selectControllerForDevice(controller)
                                    },
                                )
                            }
                        }
                    }
                }
            }

            VerticalDivider(
                modifier = Modifier.fillMaxHeight(),
                color = MaterialTheme.colorScheme.outlineVariant,
            )

            Box(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .background(MaterialTheme.colorScheme.background),
            ) {
                Column(modifier = Modifier.fillMaxSize()) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(60.dp)
                            .padding(horizontal = 16.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Column(modifier = Modifier.weight(1f)) {
                            Text(
                                text = selectedController?.name
                                    ?: tr("Controller {0}", controllerIndex + 1),
                                fontSize = 18.sp,
                                fontWeight = FontWeight.SemiBold,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            Text(
                                text = if (selectedController != null) {
                                    tr("Connected controller {0}", controllerIndex + 1)
                                } else {
                                    tr("No controllers connected")
                                },
                                fontSize = 11.sp,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                maxLines = 1,
                            )
                        }
                        OutlinedButton(
                            onClick = {
                                val controller = selectedController
                                if (controller != null) {
                                    viewModel.mapAllInputs(controller.id)
                                }
                            },
                            enabled = selectedController != null,
                            shape = RoundedCornerShape(12.dp),
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_auto_fix_high),
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                            Spacer(Modifier.width(4.dp))
                            Text(tr("Auto map"), fontSize = 13.sp)
                        }
                        Spacer(Modifier.width(4.dp))
                        IconButton(onClick = { showCalibrationDialog = true }) {
                            Icon(
                                painter = painterResource(R.drawable.ic_tune),
                                contentDescription = tr("Calibration"),
                            )
                        }
                    }

                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 12.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        IconButton(
                            onClick = {
                                val target = (pagerState.currentPage - 1)
                                    .coerceAtLeast(0)
                                pagerScope.launch {
                                    pagerState.animateScrollToPage(target)
                                }
                            },
                            enabled = pagerState.currentPage > 0,
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_chevron_right),
                                contentDescription = null,
                                modifier = Modifier.graphicsLayer { rotationZ = 180f },
                            )
                        }
                        Column(
                            modifier = Modifier.weight(1f),
                            horizontalAlignment = Alignment.CenterHorizontally,
                        ) {
                            Text(
                                text = controllerTypeToString(
                                    TabletControllerTypePages[pagerState.currentPage]
                                ),
                                fontSize = 16.sp,
                                fontWeight = FontWeight.SemiBold,
                                maxLines = 1,
                            )
                            Text(
                                text = tr("Swipe to choose controller type") +
                                    "  ${pagerState.currentPage + 1}/${TabletControllerTypePages.size}",
                                fontSize = 11.sp,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                maxLines = 1,
                            )
                        }
                        IconButton(
                            onClick = {
                                val target = (pagerState.currentPage + 1)
                                    .coerceAtMost(TabletControllerTypePages.lastIndex)
                                pagerScope.launch {
                                    pagerState.animateScrollToPage(target)
                                }
                            },
                            enabled = pagerState.currentPage < TabletControllerTypePages.lastIndex,
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.ic_chevron_right),
                                contentDescription = null,
                            )
                        }
                    }

                    HorizontalPager(
                        state = pagerState,
                        modifier = Modifier
                            .weight(1f)
                            .fillMaxWidth(),
                        pageSpacing = 12.dp,
                    ) { page ->
                        val pageType = TabletControllerTypePages[page]
                        val isCurrentType = pageType == controllerType
                        Column(
                            modifier = Modifier
                                .fillMaxSize()
                                .padding(horizontal = 16.dp),
                            horizontalAlignment = Alignment.CenterHorizontally,
                        ) {
                            if (pageType == EmulatedControllerType.DISABLED) {
                                DisabledControllerPreview(
                                    modifier = Modifier
                                        .weight(1f)
                                        .fillMaxWidth(),
                                )
                            } else {
                                ControllerPreview(
                                    controllerType = pageType,
                                    controlsMapping = controls,
                                    activeInputNames = if (isCurrentType) {
                                        activeInputNames
                                    } else {
                                        emptySet()
                                    },
                                    leftStick = if (isCurrentType) leftStick else StickVector(),
                                    rightStick = if (isCurrentType) rightStick else StickVector(),
                                    pendingControlId = if (isCurrentType) {
                                        buttonToBind?.id
                                    } else {
                                        null
                                    },
                                    onLongPressControl = { id, label ->
                                        if (isCurrentType && pageType != EmulatedControllerType.DISABLED) {
                                            viewModel.setButtonToBind(ButtonInfo(label, id))
                                        }
                                    },
                                    modifier = Modifier
                                        .weight(1f)
                                        .fillMaxWidth(),
                                )
                            }

                            if (pageType != EmulatedControllerType.DISABLED) {
                                StickMetricsRow(
                                    showRightStick = pageType != EmulatedControllerType.WIIMOTE,
                                    leftStick = if (isCurrentType) leftStick else StickVector(),
                                    rightStick = if (isCurrentType) rightStick else StickVector(),
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(bottom = 6.dp),
                                )
                            }
                        }
                    }

                    BindingStatusBar(
                        buttonToBind = buttonToBind,
                        showHint = controllerType != EmulatedControllerType.DISABLED,
                        onCancel = { viewModel.clearButtonToBind() },
                        onClearMapping = {
                            val pending = buttonToBind
                            if (pending != null) {
                                viewModel.clearButtonMapping(pending.id)
                                viewModel.clearButtonToBind()
                            }
                        },
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 16.dp, vertical = 4.dp),
                    )
                }

                SnackbarHost(
                    hostState = snackbarHostState,
                    modifier = Modifier
                        .align(Alignment.BottomCenter)
                        .padding(16.dp),
                )
            }
        }
    }

    if (showCalibrationDialog) {
        Dialog(onDismissRequest = { showCalibrationDialog = false }) {
            Surface(
                shape = RoundedCornerShape(20.dp),
                color = MaterialTheme.colorScheme.surfaceContainer,
                modifier = Modifier
                    .widthIn(min = 480.dp, max = 720.dp)
                    .heightIn(max = 520.dp),
            ) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(480.dp),
                ) {
                    ControllerCalibrationTab(
                        controllers = controllers,
                        controllerType = controllerType,
                        activeController = activeController,
                        onSelectController = viewModel::setActiveController,
                        onSetControllerSettings = viewModel::setControllerSettings,
                        onRefresh = { viewModel.refreshAvailableControllers() },
                    )
                }
            }
        }
    }
}

@Composable
private fun ControllerSidebarItem(
    controller: InputController,
    slotIndex: Int,
    selected: Boolean,
    onClick: () -> Unit,
) {
    Surface(
        onClick = onClick,
        shape = RoundedCornerShape(12.dp),
        color = if (selected) {
            MaterialTheme.colorScheme.primaryContainer
        } else {
            MaterialTheme.colorScheme.surfaceContainerHigh
        },
        contentColor = if (selected) {
            MaterialTheme.colorScheme.onPrimaryContainer
        } else {
            MaterialTheme.colorScheme.onSurface
        },
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 12.dp, vertical = 10.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Surface(
                color = if (selected) {
                    MaterialTheme.colorScheme.primary
                } else {
                    MaterialTheme.colorScheme.surfaceContainerHighest
                },
                shape = RoundedCornerShape(10.dp),
                modifier = Modifier.size(40.dp),
            ) {
                Box(contentAlignment = Alignment.Center) {
                    Icon(
                        painter = painterResource(R.drawable.ic_controller),
                        contentDescription = null,
                        tint = if (selected) {
                            MaterialTheme.colorScheme.onPrimary
                        } else {
                            MaterialTheme.colorScheme.primary
                        },
                        modifier = Modifier.size(22.dp),
                    )
                }
            }
            Spacer(Modifier.width(10.dp))
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = controller.name,
                    fontSize = 15.sp,
                    fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Medium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Spacer(Modifier.height(2.dp))
                val features = buildList {
                    add(tr("Controller {0}", slotIndex + 1))
                    if (controller.hasMotion) add(tr("Motion"))
                    if (controller.hasRumble) add(tr("Rumble"))
                }.joinToString(" · ")
                Text(
                    text = features,
                    fontSize = 11.sp,
                    color = if (selected) {
                        MaterialTheme.colorScheme.onPrimaryContainer.copy(alpha = 0.78f)
                    } else {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    },
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            if (selected) {
                Icon(
                    painter = painterResource(R.drawable.ic_check),
                    contentDescription = null,
                    modifier = Modifier
                        .padding(start = 6.dp)
                        .size(18.dp),
                )
            }
        }
    }
}

@Composable
private fun StickMetricsRow(
    showRightStick: Boolean,
    leftStick: StickVector,
    rightStick: StickVector,
    modifier: Modifier = Modifier,
) {
    Row(
        modifier = modifier,
        horizontalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        StickMetricCard(
            label = if (showRightStick) tr("Left stick") else "Nunchuk",
            vector = leftStick,
            modifier = Modifier.weight(1f),
        )
        if (showRightStick) {
            StickMetricCard(
                label = tr("Right stick"),
                vector = rightStick,
                modifier = Modifier.weight(1f),
            )
        }
    }
}

@Composable
private fun StickMetricCard(
    label: String,
    vector: StickVector,
    modifier: Modifier = Modifier,
) {
    Surface(
        color = MaterialTheme.colorScheme.surfaceContainer,
        shape = RoundedCornerShape(10.dp),
        modifier = modifier.heightIn(min = 38.dp),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 6.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = label,
                fontSize = 12.sp,
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.primary,
                maxLines = 1,
            )
            Spacer(Modifier.width(8.dp))
            val angle = if (vector.magnitude >= 0.05f) {
                "${vector.angleDegrees.roundToInt()}°"
            } else {
                "--"
            }
            val offset = "${(vector.magnitude * 100f).roundToInt()}%"
            val coords = String.format(
                java.util.Locale.US,
                "(%.2f, %.2f)",
                vector.x,
                vector.y,
            )
            Text(
                text = tr("Angle") + " $angle  " + tr("Offset") + " $offset  $coords",
                fontSize = 12.sp,
                color = MaterialTheme.colorScheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

@Composable
private fun DisabledControllerPreview(modifier: Modifier = Modifier) {
    Box(
        modifier = modifier,
        contentAlignment = Alignment.Center,
    ) {
        Surface(
            color = MaterialTheme.colorScheme.surfaceContainer,
            shape = RoundedCornerShape(24.dp),
            modifier = Modifier
                .widthIn(max = 360.dp)
                .padding(24.dp),
        ) {
            Column(
                modifier = Modifier.padding(horizontal = 28.dp, vertical = 24.dp),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_controller),
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(56.dp),
                )
                Text(
                    text = tr("Disabled"),
                    fontSize = 20.sp,
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    text = tr("This controller slot is turned off"),
                    fontSize = 13.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    textAlign = TextAlign.Center,
                )
            }
        }
    }
}

@Composable
private fun BindingStatusBar(
    buttonToBind: ButtonInfo?,
    showHint: Boolean,
    onCancel: () -> Unit,
    onClearMapping: () -> Unit,
    modifier: Modifier = Modifier,
) {
    if (buttonToBind != null) {
        Surface(
            color = MaterialTheme.colorScheme.tertiaryContainer,
            contentColor = MaterialTheme.colorScheme.onTertiaryContainer,
            shape = RoundedCornerShape(12.dp),
            modifier = modifier,
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 12.dp, vertical = 2.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Icon(
                    painter = painterResource(R.drawable.ic_tune),
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(8.dp))
                Text(
                    text = tr(
                        "Rebinding {0}: press a button or move a stick now",
                        buttonToBind.name,
                    ),
                    fontSize = 13.sp,
                    fontWeight = FontWeight.Medium,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                TextButton(onClick = onClearMapping) {
                    Text(tr("Clear"))
                }
                TextButton(onClick = onCancel) {
                    Text(tr("Cancel"))
                }
            }
        }
    } else if (showHint) {
        Text(
            text = tr("Long press a button on the silhouette to rebind it. Move the sticks to see angle and offset."),
            fontSize = 12.sp,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = modifier.padding(vertical = 12.dp),
        )
    }
}