package dev.andwellu.emulator.common.settings

import android.content.Context
import androidx.datastore.core.DataStore
import androidx.datastore.core.MultiProcessDataStoreFactory
import androidx.datastore.core.Serializer
import androidx.datastore.dataStoreFile
import dev.andwellu.emulator.common.ui.localization.AUTO_LANGUAGE
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import java.io.InputStream
import java.io.OutputStream

@Serializable
data class PadAppearance(
    val widthFraction: Float = 0.34f,
    val opacity: Float = 1f,
    // Normalized travel within the screen bounds (0..1). Negative X means "use the default side".
    val posX: Float = -1f,
    val posY: Float = 0.62f,
)

@Serializable
data class EmulationSettings(
    val gamePadPosition: GamePadPosition = GamePadPosition.RIGHT,
    val gamePadLayoutMode: GamePadLayoutMode = GamePadLayoutMode.EDGE_DRAWER,
    // DIAGONAL_SPLIT: screen corner the GamePad is docked to (TV takes the opposite corner)
    val gamePadCorner: GamePadCorner = GamePadCorner.BOTTOM_RIGHT,
    // GamePad width as a fraction of the screen width (16:9 is always kept).
    // Kept per layout so switching layouts restores the last size used in each.
    val gamePadDrawerWidthFraction: Float = 0.42f,
    // EDGE_DRAWER: edge the drawer slides out from
    val gamePadDrawerSide: GamePadDrawerSide = GamePadDrawerSide.RIGHT,
    val gamePadDiagonalWidthFraction: Float = 0.27f,
    // Blurred copy of the game picture behind the TV / GamePad windows (false = plain black)
    val gamePadBackgroundBlur: Boolean = true,
    // GamePad overlay appearance is stored per game title ID. The four flat fields
    // below are the legacy global values; they are kept so existing settings files
    // still decode and are no longer written.
    val padWidthFraction: Float = 0.34f,
    val padOpacity: Float = 1f,
    val padPosX: Float = -1f,
    val padPosY: Float = 0.62f,
    val padAppearances: Map<String, PadAppearance> = emptyMap(),
    // OE360: set once the user picks an emulated controller type in the controller
    // settings; the start-up default policy (GamePad when no gamepad is connected)
    // leaves a deliberate choice alone
    val isControllerTypeChosenManually: Boolean = false,
    // OE360: set once the user toggled the touch overlay; the start-up default policy
    // only turns the overlay on while it has never been touched
    val isOverlayVisibilityChosenManually: Boolean = false,
)

@Serializable
enum class GameListStyle {
    LARGE,
    SMALL,
    LIST,
}

@Serializable
data class GuiSettings(
    val language: String = AUTO_LANGUAGE,
    val gameListStyle: GameListStyle = GameListStyle.LARGE,
)

@Serializable
data class InputOverlayRect(
    val left: Int,
    val top: Int,
    val right: Int,
    val bottom: Int,
)

@Serializable
data class InputOverlaySettings(
    val isVibrateOnTouchEnabled: Boolean = false,
    val isOverlayEnabled: Boolean = false,
    val controllerIndex: Int = 0,
    val alpha: Int = 64,
    val inputVisibilityMap: Map<OverlayInputConfig, Boolean> = emptyMap(),
    val inputOverlayRectMap: Map<OverlayInputConfig, InputOverlayRect> = emptyMap(),
)

@Serializable
data class AppSettings(
    val guiSettings: GuiSettings = GuiSettings(),
    val emulationSettings: EmulationSettings = EmulationSettings(),
    val inputOverlaySettings: InputOverlaySettings = InputOverlaySettings(),
    val hotkeySettings: Map<HotkeyAction, HotkeyCombo> = emptyMap(),
)

object AppSettingsSerializer : Serializer<AppSettings> {
    override val defaultValue: AppSettings = AppSettings()

    override suspend fun readFrom(input: InputStream): AppSettings = try {
        Json.decodeFromString<AppSettings>(input.readBytes().decodeToString())
    } catch (_: Exception) {
        defaultValue
    }

    override suspend fun writeTo(t: AppSettings, output: OutputStream) {
        output.write(Json.encodeToString(t).encodeToByteArray())
    }
}

object AppSettingsStore {
    private lateinit var _dataStore: DataStore<AppSettings>
    val dataStore: DataStore<AppSettings>
        get() = _dataStore

    fun init(context: Context) {
        _dataStore = MultiProcessDataStoreFactory.create(
            serializer = AppSettingsSerializer,
            corruptionHandler = null,
            produceFile = { context.dataStoreFile("appSettings.json") },
        )
    }
}
