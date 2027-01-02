// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui.compose

import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.WindowInsetsSides
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.only
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.rememberTopAppBarState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.Saver
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.SessionLauncher
import com.xxiao.ilemu.containers.ContainerOperation

internal sealed interface AppRoute {
    data object Home : AppRoute
    data class ContainerEditor(val containerId: String? = null) : AppRoute
    data object FirmwareManager : AppRoute
    data class Logs(val containerId: String) : AppRoute

    companion object {
        val RouteSaver: Saver<AppRoute, List<String>> = Saver(
            save = { route ->
                when (route) {
                    Home -> listOf("home")
                    is ContainerEditor -> listOf("editor", route.containerId.orEmpty())
                    FirmwareManager -> listOf("firmware")
                    is Logs -> listOf("logs", route.containerId)
                }
            },
            restore = { saved ->
                when (saved.firstOrNull()) {
                    "editor" -> ContainerEditor(saved.getOrNull(1)?.takeIf { it.isNotEmpty() })
                    "firmware" -> FirmwareManager
                    "logs" -> saved.getOrNull(1)?.takeIf { it.isNotEmpty() }?.let { Logs(it) } ?: Home
                    else -> Home
                }
            },
        )
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun ILEmuApp(
    launcher: SessionLauncher,
    containerOperation: ContainerOperation,
    ready: Boolean,
    initialNotice: String? = null,
) {
    val context = LocalContext.current
    val settings = remember(context) { AppSettings(context) }
    var appearance by remember { mutableIntStateOf(settings.appearance) }
    var followSystemColors by remember { mutableIntStateOf(if (settings.followSystemColors) 1 else 0) }
    var currentRoute by rememberSaveable(stateSaver = AppRoute.RouteSaver) {
        mutableStateOf<AppRoute>(AppRoute.Home)
    }

    val pagerState = rememberPagerState(initialPage = 0, pageCount = { 2 })
    val libraryListState = rememberLazyListState()
    val settingsScrollState = rememberLazyListState()
    val libraryTopBarState = rememberTopAppBarState()
    val settingsTopBarState = rememberTopAppBarState()

    val navigateBackToHome: () -> Unit = {
        currentRoute = AppRoute.Home
    }

    ILEmuTheme(
        appearance = appearance,
        followSystemColors = followSystemColors == 1,
    ) {
        Surface(
            modifier = Modifier.fillMaxSize(),
            color = MaterialTheme.colorScheme.background,
        ) {
            val effectiveRoute = if (!ready && (currentRoute is AppRoute.ContainerEditor ||
                currentRoute is AppRoute.Logs)) AppRoute.Home else currentRoute
            Box(Modifier.fillMaxSize()) {
                HomeScreen(
                    launcher = launcher,
                    ready = ready,
                    pagerState = pagerState,
                    libraryListState = libraryListState,
                    settingsScrollState = settingsScrollState,
                    libraryTopBarState = libraryTopBarState,
                    settingsTopBarState = settingsTopBarState,
                    appearance = appearance,
                    followSystemColors = followSystemColors == 1,
                    isHomeActive = effectiveRoute == AppRoute.Home,
                    initialNotice = initialNotice,
                    onAppearanceChange = { mode ->
                        settings.appearance = mode
                        appearance = mode
                    },
                    onFollowSystemColorsChange = { enabled ->
                        settings.followSystemColors = enabled
                        followSystemColors = if (enabled) 1 else 0
                    },
                    onAddContainer = {
                        containerOperation.reset()
                        currentRoute = AppRoute.ContainerEditor(null)
                    },
                    onOpenContainerSettings = { id ->
                        containerOperation.reset()
                        currentRoute = AppRoute.ContainerEditor(id)
                    },
                    onOpenLogs = { id ->
                        currentRoute = AppRoute.Logs(id)
                    },
                    onOpenFirmwareManager = {
                        currentRoute = AppRoute.FirmwareManager
                    },
                )
                AnimatedContent(
                    targetState = effectiveRoute.takeUnless { it == AppRoute.Home },
                    modifier = Modifier.fillMaxSize(),
                    transitionSpec = {
                        ((slideInHorizontally(tween(180, easing = FastOutSlowInEasing)) { it / 12 } +
                            fadeIn(tween(150))) togetherWith fadeOut(tween(120))).using(null)
                    },
                    label = "detailRoute",
                ) { route ->
                    if (route != null) {
                        Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
                            when (route) {
                                is AppRoute.ContainerEditor -> ContainerEditorScreen(
                                    active = route == effectiveRoute,
                                    containerId = route.containerId,
                                    operation = containerOperation,
                                    onClose = navigateBackToHome,
                                )
                                AppRoute.FirmwareManager -> FirmwareManagerScreen(
                                    active = route == effectiveRoute,
                                    onBack = navigateBackToHome,
                                )
                                is AppRoute.Logs -> LogsScreen(
                                    active = route == effectiveRoute,
                                    containerId = route.containerId,
                                    onBack = navigateBackToHome,
                                )
                                AppRoute.Home -> Unit
                            }
                        }
                    }
                }
            }
        }
    }
}

// The Material top bar handles status bars. A visible action bar owns the
// navigation inset so its background can extend behind the system controls.
@Composable
internal fun DetailLayout(
    topBar: @Composable () -> Unit,
    hasBottomBar: Boolean = false,
    bottomBar: @Composable () -> Unit = {},
    snackbarHost: @Composable () -> Unit = {},
    content: @Composable () -> Unit,
) {
    Column(
        Modifier.fillMaxSize()
            .windowInsetsPadding(WindowInsets.safeDrawing.only(WindowInsetsSides.Horizontal))
            .imePadding(),
    ) {
        topBar()
        Box(
            Modifier.weight(1f).then(if (hasBottomBar) Modifier else Modifier.navigationBarsPadding()),
        ) {
            content()
            Box(Modifier.align(Alignment.BottomCenter)) { snackbarHost() }
        }
        bottomBar()
    }
}
