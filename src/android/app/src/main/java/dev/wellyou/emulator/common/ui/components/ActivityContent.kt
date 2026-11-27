package dev.wellyou.emulator.common.ui.components

import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import dev.wellyou.emulator.common.ui.theme.WellYouTheme

@Composable
fun ActivityContent(content: @Composable () -> Unit) {
    WellYouTheme {
        Surface(
            modifier = Modifier.fillMaxSize(),
            color = MaterialTheme.colorScheme.background
        ) {
            content()
        }
    }
}