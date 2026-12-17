package dev.andwellu.emulator.settings.emulatedusbdevices

import androidx.compose.runtime.Composable
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.ScreenContent
import dev.andwellu.emulator.common.ui.components.Toggle
import dev.andwellu.emulator.common.ui.localization.tr
import dev.andwellu.emulator.nativeinterface.NativeSettings

@Composable
fun EmulatedUSBDevicesSettingsScreen(navigateBack: () -> Unit) {
    ScreenContent(
        appBarText = tr("Emulated USB Devices"),
        navigateBack = navigateBack,
    ) {
        Toggle(
            tr("Emulate Skylander Portal"),
            iconRes = R.drawable.ic_view_in_ar,
            initialCheckedState = NativeSettings::isEmulateSkylanderPortalEnabled,
            onCheckedChanged = NativeSettings::setEmulateSkylanderPortalEnabled,
        )

        Toggle(
            tr("Emulate Infinity Base"),
            iconRes = R.drawable.ic_layers,
            initialCheckedState = NativeSettings::isEmulateInfinityBaseEnabled,
            onCheckedChanged = NativeSettings::setEmulateInfinityBaseEnabled,
        )

        Toggle(
            tr("Emulate Dimensions Toypad"),
            iconRes = R.drawable.ic_devices,
            initialCheckedState = NativeSettings::isEmulateDimensionsToypadEnabled,
            onCheckedChanged = NativeSettings::setEmulateDimensionsToypadEnabled,
        )
    }
}

