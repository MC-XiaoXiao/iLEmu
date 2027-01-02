// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui.compose

import android.content.ActivityNotFoundException
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.widget.Toast
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyListState
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.statusBars
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.selection.SelectionContainer
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.MediumTopAppBar
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.material3.TopAppBarState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalResources
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.BuildConfig
import com.xxiao.ilemu.R
import com.xxiao.ilemu.SessionExecutor
import com.xxiao.ilemu.firmware.DownloadedFirmwareStore
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private enum class SettingsDialog {
    NONE, EXECUTOR, LOG_TAIL, DOWNLOAD_THREADS, APPEARANCE, LICENSES
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun SettingsPage(
    scrollState: LazyListState,
    topBarState: TopAppBarState,
    appearance: Int,
    followSystemColors: Boolean,
    active: Boolean,
    onAppearanceChange: (Int) -> Unit,
    onFollowSystemColorsChange: (Boolean) -> Unit,
    onOpenFirmwareManager: () -> Unit,
) {
    val context = LocalContext.current
    val resources = LocalResources.current
    val scope = rememberCoroutineScope()
    val prefs = remember(context) { AppSettings(context) }
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior(topBarState)

    var keepAwake by remember { mutableStateOf(prefs.keepAwake) }
    var simulateScreenBrightness by remember { mutableStateOf(prefs.simulateScreenBrightness) }
    var haptics by remember { mutableStateOf(prefs.haptics) }
    var bindVolumeKeys by remember { mutableStateOf(prefs.bindVolumeKeys) }
    var useHostCamera by remember { mutableStateOf(prefs.useHostCamera) }
    var useHostMicrophone by remember { mutableStateOf(prefs.useHostMicrophone) }
    var syncHostBattery by remember { mutableStateOf(prefs.syncHostBattery) }
    var networkAccess by remember { mutableStateOf(prefs.networkAccess) }
    var sessionExecutor by remember { mutableStateOf(prefs.sessionExecutor) }
    var logTailKiB by remember { mutableIntStateOf(prefs.logTailKiB) }
    var downloadThreads by remember { mutableIntStateOf(prefs.downloadThreads) }
    var firmwareSummary by remember { mutableStateOf(resources.getString(R.string.status_loading)) }

    var activeDialog by remember { mutableStateOf(SettingsDialog.NONE) }
    var licenseFiles by remember { mutableStateOf<List<String>>(emptyList()) }
    var activeLicense by remember { mutableStateOf<Pair<String, String>?>(null) }

    var unavailable by remember { mutableStateOf<String?>(null) }
    var checkedExecutor by remember { mutableStateOf(false) }
    LaunchedEffect(context) {
        unavailable = withContext(Dispatchers.IO) { SessionExecutor.nativeUnavailableReason(context.applicationContext) }
        checkedExecutor = true
    }
    val effectiveExecutor = if (unavailable == null) sessionExecutor else SessionExecutor.JIT
    val availableExecutors = remember(unavailable) {
        SessionExecutor.entries.filter { it == SessionExecutor.JIT || unavailable == null }
    }

    // The pager also composes this page while the library is visible.
    LaunchedEffect(active) {
        if (!active) return@LaunchedEffect
        val summary = withContext(Dispatchers.IO) {
            val (count, totalBytes) = DownloadedFirmwareStore(context).summary()
            if (count == 0) resources.getString(R.string.firmware_manager_empty)
            else resources.getString(R.string.firmware_manager_summary, count, DownloadedFirmwareStore.formatSize(totalBytes))
        }
        firmwareSummary = summary
    }

    val executorSummary = when (effectiveExecutor) {
        SessionExecutor.JIT -> {
            if (unavailable != null) {
                "${stringResource(R.string.session_executor_jit)}\n$unavailable"
            } else {
                stringResource(R.string.session_executor_jit_default)
            }
        }
        SessionExecutor.NATIVE_A32 ->
            "${stringResource(R.string.session_executor_native_a32)}\n${stringResource(R.string.session_executor_native_a32_supported)}"
    }

    val appearanceModes = listOf(-1, 1, 2)
    val appearanceLabels = listOf(
        stringResource(R.string.settings_theme_follow_system),
        stringResource(R.string.settings_theme_light),
        stringResource(R.string.settings_theme_dark),
    )
    val appearanceSummary = appearanceLabels[appearanceModes.indexOf(appearance).coerceAtLeast(0)]

    val githubRepoUrl = stringResource(R.string.github_repository_url)

    Scaffold(
        modifier = Modifier
            .fillMaxSize()
            .nestedScroll(scrollBehavior.nestedScrollConnection),
        contentWindowInsets = WindowInsets.statusBars,
        topBar = {
            MediumTopAppBar(
                title = { Text(text = stringResource(R.string.navigation_settings)) },
                scrollBehavior = scrollBehavior,
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
                ),
            )
        },
    ) { innerPadding ->
        LazyColumn(
            state = scrollState,
            modifier = Modifier.fillMaxSize().padding(innerPadding),
            contentPadding = PaddingValues(bottom = 24.dp),
        ) {
            item(key = "interaction", contentType = "header") {
                SettingsSectionHeader(title = stringResource(R.string.settings_section_interaction), isFirst = true)
            }
            item(key = "awake", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_keep_awake),
                    checked = keepAwake,
                    onCheckedChange = {
                        keepAwake = it
                        prefs.keepAwake = it
                    },
                )
            }
            item(key = "screenBrightness", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_simulate_screen_brightness),
                    checked = simulateScreenBrightness,
                    onCheckedChange = {
                        simulateScreenBrightness = it
                        prefs.simulateScreenBrightness = it
                    },
                )
            }
            item(key = "syncHostBattery", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_sync_host_battery),
                    summary = stringResource(R.string.settings_sync_host_battery_summary),
                    checked = syncHostBattery,
                    onCheckedChange = {
                        syncHostBattery = it
                        prefs.syncHostBattery = it
                    },
                )
            }
            item(key = "haptics", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_haptics),
                    checked = haptics,
                    onCheckedChange = {
                        haptics = it
                        prefs.haptics = it
                    },
                )
            }
            item(key = "volume", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_bind_volume_keys),
                    summary = stringResource(R.string.settings_bind_volume_keys_summary),
                    checked = bindVolumeKeys,
                    onCheckedChange = {
                        bindVolumeKeys = it
                        prefs.bindVolumeKeys = it
                    },
                )
            }
            item(key = "hardwareNetwork", contentType = "header") {
                SettingsSectionHeader(title = stringResource(R.string.settings_section_hardware_network))
            }
            item(key = "camera", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_camera_input),
                    summary = stringResource(R.string.settings_camera_input_summary),
                    checked = useHostCamera,
                    onCheckedChange = {
                        useHostCamera = it
                        prefs.useHostCamera = it
                    },
                )
            }
            item(key = "microphone", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_microphone_input),
                    summary = stringResource(R.string.settings_microphone_input_summary),
                    checked = useHostMicrophone,
                    onCheckedChange = {
                        useHostMicrophone = it
                        prefs.useHostMicrophone = it
                    },
                )
            }
            item(key = "network", contentType = "switch") {
                SwitchSettingsItem(
                    title = stringResource(R.string.settings_network_access),
                    checked = networkAccess,
                    onCheckedChange = {
                        networkAccess = it
                        prefs.networkAccess = it
                    },
                )
            }
            item(key = "execution", contentType = "header") {
                SettingsSectionHeader(title = stringResource(R.string.session_execution_settings))
            }
            item(key = "executor", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.session_executor),
                    summary = if (checkedExecutor) executorSummary else stringResource(R.string.settings_executor_checking),
                    enabled = checkedExecutor,
                    onClick = {
                        if (unavailable != null) {
                            Toast.makeText(context, unavailable, Toast.LENGTH_SHORT).show()
                        } else {
                            activeDialog = SettingsDialog.EXECUTOR
                        }
                    },
                )
            }
            item(key = "logTail", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.settings_log_tail_limit),
                    summary = AppSettings.formatLogTail(logTailKiB),
                    onClick = { activeDialog = SettingsDialog.LOG_TAIL },
                )
            }
            item(key = "download", contentType = "header") {
                SettingsSectionHeader(title = stringResource(R.string.settings_section_download))
            }
            item(key = "threads", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.settings_download_threads),
                    summary = downloadThreads.toString(),
                    onClick = { activeDialog = SettingsDialog.DOWNLOAD_THREADS },
                )
            }
            item(key = "firmware", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.firmware_manager_title),
                    summary = firmwareSummary,
                    onClick = onOpenFirmwareManager,
                )
            }
            item(key = "appearance", contentType = "header") {
                SettingsSectionHeader(title = stringResource(R.string.settings_section_appearance))
            }
            item(key = "theme", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.settings_theme_mode),
                    summary = appearanceSummary,
                    onClick = { activeDialog = SettingsDialog.APPEARANCE },
                )
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                item(key = "colors", contentType = "switch") {
                    SwitchSettingsItem(
                        title = stringResource(R.string.settings_follow_system_colors),
                        checked = followSystemColors,
                        onCheckedChange = onFollowSystemColorsChange,
                    )
                }
            }
            item(key = "about", contentType = "header") {
                SettingsSectionHeader(title = stringResource(R.string.settings_section_about))
            }
            item(key = "version", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.app_name),
                    summary = BuildConfig.VERSION_NAME,
                )
            }
            item(key = "repository", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.github_repository),
                    summary = "MC-XiaoXiao/iLEmu",
                    onClick = {
                        try {
                            context.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(githubRepoUrl)))
                        } catch (_: ActivityNotFoundException) {
                            Toast.makeText(context, R.string.settings_no_browser, Toast.LENGTH_SHORT).show()
                        }
                    },
                )
            }
            item(key = "licenses", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.settings_open_source_licenses),
                    onClick = {
                        scope.launch {
                            val collected = withContext(Dispatchers.IO) {
                                collectLicenseAssets(context.applicationContext)
                            }
                            if (collected.isEmpty()) {
                                Toast.makeText(context, R.string.settings_licenses_not_found, Toast.LENGTH_SHORT).show()
                            } else {
                                licenseFiles = collected
                                activeDialog = SettingsDialog.LICENSES
                            }
                        }
                    },
                )
            }
        }
    }

    when (activeDialog) {
        SettingsDialog.NONE -> Unit
        SettingsDialog.EXECUTOR -> {
            val labels = availableExecutors.map { stringResource(it.label) }
            SingleChoiceDialog(
                title = stringResource(R.string.session_executor),
                options = labels,
                selectedIndex = availableExecutors.indexOf(sessionExecutor).coerceAtLeast(0),
                onSelect = { index ->
                    val chosen = availableExecutors[index]
                    sessionExecutor = chosen
                    prefs.sessionExecutor = chosen
                },
                onDismiss = { activeDialog = SettingsDialog.NONE },
            )
        }
        SettingsDialog.LOG_TAIL -> {
            val options = AppSettings.LOG_TAIL_OPTIONS_KIB
            SingleChoiceDialog(
                title = stringResource(R.string.settings_log_tail_limit),
                options = options.map(AppSettings::formatLogTail),
                selectedIndex = options.indexOf(logTailKiB).coerceAtLeast(0),
                onSelect = { index ->
                    val chosen = options[index]
                    logTailKiB = chosen
                    prefs.logTailKiB = chosen
                },
                onDismiss = { activeDialog = SettingsDialog.NONE },
            )
        }
        SettingsDialog.DOWNLOAD_THREADS -> {
            val options = (1..8).toList()
            SingleChoiceDialog(
                title = stringResource(R.string.settings_download_threads),
                options = options.map { it.toString() },
                selectedIndex = options.indexOf(downloadThreads).coerceAtLeast(0),
                onSelect = { index ->
                    val chosen = options[index]
                    downloadThreads = chosen
                    prefs.downloadThreads = chosen
                },
                onDismiss = { activeDialog = SettingsDialog.NONE },
            )
        }
        SettingsDialog.APPEARANCE -> {
            SingleChoiceDialog(
                title = stringResource(R.string.settings_theme_mode),
                options = appearanceLabels,
                selectedIndex = appearanceModes.indexOf(appearance).coerceAtLeast(0),
                onSelect = { index -> onAppearanceChange(appearanceModes[index]) },
                onDismiss = { activeDialog = SettingsDialog.NONE },
            )
        }
        SettingsDialog.LICENSES -> {
            AlertDialog(
                onDismissRequest = { activeDialog = SettingsDialog.NONE },
                title = { Text(stringResource(R.string.settings_open_source_licenses)) },
                text = {
                    LazyColumn(Modifier.fillMaxWidth().heightIn(max = 420.dp)) {
                        items(licenseFiles, key = { it }, contentType = { "license" }) { path ->
                            val label = path.removePrefix("licenses/")
                            Text(
                                text = label,
                                style = MaterialTheme.typography.bodyLarge,
                                color = MaterialTheme.colorScheme.onSurface,
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .clickable {
                                        activeDialog = SettingsDialog.NONE
                                        scope.launch {
                                            val content = withContext(Dispatchers.IO) {
                                                runCatching {
                                                    context.assets.open(path).bufferedReader().use { it.readText() }
                                                }.getOrElse { resources.getString(R.string.settings_license_read_failed, it.message) }
                                            }
                                            activeLicense = label to content
                                        }
                                    }
                                    .padding(vertical = 12.dp, horizontal = 4.dp),
                            )
                        }
                    }
                },
                confirmButton = {},
                dismissButton = {
                    TextButton(onClick = { activeDialog = SettingsDialog.NONE }) {
                        Text(stringResource(R.string.action_close))
                    }
                },
            )
        }
    }

    activeLicense?.let { (title, content) ->
        AlertDialog(
            onDismissRequest = { activeLicense = null },
            title = { Text(title) },
            text = {
                SelectionContainer {
                    Text(
                        text = content,
                        style = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 460.dp)
                            .verticalScroll(rememberScrollState()),
                    )
                }
            },
            confirmButton = {
                TextButton(onClick = { activeLicense = null }) {
                    Text(stringResource(R.string.action_close))
                }
            },
        )
    }
}

private var licenseCache: List<String>? = null

@Synchronized
private fun collectLicenseAssets(context: android.content.Context): List<String> {
    licenseCache?.let { return it }
    val root = "licenses"
    val result = mutableListOf<String>()
    fun walk(path: String) {
        val children = runCatching { context.assets.list(path) }.getOrNull().orEmpty().sorted()
        if (children.isEmpty()) result += path
        else children.forEach { walk("$path/$it") }
    }
    val top = runCatching { context.assets.list(root) }.getOrNull().orEmpty().sorted()
    top.forEach { walk("$root/$it") }
    return result.toList().also { licenseCache = it }
}
