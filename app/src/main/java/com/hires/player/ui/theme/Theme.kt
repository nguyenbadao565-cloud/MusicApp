package com.hires.player.ui.theme

import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color

private val HiResDarkColors = darkColorScheme(
    primary = Color(0xFF38BDF8),
    onPrimary = Color(0xFF04131D),
    primaryContainer = Color(0xFF0F2C40),
    onPrimaryContainer = Color(0xFFC8ECFF),
    secondary = Color(0xFF818CF8),
    onSecondary = Color(0xFF0D102E),
    background = Color(0xFF0B0E14),
    onBackground = Color(0xFFE5EAF2),
    surface = Color(0xFF131823),
    onSurface = Color(0xFFE5EAF2),
    surfaceVariant = Color(0xFF1C2434),
    onSurfaceVariant = Color(0xFF9FB0C9),
    outline = Color(0xFF2D3A50)
)

@Composable
fun HiResPlayerTheme(content: @Composable () -> Unit) {
    MaterialTheme(
        colorScheme = HiResDarkColors,
        content = content
    )
}
