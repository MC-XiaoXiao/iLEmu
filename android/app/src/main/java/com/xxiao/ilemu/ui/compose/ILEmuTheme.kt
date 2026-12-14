package com.xxiao.ilemu.ui.compose

import android.app.Activity
import android.graphics.drawable.ColorDrawable
import android.os.Build
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.AnimationSpec
import androidx.compose.animation.core.tween
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.ColorScheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.sp
import androidx.core.view.WindowCompat

private val ILEmuLightColorScheme = lightColorScheme(
    primary = Color(0xFF005DB7),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFFD6E3FF),
    onPrimaryContainer = Color(0xFF001B3D),
    inversePrimary = Color(0xFFA9C7FF),
    secondary = Color(0xFF49607B),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFFD1E4FF),
    onSecondaryContainer = Color(0xFF011D35),
    tertiary = Color(0xFF24676F),
    onTertiary = Color(0xFFFFFFFF),
    tertiaryContainer = Color(0xFFAEEDF6),
    onTertiaryContainer = Color(0xFF001F23),
    background = Color(0xFFF8F9FF),
    onBackground = Color(0xFF181C21),
    surface = Color(0xFFF8F9FF),
    onSurface = Color(0xFF181C21),
    surfaceVariant = Color(0xFFDBE3F1),
    onSurfaceVariant = Color(0xFF3F4753),
    inverseSurface = Color(0xFF2D3136),
    inverseOnSurface = Color(0xFFEEF0F8),
    surfaceDim = Color(0xFFD7DAE1),
    surfaceBright = Color(0xFFF8F9FF),
    surfaceContainerLowest = Color(0xFFFFFFFF),
    surfaceContainerLow = Color(0xFFF1F3FB),
    surfaceContainer = Color(0xFFEBEEF5),
    surfaceContainerHigh = Color(0xFFE6E8F0),
    surfaceContainerHighest = Color(0xFFE0E2EA),
    outline = Color(0xFF707884),
    outlineVariant = Color(0xFFBFC7D5),
)

private val ILEmuDarkColorScheme = darkColorScheme(
    primary = Color(0xFFA9C7FF),
    onPrimary = Color(0xFF003063),
    primaryContainer = Color(0xFF00468C),
    onPrimaryContainer = Color(0xFFD6E3FF),
    inversePrimary = Color(0xFF005DB7),
    secondary = Color(0xFFB1C9E8),
    onSecondary = Color(0xFF1A324B),
    secondaryContainer = Color(0xFF314862),
    onSecondaryContainer = Color(0xFFD1E4FF),
    tertiary = Color(0xFF92D1D9),
    onTertiary = Color(0xFF00363C),
    tertiaryContainer = Color(0xFF004F56),
    onTertiaryContainer = Color(0xFFAEEDF6),
    background = Color(0xFF101419),
    onBackground = Color(0xFFE0E2EA),
    surface = Color(0xFF101419),
    onSurface = Color(0xFFE0E2EA),
    surfaceVariant = Color(0xFF3F4753),
    onSurfaceVariant = Color(0xFFBFC7D5),
    inverseSurface = Color(0xFFE0E2EA),
    inverseOnSurface = Color(0xFF2D3136),
    surfaceDim = Color(0xFF101419),
    surfaceBright = Color(0xFF36393F),
    surfaceContainerLowest = Color(0xFF0B0E13),
    surfaceContainerLow = Color(0xFF181C21),
    surfaceContainer = Color(0xFF1C2025),
    surfaceContainerHigh = Color(0xFF272A30),
    surfaceContainerHighest = Color(0xFF31353B),
    outline = Color(0xFF89919E),
    outlineVariant = Color(0xFF3F4753),
)

/** Android SettingsLib standard large preference title typography (20sp / 26sp). */
internal val SettingsTitleStyle = TextStyle(
    fontSize = 20.sp,
    lineHeight = 26.sp,
    letterSpacing = 0.sp,
    fontWeight = FontWeight.Normal,
)

private val ThemeColorSpec: AnimationSpec<Color> = tween(durationMillis = 240)

@Composable
private fun animateThemeColor(target: Color): Color {
    val value by animateColorAsState(targetValue = target, animationSpec = ThemeColorSpec, label = "themeColor")
    return value
}

@Composable
private fun ColorScheme.animated(): ColorScheme = copy(
    primary = animateThemeColor(primary),
    onPrimary = animateThemeColor(onPrimary),
    primaryContainer = animateThemeColor(primaryContainer),
    onPrimaryContainer = animateThemeColor(onPrimaryContainer),
    inversePrimary = animateThemeColor(inversePrimary),
    secondary = animateThemeColor(secondary),
    onSecondary = animateThemeColor(onSecondary),
    secondaryContainer = animateThemeColor(secondaryContainer),
    onSecondaryContainer = animateThemeColor(onSecondaryContainer),
    tertiary = animateThemeColor(tertiary),
    onTertiary = animateThemeColor(onTertiary),
    tertiaryContainer = animateThemeColor(tertiaryContainer),
    onTertiaryContainer = animateThemeColor(onTertiaryContainer),
    background = animateThemeColor(background),
    onBackground = animateThemeColor(onBackground),
    surface = animateThemeColor(surface),
    onSurface = animateThemeColor(onSurface),
    surfaceVariant = animateThemeColor(surfaceVariant),
    onSurfaceVariant = animateThemeColor(onSurfaceVariant),
    surfaceTint = animateThemeColor(surfaceTint),
    inverseSurface = animateThemeColor(inverseSurface),
    inverseOnSurface = animateThemeColor(inverseOnSurface),
    error = animateThemeColor(error),
    onError = animateThemeColor(onError),
    errorContainer = animateThemeColor(errorContainer),
    onErrorContainer = animateThemeColor(onErrorContainer),
    outline = animateThemeColor(outline),
    outlineVariant = animateThemeColor(outlineVariant),
    scrim = animateThemeColor(scrim),
    surfaceBright = animateThemeColor(surfaceBright),
    surfaceDim = animateThemeColor(surfaceDim),
    surfaceContainer = animateThemeColor(surfaceContainer),
    surfaceContainerHigh = animateThemeColor(surfaceContainerHigh),
    surfaceContainerHighest = animateThemeColor(surfaceContainerHighest),
    surfaceContainerLow = animateThemeColor(surfaceContainerLow),
    surfaceContainerLowest = animateThemeColor(surfaceContainerLowest),
)

@Composable
internal fun ILEmuTheme(
    appearance: Int,
    followSystemColors: Boolean,
    content: @Composable () -> Unit,
) {
    val systemDark = isSystemInDarkTheme()
    val darkTheme = when (appearance) {
        1 -> false
        2 -> true
        else -> systemDark
    }
    val context = LocalContext.current
    val targetScheme = when {
        followSystemColors && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S -> {
            if (darkTheme) dynamicDarkColorScheme(context) else dynamicLightColorScheme(context)
        }
        darkTheme -> ILEmuDarkColorScheme
        else -> ILEmuLightColorScheme
    }
    val animatedScheme = targetScheme.animated()
    val view = LocalView.current
    if (!view.isInEditMode) {
        SideEffect {
            val window = (view.context as? Activity)?.window ?: return@SideEffect
            WindowCompat.getInsetsController(window, view).apply {
                isAppearanceLightStatusBars = !darkTheme
                isAppearanceLightNavigationBars = !darkTheme
            }
            window.setBackgroundDrawable(ColorDrawable(targetScheme.background.toArgb()))
        }
    }

    MaterialTheme(
        colorScheme = animatedScheme,
        content = content,
    )
}
