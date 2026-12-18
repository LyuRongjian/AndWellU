package dev.andwellu.emulator.settings

import androidx.navigation.NavGraphBuilder
import androidx.navigation.NavHostController
import androidx.navigation.compose.composable
import androidx.navigation.compose.navigation
import dev.andwellu.emulator.settings.input.controller.ControllerSettingsScreen
import kotlinx.serialization.Serializable

@Serializable
object SettingsRoute

@Serializable
object ControllerSettingsRoute

private object SettingsRoutes {
    @Serializable
    object SettingsHomeScreenRoute
}

fun NavGraphBuilder.settingsNavigation(navController: NavHostController) {
    composable<ControllerSettingsRoute> {
        ControllerSettingsScreen(navigateBack = { navController.popBackStack() })
    }

    // OE361: settings is a single two-pane screen (the app is locked to landscape);
    // categories and their sub-pages are shown in its detail pane, not pushed as routes
    navigation<SettingsRoute>(startDestination = SettingsRoutes.SettingsHomeScreenRoute) {
        composable<SettingsRoutes.SettingsHomeScreenRoute> {
            SettingsHomeScreen(
                navigateBack = { navController.popBackStack() },
                goToControllerSettingsScreen = { navController.navigate(ControllerSettingsRoute) },
            )
        }
    }
}
