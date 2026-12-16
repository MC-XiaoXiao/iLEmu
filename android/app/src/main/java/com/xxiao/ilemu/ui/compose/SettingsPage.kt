package com.xxiao.ilemu.ui.compose

import android.content.ActivityNotFoundException
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.widget.Toast
import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Column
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
    NONE, EXECUTOR, LOG_TAIL, DEFAULT_CORES, DEFAULT_JIT, DOWNLOAD_THREADS, APPEARANCE, LICENSES
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun SettingsPage(
    scrollState: ScrollState,
    topBarState: TopAppBarState,
    appearance: Int,
    followSystemColors: Boolean,
    refreshSignal: Int,
    onAppearanceChange: (Int) -> Unit,
    onFollowSystemColorsChange: (Boolean) -> Unit,
    onOpenFirmwareManager: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val prefs = remember(context) { AppSettings(context) }
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior(topBarState)

    var keepAwake by remember { mutableStateOf(prefs.keepAwake) }
    var haptics by remember { mutableStateOf(prefs.haptics) }
    var bindVolumeKeys by remember { mutableStateOf(prefs.bindVolumeKeys) }
    var useHostCamera by remember { mutableStateOf(prefs.useHostCamera) }
    var sessionExecutor by remember { mutableStateOf(prefs.sessionExecutor) }
    var logTailKiB by remember { mutableIntStateOf(prefs.logTailKiB) }
    var defaultCores by remember { mutableIntStateOf(prefs.defaultCores) }
    var defaultJit by remember { mutableIntStateOf(prefs.defaultJit) }
    var downloadThreads by remember { mutableIntStateOf(prefs.downloadThreads) }
    var firmwareSummary by remember { mutableStateOf("正在读取…") }

    var activeDialog by remember { mutableStateOf(SettingsDialog.NONE) }
    var licenseFiles by remember { mutableStateOf<List<String>>(emptyList()) }
    var activeLicense by remember { mutableStateOf<Pair<String, String>?>(null) }

    val unavailable = remember(context) { SessionExecutor.nativeUnavailableReason(context) }
    val effectiveExecutor = if (unavailable == null) sessionExecutor else SessionExecutor.JIT
    val availableExecutors = remember(unavailable) {
        SessionExecutor.entries.filter { it == SessionExecutor.JIT || unavailable == null }
    }

    LaunchedEffect(refreshSignal) {
        val summary = withContext(Dispatchers.IO) {
            val (count, totalBytes) = DownloadedFirmwareStore(context).summary()
            if (count == 0) "暂无已下载固件"
            else "共 $count 个固件（${DownloadedFirmwareStore.formatSize(totalBytes)}）"
        }
        firmwareSummary = summary
    }

    val executorSummary = when (effectiveExecutor) {
        SessionExecutor.JIT -> {
            val base = stringResource(R.string.session_executor_jit_default)
            if (unavailable != null) "$base\n$unavailable" else base
        }
        SessionExecutor.NATIVE_A32 ->
            "${stringResource(R.string.session_executor_native_a32)}\n${SessionExecutor.nativeStatusDescription(context)}\n${stringResource(R.string.session_native_scheduling)}"
    }

    val appearanceModes = listOf(-1, 1, 2)
    val appearanceLabels = listOf("跟随系统", "浅色", "深色")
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
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding)
                .verticalScroll(scrollState)
                .padding(bottom = 24.dp),
        ) {
            SettingsSectionHeader(title = "交互", isFirst = true)
            SwitchSettingsItem(
                title = "运行时保持屏幕常亮",
                checked = keepAwake,
                onCheckedChange = {
                    keepAwake = it
                    prefs.keepAwake = it
                },
            )
            SwitchSettingsItem(
                title = "按键振动反馈",
                checked = haptics,
                onCheckedChange = {
                    haptics = it
                    prefs.haptics = it
                },
            )
            SwitchSettingsItem(
                title = "使用主机音量键",
                summary = "开启后按设备音量键将触发模拟音量键",
                checked = bindVolumeKeys,
                onCheckedChange = {
                    bindVolumeKeys = it
                    prefs.bindVolumeKeys = it
                },
            )
            SwitchSettingsItem(
                title = "使用主机相机",
                summary = "关闭时相机取景将显示彩条测试画面",
                checked = useHostCamera,
                onCheckedChange = {
                    useHostCamera = it
                    prefs.useHostCamera = it
                },
            )

            SettingsSectionHeader(title = stringResource(R.string.session_execution_settings))
            SettingsItem(
                title = stringResource(R.string.session_executor),
                summary = executorSummary,
                onClick = {
                    if (unavailable != null) {
                        Toast.makeText(context, unavailable, Toast.LENGTH_SHORT).show()
                    } else {
                        activeDialog = SettingsDialog.EXECUTOR
                    }
                },
            )
            SettingsItem(
                title = "日志读取上限",
                summary = AppSettings.formatLogTail(logTailKiB),
                onClick = { activeDialog = SettingsDialog.LOG_TAIL },
            )

            SettingsSectionHeader(title = "JIT 默认设置")
            SettingsItem(
                title = stringResource(R.string.session_jit_cores),
                summary = defaultCores.toString(),
                onClick = { activeDialog = SettingsDialog.DEFAULT_CORES },
            )
            SettingsItem(
                title = "每执行器 JIT 缓存",
                summary = "$defaultJit MiB",
                onClick = { activeDialog = SettingsDialog.DEFAULT_JIT },
            )

            SettingsSectionHeader(title = "下载")
            SettingsItem(
                title = "下载线程数",
                summary = downloadThreads.toString(),
                onClick = { activeDialog = SettingsDialog.DOWNLOAD_THREADS },
            )
            SettingsItem(
                title = "固件管理",
                summary = firmwareSummary,
                onClick = onOpenFirmwareManager,
            )

            SettingsSectionHeader(title = "外观")
            SettingsItem(
                title = "主题模式",
                summary = appearanceSummary,
                onClick = { activeDialog = SettingsDialog.APPEARANCE },
            )
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                SwitchSettingsItem(
                    title = "跟随系统颜色",
                    checked = followSystemColors,
                    onCheckedChange = onFollowSystemColorsChange,
                )
            }

            SettingsSectionHeader(title = "关于")
            SettingsItem(
                title = "iLEmu",
                summary = BuildConfig.VERSION_NAME,
            )
            SettingsItem(
                title = stringResource(R.string.github_repository),
                summary = "MC-XiaoXiao/iLEmu",
                onClick = {
                    try {
                        context.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(githubRepoUrl)))
                    } catch (_: ActivityNotFoundException) {
                        Toast.makeText(context, "没有可用的浏览器", Toast.LENGTH_SHORT).show()
                    }
                },
            )
            SettingsItem(
                title = "开源许可",
                summary = "查看第三方组件许可协议",
                onClick = {
                    val collected = collectLicenseAssets(context)
                    if (collected.isEmpty()) {
                        Toast.makeText(context, "未找到开源许可文件", Toast.LENGTH_SHORT).show()
                    } else {
                        licenseFiles = collected
                        activeDialog = SettingsDialog.LICENSES
                    }
                },
            )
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
                title = "日志读取上限",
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
        SettingsDialog.DEFAULT_CORES -> {
            val options = (1..8).toList()
            SingleChoiceDialog(
                title = stringResource(R.string.session_jit_cores),
                options = options.map { it.toString() },
                selectedIndex = options.indexOf(defaultCores).coerceAtLeast(0),
                onSelect = { index ->
                    val chosen = options[index]
                    defaultCores = chosen
                    prefs.defaultCores = chosen
                },
                onDismiss = { activeDialog = SettingsDialog.NONE },
            )
        }
        SettingsDialog.DEFAULT_JIT -> {
            val options = listOf(8, 16, 32, 64, 128)
            SingleChoiceDialog(
                title = "每执行器 JIT 缓存",
                options = options.map { "$it MiB" },
                selectedIndex = options.indexOf(defaultJit).coerceAtLeast(0),
                onSelect = { index ->
                    val chosen = options[index]
                    defaultJit = chosen
                    prefs.defaultJit = chosen
                },
                onDismiss = { activeDialog = SettingsDialog.NONE },
            )
        }
        SettingsDialog.DOWNLOAD_THREADS -> {
            val options = (1..8).toList()
            SingleChoiceDialog(
                title = "下载线程数",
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
                title = "主题模式",
                options = appearanceLabels,
                selectedIndex = appearanceModes.indexOf(appearance).coerceAtLeast(0),
                onSelect = { index -> onAppearanceChange(appearanceModes[index]) },
                onDismiss = { activeDialog = SettingsDialog.NONE },
            )
        }
        SettingsDialog.LICENSES -> {
            AlertDialog(
                onDismissRequest = { activeDialog = SettingsDialog.NONE },
                title = { Text("开源许可") },
                text = {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 420.dp)
                            .verticalScroll(rememberScrollState()),
                    ) {
                        licenseFiles.forEach { path ->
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
                                                }.getOrElse { "无法读取许可文件：${it.message}" }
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
                        Text("关闭")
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
                    Text("关闭")
                }
            },
        )
    }
}

private fun collectLicenseAssets(context: android.content.Context, root: String = "licenses"): List<String> {
    val result = mutableListOf<String>()
    fun walk(path: String) {
        val children = runCatching { context.assets.list(path) }.getOrNull().orEmpty().sorted()
        if (children.isEmpty()) result += path
        else children.forEach { walk("$path/$it") }
    }
    val top = runCatching { context.assets.list(root) }.getOrNull().orEmpty().sorted()
    top.forEach { walk("$root/$it") }
    return result
}
