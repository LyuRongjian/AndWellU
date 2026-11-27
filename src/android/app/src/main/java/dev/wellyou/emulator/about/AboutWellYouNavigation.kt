package dev.wellyou.emulator.about

import androidx.navigation.NavGraphBuilder
import androidx.navigation.NavHostController
import androidx.navigation.compose.composable
import kotlinx.serialization.Serializable

@Serializable
object AboutWellYouRoute

fun NavGraphBuilder.aboutWellYouNavigation(navController: NavHostController) {
    composable<AboutWellYouRoute> {
        AboutWellYouScreen { navController.popBackStack() }
    }
}
