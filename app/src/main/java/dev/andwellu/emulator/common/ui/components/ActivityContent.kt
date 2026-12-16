package dev.andwellu.emulator.common.ui.components

import android.app.Activity
import android.content.Context
import android.content.ContextWrapper
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.SideEffect
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.platform.LocalView
import androidx.core.view.WindowCompat
import dev.andwellu.emulator.common.ui.theme.AndWellUTheme

@Composable
fun ActivityContent(content: @Composable () -> Unit) {
    AndWellUTheme {
        val view = LocalView.current
        val background = MaterialTheme.colorScheme.background
        val darkTheme = background.luminance() < 0.5f

        if (!view.isInEditMode) {
            SideEffect {
                val window = view.context.findActivity()?.window ?: return@SideEffect
                window.statusBarColor = background.toArgb()
                window.navigationBarColor = background.toArgb()
                val controller = WindowCompat.getInsetsController(window, view)
                controller.isAppearanceLightStatusBars = !darkTheme
                controller.isAppearanceLightNavigationBars = !darkTheme
            }
        }

        Surface(
            modifier = Modifier.fillMaxSize(),
            color = background
        ) {
            content()
        }
    }
}

private tailrec fun Context.findActivity(): Activity? = when (this) {
    is Activity -> this
    is ContextWrapper -> baseContext.findActivity()
    else -> null
}