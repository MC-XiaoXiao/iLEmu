package com.xxiao.ilemu.ui.compose

import android.content.Intent
import android.graphics.Bitmap
import android.net.Uri
import android.os.SystemClock
import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExposedDropdownMenuAnchorType
import androidx.compose.material3.ExposedDropdownMenuBox
import androidx.compose.material3.ExposedDropdownMenuDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SegmentedButton
import androidx.compose.material3.SegmentedButtonDefaults
import androidx.compose.material3.SingleChoiceSegmentedButtonRow
import androidx.compose.material3.SnackbarDuration
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.unit.dp
import androidx.documentfile.provider.DocumentFile
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerLogo
import com.xxiao.ilemu.containers.JsonObjectValue
import com.xxiao.ilemu.containers.ContainerOperation
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.containers.ContainerStorage
import com.xxiao.ilemu.containers.ContainerTasks
import com.xxiao.ilemu.firmware.DownloadState
import com.xxiao.ilemu.firmware.DownloadedFirmwareStore
import com.xxiao.ilemu.firmware.FirmwareCatalog
import com.xxiao.ilemu.firmware.FirmwareDownloadService
import com.xxiao.ilemu.firmware.FirmwareIdentity
import com.xxiao.ilemu.firmware.FirmwareImporter
import com.xxiao.ilemu.firmware.FirmwareMetadata
import com.xxiao.ilemu.firmware.FirmwarePreparation
import com.xxiao.ilemu.firmware.FirmwareRelease
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private val JitSizes = listOf(8, 16, 32, 64, 128)
private const val DefaultLocalSourceHint = "可导入 rootfs、解包的 IPSW 或容器快照，自动识别版本。"

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun ContainerEditorScreen(
    active: Boolean,
    containerId: String?,
    operation: ContainerOperation,
    onClose: () -> Unit,
) {
    val context = LocalContext.current
    val app = context.applicationContext
    val scope = rememberCoroutineScope()
    val density = LocalDensity.current
    val repository = remember(context) { ContainerRepository(context) }
    val firmwareStore = remember(context) { DownloadedFirmwareStore(app) }
    val defaults = remember(context) { AppSettings(context) }
    val models = remember { FirmwareMetadata.models() }
    val snackbarHostState = remember { SnackbarHostState() }
    val scrollState = rememberLazyListState()

    val editing = containerId != null
    val opState = operation.state

    var initError by remember { mutableStateOf<String?>(null) }
    var original by remember(containerId) {
        mutableStateOf(
            runCatching {
                val loaded = containerId?.let { ContainerRepository.cached(it) ?: error("容器不存在") }
                loaded?.let { check(!ContainerTasks.isBusy(it.id) || opState.working) { "容器正在使用中" } }
                loaded
            }.onFailure { initError = it.message ?: "无法读取容器" }.getOrNull(),
        )
    }

    val initialEntry = original
    var name by rememberSaveable(containerId) { mutableStateOf(initialEntry?.name.orEmpty()) }
    var nameError by remember { mutableStateOf<String?>(null) }
    var userEditedName by rememberSaveable(containerId) { mutableStateOf(false) }
    var lastSuggestedName by rememberSaveable(containerId) { mutableStateOf("") }

    var selectedDeviceIndex by rememberSaveable(containerId) {
        mutableIntStateOf(models.indexOfFirst { it.identifier == initialEntry?.device }.coerceAtLeast(0))
    }
    var deviceMenuExpanded by remember { mutableStateOf(false) }

    var storageTree by rememberSaveable(containerId) { mutableStateOf(initialEntry?.storageTree.orEmpty()) }
    var sourceUriString by rememberSaveable(containerId) { mutableStateOf<String?>(null) }
    var localMode by rememberSaveable(containerId) { mutableStateOf(false) }
    var sourceRequest by remember { mutableIntStateOf(0) }
    var resolvingSource by remember { mutableStateOf(localMode && sourceUriString != null) }
    var resolvingStorage by remember { mutableStateOf(false) }
    val working = opState.working || resolvingSource || resolvingStorage
    var savedReleaseBuild by rememberSaveable(containerId) { mutableStateOf<String?>(null) }
    var savedReleaseUrl by rememberSaveable(containerId) { mutableStateOf<String?>(null) }
    var releases by remember { mutableStateOf<List<FirmwareRelease>>(emptyList()) }
    var catalogLoading by remember { mutableStateOf(false) }
    var selectedReleaseIndex by remember { mutableIntStateOf(0) }
    var firmwareMenuExpanded by remember { mutableStateOf(false) }
    var catalogReloadTick by remember { mutableIntStateOf(0) }

    var identity by remember { mutableStateOf<FirmwareIdentity?>(null) }
    var sourceInfoText by remember {
        mutableStateOf(
            initialEntry?.let {
                "iOS ${it.version} (${it.build})，" + if (it.ready) "已就绪" else "等待导入运行固件"
            } ?: DefaultLocalSourceHint,
        )
    }

    var cores by rememberSaveable(containerId) {
        mutableIntStateOf((initialEntry?.cores ?: defaults.defaultCores).coerceIn(1, 8))
    }
    var jitCacheMiB by rememberSaveable(containerId) {
        val raw = initialEntry?.jitCacheMiB ?: defaults.defaultJit
        mutableIntStateOf(raw.takeIf { it in JitSizes } ?: JitSizes.first())
    }
    var headless by rememberSaveable(containerId) { mutableStateOf(initialEntry?.headless ?: false) }
    var decryptionKey by rememberSaveable(containerId) { mutableStateOf(initialEntry?.decryptionKey.orEmpty()) }
    var keyError by remember { mutableStateOf<String?>(null) }
    var advancedExpanded by rememberSaveable(containerId) { mutableStateOf(false) }

    var statusText by remember { mutableStateOf(initError.orEmpty()) }
    var logoSummary by remember { mutableStateOf("") }
    var canResetLogo by remember { mutableStateOf(false) }
    var logoPreview by remember { mutableStateOf<Bitmap?>(null) }

    // Dialog states
    var showRenameDialog by remember { mutableStateOf(false) }
    var showKeyDialog by remember { mutableStateOf(false) }
    var showStorageDialog by remember { mutableStateOf(false) }
    var pendingStorageConfirm by remember { mutableStateOf<Pair<Boolean, Uri?>?>(null) } // Pair(isSet, uri)
    var showCoresDialog by remember { mutableStateOf(false) }
    var showJitDialog by remember { mutableStateOf(false) }
    var showLogoDialog by rememberSaveable(containerId) { mutableStateOf(false) }
    var showDeleteDialog by remember { mutableStateOf(false) }

    val folderNames = remember { mutableMapOf<Uri, String>() }
    suspend fun folderName(uri: Uri): String {
        folderNames[uri]?.let { return it }
        val name = withContext(Dispatchers.IO) {
            runCatching { DocumentFile.fromTreeUri(app, uri)?.name }.getOrNull() ?: "所选文件夹"
        }
        folderNames[uri] = name
        return name
    }

    fun showError(message: String) {
        statusText = message
        scope.launch {
            snackbarHostState.showSnackbar(message, duration = SnackbarDuration.Long)
        }
    }

    fun suggestName(devIdx: Int = selectedDeviceIndex, local: Boolean = localMode, rels: List<FirmwareRelease> = releases, relIdx: Int = selectedReleaseIndex, idt: FirmwareIdentity? = identity) {
        if (original != null || userEditedName) return
        val model = models.getOrNull(devIdx) ?: return
        val version = if (local) idt?.version else rels.getOrNull(relIdx)?.version
        val candidate = if (!version.isNullOrBlank()) "${model.name} iOS $version" else model.name
        if (name != candidate) {
            lastSuggestedName = candidate
            name = candidate
        }
    }

    fun updateExisting(change: (Container) -> Container) {
        val current = original ?: return
        if (working) {
            Toast.makeText(context, "正在保存，请稍候", Toast.LENGTH_SHORT).show()
            return
        }
        statusText = ""
        operation.start(current.id, { repository.update(current.id, change) })
    }

    // Activity result launchers
    val logoPicker = rememberLauncherForActivityResult(ActivityResultContracts.GetContent()) { uri ->
        val entry = original ?: return@rememberLauncherForActivityResult
        if (uri != null && !working) {
            val model = models.first { it.identifier == entry.device }
            statusText = ""
            operation.start(entry.id, {
                ContainerLogo(repository.home(entry)).select(app.contentResolver, uri, model.width, model.height)
            })
        }
    }

    val sourcePicker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null) {
            // Invalidate the old grant and identity before the next click can run.
            resolvingSource = true
            identity = null
            localMode = true
            sourceUriString = uri.toString()
            sourceRequest++
        }
    }

    val storagePicker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null && uri.toString() != storageTree) {
            pendingStorageConfirm = true to uri
        }
    }

    // Observe operation state changes
    LaunchedEffect(opState) {
        if (opState.working && opState.progress != null) {
            statusText = opState.progress
        }
        if (opState.completed) {
            operation.reset()
            onClose()
            return@LaunchedEffect
        }
        if (!opState.working) {
            original?.let { current ->
                val latest = runCatching { ContainerRepository.cached(current.id) ?: error("容器不存在") }.getOrElse { error ->
                    showError("无法读取容器：${error.message}")
                    onClose()
                    return@LaunchedEffect
                }
                original = latest
                name = latest.name
                cores = latest.cores
                jitCacheMiB = latest.jitCacheMiB
                headless = latest.headless
                decryptionKey = latest.decryptionKey
                if (storageTree != latest.storageTree) {
                    storageTree = latest.storageTree
                    statusText = ""
                }
            }
            opState.error?.let { err ->
                showError("保存失败：${err.message}")
                operation.consumeError()
            }
        }
    }

    // Defer archive migration, file checks and decoding until the logo can be seen.
    LaunchedEffect(original?.id, original?.ready, working, advancedExpanded, density) {
        val entry = original ?: return@LaunchedEffect
        if (working || !advancedExpanded) return@LaunchedEffect
        val model = models.firstOrNull { it.identifier == entry.device }
        val sizePx = with(density) { 48.dp.roundToPx() }
        val result = withContext(Dispatchers.IO) {
            runCatching {
                val logo = ContainerLogo(repository.home(entry), firmwareStore.firmwareFile(entry))
                logo.preview(entry.ready, model, sizePx)
            }
        }
        result.onSuccess {
            logoSummary = it.summary
            canResetLogo = it.canReset
            logoPreview = it.thumbnail.getOrNull()
        }
        if (result.isFailure || result.getOrNull()?.thumbnail?.isFailure == true) showError("无法预览启动 Logo")
    }

    // Load online firmware catalog when needed
    val fixedDeviceModel = original?.takeIf { it.ready || it.firmware != null }?.let { current ->
        models.firstOrNull { it.identifier == current.device }?.toString() ?: current.device
    }
    val needsOnlineCatalog = original?.ready != true && original?.firmware == null && !localMode && initError == null

    LaunchedEffect(selectedDeviceIndex, needsOnlineCatalog, catalogReloadTick) {
        if (!needsOnlineCatalog) return@LaunchedEffect
        val device = models.getOrNull(selectedDeviceIndex)?.identifier ?: return@LaunchedEffect
        catalogLoading = true
        releases = emptyList()
        selectedReleaseIndex = 0
        val result = withContext(Dispatchers.IO) {
            runCatching { FirmwareCatalog(app).releases(device) }
        }
        catalogLoading = false
        val loaded = result.getOrDefault(emptyList())
        releases = loaded
        val matchedIndex = savedReleaseBuild?.let { build ->
            loaded.indexOfFirst { it.build == build && it.url == savedReleaseUrl }.takeIf { it >= 0 }
                ?: loaded.indexOfFirst { it.build == build }.takeIf { it >= 0 }
        } ?: 0
        savedReleaseBuild = loaded.getOrNull(matchedIndex)?.build
        savedReleaseUrl = loaded.getOrNull(matchedIndex)?.url
        selectedReleaseIndex = matchedIndex
        suggestName(rels = loaded, relIdx = matchedIndex)
        if (result.isFailure && !working) {
            statusText = "获取固件失败：${result.exceptionOrNull()?.message}；可切换至「本地导入」。"
        }
    }

    // Inspect selected local firmware folder
    LaunchedEffect(sourceUriString, localMode, sourceRequest) {
        if (!localMode) return@LaunchedEffect
        val uriStr = sourceUriString
        if (uriStr == null) {
            identity = null
            sourceInfoText = DefaultLocalSourceHint
            return@LaunchedEffect
        }
        val uri = Uri.parse(uriStr)
        identity = null
        sourceInfoText = "正在识别所选文件夹中的固件 plist…"
        statusText = ""
        resolvingSource = true
        try {
            withContext(Dispatchers.IO) {
                app.contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            val result = withContext(Dispatchers.IO) {
                runCatching { FirmwareImporter(app).identity(uri) }
            }
            val parsed = result.getOrNull()
            sourceInfoText = parsed?.let { "已识别：iOS ${it.version} (${it.build})\n文件夹：${folderName(uri)}" }
                ?: "目录识别失败：${result.exceptionOrNull()?.message ?: "未找到有效的固件信息"}"
            identity = parsed
            var nextDeviceIdx = selectedDeviceIndex
            parsed?.devices?.firstOrNull()?.let { device ->
                val idx = models.indexOfFirst { it.identifier == device }
                if (idx >= 0 && fixedDeviceModel == null) {
                    selectedDeviceIndex = idx
                    nextDeviceIdx = idx
                }
            }
            suggestName(devIdx = nextDeviceIdx, local = true, idt = parsed)
        } catch (error: Exception) {
            if (error is CancellationException) throw error
            sourceUriString = null
            showError(error.message ?: "无法访问所选文件夹")
        } finally {
            resolvingSource = false
        }
    }

    // Initial name suggestion when ready/fixed or switching modes
    LaunchedEffect(Unit) {
        if (!needsOnlineCatalog && sourceUriString == null) {
            suggestName()
        }
    }

    fun handleBack() {
        if (working) {
            Toast.makeText(context, "正在保存，请稍候", Toast.LENGTH_SHORT).show()
        } else {
            operation.reset()
            onClose()
        }
    }

    BackHandler(enabled = active) { handleBack() }

    fun validateName(value: String): String? =
        if (value.length in 1..80) null else "请输入容器名称（1–80 个字符）"

    fun validateKey(value: String): String? =
        if (value.isEmpty() || value.matches(Regex("[a-fA-F0-9]{72}"))) null
        else "RootFS 密钥应为 72 位十六进制字符串"

    fun prepareFirmware() {
        if (operation.state.working || resolvingSource || resolvingStorage || original?.ready == true || initError != null) return
        nameError = null
        keyError = null
        try {
            val trimmedName = original?.name ?: name.trim()
            validateName(trimmedName)?.let {
                nameError = it
                scope.launch { scrollState.animateScrollToItem(0) }
                return
            }
            val device = original?.device?.takeIf { fixedDeviceModel != null } ?: models[selectedDeviceIndex].identifier
            val key = if (editing) original?.decryptionKey.orEmpty() else decryptionKey.trim()
            validateKey(key)?.let {
                advancedExpanded = true
                keyError = it
                return
            }
            val source = if (localMode) sourceUriString?.let(Uri::parse) else null
            if (localMode) {
                require(source != null) { "请先选择要导入的固件文件夹" }
                require(identity != null && identity!!.accepts(device)) { "请先完成目录识别，并选择匹配的设备" }
            }
            val selected = if (!localMode && original?.firmware == null && original?.ready != true) {
                releases.getOrNull(selectedReleaseIndex)
            } else null
            require(original?.firmware != null || source != null || selected != null) { "请选择固件版本或切换到本地导入" }

            val entry = (original ?: Container(name = trimmedName, device = device)).copy(
                name = trimmedName,
                device = device,
                storageTree = storageTree,
                decryptionKey = key,
                headless = headless,
                cores = cores,
                jitCacheMiB = jitCacheMiB,
                version = selected?.version ?: original?.version ?: "",
                build = selected?.build ?: original?.build ?: "",
                firmware = original?.firmware ?: selected?.json()?.let(JsonObjectValue::of),
            )
            statusText = if (source != null) "正在导入固件，请保持此页面打开…" else "正在保存容器…"
            var lastImportPublishAt = 0L
            var lastImportPhase = ""
            var lastImportPercent: Int? = null
            operation.start(
                entry.id,
                {
                    if (source != null) {
                        FirmwareImporter(app).importTree(entry, source) { phase, percent ->
                            val now = SystemClock.elapsedRealtime()
                            if (phase == lastImportPhase && percent == lastImportPercent) return@importTree
                            if (phase == lastImportPhase && percent != 100 && percent != 0 && now - lastImportPublishAt < 250L) return@importTree
                            lastImportPhase = phase
                            lastImportPercent = percent
                            lastImportPublishAt = now
                            val label = if (phase == "固件已就绪") phase else DownloadState.formatStage(phase, percent)
                            operation.updateProgress("$label，请保持此页面打开")
                        }
                    } else {
                        repository.save(entry)
                    }
                },
                {
                    if (source == null && !entry.ready && entry.firmware != null) {
                        FirmwareDownloadService.start(app, entry.id)
                    }
                },
            )
        } catch (error: Exception) {
            showError(error.message ?: "无法准备固件")
        }
    }

    val isReady = original?.ready == true
    val hasExistingFirmware = original?.firmware != null
    val prepareLabel = when {
        editing && localMode -> "导入固件"
        editing -> "准备固件"
        localMode -> "创建并导入"
        else -> "创建并下载"
    }
    var storageSummary by remember(storageTree) {
        mutableStateOf(if (storageTree.isEmpty()) "App 存储" else "所选文件夹")
    }
    LaunchedEffect(storageTree) {
        if (storageTree.isNotEmpty()) storageSummary = folderName(Uri.parse(storageTree))
    }
    val chevronRotation by animateFloatAsState(if (advancedExpanded) 180f else 0f, label = "advancedArrow")

    DetailLayout(
        hasBottomBar = !isReady && initError == null,
        snackbarHost = { SnackbarHost(hostState = snackbarHostState) },
        topBar = {
            TopAppBar(
                title = { Text(if (editing) "容器设置" else "添加容器") },
                navigationIcon = {
                    IconButton(onClick = ::handleBack) {
                        Icon(
                            painter = painterResource(R.drawable.ic_back),
                            contentDescription = "返回",
                        )
                    }
                },
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainer,
                ),
            )
        },
        bottomBar = {
            if (!isReady && initError == null) {
                Surface(
                    color = MaterialTheme.colorScheme.surfaceContainerHigh,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .navigationBarsPadding()
                            .padding(horizontal = 16.dp, vertical = 12.dp),
                    ) {
                        Button(
                            onClick = ::prepareFirmware,
                            enabled = !working,
                            modifier = Modifier
                                .fillMaxWidth()
                                .height(48.dp),
                        ) {
                            Text(prepareLabel)
                        }
                    }
                }
            }
        },
    ) {
        LazyColumn(
            state = scrollState,
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(bottom = 24.dp),
        ) {
            if (initError != null) {
                item(key = "error", contentType = "error") {
                    Text(
                        text = statusText,
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.error,
                        modifier = Modifier.padding(horizontal = SettingsHorizontalInset, vertical = 16.dp),
                    )
                }
                return@LazyColumn
            }
            item(key = "basic", contentType = "header") {
                SettingsSectionHeader(title = "基本信息", isFirst = true)
            }
            item(key = "name", contentType = "name") {
                if (editing) {
                    SettingsItem(
                        title = "容器名称",
                        summary = name,
                        enabled = !working,
                        onClick = { showRenameDialog = true },
                    )
                } else {
                    OutlinedTextField(
                        value = name,
                        onValueChange = { updated ->
                            if (updated.length <= 80) {
                                name = updated
                                nameError = null
                                val trimmed = updated.trim()
                                userEditedName = trimmed.isNotEmpty() && trimmed != lastSuggestedName
                            }
                        },
                        label = { Text("容器名称") },
                        placeholder = { Text("例如：我的 iPhone") },
                        singleLine = true,
                        isError = nameError != null,
                        supportingText = nameError?.let { msg -> { Text(msg) } },
                        enabled = !working,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = SettingsHorizontalInset, vertical = 8.dp),
                    )
                }
            }
            item(key = "device", contentType = "device") {
                if (fixedDeviceModel != null) {
                    SettingsItem(
                        title = "设备型号",
                        summary = fixedDeviceModel,
                    )
                } else {
                    ExposedDropdownMenuBox(
                        expanded = deviceMenuExpanded,
                        onExpandedChange = { if (!working) deviceMenuExpanded = it },
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = SettingsHorizontalInset, vertical = 8.dp),
                    ) {
                        OutlinedTextField(
                            value = models.getOrNull(selectedDeviceIndex)?.toString().orEmpty(),
                            onValueChange = {},
                            readOnly = true,
                            label = { Text("设备型号") },
                            trailingIcon = { ExposedDropdownMenuDefaults.TrailingIcon(expanded = deviceMenuExpanded) },
                            enabled = !working,
                            modifier = Modifier
                                .fillMaxWidth()
                                .menuAnchor(ExposedDropdownMenuAnchorType.PrimaryNotEditable),
                        )
                        ExposedDropdownMenu(
                            expanded = deviceMenuExpanded,
                            onDismissRequest = { deviceMenuExpanded = false },
                        ) {
                            models.forEachIndexed { index, option ->
                                DropdownMenuItem(
                                    text = { Text(option.toString()) },
                                    onClick = {
                                        deviceMenuExpanded = false
                                        if (selectedDeviceIndex != index) {
                                            selectedDeviceIndex = index
                                            savedReleaseBuild = null
                                            savedReleaseUrl = null
                                            suggestName(devIdx = index)
                                        }
                                    },
                                )
                            }
                        }
                    }
                }
            }
            if (isReady) {
                item(key = "firmware", contentType = "setting") {
                    SettingsItem(
                        title = "运行固件",
                        summary = sourceInfoText,
                    )
                }
            } else {
                item(key = "source", contentType = "source") {
                    SingleChoiceSegmentedButtonRow(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = SettingsHorizontalInset, vertical = 10.dp),
                    ) {
                        SegmentedButton(
                            selected = !localMode,
                            onClick = {
                                if (localMode) {
                                    localMode = false
                                    sourceUriString = null
                                    identity = null
                                    sourceInfoText = DefaultLocalSourceHint
                                    statusText = ""
                                    suggestName(local = false)
                                }
                            },
                            shape = SegmentedButtonDefaults.itemShape(index = 0, count = 2),
                            enabled = !working,
                        ) {
                            Text(if (hasExistingFirmware) "已有在线固件" else "在线下载")
                        }
                        SegmentedButton(
                            selected = localMode,
                            onClick = {
                                if (!localMode) {
                                    localMode = true
                                    if (sourceUriString == null) {
                                        sourceInfoText = DefaultLocalSourceHint
                                        statusText = ""
                                    }
                                    suggestName(local = true)
                                }
                            },
                            shape = SegmentedButtonDefaults.itemShape(index = 1, count = 2),
                            enabled = !working,
                        ) {
                            Text("本地导入")
                        }
                    }
                }
                item(key = "firmwareSource", contentType = "firmwareSource") {
                    if (!localMode) {
                        if (hasExistingFirmware) {
                            Text(
                                text = sourceInfoText,
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.padding(horizontal = SettingsHorizontalInset, vertical = 4.dp),
                            )
                        } else {
                            val firmwareFieldText = when {
                                catalogLoading -> "正在获取固件版本…"
                                releases.isEmpty() -> "暂无可校验的固件"
                                else -> releases.getOrNull(selectedReleaseIndex)?.toString().orEmpty()
                            }
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .padding(
                                        start = SettingsHorizontalInset,
                                        end = SettingsHorizontalInset - 4.dp,
                                        top = 4.dp,
                                        bottom = 4.dp,
                                    ),
                            ) {
                                ExposedDropdownMenuBox(
                                    expanded = firmwareMenuExpanded,
                                    onExpandedChange = {
                                        if (!working && !catalogLoading && releases.isNotEmpty()) {
                                            firmwareMenuExpanded = it
                                        }
                                    },
                                    modifier = Modifier.weight(1f),
                                ) {
                                    OutlinedTextField(
                                        value = firmwareFieldText,
                                        onValueChange = {},
                                        readOnly = true,
                                        label = { Text("在线固件版本") },
                                        trailingIcon = {
                                            ExposedDropdownMenuDefaults.TrailingIcon(expanded = firmwareMenuExpanded)
                                        },
                                        enabled = !working && !catalogLoading && releases.isNotEmpty(),
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .menuAnchor(ExposedDropdownMenuAnchorType.PrimaryNotEditable),
                                    )
                                }
                                Spacer(modifier = Modifier.width(4.dp))
                                IconButton(
                                    onClick = { catalogReloadTick++ },
                                    enabled = !working,
                                    modifier = Modifier.size(48.dp),
                                ) {
                                    Icon(
                                        painter = painterResource(R.drawable.ic_refresh),
                                        contentDescription = "刷新版本列表",
                                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                        modifier = Modifier.size(22.dp),
                                    )
                                }
                            }
                            Text(
                                text = "在线下载后自动校验并解包运行固件。",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.padding(horizontal = SettingsHorizontalInset, vertical = 4.dp),
                            )
                        }
                    } else {
                        FilledTonalButton(
                            onClick = { sourcePicker.launch(sourceUriString?.let(Uri::parse)) },
                            enabled = !working,
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = SettingsHorizontalInset, vertical = 4.dp)
                                .height(48.dp),
                        ) {
                            Text(if (sourceUriString != null) "重新选择固件文件夹" else "选择固件文件夹")
                        }
                        Surface(
                            color = MaterialTheme.colorScheme.surfaceContainer,
                            shape = RoundedCornerShape(12.dp),
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = SettingsHorizontalInset, vertical = 6.dp),
                        ) {
                            Text(
                                text = sourceInfoText,
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp),
                            )
                        }
                    }
                }
            }
            item(key = "storage", contentType = "setting") {
                SettingsItem(
                    title = "存储位置",
                    summary = storageSummary,
                    enabled = !working,
                    onClick = { showStorageDialog = true },
                )
            }
            item(key = "runtime", contentType = "header") {
                SettingsSectionHeader(title = "运行参数")
            }
            item(key = "cores", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.session_jit_cores),
                    summary = cores.toString(),
                    enabled = !working,
                    onClick = { showCoresDialog = true },
                )
            }
            item(key = "jit", contentType = "setting") {
                SettingsItem(
                    title = "每执行器 JIT 缓存",
                    summary = "$jitCacheMiB MiB",
                    enabled = !working,
                    onClick = { showJitDialog = true },
                )
            }
            item(key = "advanced", contentType = "setting") {
                SettingsItem(
                    title = "高级选项",
                    trailing = {
                        Icon(
                            painter = painterResource(R.drawable.ic_expand_more),
                            contentDescription = if (advancedExpanded) "已展开" else "已收起",
                            tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier.rotate(chevronRotation),
                        )
                    },
                    onClick = { advancedExpanded = !advancedExpanded },
                )
            }
            item(key = "advancedOptions", contentType = "advancedOptions") {
                AnimatedVisibility(visible = advancedExpanded) {
                    Column(modifier = Modifier.fillMaxWidth()) {
                        SwitchSettingsItem(
                            title = "无画面诊断",
                            checked = headless,
                            enabled = !working,
                            onCheckedChange = { checked ->
                                headless = checked
                                if (editing) updateExisting { it.copy(headless = checked) }
                            },
                        )

                        if (editing) {
                            SettingsItem(
                                title = "启动 Logo",
                                summary = logoSummary,
                                enabled = !working,
                                trailing = {
                                    Box(
                                        contentAlignment = Alignment.Center,
                                        modifier = Modifier
                                            .size(48.dp)
                                            .clip(RoundedCornerShape(8.dp))
                                            .background(Color.Black)
                                            .padding(6.dp),
                                    ) {
                                        logoPreview?.let { bmp ->
                                            Image(
                                                bitmap = bmp.asImageBitmap(),
                                                contentDescription = null,
                                                contentScale = ContentScale.Fit,
                                                modifier = Modifier.fillMaxSize(),
                                            )
                                        }
                                    }
                                },
                                onClick = { showLogoDialog = true },
                            )
                        }

                        if (!isReady) {
                            if (editing) {
                                SettingsItem(
                                    title = "RootFS 解密密钥",
                                    summary = if (decryptionKey.isEmpty()) "自动获取" else "已设置",
                                    enabled = !working,
                                    onClick = { showKeyDialog = true },
                                )
                            } else {
                                OutlinedTextField(
                                    value = decryptionKey,
                                    onValueChange = { updated ->
                                        if (updated.length <= 72) {
                                            decryptionKey = updated
                                            keyError = null
                                        }
                                    },
                                    label = { Text("RootFS 解密密钥（可选）") },
                                    placeholder = { Text("自动获取失败时填写") },
                                    singleLine = true,
                                    isError = keyError != null,
                                    supportingText = keyError?.let { msg -> { Text(msg) } },
                                    enabled = !working,
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = SettingsHorizontalInset, vertical = 8.dp),
                                )
                            }
                        }
                    }
                }
            }
            if (statusText.isNotEmpty()) {
                item(key = "status", contentType = "status") {
                    Text(
                        text = statusText,
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(
                            start = SettingsHorizontalInset,
                            end = SettingsHorizontalInset,
                            top = 12.dp,
                        ),
                    )
                }
            }

            if (editing) {
                item(key = "actions", contentType = "header") {
                    SettingsSectionHeader(title = "容器操作")
                }
                item(key = "delete", contentType = "setting") {
                    SettingsItem(
                        title = "删除容器",
                        summary = "移除此容器及其运行固件和数据",
                        titleColor = MaterialTheme.colorScheme.error,
                        enabled = !working,
                        onClick = {
                            val entry = original ?: return@SettingsItem
                            if (working || ContainerTasks.isBusy(entry.id)) {
                                showError("容器正在使用中，暂不可删除")
                            } else {
                                showDeleteDialog = true
                            }
                        },
                    )
                }
            }
        }
    }

    // Dialogs
    if (firmwareMenuExpanded) {
        AlertDialog(
            onDismissRequest = { firmwareMenuExpanded = false },
            title = { Text("在线固件版本") },
            text = {
                LazyColumn(Modifier.fillMaxWidth().heightIn(max = 420.dp)) {
                    itemsIndexed(
                        items = releases,
                        key = { _, release -> "${release.build}:${release.url}" },
                        contentType = { _, _ -> "release" },
                    ) { index, release ->
                        DropdownMenuItem(
                            text = { Text(release.toString()) },
                            onClick = {
                                firmwareMenuExpanded = false
                                selectedReleaseIndex = index
                                savedReleaseBuild = release.build
                                savedReleaseUrl = release.url
                                suggestName(relIdx = index)
                            },
                        )
                    }
                }
            },
            confirmButton = {},
            dismissButton = {
                TextButton(onClick = { firmwareMenuExpanded = false }) { Text("取消") }
            },
        )
    }

    if (showRenameDialog && editing) {
        EditTextDialog(
            title = "修改容器名称",
            label = "容器名称",
            initialValue = name,
            maxLength = 80,
            validate = ::validateName,
            onConfirm = { updated ->
                if (updated != name) {
                    name = updated
                    updateExisting { it.copy(name = updated) }
                }
            },
            onDismiss = { showRenameDialog = false },
        )
    }

    if (showKeyDialog && editing) {
        EditTextDialog(
            title = "修改 RootFS 解密密钥",
            label = "RootFS 解密密钥",
            placeholder = "留空自动获取",
            initialValue = decryptionKey,
            maxLength = 72,
            secret = true,
            validate = ::validateKey,
            onConfirm = { updated ->
                if (updated != decryptionKey) {
                    decryptionKey = updated
                    updateExisting { it.copy(decryptionKey = updated) }
                }
            },
            onDismiss = { showKeyDialog = false },
        )
    }

    if (showStorageDialog) {
        SingleChoiceDialog(
            title = "存储位置",
            options = listOf("App 存储", "选择文件夹…"),
            selectedIndex = if (storageTree.isEmpty()) 0 else 1,
            onSelect = { which ->
                if (which == 1) {
                    storagePicker.launch(storageTree.takeIf { it.isNotEmpty() }?.let(Uri::parse))
                } else if (storageTree.isNotEmpty()) {
                    pendingStorageConfirm = true to null
                }
            },
            onDismiss = { showStorageDialog = false },
        )
    }

    pendingStorageConfirm?.let { (_, uri) ->
        var folder by remember(uri) { mutableStateOf(folderNames[uri] ?: "所选文件夹") }
        LaunchedEffect(uri) { if (uri != null) folder = folderName(uri) }
        val message = if (uri == null) {
            "切换后将停止同步到原文件夹。卸载 App 会同时删除 App 内的容器。"
        } else {
            "将固件和数据同步到「$folder」。停止运行后会自动同步，文件夹和 App 内的运行副本都会占用空间。"
        }
        ConfirmDialog(
            title = "更改存储位置？",
            message = message,
            confirmText = "确定",
            onConfirm = {
                resolvingStorage = true
                scope.launch {
                    try {
                        if (uri != null) withContext(Dispatchers.IO) {
                            app.contentResolver.takePersistableUriPermission(
                                uri,
                                Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION,
                            )
                        }
                        if (uri != null) folderName(uri)
                        val tree = uri?.toString().orEmpty()
                        val entry = original
                        if (entry == null) {
                            storageTree = tree
                        } else {
                            if (entry.ready && tree.isNotEmpty()) statusText = "正在同步到所选文件夹…"
                            operation.start(entry.id, {
                                val latest = repository.get(entry.id)
                                if (latest.ready && tree.isNotEmpty()) {
                                    ContainerStorage(app).checkpoint(latest.copy(storageTree = tree))
                                }
                                repository.update(entry.id) { it.copy(storageTree = tree) }
                            })
                        }
                    } catch (error: Exception) {
                        if (error is CancellationException) throw error
                        showError("无法更改存储位置：${error.message}")
                    } finally {
                        resolvingStorage = false
                    }
                }
            },
            onDismiss = { pendingStorageConfirm = null },
        )
    }

    if (showCoresDialog) {
        val options = (1..8).toList()
        SingleChoiceDialog(
            title = stringResource(R.string.session_jit_cores),
            options = options.map { it.toString() },
            selectedIndex = options.indexOf(cores).coerceAtLeast(0),
            onSelect = { idx ->
                val value = options[idx]
                cores = value
                if (editing) updateExisting { it.copy(cores = value) }
            },
            onDismiss = { showCoresDialog = false },
        )
    }

    if (showJitDialog) {
        SingleChoiceDialog(
            title = "每执行器 JIT 缓存",
            options = JitSizes.map { "$it MiB" },
            selectedIndex = JitSizes.indexOf(jitCacheMiB).coerceAtLeast(0),
            onSelect = { idx ->
                val value = JitSizes[idx]
                jitCacheMiB = value
                if (editing) updateExisting { it.copy(jitCacheMiB = value) }
            },
            onDismiss = { showJitDialog = false },
        )
    }

    if (showLogoDialog && editing) {
        AlertDialog(
            onDismissRequest = { showLogoDialog = false },
            title = { Text("启动 Logo") },
            text = {
                Column(modifier = Modifier.fillMaxWidth()) {
                    Text(
                        text = "选择本地图像",
                        style = SettingsTitleStyle,
                        color = MaterialTheme.colorScheme.onSurface,
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable {
                                showLogoDialog = false
                                if (!working) logoPicker.launch("image/*")
                            }
                            .padding(vertical = 14.dp, horizontal = 4.dp),
                    )
                    Text(
                        text = "重置",
                        style = SettingsTitleStyle,
                        color = MaterialTheme.colorScheme.onSurface.copy(alpha = if (canResetLogo) 1f else 0.38f),
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable(enabled = canResetLogo) {
                                showLogoDialog = false
                                val entry = original ?: return@clickable
                                if (!working) {
                                    statusText = ""
                                    operation.start(entry.id, {
                                        val logo = ContainerLogo(repository.home(entry), firmwareStore.firmwareFile(entry))
                                        if (entry.ready && logo.canRecover) FirmwarePreparation(app).recoverLogo(entry)
                                        logo.reset()
                                    })
                                }
                            }
                            .padding(vertical = 14.dp, horizontal = 4.dp),
                    )
                }
            },
            confirmButton = {},
            dismissButton = {
                TextButton(onClick = { showLogoDialog = false }) {
                    Text("取消")
                }
            },
        )
    }

    if (showDeleteDialog && editing) {
        val entry = original
        if (entry != null) {
            ConfirmDialog(
                title = "删除“${entry.name}”？",
                message = if (entry.legacy) "移除列表项，保留原有固件目录。"
                else "此容器的运行固件和数据将被删除，已下载的固件包会保留。",
                confirmText = "删除",
                isDestructive = true,
                onConfirm = {
                    operation.start(
                        entry.id,
                        {
                            ContainerStorage(app).delete(repository.get(entry.id))
                            repository.removeOwned(entry.id)
                        },
                        {
                            Toast.makeText(app, "已删除 ${entry.name}", Toast.LENGTH_SHORT).show()
                        },
                    )
                },
                onDismiss = { showDeleteDialog = false },
            )
        }
    }
}

@Composable
private fun EditTextDialog(
    title: String,
    label: String,
    initialValue: String,
    maxLength: Int,
    placeholder: String = "",
    secret: Boolean = false,
    validate: (String) -> String?,
    onConfirm: (String) -> Unit,
    onDismiss: () -> Unit,
) {
    var value by remember { mutableStateOf(initialValue) }
    var error by remember { mutableStateOf<String?>(null) }

    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(title) },
        text = {
            OutlinedTextField(
                value = value,
                onValueChange = { updated ->
                    if (updated.length <= maxLength) {
                        value = updated
                        error = null
                    }
                },
                label = { Text(label) },
                placeholder = if (placeholder.isNotEmpty()) ({ Text(placeholder) }) else null,
                singleLine = true,
                visualTransformation = if (secret) PasswordVisualTransformation() else VisualTransformation.None,
                isError = error != null,
                supportingText = error?.let { msg -> { Text(msg) } },
                modifier = Modifier.fillMaxWidth(),
            )
        },
        confirmButton = {
            TextButton(onClick = {
                val trimmed = value.trim()
                val err = validate(trimmed)
                if (err != null) {
                    error = err
                } else {
                    onDismiss()
                    onConfirm(trimmed)
                }
            }) {
                Text("确定")
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text("取消")
            }
        },
    )
}
