package dev.andwellu.emulator.about

import androidx.navigation.NavGraphBuilder
import androidx.navigation.NavHostController
import androidx.navigation.compose.composable
import kotlinx.serialization.Serializable

@Serializable
object AboutAndWellURoute

fun NavGraphBuilder.aboutAndWellUNavigation(navController: NavHostController) {
    composable<AboutAndWellURoute> {
        AboutAndWellUScreen { navController.popBackStack() }
    }
}
