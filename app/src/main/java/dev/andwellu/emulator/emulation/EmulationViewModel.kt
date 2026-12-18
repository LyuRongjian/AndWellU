package dev.andwellu.emulator.emulation

import android.view.SurfaceHolder
import androidx.datastore.core.DataStore
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.CreationExtras
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import dev.andwellu.emulator.common.either.Either
import dev.andwellu.emulator.common.either.Error
import dev.andwellu.emulator.common.either.Success
import dev.andwellu.emulator.common.either.attemptWithContext
import dev.andwellu.emulator.common.either.bind
import dev.andwellu.emulator.common.either.mapError
import dev.andwellu.emulator.common.settings.AppSettings
import dev.andwellu.emulator.common.settings.AppSettingsStore
import dev.andwellu.emulator.common.settings.InputOverlayRect
import dev.andwellu.emulator.common.settings.InputOverlaySettings
import dev.andwellu.emulator.common.settings.GamePadCorner
import dev.andwellu.emulator.common.settings.GamePadDrawerSide
import dev.andwellu.emulator.common.settings.GamePadLayoutMode
import dev.andwellu.emulator.common.settings.OverlayInputConfig
import dev.andwellu.emulator.nativeinterface.NativeEmulation
import dev.andwellu.emulator.nativeinterface.NativeEmulation.PrepareTitleResult
import dev.andwellu.emulator.nativeinterface.NativeException
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.nativeinterface.NativeSettings
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class SideMenuState(
    val isMotionEnabled: Boolean = false,
    val isTVReplacedWithPad: Boolean = false,
    val isPadVisible: Boolean = true,
    val isInputOverlayVisible: Boolean = false,
    val isPerformanceOverlayVisible: Boolean = true,
    val gamePadLayoutMode: GamePadLayoutMode = GamePadLayoutMode.EDGE_DRAWER,
    val gamePadCorner: GamePadCorner = GamePadCorner.BOTTOM_RIGHT,
    val gamePadDrawerSide: GamePadDrawerSide = GamePadDrawerSide.RIGHT,
    val isGamePadBackgroundBlurEnabled: Boolean = true,
    // true once the stored settings were applied (the screen must not create surfaces before)
    val isSettingsLoaded: Boolean = false,
)

class ConditionFlags(
    var isMainConditionMet: Boolean = false, var isPadConditionMet: Boolean = false
) {
    fun get(isMain: Boolean): Boolean {
        return if (isMain) isMainConditionMet else isPadConditionMet
    }

    fun set(isMain: Boolean, value: Boolean) {
        if (isMain) {
            isMainConditionMet = value
        } else {
            isPadConditionMet = value
        }
    }
}

sealed interface NativeError {
    data class SurfaceCreationError(val message: String) : NativeError
    data class RendererInitializationError(val message: String) : NativeError

    object GameFilesNotFoundError : NativeError
    object NoDiscKeysError : NativeError
    object NoTitleTikError : NativeError
    data class UnknownTilePrepareError(val launchPath: String) : NativeError
    data class SystemInitializationError(val message: String) : NativeError

    object LaunchingTitleError : NativeError
}

class EmulationViewModel(
    private val launchPath: String,
    private val gameTitleId: String? = null,
    private val dataStore: DataStore<AppSettings> = AppSettingsStore.dataStore
) : ViewModel() {
    private val _emulationError = MutableStateFlow<NativeError?>(null)
    val emulationError = _emulationError.asStateFlow()

    private val _sideMenuState = MutableStateFlow(SideMenuState())
    val sideMenuState = _sideMenuState.asStateFlow()

    // GamePad width fractions (screen width) per layout; null until DataStore was read
    val gamePadDrawerWidthFraction = dataStore.data.map { it.emulationSettings.gamePadDrawerWidthFraction }
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5000), null)
    val gamePadDiagonalWidthFraction = dataStore.data.map { it.emulationSettings.gamePadDiagonalWidthFraction }
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5000), null)
    private var gamePadSizeSaveJob: Job? = null

    val isInputOverlayVisible =
        sideMenuState.map { it.isInputOverlayVisible }
            .stateIn(
                viewModelScope,
                SharingStarted.WhileSubscribed(5000),
                false,
            )

    init {
        // Fresh installs have no controller profile; without one the input overlay
        // renders no buttons. Create a default VPAD (idempotent) before anything
        // reads the controller state.
        NativeInput.ensureDefaultEmulatedController(0)

        viewModelScope.launch {
            val settings = dataStore.data.first()
            _sideMenuState.update {
                it.copy(
                    isInputOverlayVisible = settings.inputOverlaySettings.isOverlayEnabled,
                    isPerformanceOverlayVisible = NativeSettings.isOverlayEnabled() &&
                        NativeSettings.getOverlayPosition() != NativeSettings.OverlayScreenPosition.DISABLED,
                )
            }
            _sideMenuState.update {
                it.copy(
                    gamePadLayoutMode = settings.emulationSettings.gamePadLayoutMode,
                    gamePadCorner = settings.emulationSettings.gamePadCorner,
                    gamePadDrawerSide = settings.emulationSettings.gamePadDrawerSide,
                    isGamePadBackgroundBlurEnabled = settings.emulationSettings.gamePadBackgroundBlur,
                    isSettingsLoaded = true,
                )
            }
        }
    }

    fun setGamePadLayoutMode(mode: GamePadLayoutMode) {
        _sideMenuState.update { it.copy(gamePadLayoutMode = mode) }
        viewModelScope.launch {
            dataStore.updateData {
                it.copy(emulationSettings = it.emulationSettings.copy(gamePadLayoutMode = mode))
            }
        }
    }

    fun setGamePadDrawerSide(side: GamePadDrawerSide) {
        _sideMenuState.update { it.copy(gamePadDrawerSide = side) }
        viewModelScope.launch {
            dataStore.updateData {
                it.copy(emulationSettings = it.emulationSettings.copy(gamePadDrawerSide = side))
            }
        }
    }

    fun setGamePadCorner(corner: GamePadCorner) {
        _sideMenuState.update { it.copy(gamePadCorner = corner) }
        viewModelScope.launch {
            dataStore.updateData {
                it.copy(emulationSettings = it.emulationSettings.copy(gamePadCorner = corner))
            }
        }
    }

    fun setGamePadBackgroundBlurEnabled(enabled: Boolean) {
        _sideMenuState.update { it.copy(isGamePadBackgroundBlurEnabled = enabled) }
        viewModelScope.launch {
            dataStore.updateData {
                it.copy(emulationSettings = it.emulationSettings.copy(gamePadBackgroundBlur = enabled))
            }
        }
    }

    // called on every drag frame; the write is debounced, the UI uses the in-memory value
    fun setGamePadWidthFraction(mode: GamePadLayoutMode, fraction: Float) {
        gamePadSizeSaveJob?.cancel()
        gamePadSizeSaveJob = viewModelScope.launch {
            delay(300)
            dataStore.updateData {
                val es = it.emulationSettings
                it.copy(
                    emulationSettings = when (mode) {
                        GamePadLayoutMode.EDGE_DRAWER -> es.copy(gamePadDrawerWidthFraction = fraction)
                        GamePadLayoutMode.DIAGONAL_SPLIT -> es.copy(gamePadDiagonalWidthFraction = fraction)
                    }
                )
            }
        }
    }

    val inputOverlaySettings = dataStore.data.map { it.inputOverlaySettings }.stateIn(
        viewModelScope,
        SharingStarted.WhileSubscribed(5000),
        InputOverlaySettings(),
    )

    fun saveInputOverlayRectangles(inputOverlayRectMap: Map<OverlayInputConfig, InputOverlayRect>) {
        viewModelScope.launch {
            dataStore.updateData {
                val overlaySettings =
                    it.inputOverlaySettings.copy(inputOverlayRectMap = inputOverlayRectMap)

                it.copy(inputOverlaySettings = overlaySettings)
            }
        }
    }

    fun resetInputOverlayLayout() {
        viewModelScope.launch {
            dataStore.updateData {
                val overlaySettings =
                    it.inputOverlaySettings.copy(inputOverlayRectMap = emptyMap())

                it.copy(inputOverlaySettings = overlaySettings)
            }
        }
    }

    fun updateSideMenuState(sideMenuState: SideMenuState) {
        _sideMenuState.value = sideMenuState
    }

    // In-game toggle for the stats overlay. The renderer reads the config every frame, so the
    // change applies immediately. Enabling with no configured position picks the top-left corner;
    // disabling keeps the configured position untouched.
    fun setPerformanceOverlayEnabled(enabled: Boolean) {
        if (enabled && NativeSettings.getOverlayPosition() == NativeSettings.OverlayScreenPosition.DISABLED) {
            NativeSettings.setOverlayPosition(NativeSettings.OverlayScreenPosition.TOP_LEFT)
        }
        NativeSettings.setOverlayEnabled(enabled)
        NativeSettings.saveSettings()
        _sideMenuState.update { it.copy(isPerformanceOverlayVisible = enabled) }
    }

    // OE329: persist the overlay visibility toggle so it survives process restarts
    fun setOverlayEnabled(enabled: Boolean) {
        _sideMenuState.update { it.copy(isInputOverlayVisible = enabled) }
        viewModelScope.launch {
            dataStore.updateData {
                it.copy(inputOverlaySettings = it.inputOverlaySettings.copy(isOverlayEnabled = enabled),
                    emulationSettings = it.emulationSettings.copy(isOverlayVisibilityChosenManually = true))
            }
        }
    }

    val gamePadPosition = dataStore.data.map { it.emulationSettings.gamePadPosition }
        .stateIn(
            viewModelScope,
            SharingStarted.WhileSubscribed(5000),
            null,
        )

    val destroyedSurfaces = ConditionFlags()
    var setSurfaces = ConditionFlags()

    @Volatile
    private var rendererInitialized = false

    @Volatile
    private var padSurfaceInitialized = false

    private inner class CanvasSurfaceHolderCallback(val isMainCanvas: Boolean) :
        SurfaceHolder.Callback {

        override fun surfaceCreated(surfaceHolder: SurfaceHolder) {}

        override fun surfaceChanged(
            surfaceHolder: SurfaceHolder,
            format: Int,
            width: Int,
            height: Int,
        ) {
            android.util.Log.d("odin2c", "CanvasCB.surfaceChanged main=$isMainCanvas w=$width h=$height")
            try {
                NativeEmulation.setSurfaceSize(width, height, isMainCanvas)

                if (setSurfaces.get(isMainCanvas)) {
                    return
                }

                NativeEmulation.setSurface(surfaceHolder.surface, isMainCanvas)
                val mainSurfaceWasDestroyed = destroyedSurfaces.get(isMain = true)

                if (mainSurfaceWasDestroyed && isMainCanvas) {
                    NativeEmulation.resumeTitle()
                }

                setSurfaces.set(isMainCanvas, true)

                if (!isMainCanvas && rendererInitialized && !padSurfaceInitialized) {
                    NativeEmulation.initializeSurface(isMainCanvas = false)
                    padSurfaceInitialized = true
                }

                destroyedSurfaces.set(isMainCanvas, false)
            } catch (exception: NativeException) {
                _emulationError.value = NativeError.SurfaceCreationError(exception.message!!)
            }
        }

        override fun surfaceDestroyed(surfaceHolder: SurfaceHolder) {
            if (setSurfaces.get(isMain = false)) {
                NativeEmulation.clearPadSurface()
                setSurfaces.set(isMain = false, false)
                padSurfaceInitialized = false
                destroyedSurfaces.set(isMain = false, true)
            }

            if (isMainCanvas) {
                NativeEmulation.pauseTitle()

                setSurfaces.set(isMain = true, false)
                destroyedSurfaces.set(isMain = true, true)
            }
        }
    }

    val mainHolderCallback: SurfaceHolder.Callback = CanvasSurfaceHolderCallback(true)
    val padHolderCallback: SurfaceHolder.Callback = CanvasSurfaceHolderCallback(false)

    private suspend fun initializeSystems() = attemptWithContext(Dispatchers.IO) {
        NativeEmulation.initializeSystems()
    }.mapError { NativeError.SystemInitializationError(it) }

    private suspend fun initializeRenderer() = attemptWithContext(Dispatchers.IO) {
        NativeEmulation.initializeRenderer()
        NativeEmulation.initializeSurface(isMainCanvas = true)
        rendererInitialized = true
    }.mapError { NativeError.RendererInitializationError(it) }

    private suspend fun initializePadSurface() = attemptWithContext(Dispatchers.IO) {
        if (setSurfaces.get(isMain = false) && !padSurfaceInitialized) {
            NativeEmulation.initializeSurface(isMainCanvas = false)
            padSurfaceInitialized = true
        }
    }.mapError { NativeError.SurfaceCreationError(it) }

    private suspend fun prepareTitle(): Either<Unit, NativeError> =
        attemptWithContext(Dispatchers.IO) { NativeEmulation.prepareTitle(launchPath) }
            .fold(
                onSuccess = { result ->
                    when (result) {
                        PrepareTitleResult.SUCCESSFUL -> Success(Unit)
                        PrepareTitleResult.ERROR_GAME_BASE_FILES_NOT_FOUND -> Error(NativeError.GameFilesNotFoundError)
                        PrepareTitleResult.ERROR_NO_DISC_KEY -> Error(NativeError.NoDiscKeysError)
                        PrepareTitleResult.ERROR_NO_TITLE_TIK -> Error(NativeError.NoTitleTikError)
                        else -> Error(NativeError.UnknownTilePrepareError(launchPath))
                    }
                },
                onError = { Error(NativeError.UnknownTilePrepareError(launchPath)) }
            )

    private suspend fun launchTitle() =
        attemptWithContext(Dispatchers.IO) { NativeEmulation.launchTitle() }
            .mapError { NativeError.LaunchingTitleError }

    private val _isEmulationInitialized = MutableStateFlow(false)
    val isEmulationInitialized = _isEmulationInitialized.asStateFlow()
    private var emulationInitializationJob: Job? = null
    fun initializeEmulation() {
        android.util.Log.d("odin2c", "initializeEmulation ENTER job=" + emulationInitializationJob)
        if (_isEmulationInitialized.value || emulationInitializationJob != null) {
            return
        }

        emulationInitializationJob = viewModelScope.launch {
            prepareTitle()
                .bind { initializeSystems() }
                .bind { initializeRenderer() }
                .bind { initializePadSurface() }
                .bind { launchTitle() }
                .onError { _emulationError.value = it }

            _isEmulationInitialized.value = true
        }
    }

    companion object {
        val LAUNCH_PATH_KEY = object : CreationExtras.Key<String> {}
        val GAME_TITLE_ID_KEY = object : CreationExtras.Key<String?> {}
        val Factory: ViewModelProvider.Factory = viewModelFactory {
            initializer {
                EmulationViewModel(
                    this[LAUNCH_PATH_KEY] as String,
                    this[GAME_TITLE_ID_KEY] as String?,
                )
            }
        }
    }
}