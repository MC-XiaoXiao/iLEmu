package com.xxiao.ilemu.ui.compose

import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInHorizontally
import androidx.compose.animation.slideOutHorizontally
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.rememberTopAppBarState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.Saver
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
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
    initialNotice: String? = null,
) {
    val context = LocalContext.current
    val settings = remember(context) { AppSettings(context) }
    var appearance by remember { mutableIntStateOf(settings.appearance) }
    var followSystemColors by remember { mutableIntStateOf(if (settings.followSystemColors) 1 else 0) }
    var currentRoute by rememberSaveable(stateSaver = AppRoute.RouteSaver) {
        androidx.compose.runtime.mutableStateOf<AppRoute>(AppRoute.Home)
    }
    var homeRefreshTick by remember { mutableIntStateOf(0) }

    val pagerState = rememberPagerState(initialPage = 0, pageCount = { 2 })
    val libraryListState = rememberLazyListState()
    val settingsScrollState = rememberScrollState()
    val libraryTopBarState = rememberTopAppBarState()
    val settingsTopBarState = rememberTopAppBarState()

    val navigateBackToHome: () -> Unit = {
        currentRoute = AppRoute.Home
        homeRefreshTick++
    }

    ILEmuTheme(
        appearance = appearance,
        followSystemColors = followSystemColors == 1,
    ) {
        Surface(
            modifier = Modifier.fillMaxSize(),
            color = MaterialTheme.colorScheme.background,
        ) {
            AnimatedContent(
                targetState = currentRoute,
                transitionSpec = {
                    val enteringDetail = initialState is AppRoute.Home && targetState !is AppRoute.Home
                    val returningHome = initialState !is AppRoute.Home && targetState is AppRoute.Home
                    when {
                        enteringDetail -> {
                            (slideInHorizontally(tween(260, easing = FastOutSlowInEasing)) { it / 5 } +
                                fadeIn(tween(220))) togetherWith
                                (slideOutHorizontally(tween(260, easing = FastOutSlowInEasing)) { -it / 10 } +
                                    fadeOut(tween(180)))
                        }
                        returningHome -> {
                            (slideInHorizontally(tween(240, easing = FastOutSlowInEasing)) { -it / 10 } +
                                fadeIn(tween(200))) togetherWith
                                (slideOutHorizontally(tween(240, easing = FastOutSlowInEasing)) { it / 5 } +
                                    fadeOut(tween(180)))
                        }
                        else -> fadeIn(tween(180)) togetherWith fadeOut(tween(180))
                    }
                },
                label = "appRoute",
            ) { route ->
                when (route) {
                    AppRoute.Home -> HomeScreen(
                        launcher = launcher,
                        pagerState = pagerState,
                        libraryListState = libraryListState,
                        settingsScrollState = settingsScrollState,
                        libraryTopBarState = libraryTopBarState,
                        settingsTopBarState = settingsTopBarState,
                        appearance = appearance,
                        followSystemColors = followSystemColors == 1,
                        refreshTick = homeRefreshTick,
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
                    is AppRoute.ContainerEditor -> ContainerEditorScreen(
                        containerId = route.containerId,
                        operation = containerOperation,
                        onClose = navigateBackToHome,
                    )
                    AppRoute.FirmwareManager -> FirmwareManagerScreen(
                        onBack = navigateBackToHome,
                    )
                    is AppRoute.Logs -> LogsScreen(
                        containerId = route.containerId,
                        onBack = navigateBackToHome,
                    )
                }
            }
        }
    }
}
