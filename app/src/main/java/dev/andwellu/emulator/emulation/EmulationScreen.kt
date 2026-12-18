package dev.andwellu.emulator.emulation

import android.annotation.SuppressLint
import android.graphics.Bitmap
import android.graphics.Paint
import android.graphics.RadialGradient
import android.graphics.Shader
import android.graphics.SurfaceTexture
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.TextureView
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues

import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.displayCutout
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.systemGestureExclusion
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.wrapContentHeight
import androidx.compose.foundation.layout.wrapContentSize
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Checkbox
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.DrawerValue
import androidx.compose.material3.FilledIconButton
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ModalDrawerSheet
import androidx.compose.material3.ModalNavigationDrawer
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Slider
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.minimumInteractiveComponentSize
import androidx.compose.material3.rememberDrawerState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableLongStateOf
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
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.unit.DpRect
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.Dp

import android.os.SystemClock
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.zIndex
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.viewmodel.MutableCreationExtras
import androidx.lifecycle.viewmodel.compose.viewModel
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.MaterialButtonIconText
import dev.andwellu.emulator.common.settings.GamePadCorner
import dev.andwellu.emulator.common.settings.GamePadDrawerSide
import dev.andwellu.emulator.common.settings.GamePadLayoutMode
import dev.andwellu.emulator.common.settings.HotkeyAction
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
import dev.andwellu.emulator.nativeinterface.NativeSettings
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
    val drawerWidthFraction by viewModel.gamePadDrawerWidthFraction.collectAsState()
    val diagonalWidthFraction by viewModel.gamePadDiagonalWidthFraction.collectAsState()
    val menuOpen = drawerState.isOpen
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
                        onSetGamePadLayoutMode = viewModel::setGamePadLayoutMode,
                        onSetGamePadCorner = viewModel::setGamePadCorner,
                        onSetGamePadDrawerSide = viewModel::setGamePadDrawerSide,
                        onSetGamePadBackgroundBlur = viewModel::setGamePadBackgroundBlurEnabled,
                        drawerWidthFraction = drawerWidthFraction,
                        diagonalWidthFraction = diagonalWidthFraction,
                        onWidthFractionChange = viewModel::setGamePadWidthFraction,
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
            settingsReady = sideMenuState.isSettingsLoaded,
            menuOpen = menuOpen,
            diagonalWidthFraction = diagonalWidthFraction,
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

        // EDGE_DRAWER: the drawer lives above the virtual-button overlay. Composed after it on
        // purpose: Compose hit-testing picks the later sibling, so touches on the open pad reach
        // the pad and not the buttons underneath.
        // created only after the stored settings are applied so the TV surface exists first
        // (sibling SurfaceViews stack in creation order; the pad must end up above the TV)
        if (sideMenuState.isSettingsLoaded && sideMenuState.isPadVisible && sideMenuState.gamePadLayoutMode == GamePadLayoutMode.EDGE_DRAWER) {
            EdgeDrawerOverlay(
                side = sideMenuState.gamePadDrawerSide,
                menuOpen = menuOpen,
                widthFraction = drawerWidthFraction ?: GAMEPAD_DRAWER_DEFAULT_FRACTION,
                padHolderCallback = viewModel.padHolderCallback,
            )
        }

        // Screen-level performance panel: stays pinned to the physical screen's top-left corner
        // (not the TV window's) and is drawn in the Compose layer, so the blurred backdrop's
        // TV-surface PixelCopy only sees the game picture and never bakes the panel into the blur.
        if (sideMenuState.isSettingsLoaded && isEmulationInitialized && sideMenuState.isPerformanceOverlayVisible) {
            PerformanceOverlay()
        }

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
    drawerWidthFraction: Float?,
    diagonalWidthFraction: Float?,
    updateState: (SideMenuState) -> Unit,
    onSetGamePadLayoutMode: (GamePadLayoutMode) -> Unit,
    onSetGamePadCorner: (GamePadCorner) -> Unit,
    onSetGamePadDrawerSide: (GamePadDrawerSide) -> Unit,
    onSetGamePadBackgroundBlur: (Boolean) -> Unit,
    onWidthFractionChange: (GamePadLayoutMode, Float) -> Unit,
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
        // GamePad layout: switched live (the surfaces are re-laid out immediately).
        // While this menu is open the pad is shown as a preview on the right so the
        // size slider below can be seen next to it.
        CheckboxItem(
            label = tr("Edge drawer"),
            iconRes = R.drawable.ic_picture_in_picture_alt,
            checked = sideMenuState.gamePadLayoutMode == GamePadLayoutMode.EDGE_DRAWER,
            onCheckedChange = { checked -> if (checked) onSetGamePadLayoutMode(GamePadLayoutMode.EDGE_DRAWER) },
        )
        CheckboxItem(
            label = tr("Diagonal split"),
            iconRes = R.drawable.ic_aspect_ratio,
            checked = sideMenuState.gamePadLayoutMode == GamePadLayoutMode.DIAGONAL_SPLIT,
            onCheckedChange = { checked -> if (checked) onSetGamePadLayoutMode(GamePadLayoutMode.DIAGONAL_SPLIT) },
        )
        if (sideMenuState.gamePadLayoutMode == GamePadLayoutMode.EDGE_DRAWER) {
            Text(
                text = tr("GamePad side"),
                style = MaterialTheme.typography.titleSmall,
                modifier = Modifier.padding(start = 16.dp, top = 8.dp, bottom = 4.dp),
            )
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 8.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                for ((choice, label) in listOf(
                    GamePadDrawerSide.LEFT to tr("Left drawer"),
                    GamePadDrawerSide.RIGHT to tr("Right drawer"),
                )) {
                    val selected = choice == sideMenuState.gamePadDrawerSide
                    FilledTonalButton(
                        onClick = { onSetGamePadDrawerSide(choice) },
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(horizontal = 4.dp, vertical = 4.dp),
                        colors = ButtonDefaults.filledTonalButtonColors(
                            containerColor = if (selected) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.surfaceVariant,
                            contentColor = if (selected) MaterialTheme.colorScheme.onPrimary else MaterialTheme.colorScheme.onSurfaceVariant,
                        ),
                    ) {
                        Text(text = label, fontSize = 11.sp, maxLines = 1)
                    }
                }
            }
        } else {
            Text(
                text = tr("GamePad corner"),
                style = MaterialTheme.typography.titleSmall,
                modifier = Modifier.padding(start = 16.dp, top = 8.dp, bottom = 4.dp),
            )
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 8.dp),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                for (corner in GamePadCorner.entries) {
                    val selected = corner == sideMenuState.gamePadCorner
                    FilledTonalButton(
                        onClick = { onSetGamePadCorner(corner) },
                        modifier = Modifier.weight(1f),
                        contentPadding = PaddingValues(horizontal = 4.dp, vertical = 4.dp),
                        colors = ButtonDefaults.filledTonalButtonColors(
                            containerColor = if (selected) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.surfaceVariant,
                            contentColor = if (selected) MaterialTheme.colorScheme.onPrimary else MaterialTheme.colorScheme.onSurfaceVariant,
                        ),
                    ) {
                        Text(text = gamePadCornerToString(corner), fontSize = 11.sp, maxLines = 1)
                    }
                }
            }
        }

        // size of the pad in the current layout (drawer: 30..65% of the width, diagonal: 15..50%)
        val isDrawer = sideMenuState.gamePadLayoutMode == GamePadLayoutMode.EDGE_DRAWER
        val minFraction = if (isDrawer) GAMEPAD_DRAWER_MIN_FRACTION else GAMEPAD_DIAGONAL_MIN_FRACTION
        val maxFraction = if (isDrawer) GAMEPAD_DRAWER_MAX_FRACTION else GAMEPAD_DIAGONAL_MAX_FRACTION
        val defaultFraction = if (isDrawer) GAMEPAD_DRAWER_DEFAULT_FRACTION else GAMEPAD_DIAGONAL_DEFAULT_FRACTION
        val currentFraction = (if (isDrawer) drawerWidthFraction else diagonalWidthFraction) ?: defaultFraction
        Row(verticalAlignment = Alignment.CenterVertically) {
            Icon(
                painter = painterResource(R.drawable.ic_resize),
                contentDescription = null,
                modifier = Modifier
                    .padding(end = 4.dp)
                    .size(16.dp),
            )
            Text(
                text = "${tr("GamePad size")}  ${(currentFraction.coerceIn(minFraction, maxFraction) * 100f).roundToInt()}%",
                fontSize = 14.sp,
            )
        }
        Slider(
            value = currentFraction.coerceIn(minFraction, maxFraction),
            onValueChange = { onWidthFractionChange(sideMenuState.gamePadLayoutMode, it) },
            valueRange = minFraction..maxFraction,
            modifier = Modifier
                .width(240.dp)
                .padding(start = 8.dp, bottom = 8.dp),
        )

        CheckboxItem(
            label = tr("Blurred background"),
            iconRes = R.drawable.ic_blur_on,
            checked = sideMenuState.isGamePadBackgroundBlurEnabled,
            onCheckedChange = onSetGamePadBackgroundBlur,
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

private fun gamePadCornerToString(corner: GamePadCorner) = when (corner) {
    GamePadCorner.TOP_LEFT -> tr("Top left")
    GamePadCorner.TOP_RIGHT -> tr("Top right")
    GamePadCorner.BOTTOM_LEFT -> tr("Bottom left")
    GamePadCorner.BOTTOM_RIGHT -> tr("Bottom right")
}

/**
 * Soft drop shadow around a picture window (TV / GamePad) floating on the backdrop.
 *
 * The shadow is rasterized once into a small ARGB bitmap (Android Canvas gradients) and drawn
 * as an Image. Material/Compose gradient brushes + a graphicsLayer alpha on this Android 10
 * PowerVR device rendered as a transparent rectangle that cut a bright hole through the side
 * menu scrim (looked like a second small screen behind the pad), so the shadow no longer uses
 * Compose brushes or a layer: the Image alpha comes from the draw paint instead.
 */
@Composable
private fun WindowShadow(
    left: Dp,
    top: Dp,
    width: Dp,
    height: Dp,
    radius: Dp = 20.dp,
    alpha: Float = 1f,
) {
    val density = LocalDensity.current
    val fullW = with(density) { (width + radius * 2).toPx() }.roundToInt().coerceAtLeast(2)
    val fullH = with(density) { (height + radius * 2).toPx() }.roundToInt().coerceAtLeast(2)
    val rPx = with(density) { radius.toPx() }
    val shadowBitmap = remember(fullW, fullH, rPx) {
        val scale = (512f / maxOf(fullW, fullH)).coerceAtMost(1f)
        val bw = (fullW * scale).roundToInt().coerceAtLeast(2)
        val bh = (fullH * scale).roundToInt().coerceAtLeast(2)
        createWindowShadowBitmap(bw, bh, rPx * scale)
    }
    // An ImageView (not a Compose Image/graphicsLayer) so the shadow goes through the normal
    // View canvas: the hardware driver ignores the translucent black inside Compose-drawn
    // bitmaps/layers here and the rectangle only showed up as a patch cut out of the scrim.
    AndroidView(
        modifier = Modifier
            .offset(x = left - radius, y = top - radius)
            // wrapContentSize(unbounded) keeps the oversized shadow anchored to the window's
            // top-left instead of being centered into the parent by requiredSize: the centered
            // placement plus offset shifted the whole shadow up-left by one radius and made a
            // faint rectangle peek out around the drawer pad.
            .wrapContentSize(Alignment.TopStart, unbounded = true)
            .size(width + radius * 2, height + radius * 2),
        factory = { context ->
            android.widget.ImageView(context).apply {
                scaleType = android.widget.ImageView.ScaleType.FIT_XY
                setImageBitmap(shadowBitmap)
                this.alpha = alpha.coerceIn(0f, 1f)
            }
        },
        update = { view ->
            val current = (view.drawable as? android.graphics.drawable.BitmapDrawable)?.bitmap
            if (current !== shadowBitmap) view.setImageBitmap(shadowBitmap)
            view.alpha = alpha.coerceIn(0f, 1f)
        },
    )
}

/** Rasterizes the window shadow: transparent in the window body, soft black falloff outside. */
private fun createWindowShadowBitmap(widthPx: Int, heightPx: Int, radiusPx: Float): Bitmap {
    val bitmap = Bitmap.createBitmap(widthPx, heightPx, Bitmap.Config.ARGB_8888)
    val canvas = android.graphics.Canvas(bitmap)
    val w = widthPx.toFloat()
    val h = heightPx.toFloat()
    val r = radiusPx.coerceIn(0f, minOf(w, h) / 2f)
    if (r <= 0f) return bitmap
    val edge = android.graphics.Color.argb(158, 0, 0, 0) // 62% black at the window edge
    val clear = android.graphics.Color.argb(0, 0, 0, 0)
    val paint = Paint(Paint.ANTI_ALIAS_FLAG)

    // top / bottom / left / right bands: fade from the window edge outwards
    paint.shader = android.graphics.LinearGradient(0f, 0f, 0f, r, clear, edge, Shader.TileMode.CLAMP)
    canvas.drawRect(r, 0f, w - r, r, paint)
    paint.shader = android.graphics.LinearGradient(0f, h - r, 0f, h, edge, clear, Shader.TileMode.CLAMP)
    canvas.drawRect(r, h - r, w - r, h, paint)
    paint.shader = android.graphics.LinearGradient(0f, 0f, r, 0f, clear, edge, Shader.TileMode.CLAMP)
    canvas.drawRect(0f, r, r, h - r, paint)
    paint.shader = android.graphics.LinearGradient(w - r, 0f, w, 0f, edge, clear, Shader.TileMode.CLAMP)
    canvas.drawRect(w - r, r, w, h - r, paint)

    // corners: radial falloff from the window corner
    fun corner(cx: Float, cy: Float, l: Float, t: Float, rt: Float, b: Float) {
        paint.shader = RadialGradient(cx, cy, r, edge, clear, Shader.TileMode.CLAMP)
        canvas.drawRect(l, t, rt, b, paint)
    }
    corner(r, r, 0f, 0f, r, r)
    corner(w - r, r, w - r, 0f, w, r)
    corner(r, h - r, 0f, h - r, r, h)
    corner(w - r, h - r, w - r, h - r, w, h)
    return bitmap
}

/**
 * Screen-level performance panel. Reads the formatted stats from native (same values and
 * visibility toggles as the ImGui panel) and draws it in the Compose window layer at the
 * physical screen's top-left corner. It never moves with the TV window and is not part of
 * the TV surface, so PixelCopy used by [BlurredBackdrop] cannot capture or blur it.
 */
@Composable
private fun PerformanceOverlay() {
    var statsText by remember { mutableStateOf("") }
    var textScalePercent by remember { mutableIntStateOf(100) }
    LaunchedEffect(Unit) {
        while (true) {
            statsText = runCatching { NativeSettings.getPerformanceOverlayText() }.getOrDefault("")
            textScalePercent = runCatching { NativeSettings.getOverlayTextScalePercentage() }.getOrDefault(100)
            delay(200)
        }
    }
    if (statsText.isNotEmpty()) {
        val fontSize = 14f * textScalePercent / 100f
        Box(modifier = Modifier.fillMaxSize()) {
            Text(
                text = statsText,
                color = Color.White,
                fontFamily = FontFamily.Default,
                fontSize = fontSize.sp,
                lineHeight = (fontSize * 1.2f).sp,
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(start = 8.dp, top = 8.dp)
                    .background(Color.Black.copy(alpha = 0.65f))
                    .padding(horizontal = 8.dp, vertical = 4.dp),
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
    settingsReady: Boolean,
    menuOpen: Boolean,
    diagonalWidthFraction: Float?,
    mainHolderCallback: SurfaceHolder.Callback,
    padHolderCallback: SurfaceHolder.Callback,
    onInitializeEmulation: () -> Unit
) {
    if (!settingsReady) {
        // wait for the stored settings before creating any surface
        return
    }

    val layoutMode = sideMenuState.gamePadLayoutMode
    // OE359: do not gate the pad window on the native DRC pixel probe here. That probe only
    // validates while the pad has a real swapchain; on devices that render the GamePad into a
    // TextureView (API <= 30, e.g. Odin) it never validates, so the diagonal split silently
    // degraded to "TV only, no GamePad". The edge drawer already shows the pad whenever it is
    // enabled, and this keeps the two layouts consistent.
    val showPad = sideMenuState.isPadVisible
    // While the side menu is open the diagonal layout previews the pad at the bottom-right,
    // whatever corner the user picked, so the size slider can be seen next to it.
    val corner = if (menuOpen) GamePadCorner.BOTTOM_RIGHT else sideMenuState.gamePadCorner

    // surfaces whose content feeds the blurred backdrop
    var tvView by remember { mutableStateOf<View?>(null) }
    var movieView by remember { mutableStateOf<View?>(null) }
    var movieActive by remember { mutableStateOf(false) }

    BoxWithConstraints(modifier = Modifier.fillMaxSize().background(Color.Black)) {
        val density = LocalDensity.current
        // diagonal split keeps the two picture windows inside the cutout-safe area while the
        // blurred backdrop reaches the physical edges; edge drawer keeps the TV window centred
        // on the screen and avoids the cutout only when the centred box would touch it
        val cutout = WindowInsets.displayCutout
        val cutoutLeft = with(density) { cutout.getLeft(this, LayoutDirection.Ltr).toDp() }
        val cutoutTop = with(density) { cutout.getTop(this).toDp() }
        val cutoutRight = with(density) { cutout.getRight(this, LayoutDirection.Ltr).toDp() }
        val cutoutBottom = with(density) { cutout.getBottom(this).toDp() }
        val safeWidth = (maxWidth - cutoutLeft - cutoutRight).coerceAtLeast(1.dp)
        val safeHeight = (maxHeight - cutoutTop - cutoutBottom).coerceAtLeast(1.dp)
        val useSafeArea = layoutMode == GamePadLayoutMode.DIAGONAL_SPLIT && showPad
        val areaLeft = if (useSafeArea) cutoutLeft else 0.dp
        val areaTop = if (useSafeArea) cutoutTop else 0.dp
        val areaWidth = if (useSafeArea) safeWidth else maxWidth
        val areaHeight = if (useSafeArea) safeHeight else maxHeight
        val diagonalLayout = if (useSafeArea) {
            computeDiagonalLayout(areaWidth, areaHeight, corner, diagonalWidthFraction ?: GAMEPAD_DIAGONAL_DEFAULT_FRACTION)
        } else {
            null
        }

        // One blurred copy of the live picture over the whole physical screen. In EDGE_DRAWER
        // it fills the bars beside the 16:9 TV window; in DIAGONAL_SPLIT it fills the free
        // quadrants. When the switch is off the layer is transparent and the root black shows.
        BlurredBackdrop(
            enabled = sideMenuState.isGamePadBackgroundBlurEnabled,
            sourceProvider = { if (movieActive) (movieView ?: tvView) else tvView },
        )

        val centredTv = centredTvWindow(maxWidth, maxHeight, cutoutLeft, cutoutTop, safeWidth, safeHeight)
        val tvLeft = diagonalLayout?.tvLeft ?: centredTv.left
        val tvTop = diagonalLayout?.tvTop ?: centredTv.top
        val tvWidth = diagonalLayout?.tvWidth ?: centredTv.width
        val tvHeight = diagonalLayout?.tvHeight ?: centredTv.height

        Box(
            modifier = Modifier
                .offset(x = areaLeft, y = areaTop)
                .size(areaWidth, areaHeight),
        ) {
            val tvModifier = Modifier
                .offset(x = tvLeft, y = tvTop)
                .size(tvWidth, tvHeight)
            WindowShadow(left = tvLeft, top = tvTop, width = tvWidth, height = tvHeight)
            EmulationSurface(
                modifier = tvModifier,
                isTV = true,
                holderCallback = mainHolderCallback,
                afterInit = { onInitializeEmulation() },
                onViewCreated = { tvView = it },
            )
            // OE352: movie direct-output overlay. Sits above the emulator surface and is
            // expanded only while the decoder is actually presenting frames into it.
            LaunchedEffect(Unit) {
                // OE359: poll at refresh rate while a movie is up so the overlay tracks the
                // decoder within a frame or two, and hide only after three inactive polls so
                // a movie resuming on the same session (H264DECEEnd -> H264DECBegin) does not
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
                MovieOverlaySurface(
                    active = movieActive,
                    tvBounds = DpRect(tvLeft, tvTop, tvLeft + tvWidth, tvTop + tvHeight),
                    onViewCreated = { movieView = it },
                )
            }
            if (diagonalLayout != null) {
                val padModifier = Modifier
                    .offset(x = diagonalLayout.padLeft, y = diagonalLayout.padTop)
                    .size(diagonalLayout.padWidth, diagonalLayout.padHeight)
                WindowShadow(
                    left = diagonalLayout.padLeft,
                    top = diagonalLayout.padTop,
                    width = diagonalLayout.padWidth,
                    height = diagonalLayout.padHeight,
                )
                EmulationSurface(
                    modifier = padModifier,
                    isTV = false,
                    holderCallback = padHolderCallback,
                )
            }
        }
    }
}

private data class TvWindow(
    val left: Dp,
    val top: Dp,
    val width: Dp,
    val height: Dp,
)

/** 16:9 TV window centred on screen, nudged into the cutout-safe area only if it overlaps it. */
private fun centredTvWindow(
    screenWidth: Dp,
    screenHeight: Dp,
    safeLeft: Dp,
    safeTop: Dp,
    safeWidth: Dp,
    safeHeight: Dp,
): TvWindow {
    var width = screenWidth
    var height = width * 9f / 16f
    if (height > screenHeight) {
        height = screenHeight
        width = height * 16f / 9f
    }
    var left = (screenWidth - width) / 2
    var top = (screenHeight - height) / 2
    val overlapsCutout = left < safeLeft || top < safeTop ||
        left + width > safeLeft + safeWidth || top + height > safeTop + safeHeight
    if (overlapsCutout) {
        width = safeWidth
        height = width * 9f / 16f
        if (height > safeHeight) {
            height = safeHeight
            width = height * 16f / 9f
        }
        left = safeLeft + (safeWidth - width) / 2
        top = safeTop + (safeHeight - height) / 2
    }
    return TvWindow(left, top, width, height)
}

private const val GAMEPAD_DRAWER_DEFAULT_FRACTION = 0.42f
private const val GAMEPAD_DRAWER_MIN_FRACTION = 0.30f
private const val GAMEPAD_DRAWER_MAX_FRACTION = 0.65f
private const val GAMEPAD_DIAGONAL_DEFAULT_FRACTION = 0.27f
private const val GAMEPAD_DIAGONAL_MIN_FRACTION = 0.15f
// never larger than the TV box (TV width = screen width - pad width)
private const val GAMEPAD_DIAGONAL_MAX_FRACTION = 0.5f

/** TV box and GamePad box of the diagonal split (dp). The GamePad is docked to one screen corner, the TV to the opposite one. */
private data class DiagonalLayout(
    val padLeft: Dp,
    val padTop: Dp,
    val padWidth: Dp,
    val padHeight: Dp,
    val tvLeft: Dp,
    val tvTop: Dp,
    val tvWidth: Dp,
    val tvHeight: Dp,
)

private fun computeDiagonalLayout(
    screenWidth: Dp,
    screenHeight: Dp,
    corner: GamePadCorner,
    padFraction: Float,
): DiagonalLayout {
    val maxPadWidth = minOf(screenWidth * GAMEPAD_DIAGONAL_MAX_FRACTION, screenHeight * 0.6f * 16f / 9f)
    val padWidth = (screenWidth * padFraction).coerceIn(screenWidth * GAMEPAD_DIAGONAL_MIN_FRACTION, maxPadWidth)
    val padHeight = padWidth * 9f / 16f
    // the TV fills the rest of the width so both boxes share one vertical boundary;
    // it is capped to the screen height (the backdrop shows below it when that happens)
    var tvWidth = screenWidth - padWidth
    var tvHeight = tvWidth * 9f / 16f
    if (tvHeight > screenHeight) {
        tvHeight = screenHeight
        tvWidth = tvHeight * 16f / 9f
    }
    val padLeft = if (corner == GamePadCorner.TOP_LEFT || corner == GamePadCorner.BOTTOM_LEFT) 0.dp else screenWidth - padWidth
    val padTop = if (corner == GamePadCorner.TOP_LEFT || corner == GamePadCorner.TOP_RIGHT) 0.dp else screenHeight - padHeight
    val tvLeft = if (corner == GamePadCorner.TOP_LEFT || corner == GamePadCorner.BOTTOM_LEFT) screenWidth - tvWidth else 0.dp
    val tvTop = if (corner == GamePadCorner.TOP_LEFT || corner == GamePadCorner.TOP_RIGHT) screenHeight - tvHeight else 0.dp
    return DiagonalLayout(
        padLeft = padLeft,
        padTop = padTop,
        padWidth = padWidth,
        padHeight = padHeight,
        tvLeft = tvLeft,
        tvTop = tvTop,
        tvWidth = tvWidth,
        tvHeight = tvHeight,
    )
}

/**
 * Low-resolution, continuously refreshed copy of the TV (or movie) surface, scaled over the
 * whole screen and blurred on the GPU (RenderEffect). One small PixelCopy per ~70ms, no
 * main-thread pixel work, nothing blocks the game; if a copy fails the last frame is kept.
 */
@Composable
private fun BlurredBackdrop(enabled: Boolean, sourceProvider: () -> View?, modifier: Modifier = Modifier) {
    val imageViewState = remember { mutableStateOf<android.widget.ImageView?>(null) }
    AndroidView(
        modifier = modifier.fillMaxSize(),
        factory = { context ->
            android.widget.ImageView(context).apply {
                scaleType = android.widget.ImageView.ScaleType.CENTER_CROP
                if (android.os.Build.VERSION.SDK_INT >= 31) {
                    setRenderEffect(
                        android.graphics.RenderEffect.createBlurEffect(
                            48f, 48f, android.graphics.Shader.TileMode.CLAMP,
                        ),
                    )
                }
                alpha = if (enabled) 1f else 0f
                imageViewState.value = this
            }
        },
    )
    LaunchedEffect(enabled) {
        imageViewState.value?.alpha = if (enabled) 1f else 0f
        if (!enabled) return@LaunchedEffect
        val mainHandler = android.os.Handler(android.os.Looper.getMainLooper())
        // tiny bitmap: bilinear upscaling blurs it further for free on API < 31
        val bitmap = android.graphics.Bitmap.createBitmap(96, 54, android.graphics.Bitmap.Config.ARGB_8888)
        var copyInProgress = false
        while (true) {
            val view = sourceProvider()
            if (view is SurfaceView) {
                if (!copyInProgress && view.holder?.surface?.isValid == true) {
                    copyInProgress = true
                    try {
                        android.view.PixelCopy.request(
                            view, bitmap,
                            { result ->
                                copyInProgress = false
                                if (result == android.view.PixelCopy.SUCCESS) {
                                    imageViewState.value?.setImageBitmap(bitmap)
                                }
                            },
                            mainHandler,
                        )
                    } catch (_: Exception) {
                        copyInProgress = false
                    }
                }
            } else if (view is TextureView && view.isAvailable) {
                // Odin (API 29) renders the TV into a TextureView; copy its current frame at
                // the tiny backdrop resolution. The 96x54 bitmap upscaled to full screen is
                // the blur on API < 31, and it only contains the TV picture (never Compose
                // overlays such as the performance panel).
                try {
                    val copied = view.getBitmap(bitmap)
                    if (copied != null) {
                        imageViewState.value?.setImageBitmap(copied)
                    }
                } catch (_: Exception) {
                }
            }
            delay(70)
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
private fun MovieOverlaySurface(active: Boolean, tvBounds: DpRect?, onViewCreated: (View) -> Unit) {
    // The emulator letterboxes the TV image to 16:9 inside its own surface, and a
    // SurfaceView stretches whatever the codec renders to its bounds. So the overlay
    // has to be the same 16:9 box as the TV picture: centred and full height normally,
    // or exactly the TV box of the diagonal split.
    val sizeModifier = if (!active) {
        Modifier.size(1.dp)
    } else if (tvBounds != null) {
        Modifier
            .offset(x = tvBounds.left, y = tvBounds.top)
            .size(tvBounds.right - tvBounds.left, tvBounds.bottom - tvBounds.top)
    } else {
        Modifier.fillMaxHeight().aspectRatio(16f / 9f)
    }
    val alignCenter = tvBounds == null
    Box(
        modifier = Modifier.fillMaxSize(),
        contentAlignment = if (alignCenter) Alignment.Center else Alignment.TopStart,
    ) {
        AndroidView(
            modifier = sizeModifier,
            factory = { context ->
                SurfaceView(context).apply {
                    onViewCreated(this)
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

private const val PAD_DRAWER_AUTO_COLLAPSE_MS = 3500L

/**
 * EDGE_DRAWER: the TV stays full screen. The GamePad surface is kept alive but parked just
 * outside the chosen screen edge; a tab with an arrow on that edge slides it in, and it slides
 * back by itself after a few seconds without touch inside the pad. The pad SurfaceView is never
 * recreated while the drawer opens/closes, so no swapchain churn or input rebinding happens.
 * The pad shows the game picture only: no controls, no stats. The arrow always points where the
 * pad will move when the tab is tapped (towards the screen centre when closed, towards the edge
 * when open). While the side menu is open the drawer is held open on the right as a preview.
 */
@Composable
private fun EdgeDrawerOverlay(
    side: GamePadDrawerSide,
    menuOpen: Boolean,
    widthFraction: Float,
    padHolderCallback: SurfaceHolder.Callback,
) {
    BoxWithConstraints(
        modifier = Modifier
            .fillMaxSize()
            .windowInsetsPadding(WindowInsets.displayCutout),
    ) {
        val density = LocalDensity.current
        val onRight = if (menuOpen) true else side == GamePadDrawerSide.RIGHT
        val tabWidth = 22.dp
        val tabHeight = 88.dp
        val padWidth = maxWidth * widthFraction.coerceIn(GAMEPAD_DRAWER_MIN_FRACTION, GAMEPAD_DRAWER_MAX_FRACTION)
        val padHeight = (padWidth * 9f / 16f).coerceAtMost(maxHeight)
        val padWidthUsed = padHeight * 16f / 9f
        val padTop = ((maxHeight - padHeight) / 2).coerceAtLeast(0.dp)
        // open: the pad's inner edge sits next to the tab; closed: fully beyond the screen edge
        val padLeftOpen = if (onRight) (maxWidth - padWidthUsed - tabWidth).coerceAtLeast(0.dp) else tabWidth
        val padLeftClosed = if (onRight) maxWidth else -padWidthUsed
        val tabLeftClosed = if (onRight) (maxWidth - tabWidth).coerceAtLeast(0.dp) else 0.dp
        val tabLeftOpen = if (onRight) (padLeftOpen - tabWidth).coerceAtLeast(0.dp) else padLeftOpen + padWidthUsed

        var userExpanded by rememberSaveable { mutableStateOf(false) }
        val expanded = menuOpen || userExpanded
        var pointerDownInPad by remember { mutableStateOf(false) }
        var lastPadTouchMs by remember { mutableLongStateOf(0L) }
        val slide by animateFloatAsState(
            targetValue = if (expanded) 0f else 1f,
            animationSpec = tween(durationMillis = 240),
            label = "padDrawerSlide",
        )
        if (android.os.Build.VERSION.SDK_INT <= 30) {
            // 只在抽屉完全移出屏幕后暂停呈现，展开前先恢复，避免动画中显示旧画面。
            val presentPad = expanded || slide < 0.999f
            LaunchedEffect(presentPad) {
                NativeEmulation.setPadPresentationVisible(presentPad)
            }
            DisposableEffect(Unit) {
                onDispose { NativeEmulation.setPadPresentationVisible(true) }
            }
        }
        val padLeftPx = with(density) { (padLeftOpen + (padLeftClosed - padLeftOpen) * slide).toPx() }
        val padTopPx = with(density) { padTop.toPx() }
        val tabLeftPx = with(density) { (tabLeftOpen + (tabLeftClosed - tabLeftOpen) * slide).toPx() }
        val tabTopPx = with(density) { ((maxHeight - tabHeight) / 2).toPx() }

        // auto-collapse: the timer restarts on every touch inside the pad and is paused while a
        // finger is still down there; the menu preview is never collapsed automatically
        LaunchedEffect(expanded) {
            if (expanded) lastPadTouchMs = SystemClock.uptimeMillis()
        }
        LaunchedEffect(expanded, lastPadTouchMs, pointerDownInPad, menuOpen) {
            if (expanded && !menuOpen && !pointerDownInPad) {
                delay(PAD_DRAWER_AUTO_COLLAPSE_MS)
                if (!menuOpen && !pointerDownInPad) userExpanded = false
            }
        }

        Box(
            modifier = Modifier
                .offset { IntOffset(padLeftPx.roundToInt(), padTopPx.roundToInt()) }
                .size(padWidthUsed, padHeight)
                .pointerInput(Unit) {
                    // observe only (Initial pass, nothing consumed): the pad SurfaceView below
                    // still receives every touch exactly as before
                    awaitEachGesture {
                        while (true) {
                            val event = awaitPointerEvent(PointerEventPass.Initial)
                            val pressed = event.changes.any { it.pressed }
                            if (pressed) {
                                pointerDownInPad = true
                                lastPadTouchMs = SystemClock.uptimeMillis()
                            } else if (pointerDownInPad) {
                                pointerDownInPad = false
                                lastPadTouchMs = SystemClock.uptimeMillis()
                            }
                            if (event.changes.all { !it.pressed }) break
                        }
                    }
                },
        ) {
            // Fade the shadow out as the pad parks off-screen; otherwise the 20dp halo that
            // extends past the closed pad would still peek in at the screen edge.
            WindowShadow(
                left = 0.dp,
                top = 0.dp,
                width = padWidthUsed,
                height = padHeight,
                alpha = (1f - slide).coerceIn(0f, 1f),
            )
            // TextureView instead of SurfaceView: the pad slides over the TV every animation
            // frame, and a subcomposited SurfaceView can leave a stale surface layer behind the
            // moving window (looks like a second small screen underneath). TextureView moves
            // atomically with the Compose window; the pad is small so the composition cost is
            // negligible.
            EmulationSurface(
                modifier = Modifier.fillMaxSize(),
                isTV = false,
                holderCallback = padHolderCallback,
                forceTextureView = true,
            )
        }

        // arrow tab: outside the pad, on the screen edge when closed and on the pad's TV-facing
        // side when open. The arrow points where the pad moves on tap.
        //
        // The hit area is deliberately wider than the visible pill and reaches ~20dp into the
        // screen. On Odin the system's own overlay panel (performance/settings swipe-in) owns
        // the outermost strip of the right edge, so a pill-only click target there never gets
        // the touch even though the tab is fully visible; extending the target inwards keeps
        // the right drawer usable without moving the pill off the edge.
        val tabHitExtra = 20.dp
        val tabHitExtraPx = with(density) { tabHitExtra.toPx() }
        Box(
            modifier = Modifier
                .offset {
                    IntOffset(
                        (tabLeftPx - if (onRight) tabHitExtraPx else 0f).roundToInt(),
                        tabTopPx.roundToInt(),
                    )
                }
                .size(tabWidth + tabHitExtra, tabHeight),
        ) {
            // invisible, wider tap target below the pill (a non-interactive sibling does not
            // consume the touch, so it reaches this clickable)
            Box(
                modifier = Modifier
                    .matchParentSize()
                    .systemGestureExclusion()
                    .clickable(enabled = !menuOpen) { userExpanded = !userExpanded },
            )
            Box(
                modifier = Modifier
                    .align(if (onRight) Alignment.CenterEnd else Alignment.CenterStart)
                    .size(tabWidth, tabHeight)
                    .background(
                        Color.White.copy(alpha = 0.55f),
                        if (onRight) RoundedCornerShape(topStart = 10.dp, bottomStart = 10.dp)
                        else RoundedCornerShape(topEnd = 10.dp, bottomEnd = 10.dp),
                    ),
                contentAlignment = Alignment.Center,
            ) {
                // closed -> towards the centre, open -> towards the edge
                val pointsLeft = if (onRight) !expanded else expanded
                Icon(
                    painter = painterResource(R.drawable.ic_chevron_right),
                    contentDescription = if (expanded) tr("Collapse GamePad") else tr("Expand GamePad"),
                    tint = Color.White,
                    modifier = Modifier
                        .size(16.dp)
                        .rotate(if (pointsLeft) 180f else 0f),
                )
            }
        }
    }
}

@Composable
@SuppressLint("ClickableViewAccessibility")
private fun EmulationSurface(
    modifier: Modifier,
    isTV: Boolean,
    holderCallback: SurfaceHolder.Callback,
    afterInit: () -> Unit = {},
    onViewCreated: (View) -> Unit = {},
    forceTextureView: Boolean = false,
) {
    if (forceTextureView || android.os.Build.VERSION.SDK_INT <= 30) {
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

                    // Let BlurredBackdrop read this texture (getBitmap) on API <= 30 too.
                    onViewCreated(this)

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

                    onViewCreated(this)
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

