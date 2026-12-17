package dev.andwellu.emulator.settings

import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.dropUnlessResumed
import dev.andwellu.emulator.R
import dev.andwellu.emulator.common.ui.components.Button
import dev.andwellu.emulator.common.ui.components.ScreenContent
import dev.andwellu.emulator.common.ui.localization.tr

@Composable
fun SettingsHomeScreen(
    goToGeneralSettings: () -> Unit,
    goToInputSettings: () -> Unit,
    goToGraphicsSettings: () -> Unit,
    goToEmulatedUSBDevicesSettings: () -> Unit,
    goToAudioSettings: () -> Unit,
    goToAccountSettings: () -> Unit,
    goToOverlaySettings: () -> Unit,
    navigateBack: () -> Unit
) {
    BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
        if (maxWidth >= 720.dp && maxWidth > maxHeight) {
            SettingsTabletScreen(navigateBack = navigateBack)
            return@BoxWithConstraints
        }

        ScreenContent(
            appBarText = tr("Settings"),
            navigateBack = navigateBack,
        ) {
        Button(
            label = tr("General settings"),
            iconRes = R.drawable.ic_tune,
            onClick = dropUnlessResumed(block = goToGeneralSettings)
        )
        Button(
            label = tr("Input settings"),
            iconRes = R.drawable.ic_controller,
            onClick = dropUnlessResumed(block = goToInputSettings)
        )
        Button(
            label = tr("Graphics settings"),
            iconRes = R.drawable.ic_palette,
            onClick = dropUnlessResumed(block = goToGraphicsSettings)
        )
        Button(
            label = tr("Audio settings"),
            iconRes = R.drawable.ic_volume_up,
            onClick = dropUnlessResumed(block = goToAudioSettings)
        )
        Button(
            label = tr("Overlay settings"),
            iconRes = R.drawable.ic_layers,
            onClick = dropUnlessResumed(block = goToOverlaySettings)
        )
        Button(
            label = tr("Emulated USB Devices"),
            iconRes = R.drawable.ic_usb,
            onClick = dropUnlessResumed(block = goToEmulatedUSBDevicesSettings)
        )
        Button(
            label = tr("Account settings"),
            iconRes = R.drawable.ic_account_circle,
            onClick = dropUnlessResumed(block = goToAccountSettings)
        )
        }
    }
}
