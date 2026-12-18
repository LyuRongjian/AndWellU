package dev.andwellu.emulator.settings.overlay

import dev.andwellu.emulator.R
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import dev.andwellu.emulator.common.ui.components.Header
import dev.andwellu.emulator.common.ui.components.ScreenContent
import dev.andwellu.emulator.common.ui.components.SingleSelection
import dev.andwellu.emulator.common.ui.components.Slider
import dev.andwellu.emulator.common.ui.components.Toggle
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeSettings

private val OverlayPositionChoices = listOf(
    NativeSettings.OverlayScreenPosition.DISABLED,
    NativeSettings.OverlayScreenPosition.TOP_LEFT,
    NativeSettings.OverlayScreenPosition.TOP_CENTER,
    NativeSettings.OverlayScreenPosition.TOP_RIGHT,
    NativeSettings.OverlayScreenPosition.BOTTOM_LEFT,
    NativeSettings.OverlayScreenPosition.BOTTOM_CENTER,
    NativeSettings.OverlayScreenPosition.BOTTOM_RIGHT
)

private const val OVERLAY_TEXT_SCALE_STEPS = 9

@Composable
fun OverlaySettingsScreen(navigateBack: () -> Unit) {
    var overlayPosition by rememberSaveable { mutableIntStateOf(NativeSettings.getOverlayPosition()) }
    var notificationsPosition by rememberSaveable { mutableIntStateOf(NativeSettings.getNotificationsPosition()) }
    ScreenContent(
        appBarText = tr("Overlay settings"),
        navigateBack = navigateBack,
    ) {
        Header(tr("Overlay"))
        SingleSelection(
            label = tr("Position"),
            iconRes = R.drawable.ic_open_with,
            choice = overlayPosition,
            choices = OverlayPositionChoices,
            choiceToString = { overlayScreenPositionToString(it) },
            onChoiceChanged = {
                overlayPosition = it
                NativeSettings.setOverlayPosition(it)
            },
        )
        if (overlayPosition != NativeSettings.OverlayScreenPosition.DISABLED)
            OverlaySettings()
        Header(tr("Notifications"))
        SingleSelection(
            label = tr("Position"),
            iconRes = R.drawable.ic_open_with,
            choice = notificationsPosition,
            choices = OverlayPositionChoices,
            choiceToString = { overlayScreenPositionToString(it) },
            onChoiceChanged = {
                notificationsPosition = it
                NativeSettings.setNotificationsPosition(it)
            },
        )
        if (notificationsPosition != NativeSettings.OverlayScreenPosition.DISABLED)
            NotificationSettings()
    }
}

@Composable
private fun OverlaySettings() {
    Slider(
        label = tr("Scale"),
        iconRes = R.drawable.ic_aspect_ratio,
        initialValue = NativeSettings::getOverlayTextScalePercentage,
        steps = OVERLAY_TEXT_SCALE_STEPS,
        valueFrom = NativeSettings.OVERLAY_TEXT_SCALE_MIN,
        valueTo = NativeSettings.OVERLAY_TEXT_SCALE_MAX,
        onValueChange = NativeSettings::setOverlayTextScalePercentage,
        labelFormatter = { "${it}%" }
    )
    Toggle(
        label = tr("FPS"),
        iconRes = R.drawable.ic_speed,
        description = tr("The number of frames per second. Average over last 5 seconds"),
        initialCheckedState = NativeSettings::isOverlayFPSEnabled,
        onCheckedChanged = NativeSettings::setOverlayFPSEnabled,
    )
    Toggle(
        label = tr("Draw calls per frame"),
        iconRes = R.drawable.ic_bar_chart,
        description = tr("The number of draw calls per frame. Average over last 5 seconds"),
        initialCheckedState = NativeSettings::isOverlayDrawCallsPerFrameEnabled,
        onCheckedChanged = NativeSettings::setOverlayDrawCallsPerFrameEnabled,
    )
    Toggle(
        label = tr("CPU usage"),
        iconRes = R.drawable.ic_memory,
        description = tr("CPU usage of the AndWellU process in percent"),
        initialCheckedState = NativeSettings::isOverlayCPUUsageEnabled,
        onCheckedChanged = NativeSettings::setOverlayCPUUsageEnabled,
    )
    Toggle(
        label = tr("CPU temperature"),
        iconRes = R.drawable.ic_timer,
        description = tr("Temperature of the hottest CPU thermal zone. Shows N/A when the sensor is not readable"),
        initialCheckedState = NativeSettings::isOverlayCPUTemperatureEnabled,
        onCheckedChanged = NativeSettings::setOverlayCPUTemperatureEnabled,
    )
    Toggle(
        label = tr("GPU load"),
        iconRes = R.drawable.ic_graphic_eq,
        description = tr("Approximate GPU busy time of AndWellU's Vulkan command submissions, measured with timestamp queries. Shows N/A when unsupported"),
        initialCheckedState = NativeSettings::isOverlayGPULoadEnabled,
        onCheckedChanged = NativeSettings::setOverlayGPULoadEnabled,
    )
    Toggle(
        label = tr("GPU temperature"),
        iconRes = R.drawable.ic_bolt,
        description = tr("Temperature of the GPU thermal zone. Shows N/A when the sensor is not readable"),
        initialCheckedState = NativeSettings::isOverlayGPUTemperatureEnabled,
        onCheckedChanged = NativeSettings::setOverlayGPUTemperatureEnabled,
    )
    Toggle(
        label = tr("RAM usage"),
        iconRes = R.drawable.ic_storage,
        description = tr("AndWellU RAM usage in MB"),
        initialCheckedState = NativeSettings::isOverlayRAMUsageEnabled,
        onCheckedChanged = NativeSettings::setOverlayRAMUsageEnabled,
    )
    Toggle(
        label = tr("Memory usage"),
        iconRes = R.drawable.ic_analytics,
        description = tr("Used memory of the whole device in percent, plus AndWellU's resident memory in MB"),
        initialCheckedState = NativeSettings::isOverlayMemoryUsageEnabled,
        onCheckedChanged = NativeSettings::setOverlayMemoryUsageEnabled,
    )
    Toggle(
        label = tr("DDR temperature"),
        iconRes = R.drawable.ic_layers,
        description = tr("Temperature of the DDR memory thermal zone. Shows N/A when the sensor is not readable"),
        initialCheckedState = NativeSettings::isOverlayDDRTemperatureEnabled,
        onCheckedChanged = NativeSettings::setOverlayDDRTemperatureEnabled,
    )
    Toggle(
        label = tr("Debug"),
        iconRes = R.drawable.ic_bug_report,
        description = tr("Displays internal debug information (Vulkan only)"),
        initialCheckedState = NativeSettings::isOverlayDebugEnabled,
        onCheckedChanged = NativeSettings::setOverlayDebugEnabled,
    )
}

@Composable
private fun NotificationSettings() {
    Slider(
        label = tr("Scale"),
        iconRes = R.drawable.ic_aspect_ratio,
        initialValue = NativeSettings::getNotificationsTextScalePercentage,
        steps = OVERLAY_TEXT_SCALE_STEPS,
        valueFrom = NativeSettings.OVERLAY_TEXT_SCALE_MIN,
        valueTo = NativeSettings.OVERLAY_TEXT_SCALE_MAX,
        onValueChange = NativeSettings::setNotificationsTextScalePercentage,
        labelFormatter = { "$it%" }
    )
    Toggle(
        label = tr("Controller profiles"),
        iconRes = R.drawable.ic_controller,
        description = tr("Displays the active controller profile when starting a game"),
        initialCheckedState = NativeSettings::isNotificationControllerProfilesEnabled,
        onCheckedChanged = NativeSettings::setNotificationControllerProfilesEnabled,
    )
    Toggle(
        label = tr("Shader compiler"),
        iconRes = R.drawable.ic_bolt,
        description = tr("Shows a notification after shaders have been compiled"),
        initialCheckedState = NativeSettings::isNotificationShaderCompilerEnabled,
        onCheckedChanged = NativeSettings::setNotificationShaderCompilerEnabled,
    )
    Toggle(
        label = tr("Friend list"),
        iconRes = R.drawable.ic_account_circle,
        description = tr("Shows friend list related data if online"),
        initialCheckedState = NativeSettings::isNotificationFriendListEnabled,
        onCheckedChanged = NativeSettings::setNotificationFriendListEnabled,
    )
}

private fun overlayScreenPositionToString(overlayScreenPosition: Int) = when (overlayScreenPosition) {
    NativeSettings.OverlayScreenPosition.DISABLED -> tr("Disabled")
    NativeSettings.OverlayScreenPosition.TOP_LEFT -> tr("Top left")
    NativeSettings.OverlayScreenPosition.TOP_CENTER -> tr("Top center")
    NativeSettings.OverlayScreenPosition.TOP_RIGHT -> tr("Top right")
    NativeSettings.OverlayScreenPosition.BOTTOM_LEFT -> tr("Bottom left")
    NativeSettings.OverlayScreenPosition.BOTTOM_CENTER -> tr("Bottom center")
    NativeSettings.OverlayScreenPosition.BOTTOM_RIGHT -> tr("Bottom right")
    else -> throw IllegalArgumentException("Invalid overlay position: $overlayScreenPosition")
}

