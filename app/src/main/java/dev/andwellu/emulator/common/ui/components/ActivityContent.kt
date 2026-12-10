package dev.andwellu.emulator.common.ui.components

import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import dev.andwellu.emulator.common.ui.theme.AndWellUTheme

@Composable
fun ActivityContent(content: @Composable () -> Unit) {
    AndWellUTheme {
        Surface(
            modifier = Modifier.fillMaxSize(),
            color = MaterialTheme.colorScheme.background
        ) {
            content()
        }
    }
}