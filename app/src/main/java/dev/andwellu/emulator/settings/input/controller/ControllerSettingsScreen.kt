package dev.andwellu.emulator.settings.input.controller

import androidx.compose.runtime.Composable
import androidx.lifecycle.viewmodel.MutableCreationExtras
import androidx.lifecycle.viewmodel.compose.viewModel

@Composable
fun ControllerSettingsScreen(
    navigateBack: () -> Unit,
    viewModel: ControllersViewModel = viewModel(
        key = "controller_settings_screen",
        factory = ControllersViewModel.Factory,
        extras = MutableCreationExtras().apply {
            set(ControllersViewModel.CONTROLLER_INDEX_KEY, 0)
        },
    ),
) {
    // OE361: the app is locked to landscape, so the two-pane layout is the only one
    ControllerSettingsTabletScreen(
        navigateBack = navigateBack,
        viewModel = viewModel,
    )
}
