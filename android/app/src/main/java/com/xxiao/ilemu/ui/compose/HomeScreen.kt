// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui.compose

import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.compose.animation.core.FastOutLinearInEasing
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.animation.core.animateDp
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.tween
import androidx.compose.animation.core.updateTransition
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.PagerState
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExtendedFloatingActionButton
import androidx.compose.material3.FloatingActionButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationBar
import androidx.compose.material3.NavigationBarItem
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarDuration
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBarState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalResources
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.hideFromAccessibility
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.NativeBridge
import com.xxiao.ilemu.R
import com.xxiao.ilemu.SessionLauncher
import com.xxiao.ilemu.SessionSettings
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.containers.ContainerStorage
import com.xxiao.ilemu.containers.ContainerTasks
import com.xxiao.ilemu.firmware.DownloadState
import com.xxiao.ilemu.firmware.FirmwareDownloadService
import com.xxiao.ilemu.firmware.FirmwareMetadata
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.io.File

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun HomeScreen(
    launcher: SessionLauncher,
    pagerState: PagerState,
    libraryListState: LazyListState,
    settingsScrollState: LazyListState,
    libraryTopBarState: TopAppBarState,
    settingsTopBarState: TopAppBarState,
    appearance: Int,
    followSystemColors: Boolean,
    ready: Boolean,
    isHomeActive: Boolean,
    initialNotice: String?,
    onAppearanceChange: (Int) -> Unit,
    onFollowSystemColorsChange: (Boolean) -> Unit,
    onAddContainer: () -> Unit,
    onOpenContainerSettings: (String) -> Unit,
    onOpenLogs: (String) -> Unit,
    onOpenFirmwareManager: () -> Unit,
) {
    val context = LocalContext.current
    val resources = LocalResources.current
    val lifecycleOwner = LocalLifecycleOwner.current
    val scope = rememberCoroutineScope()
    val homeVisible by rememberUpdatedState(isHomeActive)
    val repository = remember(context) { ContainerRepository(context) }
    val settings = remember(context) { AppSettings(context) }
    val snackbarHostState = remember { SnackbarHostState() }

    var sortOrder by remember { mutableIntStateOf(settings.containerSortOrder) }
    var isResumed by remember { mutableStateOf(lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) }
    var lastError by remember { mutableStateOf<String?>(null) }
    var fabHiddenByScroll by remember { mutableStateOf(false) }

    var pendingStop by remember { mutableStateOf<Container?>(null) }
    var pendingDelete by remember { mutableStateOf<Container?>(null) }

    var cards by remember { mutableStateOf<List<ContainerCardModel>?>(null) }

    var shownNotice by remember { mutableStateOf<String?>(null) }
    LaunchedEffect(initialNotice, isHomeActive) {
        if (isHomeActive && !initialNotice.isNullOrBlank() && initialNotice != shownNotice) {
            shownNotice = initialNotice
            snackbarHostState.showSnackbar(initialNotice, duration = SnackbarDuration.Long)
        }
    }

    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            when (event) {
                Lifecycle.Event.ON_RESUME -> isResumed = true
                Lifecycle.Event.ON_PAUSE -> isResumed = false
                else -> Unit
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
    }

    LaunchedEffect(isHomeActive, pagerState.settledPage) {
        if (isHomeActive && pagerState.settledPage == 0) fabHiddenByScroll = false
    }

    // StateFlow replays the latest snapshots on resume. No timer runs while idle.
    LaunchedEffect(ready, isHomeActive, isResumed, pagerState.currentPage, sortOrder) {
        if (!ready || !isHomeActive || !isResumed || pagerState.currentPage != 0) return@LaunchedEffect
        val order = sortOrder
        val (models, sessions) = withContext(Dispatchers.IO) {
            FirmwareMetadata.models().associate { it.identifier to it.name } to NativeBridge.sessions
        }
        combine(
            ContainerRepository.containers, ContainerTasks.activeIds, DownloadState.changes, sessions,
        ) { entries, busy, _, session ->
            val runningId = session?.takeIf { it.running }?.owner
            runCatching {
                val sorted = sortContainers(entries ?: repository.list(), order)
                buildList(sorted.size) {
                    for (entry in sorted) add(ContainerCardModel.from(context, entry, repository, models, entry.id in busy, runningId))
                } to null
            }.getOrElse { emptyList<ContainerCardModel>() to it.message }
        }.distinctUntilChanged().flowOn(Dispatchers.IO).collect { (loaded, error) ->
            cards = loaded
            if (error != null && error != lastError) {
                scope.launch { snackbarHostState.showSnackbar(error, duration = SnackbarDuration.Long) }
            }
            lastError = error
        }
    }

    BackHandler(enabled = isHomeActive && pagerState.currentPage != 0) {
        scope.launch { pagerState.animateScrollToPage(0) }
    }

    val atTop by remember {
        derivedStateOf { !libraryListState.canScrollBackward }
    }
    val atBottomOfScrollable by remember {
        derivedStateOf { libraryListState.canScrollBackward && !libraryListState.canScrollForward }
    }
    val fabVisible = pagerState.currentPage == 0 && (atTop || (!fabHiddenByScroll && !atBottomOfScrollable))
    val fabExpanded = atTop

    fun toast(msg: String) = Toast.makeText(context, msg, Toast.LENGTH_LONG).show()

    fun handlePrimary(entry: Container) {
        scope.launch {
            runCatching {
                val (current, arguments) = withContext(Dispatchers.IO) {
                    val value = repository.get(entry.id)
                    value to if (value.ready) SessionSettings(value).bootArguments(context) else null
                }
                if (!homeVisible || !lifecycleOwner.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) return@launch
                val busy = ContainerTasks.isBusy(current.id)
                when {
                    !current.ready && busy -> FirmwareDownloadService.pause(context)
                    !current.ready -> FirmwareDownloadService.start(context, current.id)
                    !busy -> {
                        launcher.launch(requireNotNull(arguments), current.id)
                        return@launch // No synchronous index reload during session preparation.
                    }
                    withContext(Dispatchers.IO) { NativeBridge.ownsRunningSession(current.id) } -> {
                        if (homeVisible) pendingStop = current
                    }
                    else -> toast(resources.getString(R.string.container_syncing_wait))
                }
            }.onFailure { if (isActive) toast(it.message ?: resources.getString(R.string.error_operation_incomplete)) }
        }
    }

    Scaffold(
        modifier = Modifier.fillMaxSize().semantics { if (!isHomeActive) hideFromAccessibility() },
        contentWindowInsets = WindowInsets(0, 0, 0, 0),
        snackbarHost = { SnackbarHost(hostState = snackbarHostState) },
        floatingActionButton = {
            val fabTransition = updateTransition(targetState = fabVisible, label = "fabVisibility")
            val fabScale by fabTransition.animateFloat(
                transitionSpec = {
                    if (targetState) tween(durationMillis = 220, easing = FastOutSlowInEasing)
                    else tween(durationMillis = 160, easing = FastOutLinearInEasing)
                },
                label = "fabScale",
            ) { visible -> if (visible) 1f else 0f }
            val fabAlpha by fabTransition.animateFloat(
                transitionSpec = {
                    if (targetState) tween(durationMillis = 60)
                    else tween(durationMillis = 50, delayMillis = 110)
                },
                label = "fabAlpha",
            ) { visible -> if (visible) 1f else 0f }
            val fabElevation by fabTransition.animateDp(
                transitionSpec = {
                    if (targetState) tween(durationMillis = 160, delayMillis = 60)
                    else tween(durationMillis = 90)
                },
                label = "fabElevation",
            ) { visible -> if (visible) 6.dp else 0.dp }

            val fabShape = FloatingActionButtonDefaults.extendedFabShape
            if (fabVisible || fabTransition.currentState || fabScale > 0.01f) {
                ExtendedFloatingActionButton(
                    onClick = { if (fabVisible) onAddContainer() },
                    expanded = fabExpanded,
                    shape = fabShape,
                    elevation = FloatingActionButtonDefaults.elevation(
                        defaultElevation = 0.dp,
                        pressedElevation = 0.dp,
                        focusedElevation = 0.dp,
                        hoveredElevation = 0.dp,
                    ),
                    modifier = Modifier.graphicsLayer {
                        scaleX = fabScale
                        scaleY = fabScale
                        alpha = fabAlpha
                        shape = fabShape
                        shadowElevation = fabElevation.toPx()
                        clip = false
                    },
                    icon = {
                        Icon(
                            painter = painterResource(R.drawable.ic_add),
                            contentDescription = stringResource(R.string.add_container),
                        )
                    },
                    text = { Text(stringResource(R.string.add_container)) },
                )
            }
        },
        bottomBar = {
            NavigationBar(
                containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
            ) {
                val emulatorsSelected = pagerState.currentPage == 0
                NavigationBarItem(
                    selected = emulatorsSelected,
                    onClick = {
                        if (!emulatorsSelected) {
                            scope.launch { pagerState.animateScrollToPage(0) }
                        }
                    },
                    icon = {
                        Icon(
                            painter = painterResource(
                                if (emulatorsSelected) R.drawable.ic_containers_filled
                                else R.drawable.ic_containers_outlined,
                            ),
                            contentDescription = null,
                        )
                    },
                    label = { Text(stringResource(R.string.navigation_emulators)) },
                )
                val settingsSelected = pagerState.currentPage == 1
                NavigationBarItem(
                    selected = settingsSelected,
                    onClick = {
                        if (!settingsSelected) {
                            scope.launch { pagerState.animateScrollToPage(1) }
                        }
                    },
                    icon = {
                        Icon(
                            painter = painterResource(
                                if (settingsSelected) R.drawable.ic_settings_filled
                                else R.drawable.ic_settings,
                            ),
                            contentDescription = null,
                        )
                    },
                    label = { Text(stringResource(R.string.navigation_settings)) },
                )
            }
        },
    ) { innerPadding ->
        HorizontalPager(
            state = pagerState,
            beyondViewportPageCount = 1,
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
        ) { page ->
            when (page) {
                0 -> LibraryPage(
                    cards = cards.orEmpty(),
                    loaded = cards != null,
                    sortOrder = sortOrder,
                    listState = libraryListState,
                    topBarState = libraryTopBarState,
                    isScreenActive = isHomeActive && isResumed && pagerState.currentPage == 0,
                    onScrollDirectionChanged = { scrollingDown ->
                        fabHiddenByScroll = scrollingDown
                    },
                    onSortOrderChange = { next ->
                        settings.containerSortOrder = next
                        sortOrder = next
                    },
                    onPrimary = ::handlePrimary,
                    onLogs = { entry -> onOpenLogs(entry.id) },
                    onSettings = { entry ->
                        if (ContainerTasks.isBusy(entry.id)) {
                            toast(resources.getString(R.string.container_operation_wait))
                        } else {
                            onOpenContainerSettings(entry.id)
                        }
                    },
                    onDelete = { entry ->
                        if (ContainerTasks.isBusy(entry.id)) {
                            toast(resources.getString(R.string.container_operation_wait))
                        } else {
                            pendingDelete = entry
                        }
                    },
                    onClearWarning = { entry, expected ->
                        scope.launch(Dispatchers.IO) {
                            runCatching { DownloadState.clearWarning(repository, entry, expected) }
                        }
                    },
                )
                else -> SettingsPage(
                    scrollState = settingsScrollState,
                    topBarState = settingsTopBarState,
                    appearance = appearance,
                    followSystemColors = followSystemColors,
                    active = ready && isHomeActive && isResumed && pagerState.settledPage == 1,
                    onAppearanceChange = onAppearanceChange,
                    onFollowSystemColorsChange = onFollowSystemColorsChange,
                    onOpenFirmwareManager = onOpenFirmwareManager,
                )
            }
        }
    }

    pendingStop?.let { target ->
        ConfirmDialog(
            title = stringResource(R.string.container_stop_dialog_title, target.name),
            message = stringResource(R.string.emulator_stop_dialog_message),
            confirmText = stringResource(R.string.action_close),
            dismissText = stringResource(R.string.emulator_continue_running),
            isDestructive = true,
            onConfirm = {
                scope.launch {
                    runCatching {
                        withContext(Dispatchers.IO) {
                            NativeBridge.command(File(context.filesDir, "control.fifo").path, "quit", true)
                        }
                    }.onFailure { if (isActive) toast(it.message ?: resources.getString(R.string.error_operation_incomplete)) }
                }
            },
            onDismiss = { pendingStop = null },
        )
    }

    pendingDelete?.let { target ->
        ConfirmDialog(
            title = stringResource(R.string.container_delete_dialog_title, target.name),
            message = stringResource(
                if (target.legacy) R.string.container_delete_legacy_message
                else R.string.container_delete_message,
            ),
            confirmText = stringResource(R.string.action_delete),
            isDestructive = true,
            onConfirm = {
                val app = context.applicationContext
                runCatching {
                    ContainerTasks.run(
                        app,
                        target.id,
                        {
                            ContainerStorage(app).delete(repository.get(target.id))
                            repository.removeOwned(target.id)
                        },
                        { error ->
                            app.mainExecutor.execute {
                                val message = error?.let { app.getString(R.string.container_delete_failed, it.message) }
                                    ?: app.getString(R.string.container_deleted, target.name)
                                Toast.makeText(app, message, Toast.LENGTH_LONG).show()
                            }
                        },
                    )
                }.onFailure { toast(it.message ?: resources.getString(R.string.error_operation_incomplete)) }
            },
            onDismiss = { pendingDelete = null },
        )
    }
}

private fun sortContainers(entries: List<Container>, order: Int): List<Container> = when (order) {
    1 -> entries.sortedBy { it.name.lowercase() }
    2 -> entries.sortedWith(compareByDescending<Container> { versionKey(it.version) }.thenBy { it.name.lowercase() })
    else -> entries
}

private fun versionKey(version: String): Long {
    val parts = version.split('.').mapNotNull { it.toLongOrNull() }
    var key = 0L
    for (i in 0 until 3) key = key * 1000L + (parts.getOrNull(i) ?: 0L).coerceIn(0L, 999L)
    return key
}
