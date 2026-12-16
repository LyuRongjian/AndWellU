package dev.andwellu.emulator.common.ui.theme

import android.os.Build
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext

private val DarkColorScheme = darkColorScheme(
    primary = Color(0xFF8CC8FF),
    onPrimary = Color(0xFF003258),
    primaryContainer = Color(0xFF17426B),
    onPrimaryContainer = Color(0xFFD3E8FF),
    secondary = Color(0xFFFFC46B),
    onSecondary = Color(0xFF452B00),
    secondaryContainer = Color(0xFF5E410F),
    onSecondaryContainer = Color(0xFFFFDFB0),
    background = Color(0xFF090C11),
    onBackground = Color(0xFFF2F5FA),
    surface = Color(0xFF111620),
    onSurface = Color(0xFFF2F5FA),
    surfaceVariant = Color(0xFF1B2230),
    onSurfaceVariant = Color(0xFFB8C2D4),
    surfaceContainer = Color(0xFF151B26),
    surfaceContainerHigh = Color(0xFF1C2432),
    surfaceContainerHighest = Color(0xFF232D3F),
    outline = Color(0xFF3A4559),
    outlineVariant = Color(0xFF2A3445),
    error = Color(0xFFFFB4AB),
    onError = Color(0xFF690005),
)

private val LightColorScheme = lightColorScheme(
    primary = Color(0xFF1762C4),
    onPrimary = Color.White,
    primaryContainer = Color(0xFFD9E7FF),
    onPrimaryContainer = Color(0xFF00305F),
    secondary = Color(0xFF9A5B00),
    onSecondary = Color.White,
    secondaryContainer = Color(0xFFFFDDB3),
    onSecondaryContainer = Color(0xFF311B00),
    background = Color(0xFFF4F6FA),
    onBackground = Color(0xFF131822),
    surface = Color(0xFFFFFFFF),
    onSurface = Color(0xFF131822),
    surfaceVariant = Color(0xFFE4E9F3),
    onSurfaceVariant = Color(0xFF4A5568),
    surfaceContainer = Color(0xFFF0F3F8),
    surfaceContainerHigh = Color(0xFFE9EDF5),
    surfaceContainerHighest = Color(0xFFE1E7F1),
    outline = Color(0xFFB9C3D3),
    outlineVariant = Color(0xFFD2DAE6),
    error = Color(0xFFBA1A1A),
    onError = Color.White,
)

@Composable
fun AndWellUTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    dynamicColor: Boolean = false,
    content: @Composable () -> Unit,
) {
    val colorScheme = when {
        dynamicColor && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S -> {
            val context = LocalContext.current
            if (darkTheme) dynamicDarkColorScheme(context) else dynamicLightColorScheme(context)
        }

        darkTheme -> DarkColorScheme
        else -> LightColorScheme
    }

    MaterialTheme(
        colorScheme = colorScheme,
        content = content
    )
}