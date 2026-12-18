package dev.andwellu.emulator.settings.input.controller

import android.view.KeyEvent
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.CreationExtras
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import dev.andwellu.emulator.common.android.inputdevice.hasMotion
import dev.andwellu.emulator.common.android.inputdevice.hasRumble
import dev.andwellu.emulator.common.android.inputdevice.listGameControllers
import dev.andwellu.emulator.common.android.inputdevice.toControllerInfo
import dev.andwellu.emulator.common.input.GamepadInputSource
import dev.andwellu.emulator.common.settings.AppSettingsStore
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.settings.input.enabledControllerSlots
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

data class ButtonInfo(
    val name: String,
    val id: Int,
)

data class InputController(
    val id: Int,
    val name: String,
    val descriptor: String,
    val hasMotion: Boolean,
    val hasRumble: Boolean,
)

data class ActiveController(
    val controller: InputController,
    val settings: NativeInput.ControllerSettings
)

class ControllersViewModel(initialControllerIndex: Int) : ViewModel() {
    private var _controllerIndex: Int = initialControllerIndex
    var controllerIndex: Int
        get() = _controllerIndex
        private set(value) {
            _controllerIndex = value
            _controllerIndexFlow.value = value
        }

    private val _controllerIndexFlow = MutableStateFlow(initialControllerIndex)
    val controllerIndexFlow = _controllerIndexFlow.asStateFlow()

    private var _controllerType = MutableStateFlow(NativeInput.getControllerType(controllerIndex))
    val controllerType = _controllerType.asStateFlow()

    private val _controls = MutableStateFlow<Map<Int, String>>(emptyMap())
    val controls = _controls.asStateFlow()

    private val _controllers = MutableStateFlow<List<InputController>>(emptyList())
    val controllers = _controllers.asStateFlow()

    private val _buttonToBind = MutableStateFlow<ButtonInfo?>(null)
    val buttonToBind = _buttonToBind.asStateFlow()

    fun setButtonToBind(buttonInfo: ButtonInfo) {
        _buttonToBind.value = buttonInfo
    }

    fun clearButtonToBind() {
        _buttonToBind.value = null
    }

    private fun getControllerMapping(buttonId: Int) =
        buttonId to NativeInput.getControllerMapping(controllerIndex, buttonId)

    fun selectControllerIndex(index: Int) {
        if (index == controllerIndex) {
            return
        }
        save()
        controllerIndex = index
        _controllerType.value = NativeInput.getControllerType(index)
        refreshControllerData()
    }

    fun selectControllerForDevice(controller: InputController) {
        val index = _controllers.value.indexOfFirst { it.descriptor == controller.descriptor }
            .coerceIn(0, NativeInput.MAX_CONTROLLERS - 1)
        selectControllerIndex(index)
        setActiveController(controller)
    }

    fun setControllerType(controllerType: Int) {
        if (!isControllerTypeAllowed(controllerType) || _controllerType.value == controllerType)
            return
        _controllerType.value = controllerType
        NativeInput.setControllerType(controllerIndex, controllerType)
        // OE360: a type picked here is a deliberate choice; the start-up default
        // policy must not replace it (see NativeInput.applyDefaultControllerPolicy)
        if (controllerIndex == 0) {
            viewModelScope.launch {
                AppSettingsStore.dataStore.updateData {
                    it.copy(emulationSettings = it.emulationSettings.copy(isControllerTypeChosenManually = true))
                }
            }
        }
        if (controllerType == NativeInput.EmulatedControllerType.DISABLED) {
            // Keep the single virtual controller bound to an enabled slot.
            viewModelScope.launch {
                val fallback = enabledControllerSlots().firstOrNull()?.index
                if (fallback != null) {
                    AppSettingsStore.dataStore.updateData {
                        val overlay = it.inputOverlaySettings
                        if (overlay.controllerIndex == controllerIndex) {
                            it.copy(
                                inputOverlaySettings = overlay.copy(controllerIndex = fallback)
                            )
                        } else {
                            it
                        }
                    }
                }
            }
        }
        refreshControllerData()
    }

    fun mapKeyEvent(keyEvent: KeyEvent, buttonId: Int) {
        InputMapper.mapKeyEventToMappingId(controllerIndex, buttonId, keyEvent)
        // A remap can swap the binding of another button that previously used
        // the same physical input, so refresh every logical button's mapping.
        refreshControllerData()
    }

    fun getControllerTypeAt(index: Int): Int = NativeInput.getControllerType(index)

    fun configureController(
        controller: InputController,
        slotIndex: Int,
        controllerType: Int,
    ): Boolean {
        if (!isControllerTypeAllowedForSlot(slotIndex, controllerType)) {
            return false
        }

        selectControllerIndex(slotIndex)
        setControllerType(controllerType)

        if (controllerType != NativeInput.EmulatedControllerType.DISABLED) {
            mapAllInputs(controller.id)
        }
        return true
    }

    fun refreshAvailableControllers(): Boolean {
        val gameControllers = listGameControllers()

        val inputControllers = gameControllers.map {
            InputController(
                id = it.id,
                name = it.name,
                descriptor = it.descriptor,
                hasMotion = it.hasMotion(),
                hasRumble = it.hasRumble(),
            )
        }

        val previousDescriptor = _activeController.value?.controller?.descriptor
        _controllers.value = inputControllers

        NativeInput.setControllers(gameControllers.map { it.toControllerInfo() }.toTypedArray())

        val active = inputControllers.firstOrNull { it.descriptor == previousDescriptor }
            ?: inputControllers.firstOrNull()
        if (active != null) {
            val activeIndex = inputControllers.indexOf(active)
                .coerceIn(0, NativeInput.MAX_CONTROLLERS - 1)
            selectControllerIndex(activeIndex)
        }
        setActiveController(active)

        return gameControllers.isNotEmpty()
    }

    fun mapAllInputs(deviceId: Int) {
        val oldControls = _controls.value
        _controls.value = emptyMap()
        oldControls.keys.forEach { NativeInput.clearControllerMapping(controllerIndex, it) }

        InputMapper.mapAllInputs(deviceId, controllerIndex)

        val buttons = getNativeButtonsForControllerType(controllerType.value)
        buttons.forEach { _controls.value += getControllerMapping(it.nativeKeyCode) }
    }

    fun tryMapMotionEvent(
        snapshot: GamepadInputSource.MotionSnapshot,
        buttonId: Int,
    ): Boolean {
        if (InputMapper.tryMapMotionEventToMappingId(controllerIndex, buttonId, snapshot)) {
            refreshControllerData()
            return true
        }
        return false
    }

    fun clearButtonMapping(buttonId: Int) {
        _controls.value -= buttonId
        NativeInput.clearControllerMapping(controllerIndex, buttonId)
    }

    private fun refreshControllerData() {
        _controls.value = NativeInput.getControllerMappings(controllerIndex)
    }

    fun isControllerTypeAllowed(controllerType: Int): Boolean =
        isControllerTypeAllowedForSlot(controllerIndex, controllerType)

    fun isControllerTypeAllowedForSlot(index: Int, controllerType: Int): Boolean {
        if (controllerType == NativeInput.EmulatedControllerType.DISABLED) {
            return true
        }

        val currentControllerType = NativeInput.getControllerType(index)
        val counts = NativeInput.getControllersCount()

        if (controllerType == NativeInput.EmulatedControllerType.VPAD) {
            return currentControllerType == NativeInput.EmulatedControllerType.VPAD ||
                counts.vpadCount < NativeInput.MAX_VPAD_CONTROLLERS
        }

        val isWPAD = currentControllerType != NativeInput.EmulatedControllerType.VPAD
                && currentControllerType != NativeInput.EmulatedControllerType.DISABLED

        return isWPAD || counts.wpadCount < NativeInput.MAX_WPAD_CONTROLLERS
    }

    private val _activeController = MutableStateFlow<ActiveController?>(null)
    val activeController = _activeController.asStateFlow()

    fun setActiveController(controller: InputController?) {
        if (controller == null) {
            _activeController.value = null
            return
        }

        val settings = NativeInput.getControllerSettings(
            controllerIndex,
            controller.descriptor,
            controller.name
        ) ?: NativeInput.ControllerSettings()
        _activeController.value = ActiveController(controller, settings)
    }

    fun setControllerSettings(
        controller: InputController,
        settings: NativeInput.ControllerSettings
    ) {
        NativeInput.setControllerSettings(
            controllerIndex,
            controller.descriptor,
            controller.name,
            settings
        )
        _activeController.value = _activeController.value?.copy(settings = settings)
    }

    fun save() {
        NativeInput.saveInputs()
    }

    init {
        refreshControllerData()
    }

    companion object {
        val CONTROLLER_INDEX_KEY = object : CreationExtras.Key<Int> {}
        val Factory: ViewModelProvider.Factory = viewModelFactory {
            initializer {
                ControllersViewModel(
                    this[CONTROLLER_INDEX_KEY] as Int
                )
            }
        }
    }
}