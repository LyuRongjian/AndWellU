package dev.andwellu.emulator.settings

import androidx.compose.runtime.Composable

@Composable
fun SettingsHomeScreen(
    navigateBack: () -> Unit,
    goToControllerSettingsScreen: () -> Unit,
) {
    // OE361: the app is locked to landscape, so the two-pane layout is the only one
    SettingsTabletScreen(
        navigateBack = navigateBack,
        goToControllerSettingsScreen = goToControllerSettingsScreen,
    )
}
