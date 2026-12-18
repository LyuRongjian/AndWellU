package dev.andwellu.emulator.emulation

import android.annotation.SuppressLint
import android.graphics.SurfaceTexture
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.TextureView
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.wrapContentHeight
import androidx.compose.foundation.layout.wrapContentSize
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Checkbox
import androidx.compose.material3.DrawerValue
import androidx.compose.material3.FilledIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ModalDrawerSheet
import androidx.compose.material3.ModalNavigationDrawer
import androidx.compose.material3.Slider
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.minimumInteractiveComponentSize
import androidx.compose.material3.rememberDrawerState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.viewmodel.MutableCreationExtras
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.MaterialButtonIconText
import dev.andwellu.emulator.common.settings.GamePadPosition
import dev.andwellu.emulator.common.settings.HotkeyAction
import dev.andwellu.emulator.common.settings.PadAppearance
import dev.andwellu.emulator.common.ui.extensions.showMessage
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.emulation.emulatedusbdevices.EmulatedUSBDevicesDialog
import dev.andwellu.emulator.emulation.input.HotkeyManager
import dev.andwellu.emulator.emulation.inputoverlay.InputOverlaySurface
import dev.andwellu.emulator.emulation.inputoverlay.InputOverlaySurfaceView
import dev.andwellu.emulator.emulation.inputoverlay.InputOverlaySurfaceView.InputMode.DEFAULT
import dev.andwellu.emulator.emulation.inputoverlay.InputOverlaySurfaceView.InputMode.EDIT_POSITION
import dev.andwellu.emulator.emulation.inputoverlay.InputOverlaySurfaceView.InputMode.EDIT_SIZE
import dev.andwellu.emulator.nativeinterface.NativeEmulation
import dev.andwellu.emulator.settings.input.controller.ControllerSettingsOverlay
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlin.math.roundToInt

@Composable
fun EmulationScreen(
    gamePath: String,
    gameTitleId: String? = null,
    setMotionSensorEnabled: (Boolean) -> Unit,
    setInputListeningEnabled: (Boolean) -> Unit,
    onQuit: () -> Unit,
    viewModel: EmulationViewModel = viewModel(
        factory = EmulationViewModel.Factory, extras = MutableCreationExtras().apply {
            set(EmulationViewModel.LAUNCH_PATH_KEY, gamePath)
            set(EmulationViewModel.GAME_TITLE_ID_KEY, gameTitleId)
        }),
) {
    val snackbarHostState = remember { SnackbarHostState() }
    val drawerState = rememberDrawerState(initialValue = DrawerValue.Closed)
    val scope = rememberCoroutineScope()
    var showQuitConfirmationDialog by remember { mutableStateOf(false) }
    var inputOverlayInputMode by rememberSaveable { mutableStateOf(DEFAULT) }
    var showEmulatedUSBDevices by remember { mutableStateOf(false) }
    var showControllerSettings by rememberSaveable { mutableStateOf(false) }

    val emulationError by viewModel.emulationError.collectAsState()
    val isEmulationInitialized by viewModel.isEmulationInitialized.collectAsState()
    val sideMenuState by viewModel.sideMenuState.collectAsState()
    val gamePadPosition by viewModel.gamePadPosition.collectAsState()
    val padAppearance by viewModel.padAppearance.collectAsState()
    val isInputOverlayVisible by viewModel.isInputOverlayVisible.collectAsState()
    val inputOverlaySettings by viewModel.inputOverlaySettings.collectAsState()


    fun closeDrawer() {
        scope.launch {
            drawerState.close()
        }
    }

    suspend fun toggleMenu() {
        drawerState.apply {
            if (isClosed) {
                open()
            } else {
                close()
            }
        }
    }

    BackHandler {
        if (drawerState.isAnimationRunning) {
            return@BackHandler
        }

        scope.launch {
            toggleMenu()
        }
    }

    LaunchedEffect(drawerState.isClosed, showControllerSettings) {
        setInputListeningEnabled(drawerState.isClosed && !showControllerSettings)
    }

    LaunchedEffect(Unit) {
        HotkeyManager.actions.collect { action ->
            when (action) {
                HotkeyAction.QUIT -> showQuitConfirmationDialog = true
                HotkeyAction.TOGGLE_MENU -> toggleMenu()
                HotkeyAction.SHOW_EMULATED_USB_DEVICES_DIALOG -> showEmulatedUSBDevices = true
            }
        }
    }

    ModalNavigationDrawer(
        drawerState = drawerState,
        gesturesEnabled = drawerState.isOpen,
        drawerContent = {
            ModalDrawerSheet {
                Column(
                    modifier = Modifier
                        .padding(horizontal = 8.dp)
                        .width(IntrinsicSize.Max)
                        .verticalScroll(rememberScrollState())
                ) {
                    EmulationSideMenuContent(
                        sideMenuState = sideMenuState,
                        gamePadPosition = gamePadPosition,
                        padAppearance = padAppearance,
                        onPadAppearanceChange = viewModel::updatePadAppearance,
                        updateState = {
                            viewModel.updateSideMenuState(it)
                            setMotionSensorEnabled(it.isMotionEnabled)
                            NativeEmulation.setReplaceTVWithPadView(it.isTVReplacedWithPad)
                            closeDrawer()
                        },
                        onSetInputOverlayEnabled = {
                            viewModel.setOverlayEnabled(it)
                            closeDrawer()
                        },
                        onSetPerformanceOverlayEnabled = {
                            viewModel.setPerformanceOverlayEnabled(it)
                            closeDrawer()
                        },
                        onEditInputOverlay = {
                            snackbarHostState.showMessage(scope, tr("Edit input positions"))
                            inputOverlayInputMode = EDIT_POSITION
                            closeDrawer()
                        },
                        onResetInputOverlay = {
                            viewModel.resetInputOverlayLayout()
                            closeDrawer()
                        },
                        onQuit = {
                            showQuitConfirmationDialog = true
                            closeDrawer()
                        },
                        onShowControllerSettings = {
                            showControllerSettings = true
                            closeDrawer()
                        },
                        onShowEmulatedUSBDevices = {
                            showEmulatedUSBDevices = true
                            closeDrawer()
                        },
                    )
                }
            }
        },
    ) {
        EmulationSurfaces(
            sideMenuState = sideMenuState,
            gamePadPosition = gamePadPosition,
            padAppearance = padAppearance,
            onPadAppearanceChange = viewModel::updatePadAppearance,
            mainHolderCallback = viewModel.mainHolderCallback,
            padHolderCallback = viewModel.padHolderCallback,
            onInitializeEmulation = viewModel::initializeEmulation,
        )

        InputOverlaySurface(
            isVisible = isInputOverlayVisible,
            inputOverlaySettings = inputOverlaySettings,
            inputMode = inputOverlayInputMode,
            onEditFinished = { viewModel.saveInputOverlayRectangles(it) },
        )

        if (inputOverlayInputMode != DEFAULT) {
            EditInputsLayout(
                inputMode = inputOverlayInputMode,
                onFinishClick = {
                    snackbarHostState.showMessage(scope, tr("Exited input edit mode"))
                    inputOverlayInputMode = DEFAULT
                },
                onMoveClick = {
                    snackbarHostState.showMessage(scope, tr("Edit input positions"))
                    inputOverlayInputMode = EDIT_POSITION
                },
                onResizeClick = {
                    snackbarHostState.showMessage(scope, tr("Edit input size"))
                    inputOverlayInputMode = EDIT_SIZE
                },
            )
        }
    }

    Box(modifier = Modifier.fillMaxSize()) {
        SnackbarHost(
            hostState = snackbarHostState,
            modifier = Modifier
                .align(Alignment.BottomCenter)
                .padding(16.dp)
        )
    }

    emulationError?.let {
        EmulationErrorDialog(it, onQuit)
    }

    if (!isEmulationInitialized) {
        EmulationLoadingDialog()
    }

    if (showQuitConfirmationDialog) {
        EmulationQuitConfirmationDialog(
            onQuit = onQuit,
            onDismiss = { showQuitConfirmationDialog = false },
        )
    }

    if (showEmulatedUSBDevices) {
        EmulatedUSBDevicesDialog(
            onDismiss = { showEmulatedUSBDevices = false },
        )
    }

    if (showControllerSettings) {
        ControllerSettingsOverlay(
            onDismiss = { showControllerSettings = false },
        )
    }

    EmulationTextInputDialog()
}

@Composable
private fun EditInputsLayout(
    inputMode: InputOverlaySurfaceView.InputMode,
    onFinishClick: () -> Unit,
    onMoveClick: () -> Unit,
    onResizeClick: () -> Unit
) {
    Box(
        modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center
    ) {
        Column(horizontalAlignment = Alignment.CenterHorizontally) {
            Button(onClick = onFinishClick) { MaterialButtonIconText(R.drawable.ic_check, tr("Done")) }

            Row(
                modifier = Modifier
                    .wrapContentSize()
                    .padding(8.dp),
                horizontalArrangement = Arrangement.spacedBy(36.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                FilledIconButton(enabled = inputMode != EDIT_POSITION, onClick = onMoveClick) {
                    Icon(
                        painter = painterResource(id = R.drawable.ic_move),
                        contentDescription = tr("Move")
                    )
                }

                FilledIconButton(enabled = inputMode != EDIT_SIZE, onClick = onResizeClick) {
                    Icon(
                        painter = painterResource(id = R.drawable.ic_resize),
                        contentDescription = tr("Resize"),
                    )
                }
            }
        }
    }
}

@Composable
private fun EmulationSideMenuContent(
    sideMenuState: SideMenuState,
    gamePadPosition: GamePadPosition?,
    padAppearance: PadAppearance,
    onPadAppearanceChange: (PadAppearance) -> Unit,
    updateState: (SideMenuState) -> Unit,
    onSetInputOverlayEnabled: (Boolean) -> Unit,
    onSetPerformanceOverlayEnabled: (Boolean) -> Unit,
    onShowControllerSettings: () -> Unit,
    onShowEmulatedUSBDevices: () -> Unit,
    onEditInputOverlay: () -> Unit,
    onResetInputOverlay: () -> Unit,
    onQuit: () -> Unit,
) {
    CheckboxItem(
        label = tr("Enable motion"),
        iconRes = R.drawable.ic_screen_rotation,
        checked = sideMenuState.isMotionEnabled,
        onCheckedChange = { updateState(sideMenuState.copy(isMotionEnabled = it)) },
    )

    CheckboxItem(
        label = tr("Replace TV with PAD"),
        iconRes = R.drawable.ic_tv,
        checked = sideMenuState.isTVReplacedWithPad,
        onCheckedChange = { updateState(sideMenuState.copy(isTVReplacedWithPad = it)) },
    )

    CheckboxItem(
        label = tr("Show PAD"),
        iconRes = R.drawable.ic_controller,
        checked = sideMenuState.isPadVisible,
        onCheckedChange = { updateState(sideMenuState.copy(isPadVisible = it)) },
    )

    if (sideMenuState.isPadVisible) {
        PadAppearanceControls(
            gamePadPosition = gamePadPosition,
            appearance = padAppearance,
            onAppearanceChange = onPadAppearanceChange,
        )
    }

    TextButtonItem(
        label = tr("Controller settings"),
        iconRes = R.drawable.ic_controller,
        onClick = onShowControllerSettings,
    )

    TextButtonItem(
        label = tr("Emulated USB Devices"),
        iconRes = R.drawable.ic_usb,
        onClick = onShowEmulatedUSBDevices,
    )

    CheckboxItem(
        label = tr("Performance overlay"),
        iconRes = R.drawable.ic_speed,
        checked = sideMenuState.isPerformanceOverlayVisible,
        onCheckedChange = onSetPerformanceOverlayEnabled,
    )

    CheckboxItem(
        label = tr("Show input overlay"),
        iconRes = R.drawable.ic_touch_app,
        checked = sideMenuState.isInputOverlayVisible,
        onCheckedChange = { onSetInputOverlayEnabled(it) },
    )

    TextButtonItem(
        label = tr("Edit inputs"),
        iconRes = R.drawable.ic_tune,
        enabled = sideMenuState.isInputOverlayVisible,
        onClick = onEditInputOverlay,
    )

    TextButtonItem(
        label = tr("Reset input overlay"),
        iconRes = R.drawable.ic_restart_alt,
        enabled = sideMenuState.isInputOverlayVisible,
        onClick = onResetInputOverlay,
    )

    TextButtonItem(
        label = tr("Exit"),
        iconRes = R.drawable.ic_logout,
        onClick = onQuit,
    )
}

@Composable
private fun PadAppearanceControls(
    gamePadPosition: GamePadPosition?,
    appearance: PadAppearance,
    onAppearanceChange: (PadAppearance) -> Unit,
) {
    val minWidthFraction = 0.18f
    val maxWidthFraction = 0.65f
    val minOpacity = 0.2f

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(start = 8.dp, end = 8.dp, bottom = 8.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Icon(
                painter = painterResource(R.drawable.ic_resize),
                contentDescription = null,
                modifier = Modifier
                    .padding(end = 4.dp)
                    .size(16.dp),
            )
            Text(
                text = "${tr("GamePad size")}  ${(appearance.widthFraction * 100f).roundToInt()}%",
                fontSize = 14.sp,
            )
        }
        Slider(
            value = appearance.widthFraction.coerceIn(minWidthFraction, maxWidthFraction),
            valueRange = minWidthFraction..maxWidthFraction,
            modifier = Modifier.width(240.dp),
            onValueChange = { onAppearanceChange(appearance.copy(widthFraction = it)) },
        )

        Row(verticalAlignment = Alignment.CenterVertically) {
            Icon(
                painter = painterResource(R.drawable.ic_opacity),
                contentDescription = null,
                modifier = Modifier
                    .padding(end = 4.dp)
                    .size(16.dp),
            )
            Text(
                text = "${tr("GamePad opacity")}  ${(appearance.opacity * 100f).roundToInt()}%",
                fontSize = 14.sp,
            )
        }
        Slider(
            value = appearance.opacity.coerceIn(minOpacity, 1f),
            valueRange = minOpacity..1f,
            modifier = Modifier.width(240.dp),
            onValueChange = { onAppearanceChange(appearance.copy(opacity = it)) },
        )

        Row(verticalAlignment = Alignment.CenterVertically) {
            Icon(
                painter = painterResource(R.drawable.ic_open_with),
                contentDescription = null,
                modifier = Modifier
                    .padding(end = 4.dp)
                    .size(16.dp),
            )
            Text(
                text = tr("GamePad position"),
                fontSize = 14.sp,
            )
        }
        PadPositionPicker(
            gamePadPosition = gamePadPosition,
            appearance = appearance,
            onAppearanceChange = onAppearanceChange,
            modifier = Modifier.padding(top = 4.dp),
        )
    }
}

/**
 * A small 16:9 map of the screen. Dragging inside it moves the GamePad marker
 * (its position, size and opacity mirror the real floating GamePad).
 */
@Composable
private fun PadPositionPicker(
    gamePadPosition: GamePadPosition?,
    appearance: PadAppearance,
    onAppearanceChange: (PadAppearance) -> Unit,
    modifier: Modifier = Modifier,
) {
    val startOnLeft = gamePadPosition == null ||
        gamePadPosition == GamePadPosition.LEFT ||
        gamePadPosition == GamePadPosition.ABOVE

    val pickerWidth = 240.dp
    val pickerHeight = pickerWidth * 9f / 16f

    Box(
        modifier = modifier
            .width(pickerWidth)
            .height(pickerHeight)
            .clip(RoundedCornerShape(6.dp))
            .background(Color(0xFF2B2B2B))
            .border(1.dp, Color.White.copy(alpha = 0.35f), RoundedCornerShape(6.dp)),
    ) {
        val density = LocalDensity.current
        val pickerWidthPx = with(density) { pickerWidth.toPx() }
        val pickerHeightPx = with(density) { pickerHeight.toPx() }
        val markerWidth = pickerWidth * appearance.widthFraction
        val markerHeight = markerWidth * 9f / 16f
        val maxOffsetX = with(density) { (pickerWidth - markerWidth).coerceAtLeast(0.dp).toPx() }
        val maxOffsetY = with(density) { (pickerHeight - markerHeight).coerceAtLeast(0.dp).toPx() }
        val defaultPosX = if (startOnLeft) 0f else 1f
        val posX = (if (appearance.posX < 0f) defaultPosX else appearance.posX).coerceIn(0f, 1f)
        val posY = appearance.posY.coerceIn(0f, 1f)
        val currentAppearance by rememberUpdatedState(appearance)
        val currentOnAppearanceChange by rememberUpdatedState(onAppearanceChange)
        val currentStartOnLeft by rememberUpdatedState(startOnLeft)

        Box(
            modifier = Modifier
                .fillMaxSize()
                .pointerInput(maxOffsetX, maxOffsetY) {
                    var accX = 0f
                    var accY = 0f
                    detectDragGestures(
                        onDragStart = { start ->
                            val a = currentAppearance
                            val startX = (if (a.posX < 0f) {
                                if (currentStartOnLeft) 0f else 1f
                            } else {
                                a.posX
                            }).coerceIn(0f, 1f)
                            val startY = a.posY.coerceIn(0f, 1f)
                            accX = startX * maxOffsetX
                            accY = startY * maxOffsetY
                            val markerW = pickerWidthPx * a.widthFraction
                            val markerH = markerW * 9f / 16f
                            val insideMarker = start.x in accX..(accX + markerW) &&
                                start.y in accY..(accY + markerH)
                            if (!insideMarker && maxOffsetX > 0f && maxOffsetY > 0f) {
                                accX = (start.x - markerW / 2f).coerceIn(0f, maxOffsetX)
                                accY = (start.y - markerH / 2f).coerceIn(0f, maxOffsetY)
                                currentOnAppearanceChange(
                                    currentAppearance.copy(
                                        posX = accX / maxOffsetX,
                                        posY = accY / maxOffsetY,
                                    )
                                )
                            }
                        },
                        onDrag = { change, dragAmount ->
                            change.consume()
                            accX = (accX + dragAmount.x).coerceIn(0f, maxOffsetX)
                            accY = (accY + dragAmount.y).coerceIn(0f, maxOffsetY)
                            currentOnAppearanceChange(
                                currentAppearance.copy(
                                    posX = if (maxOffsetX > 0f) accX / maxOffsetX else 0f,
                                    posY = if (maxOffsetY > 0f) accY / maxOffsetY else 0f,
                                )
                            )
                        },
                    )
                },
        ) {
            Box(
                modifier = Modifier
                    .offset {
                        IntOffset(
                            (posX * maxOffsetX).roundToInt(),
                            (posY * maxOffsetY).roundToInt(),
                        )
                    }
                    .size(markerWidth, markerHeight)
                    .alpha(appearance.opacity.coerceIn(0f, 1f))
                    .clip(RoundedCornerShape(3.dp))
                    .background(Color.White.copy(alpha = 0.85f))
                    .border(1.dp, Color.Black.copy(alpha = 0.5f), RoundedCornerShape(3.dp)),
            )
        }
    }
}

@Composable
private fun CheckboxItem(
    label: String,
    checked: Boolean,
    onCheckedChange: (Boolean) -> Unit,
    enabled: Boolean = true,
    iconRes: Int? = null,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .alpha(if (enabled) 1f else 0.6f)
            .clickable(enabled) { onCheckedChange(!checked) }
            .padding(8.dp)
            .minimumInteractiveComponentSize(),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        if (iconRes != null) {
            Icon(
                painter = painterResource(iconRes),
                contentDescription = null,
                modifier = Modifier
                    .padding(end = 10.dp)
                    .size(20.dp),
            )
        }
        Text(
            text = label,
            modifier = Modifier
                .padding(end = 8.dp)
                .weight(1f),
            fontSize = 16.sp,
        )

        Checkbox(
            checked = checked,
            onCheckedChange = null,
        )
    }
}

@Composable
private fun TextButtonItem(
    label: String,
    onClick: () -> Unit,
    enabled: Boolean = true,
    iconRes: Int? = null,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .alpha(if (enabled) 1f else 0.6f)
            .clickable(enabled = enabled, onClick = onClick)
            .padding(8.dp)
            .heightIn(min = 48.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        if (iconRes != null) {
            Icon(
                painter = painterResource(iconRes),
                contentDescription = null,
                modifier = Modifier
                    .padding(end = 10.dp)
                    .size(20.dp),
            )
        }
        Text(
            text = label,
            fontSize = 16.sp,
        )
    }
}

@Composable
private fun EmulationSurfaces(
    sideMenuState: SideMenuState,
    gamePadPosition: GamePadPosition?,
    padAppearance: PadAppearance,
    onPadAppearanceChange: (PadAppearance) -> Unit,
    mainHolderCallback: SurfaceHolder.Callback,
    padHolderCallback: SurfaceHolder.Callback,
    onInitializeEmulation: () -> Unit
) {
    if (gamePadPosition == null) {
        return
    }

    var padHasContent by remember { mutableStateOf(false) }
    LaunchedEffect(sideMenuState.isPadVisible) {
        var probeTick = 0
        while (true) {
            // The native side samples the real DRC surface on the render thread.
            // Requesting at 1 Hz is enough to hide/show the floating Pad without
            // paying a full-surface readback every frame.
            if (sideMenuState.isPadVisible && probeTick % 2 == 0) {
                NativeEmulation.requestPadContentProbe()
            }
            padHasContent = NativeEmulation.isPadContentActive()
            probeTick++
            delay(500)
        }
    }

    Box(modifier = Modifier.fillMaxSize()) {
        EmulationSurface(
            modifier = Modifier.fillMaxSize(),
            isTV = true,
            holderCallback = mainHolderCallback,
            afterInit = { onInitializeEmulation() },
        )
        // OE352: movie direct-output overlay. Sits above the emulator surface and is
        // expanded only while the decoder is actually presenting frames into it.
        var movieActive by remember { mutableStateOf(false) }
        LaunchedEffect(Unit) {
            // OE359: poll at refresh rate while a movie is up so the overlay tracks the
            // decoder within a frame or two, and hide only after three inactive polls so
            // a movie resuming on the same session (H264DECEnd -> H264DECBegin) does not
            // blink the overlay off and on.
            var inactivePolls = 0
            while (true) {
                val active = NativeEmulation.isMovieDirectActive()
                inactivePolls = if (active) 0 else inactivePolls + 1
                movieActive = active || (movieActive && inactivePolls < 3)
                delay(if (movieActive) 16 else 50)
            }
        }
        if (android.os.Build.VERSION.SDK_INT > 30) {
            MovieOverlaySurface(active = movieActive)
        }
        if (sideMenuState.isPadVisible && padHasContent) {
            FloatingPadSurface(
                gamePadPosition = gamePadPosition,
                appearance = padAppearance,
                onAppearanceChange = onPadAppearanceChange,
                padHolderCallback = padHolderCallback,
            )
        }
    }
}

// OE352: overlay Surface used by the movie decoder for direct output.
//
// The Surface has to exist before the decoder is configured, and a SurfaceView that
// is GONE or INVISIBLE gives up its Surface, so the view is kept alive permanently
// and simply shrunk to a single pixel while nothing is playing. At that size the
// overlay is not visible, and when the decoder starts presenting frames the poll
// above expands it within ~200ms.
//
// Odin (Android 10, SDK <= 30): any SurfaceView in this window breaks the main
// TextureView (white screen / flicker), so direct movie output is disabled in
// native MovieDirect and this overlay is not created on that path. Movies fall
// back to decoding through guest memory rendered into the main TextureView.
@Composable
private fun MovieOverlaySurface(active: Boolean) {
    // The emulator letterboxes the TV image to 16:9 inside its own surface, and a
    // SurfaceView stretches whatever the codec renders to its bounds. So the overlay
    // has to be the same 16:9 box, centred, or the CG would visibly change aspect
    // ratio the moment playback switches to direct output.
    val sizeModifier = if (active)
        Modifier.fillMaxHeight().aspectRatio(16f / 9f)
    else
        Modifier.size(1.dp)
    Box(modifier = Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
        AndroidView(
            modifier = sizeModifier,
            factory = { context ->
                SurfaceView(context).apply {
                    // above the emulator's own surface, below nothing else that matters
                    setZOrderMediaOverlay(true)
                    holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(holder: SurfaceHolder) {
                            NativeEmulation.setMovieSurface(holder.surface)
                        }

                        override fun surfaceChanged(
                            holder: SurfaceHolder, format: Int, width: Int, height: Int
                        ) {
                            NativeEmulation.setMovieSurface(holder.surface)
                        }

                        override fun surfaceDestroyed(holder: SurfaceHolder) {
                            NativeEmulation.setMovieSurface(null)
                        }
                    })
                }
            },
        )
    }
}

@Composable
private fun FloatingPadSurface(
    gamePadPosition: GamePadPosition,
    appearance: PadAppearance,
    onAppearanceChange: (PadAppearance) -> Unit,
    padHolderCallback: SurfaceHolder.Callback,
) {
    BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
        val density = LocalDensity.current
        val padWidth = maxWidth * appearance.widthFraction
        val padHeight = padWidth * 9f / 16f
        val maxOffsetX = with(density) { (maxWidth - padWidth).toPx() }.coerceAtLeast(0f)
        val maxOffsetY = with(density) { (maxHeight - padHeight).toPx() }.coerceAtLeast(0f)
        val startOnLeft = gamePadPosition == GamePadPosition.LEFT || gamePadPosition == GamePadPosition.ABOVE
        val posX = if (appearance.posX < 0f) (if (startOnLeft) 0f else 1f) else appearance.posX
        val posY = appearance.posY.coerceIn(0f, 1f)
        val offsetX = posX.coerceIn(0f, 1f) * maxOffsetX
        val offsetY = posY * maxOffsetY
        val currentAppearance by rememberUpdatedState(appearance)
        val currentOnAppearanceChange by rememberUpdatedState(onAppearanceChange)

        Box(
            modifier = Modifier
                .offset { IntOffset(offsetX.roundToInt(), offsetY.roundToInt()) }
                .size(padWidth, padHeight)
                .alpha(appearance.opacity.coerceIn(0f, 1f))
                .border(1.dp, Color.White.copy(alpha = 0.55f))
        ) {
            EmulationSurface(
                modifier = Modifier.fillMaxSize(),
                isTV = false,
                holderCallback = padHolderCallback,
            )
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .height(14.dp)
                    .align(Alignment.TopCenter)
                    .pointerInput(maxOffsetX, maxOffsetY) {
                        var accX = 0f
                        var accY = 0f
                        detectDragGestures(
                            onDragStart = {
                                val a = currentAppearance
                                val startX = if (a.posX < 0f) (if (startOnLeft) 0f else 1f) else a.posX
                                accX = startX.coerceIn(0f, 1f) * maxOffsetX
                                accY = a.posY.coerceIn(0f, 1f) * maxOffsetY
                            },
                            onDrag = { change, dragAmount ->
                                change.consume()
                                accX = (accX + dragAmount.x).coerceIn(0f, maxOffsetX)
                                accY = (accY + dragAmount.y).coerceIn(0f, maxOffsetY)
                                currentOnAppearanceChange(
                                    currentAppearance.copy(
                                        posX = if (maxOffsetX > 0f) accX / maxOffsetX else 0f,
                                        posY = if (maxOffsetY > 0f) accY / maxOffsetY else 0f,
                                    )
                                )
                            },
                        )
                    },
            )
        }
    }
}

@Composable
@SuppressLint("ClickableViewAccessibility")
private fun EmulationSurface(
    modifier: Modifier,
    isTV: Boolean,
    holderCallback: SurfaceHolder.Callback,
    afterInit: () -> Unit = {}
) {
    if (android.os.Build.VERSION.SDK_INT <= 30) {
        // OE349odin2f: on AYN Odin (Android 10) no SurfaceView path creates the
        // surface (punch-out / on-top / legacy insets all fail). TextureView
        // avoids punch-out entirely and Surface(SurfaceTexture) is a valid
        // ANativeWindow for the native renderer.
        AndroidView(
            modifier = modifier,
            factory = { context ->
                TextureView(context).apply {
                    var firstChange = true
                    var curHolder: TextureSurfaceHolder? = null

                    setOnTouchListener(CanvasOnTouchListener(isTV))

                    fun fireAvailable(st: SurfaceTexture, w: Int, h: Int) {
                        android.util.Log.d("odin2c", "tex available w=$w h=$h first=$firstChange")
                        val holder = TextureSurfaceHolder(st, w, h)
                        curHolder = holder
                        holderCallback.surfaceCreated(holder)
                        holderCallback.surfaceChanged(holder, android.graphics.PixelFormat.RGBA_8888, w, h)
                        if (firstChange) {
                            android.util.Log.d("odin2c", "KICK FIRE(tex) -> afterInit")
                            afterInit()
                            firstChange = false
                        }
                    }

                    surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                        override fun onSurfaceTextureAvailable(st: SurfaceTexture, w: Int, h: Int) {
                            fireAvailable(st, w, h)
                        }

                        override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, w: Int, h: Int) {
                            curHolder?.let {
                                holderCallback.surfaceChanged(it, android.graphics.PixelFormat.RGBA_8888, w, h)
                            }
                        }

                        override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                            curHolder?.let {
                                holderCallback.surfaceDestroyed(it)
                                it.release()
                            }
                            curHolder = null
                            return true
                        }

                        override fun onSurfaceTextureUpdated(st: SurfaceTexture) {}
                    }

                    // Safety: if the texture was already available before the
                    // listener was set, deliver the event via retry loop.
                    val retryTex = object : Runnable {
                        override fun run() {
                            if (firstChange && isAvailable) {
                                val st = surfaceTexture
                                if (st != null) {
                                    fireAvailable(st, width, height)
                                    return
                                }
                            }
                            if (firstChange && isAttachedToWindow) {
                                postDelayed(this, 300)
                            }
                        }
                    }
                    postDelayed(retryTex, 300)
                }
            })
    } else {
        AndroidView(
            modifier = modifier,
            factory = { context ->
                SurfaceView(context).apply {
                    var firstChange = true

                    setOnTouchListener(CanvasOnTouchListener(isTV))

                    holder.addCallback(holderCallback)

                    holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceChanged(
                            holder: SurfaceHolder, format: Int, width: Int, height: Int
                        ) {
                            if (firstChange) {
                                afterInit()
                                firstChange = false
                            }
                        }

                        override fun surfaceCreated(holder: SurfaceHolder) {}

                        override fun surfaceDestroyed(holder: SurfaceHolder) {}
                    })
                }
            })
    }
}

@Composable
private fun EmulationQuitConfirmationDialog(onQuit: () -> Unit, onDismiss: () -> Unit) {
    AlertDialog(
        title = { Text(tr("Exit confirmation")) },
        text = { Text(tr("Are you sure you want to exit?")) },
        confirmButton = { TextButton(onClick = onQuit) { MaterialButtonIconText(R.drawable.ic_check, tr("Yes")) } },
        dismissButton = { TextButton(onClick = onDismiss) { MaterialButtonIconText(R.drawable.ic_close, tr("No")) } },
        onDismissRequest = onDismiss,
    )
}

@Composable
private fun EmulationLoadingDialog() {
    AlertDialog(
        title = { Text(tr("Initializing emulation")) },
        text = { LinearProgressIndicator(modifier = Modifier.fillMaxWidth()) },
        confirmButton = {},
        onDismissRequest = {},
    )
}

@Composable
private fun EmulationErrorDialog(error: NativeError, onQuit: () -> Unit) {
    val errorMessage = remember(error) {
        when (error) {
            is NativeError.SystemInitializationError -> tr("Failed to initialize")

            is NativeError.RendererInitializationError ->
                tr("Failed creating renderer: {0}", error.message)

            is NativeError.SurfaceCreationError -> tr("Failed creating surface: {0}", error.message)

            NativeError.GameFilesNotFoundError -> tr("Unable to launch game because the base files were not found.")
            NativeError.NoDiscKeysError -> tr("Could not decrypt title. Make sure that keys.txt contains the correct disc key for this title.")
            NativeError.NoTitleTikError -> tr("Could not decrypt title because title.tik is missing.")
            is NativeError.UnknownTilePrepareError ->
                tr("Unable to launch game\nPath: {0}", error.launchPath)

            NativeError.LaunchingTitleError -> tr("Failed to launch title")
        }
    }
    AlertDialog(
        title = { Text(tr("Error")) },
        text = { Text(errorMessage) },
        confirmButton = { TextButton(onClick = onQuit) { MaterialButtonIconText(R.drawable.ic_logout, tr("Quit")) } },
        onDismissRequest = {},
    )
}

// OE349odin2f: minimal SurfaceHolder bridging a TextureView SurfaceTexture
// into the existing SurfaceHolder.Callback plumbing.
private class TextureSurfaceHolder(private val st: SurfaceTexture, private val w: Int, private val h: Int) : SurfaceHolder {
    private var surf: Surface? = null

    override fun getSurface(): Surface {
        val s = surf
        if (s != null && s.isValid) return s
        val ns = Surface(st)
        surf = ns
        return ns
    }

    fun release() {
        surf?.release()
        surf = null
    }

    fun getTexture(): SurfaceTexture = st
    override fun isCreating(): Boolean = false
    override fun setFormat(format: Int) {}
    override fun setFixedSize(width: Int, height: Int) {}
    override fun setSizeFromLayout() {}
    override fun setKeepScreenOn(keepScreenOn: Boolean) {}
    override fun setType(type: Int) {}
    override fun addCallback(callback: SurfaceHolder.Callback) {}
    override fun removeCallback(callback: SurfaceHolder.Callback) {}
    override fun getSurfaceFrame(): android.graphics.Rect =
        android.graphics.Rect(0, 0, w, h)

    override fun lockCanvas(): android.graphics.Canvas = throw UnsupportedOperationException()
    override fun lockCanvas(dirty: android.graphics.Rect): android.graphics.Canvas =
        throw UnsupportedOperationException()

    override fun unlockCanvasAndPost(canvas: android.graphics.Canvas) {}
}

