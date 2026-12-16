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
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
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
import dev.andwellu.emulator.common.settings.GamePadPosition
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
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlin.math.roundToInt

@Composable
fun EmulationScreen(
    gamePath: String,
    setMotionSensorEnabled: (Boolean) -> Unit,
    setInputListeningEnabled: (Boolean) -> Unit,
    onQuit: () -> Unit,
    viewModel: EmulationViewModel = viewModel(
        factory = EmulationViewModel.Factory, extras = MutableCreationExtras().apply {
            set(EmulationViewModel.LAUNCH_PATH_KEY, gamePath)
        }),
) {
    val snackbarHostState = remember { SnackbarHostState() }
    val drawerState = rememberDrawerState(initialValue = DrawerValue.Closed)
    val scope = rememberCoroutineScope()
    var showQuitConfirmationDialog by remember { mutableStateOf(false) }
    var inputOverlayInputMode by rememberSaveable { mutableStateOf(DEFAULT) }
    var showEmulatedUSBDevices by remember { mutableStateOf(false) }

    val emulationError by viewModel.emulationError.collectAsState()
    val isEmulationInitialized by viewModel.isEmulationInitialized.collectAsState()
    val sideMenuState by viewModel.sideMenuState.collectAsState()
    val gamePadPosition by viewModel.gamePadPosition.collectAsState()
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

    LaunchedEffect(drawerState.isClosed) {
        setInputListeningEnabled(drawerState.isClosed)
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
            Button(onClick = onFinishClick) { Text(tr("Done")) }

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
    updateState: (SideMenuState) -> Unit,
    onSetInputOverlayEnabled: (Boolean) -> Unit,
    onShowEmulatedUSBDevices: () -> Unit,
    onEditInputOverlay: () -> Unit,
    onResetInputOverlay: () -> Unit,
    onQuit: () -> Unit,
) {
    CheckboxItem(
        label = tr("Enable motion"),
        checked = sideMenuState.isMotionEnabled,
        onCheckedChange = { updateState(sideMenuState.copy(isMotionEnabled = it)) },
    )

    CheckboxItem(
        label = tr("Replace TV with PAD"),
        checked = sideMenuState.isTVReplacedWithPad,
        onCheckedChange = { updateState(sideMenuState.copy(isTVReplacedWithPad = it)) },
    )

    CheckboxItem(
        label = tr("Show PAD"),
        checked = sideMenuState.isPadVisible,
        onCheckedChange = { updateState(sideMenuState.copy(isPadVisible = it)) },
    )

    TextButtonItem(
        label = tr("Emulated USB Devices"),
        onClick = onShowEmulatedUSBDevices,
    )

    CheckboxItem(
        label = tr("Show input overlay"),
        checked = sideMenuState.isInputOverlayVisible,
        onCheckedChange = { onSetInputOverlayEnabled(it) },
    )

    TextButtonItem(
        label = tr("Edit inputs"),
        enabled = sideMenuState.isInputOverlayVisible,
        onClick = onEditInputOverlay,
    )

    TextButtonItem(
        label = tr("Reset input overlay"),
        enabled = sideMenuState.isInputOverlayVisible,
        onClick = onResetInputOverlay,
    )

    TextButtonItem(
        label = tr("Exit"),
        onClick = onQuit,
    )
}

@Composable
private fun CheckboxItem(
    label: String,
    checked: Boolean,
    onCheckedChange: (Boolean) -> Unit,
    enabled: Boolean = true,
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
) {
    Text(
        text = label,
        modifier = Modifier
            .fillMaxWidth()
            .alpha(if (enabled) 1f else 0.6f)
            .clickable(enabled = enabled, onClick = onClick)
            .padding(8.dp)
            .heightIn(min = 48.dp)
            .wrapContentHeight(align = Alignment.CenterVertically),
        fontSize = 16.sp,
    )
}

@Composable
private fun EmulationSurfaces(
    sideMenuState: SideMenuState,
    gamePadPosition: GamePadPosition?,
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
            while (true) {
                movieActive = NativeEmulation.isMovieDirectActive()
                delay(50)
            }
        }
        MovieOverlaySurface(active = movieActive)
        if (sideMenuState.isPadVisible && padHasContent) {
            FloatingPadSurface(
                gamePadPosition = gamePadPosition,
                padHolderCallback = padHolderCallback,
            )
        }
    }
}

// OE352: overlay used by the movie decoder for direct output.
//
// The surface has to exist before the decoder is configured, and a surface that
// is GONE or INVISIBLE gives it up, so the view is kept alive permanently and
// simply shrunk to a single pixel while nothing is playing. At that size the
// overlay is not visible, and when the decoder starts presenting frames the poll
// above expands it within ~200ms.
//
// On Odin (Android 10, SDK <= 30) SurfaceView cannot be used here: any
// SurfaceView in the window blanks the main TextureView. Use a TextureView
// fed by a SurfaceTexture-backed Surface on that path instead.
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
        if (android.os.Build.VERSION.SDK_INT <= 30) {
            // On Odin Android 10 any SurfaceView in the window breaks the main
            // TextureView composition (the game renders white). Use another
            // TextureView fed by a SurfaceTexture-backed Surface instead.
            AndroidView(
                modifier = sizeModifier,
                factory = { context ->
                    TextureView(context).apply {
                        var movieSurface: Surface? = null
                        surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                            override fun onSurfaceTextureAvailable(
                                st: SurfaceTexture, width: Int, height: Int
                            ) {
                                val surface = Surface(st)
                                movieSurface?.release()
                                movieSurface = surface
                                NativeEmulation.setMovieSurface(surface)
                            }

                            override fun onSurfaceTextureSizeChanged(
                                st: SurfaceTexture, width: Int, height: Int
                            ) {}

                            override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                                NativeEmulation.setMovieSurface(null)
                                movieSurface?.release()
                                movieSurface = null
                                return true
                            }

                            override fun onSurfaceTextureUpdated(st: SurfaceTexture) {}
                        }
                    }
                },
            )
        } else {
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
}

@Composable
private fun FloatingPadSurface(
    gamePadPosition: GamePadPosition,
    padHolderCallback: SurfaceHolder.Callback,
) {
    BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
        val density = LocalDensity.current
        val padWidth = maxWidth * 0.34f
        val padHeight = padWidth * 9f / 16f
        val maxOffsetX = with(density) { (maxWidth - padWidth).toPx() }
        val maxOffsetY = with(density) { (maxHeight - padHeight).toPx() }
        val startOnLeft = gamePadPosition == GamePadPosition.LEFT || gamePadPosition == GamePadPosition.ABOVE
        var offsetX by remember { mutableFloatStateOf(if (startOnLeft) 0f else maxOffsetX) }
        var offsetY by remember { mutableFloatStateOf(maxOffsetY * 0.62f) }

        Box(
            modifier = Modifier
                .offset { IntOffset(offsetX.roundToInt(), offsetY.roundToInt()) }
                .size(padWidth, padHeight)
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
                    .height(10.dp)
                    .align(Alignment.TopCenter)
                    .pointerInput(maxOffsetX, maxOffsetY) {
                        detectDragGestures(
                            onDrag = { change, dragAmount ->
                                change.consume()
                                offsetX = (offsetX + dragAmount.x).coerceIn(0f, maxOffsetX)
                                offsetY = (offsetY + dragAmount.y).coerceIn(0f, maxOffsetY)
                            },
                            onDragEnd = {
                                offsetX = if (offsetX < maxOffsetX / 2f) 0f else maxOffsetX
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
        confirmButton = { TextButton(onClick = onQuit) { Text(tr("Yes")) } },
        dismissButton = { TextButton(onClick = onDismiss) { Text(tr("No")) } },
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
        confirmButton = { TextButton(onClick = onQuit) { Text(tr("Quit")) } },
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
