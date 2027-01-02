// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.ui.compose

import android.content.Context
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
import androidx.compose.ui.platform.LocalResources
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.unit.dp
import androidx.documentfile.provider.DocumentFile
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.R
import com.xxiao.ilemu.SessionExecutor
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerLogo
import com.xxiao.ilemu.containers.JsonObjectValue
import com.xxiao.ilemu.containers.ContainerOperation
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.containers.ContainerStorage
import com.xxiao.ilemu.containers.ContainerTasks
import com.xxiao.ilemu.firmware.DownloadPhase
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

private val CoreOverrideOptions = listOf(Container.AUTO_CORES, 1, 2, 4)

private fun formatCoresLabel(context: Context, cores: Int, deviceCores: Int?, recommendAuto: Boolean = false): String = when {
    cores <= Container.AUTO_CORES -> when {
        deviceCores != null && recommendAuto -> context.getString(R.string.container_editor_cores_auto_device_recommended, deviceCores)
        deviceCores != null -> context.getString(R.string.container_editor_cores_auto_device, deviceCores)
        recommendAuto -> context.getString(R.string.container_editor_cores_auto_recommended)
        else -> context.getString(R.string.container_editor_cores_auto)
    }
    else -> context.getString(R.string.container_editor_cores_count, cores)
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
internal fun ContainerEditorScreen(
    active: Boolean,
    containerId: String?,
    operation: ContainerOperation,
    onClose: () -> Unit,
) {
    val context = LocalContext.current
    val resources = LocalResources.current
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

    var initError by remember(containerId) { mutableStateOf<String?>(null) }
    var original by remember(containerId) {
        mutableStateOf(
            runCatching {
                val loaded = containerId?.let { ContainerRepository.cached(it) ?: error(resources.getString(R.string.error_container_not_found)) }
                loaded?.let { check(!ContainerTasks.isBusy(it.id) || opState.working) { resources.getString(R.string.error_container_in_use) } }
                loaded
            }.onFailure { initError = it.message ?: resources.getString(R.string.container_editor_load_failed) }.getOrNull(),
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
    var releases by remember(containerId) { mutableStateOf<List<FirmwareRelease>>(emptyList()) }
    var catalogLoading by remember(containerId) { mutableStateOf(false) }
    var catalogFailed by remember(containerId) { mutableStateOf(false) }
    var selectedReleaseIndex by remember(containerId) { mutableIntStateOf(0) }
    var firmwareMenuExpanded by remember { mutableStateOf(false) }
    var catalogReloadTick by remember { mutableIntStateOf(0) }

    var identity by remember(containerId) { mutableStateOf<FirmwareIdentity?>(null) }
    var localSourceInfoText by remember(containerId) {
        mutableStateOf(resources.getString(R.string.container_editor_local_source_hint))
    }

    var cores by rememberSaveable(containerId) {
        mutableIntStateOf((initialEntry?.cores ?: Container.AUTO_CORES).coerceIn(Container.AUTO_CORES, Container.MAX_CORES))
    }
    var headless by rememberSaveable(containerId) { mutableStateOf(initialEntry?.headless ?: false) }
    var decryptionKey by rememberSaveable(containerId) { mutableStateOf(initialEntry?.decryptionKey.orEmpty()) }
    var keyError by remember { mutableStateOf<String?>(null) }
    var advancedExpanded by rememberSaveable(containerId) { mutableStateOf(false) }

    var statusText by remember(containerId) { mutableStateOf(initError.orEmpty()) }
    var logoSummary by remember { mutableStateOf("") }
    var canResetLogo by remember { mutableStateOf(false) }
    var logoPreview by remember { mutableStateOf<Bitmap?>(null) }

    // Dialog states
    var showRenameDialog by remember { mutableStateOf(false) }
    var showKeyDialog by remember { mutableStateOf(false) }
    var showStorageDialog by remember { mutableStateOf(false) }
    var pendingStorageConfirm by remember { mutableStateOf<Pair<Boolean, Uri?>?>(null) } // Pair(isSet, uri)
    var showCoresDialog by remember { mutableStateOf(false) }
    var showLogoDialog by rememberSaveable(containerId) { mutableStateOf(false) }
    var showDeleteDialog by remember { mutableStateOf(false) }

    val selectedExecutor = defaults.sessionExecutor
    var usingNativeExecutor by remember(selectedExecutor) { mutableStateOf(false) }
    LaunchedEffect(app, selectedExecutor) {
        usingNativeExecutor = selectedExecutor == SessionExecutor.NATIVE_A32 &&
            withContext(Dispatchers.IO) { SessionExecutor.nativeUnavailableReason(app) == null }
    }

    val folderNames = remember { mutableMapOf<Uri, String>() }
    suspend fun folderName(uri: Uri): String {
        folderNames[uri]?.let { return it }
        val name = withContext(Dispatchers.IO) {
            runCatching { DocumentFile.fromTreeUri(app, uri)?.name }.getOrNull()
                ?: app.getString(R.string.container_editor_selected_folder)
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

    fun busyWaitMessageRes(): Int = when {
        resolvingSource -> R.string.container_editor_inspecting_wait
        resolvingStorage || (opState.working && opState.kind == ContainerOperation.Kind.SYNC_STORAGE) ->
            R.string.container_editor_syncing_wait
        opState.working && opState.kind == ContainerOperation.Kind.IMPORT ->
            R.string.container_editor_importing_wait
        opState.working && opState.kind == ContainerOperation.Kind.DELETE ->
            R.string.firmware_manager_deleting_wait
        else -> R.string.container_editor_saving_wait
    }

    fun updateExisting(change: (Container) -> Container) {
        val current = original ?: return
        if (working) {
            Toast.makeText(context, busyWaitMessageRes(), Toast.LENGTH_SHORT).show()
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
                ContainerLogo(app, repository.home(entry)).select(app.contentResolver, uri, model.width, model.height)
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
                val latest = runCatching {
                    ContainerRepository.cached(current.id) ?: error(resources.getString(R.string.error_container_not_found))
                }.getOrElse { error ->
                    showError(resources.getString(R.string.container_editor_load_failed_detail, error.message))
                    onClose()
                    return@LaunchedEffect
                }
                original = latest
                name = latest.name
                cores = latest.cores
                headless = latest.headless
                decryptionKey = latest.decryptionKey
                if (storageTree != latest.storageTree) {
                    storageTree = latest.storageTree
                    statusText = ""
                }
            }
            opState.error?.let { err ->
                val errorRes = when (opState.kind) {
                    ContainerOperation.Kind.IMPORT -> R.string.container_editor_import_failed
                    ContainerOperation.Kind.SYNC_STORAGE -> R.string.container_editor_storage_change_failed
                    ContainerOperation.Kind.DELETE -> R.string.container_delete_failed
                    ContainerOperation.Kind.SAVE -> R.string.container_editor_save_failed
                }
                showError(resources.getString(errorRes, err.message))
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
                val logo = ContainerLogo(app, repository.home(entry), firmwareStore.firmwareFile(entry))
                logo.preview(entry.ready, model, sizePx)
            }
        }
        result.onSuccess {
            logoSummary = it.summary
            canResetLogo = it.canReset
            logoPreview = it.thumbnail.getOrNull()
        }
        if (result.isFailure || result.getOrNull()?.thumbnail?.isFailure == true) {
            showError(resources.getString(R.string.container_editor_logo_preview_failed))
        }
    }

    // Load online firmware catalog when needed
    val fixedDeviceModel = original?.takeIf { it.ready || it.firmware != null }?.let { current ->
        models.firstOrNull { it.identifier == current.device }?.toString() ?: current.device
    }
    val activeDeviceCores = (
        original?.takeIf { fixedDeviceModel != null }?.let { current ->
            models.firstOrNull { it.identifier == current.device }
        } ?: models.getOrNull(selectedDeviceIndex)
    )?.cores
    val needsOnlineCatalog = original?.ready != true && original?.firmware == null && !localMode && initError == null

    LaunchedEffect(selectedDeviceIndex, needsOnlineCatalog, catalogReloadTick) {
        if (!needsOnlineCatalog) return@LaunchedEffect
        val device = models.getOrNull(selectedDeviceIndex)?.identifier ?: return@LaunchedEffect
        catalogLoading = true
        catalogFailed = false
        if (!working) statusText = ""
        releases = emptyList()
        selectedReleaseIndex = 0
        val result = withContext(Dispatchers.IO) {
            runCatching { FirmwareCatalog(app).releases(device) }
        }
        catalogLoading = false
        catalogFailed = result.isFailure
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
            statusText = resources.getString(R.string.container_editor_catalog_fetch_failed, result.exceptionOrNull()?.message)
        } else if (!working) {
            statusText = ""
        }
    }

    // Inspect selected local firmware folder
    LaunchedEffect(sourceUriString, localMode, sourceRequest) {
        if (!localMode) return@LaunchedEffect
        val uriStr = sourceUriString
        if (uriStr == null) {
            identity = null
            localSourceInfoText = resources.getString(R.string.container_editor_local_source_hint)
            return@LaunchedEffect
        }
        val uri = Uri.parse(uriStr)
        identity = null
        localSourceInfoText = resources.getString(R.string.container_editor_inspecting_folder)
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
            localSourceInfoText = parsed?.let {
                resources.getString(R.string.container_editor_folder_identified, it.version, it.build, folderName(uri))
            } ?: resources.getString(
                R.string.container_editor_folder_inspect_failed,
                result.exceptionOrNull()?.message ?: resources.getString(R.string.container_editor_folder_no_valid_info),
            )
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
            showError(error.message ?: resources.getString(R.string.container_editor_folder_access_failed))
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
            Toast.makeText(context, busyWaitMessageRes(), Toast.LENGTH_SHORT).show()
        } else {
            operation.reset()
            onClose()
        }
    }

    BackHandler(enabled = active) { handleBack() }

    fun validateName(value: String): String? =
        if (value.length in 1..80) null else resources.getString(R.string.container_editor_name_validation_error)

    fun validateKey(value: String): String? =
        if (value.isEmpty() || value.matches(Regex("[a-fA-F0-9]{72}"))) null
        else resources.getString(R.string.container_editor_key_validation_error)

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
                require(source != null) { resources.getString(R.string.container_editor_select_folder_first) }
                require(identity != null && identity!!.accepts(device)) { resources.getString(R.string.container_editor_complete_inspection_first) }
            }
            val selected = if (!localMode && original?.firmware == null && original?.ready != true) {
                releases.getOrNull(selectedReleaseIndex)
            } else null
            require(original?.firmware != null || source != null || selected != null) {
                resources.getString(R.string.container_editor_select_firmware_or_local)
            }

            val entry = (original ?: Container(name = trimmedName, device = device)).copy(
                name = trimmedName,
                device = device,
                storageTree = storageTree,
                decryptionKey = key,
                headless = headless,
                cores = cores,
                version = selected?.version ?: original?.version ?: "",
                build = selected?.build ?: original?.build ?: "",
                firmware = original?.firmware ?: selected?.json()?.let(JsonObjectValue::of),
            )
            statusText = resources.getString(
                if (source != null) R.string.container_editor_importing_keep_open
                else R.string.container_editor_saving_container,
            )
            var lastImportPublishAt = 0L
            var lastImportPhase: DownloadPhase? = null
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
                            val label = phase.formatStage(app, percent)
                            operation.updateProgress(app.getString(R.string.container_editor_import_progress_keep_open, label))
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
                kind = if (source != null) ContainerOperation.Kind.IMPORT else ContainerOperation.Kind.SAVE,
            )
        } catch (error: Exception) {
            showError(error.message ?: resources.getString(R.string.container_editor_prepare_failed))
        }
    }

    val isReady = original?.ready == true
    val hasExistingFirmware = original?.firmware != null
    val existingFirmwareSummary = original?.let { entry ->
        stringResource(
            if (entry.ready) R.string.container_editor_firmware_ready
            else R.string.container_editor_firmware_pending_prepare,
            entry.version,
            entry.build,
        )
    }.orEmpty()
    val prepareLabel = stringResource(
        when {
            editing && localMode -> R.string.container_editor_action_import
            editing -> R.string.container_editor_action_prepare
            localMode -> R.string.container_editor_action_create_import
            else -> R.string.container_editor_action_create_download
        },
    )
    var storageSummary by remember(storageTree) {
        mutableStateOf(
            resources.getString(
                if (storageTree.isEmpty()) R.string.container_editor_storage_app
                else R.string.container_editor_selected_folder,
            ),
        )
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
                title = { Text(stringResource(if (editing) R.string.container_editor_title_edit else R.string.container_editor_title_add)) },
                navigationIcon = {
                    IconButton(onClick = ::handleBack) {
                        Icon(
                            painter = painterResource(R.drawable.ic_back),
                            contentDescription = stringResource(R.string.action_back),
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
                SettingsSectionHeader(title = stringResource(R.string.container_editor_section_basic), isFirst = true)
            }
            item(key = "name", contentType = "name") {
                if (editing) {
                    SettingsItem(
                        title = stringResource(R.string.container_editor_name),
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
                        label = { Text(stringResource(R.string.container_editor_name)) },
                        placeholder = { Text(stringResource(R.string.container_editor_name_placeholder)) },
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
                        title = stringResource(R.string.container_editor_device_model),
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
                            label = { Text(stringResource(R.string.container_editor_device_model)) },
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
                        title = stringResource(R.string.container_editor_running_firmware),
                        summary = existingFirmwareSummary,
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
                                    localSourceInfoText = resources.getString(R.string.container_editor_local_source_hint)
                                    statusText = ""
                                    suggestName(local = false)
                                }
                            },
                            shape = SegmentedButtonDefaults.itemShape(index = 0, count = 2),
                            enabled = !working,
                        ) {
                            Text(
                                stringResource(
                                    if (hasExistingFirmware) R.string.container_editor_source_existing_online
                                    else R.string.container_editor_source_online,
                                ),
                            )
                        }
                        SegmentedButton(
                            selected = localMode,
                            onClick = {
                                if (!localMode) {
                                    localMode = true
                                    if (sourceUriString == null) {
                                        localSourceInfoText = resources.getString(R.string.container_editor_local_source_hint)
                                        statusText = ""
                                    }
                                    suggestName(local = true)
                                }
                            },
                            shape = SegmentedButtonDefaults.itemShape(index = 1, count = 2),
                            enabled = !working,
                        ) {
                            Text(stringResource(R.string.container_editor_source_local))
                        }
                    }
                }
                item(key = "firmwareSource", contentType = "firmwareSource") {
                    if (!localMode) {
                        if (hasExistingFirmware) {
                            Text(
                                text = existingFirmwareSummary,
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                modifier = Modifier.padding(horizontal = SettingsHorizontalInset, vertical = 4.dp),
                            )
                        } else {
                            val firmwareFieldText = when {
                                catalogLoading -> stringResource(R.string.container_editor_catalog_loading)
                                catalogFailed -> stringResource(R.string.container_editor_catalog_load_failed)
                                releases.isEmpty() -> stringResource(R.string.container_editor_catalog_empty)
                                else -> releases.getOrNull(selectedReleaseIndex)?.formatLabel(context).orEmpty()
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
                                        label = { Text(stringResource(R.string.container_editor_online_firmware_version)) },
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
                                        contentDescription = stringResource(R.string.container_editor_refresh_releases),
                                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                                        modifier = Modifier.size(22.dp),
                                    )
                                }
                            }
                            Text(
                                text = stringResource(R.string.container_editor_online_hint),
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
                            Text(
                                stringResource(
                                    if (sourceUriString != null) R.string.container_editor_reselect_folder
                                    else R.string.container_editor_select_folder,
                                ),
                            )
                        }
                        Surface(
                            color = MaterialTheme.colorScheme.surfaceContainer,
                            shape = RoundedCornerShape(12.dp),
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = SettingsHorizontalInset, vertical = 6.dp),
                        ) {
                            Text(
                                text = localSourceInfoText,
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
                    title = stringResource(R.string.container_editor_storage_location),
                    summary = storageSummary,
                    enabled = !working,
                    onClick = { showStorageDialog = true },
                )
            }
            item(key = "advanced", contentType = "setting") {
                SettingsItem(
                    title = stringResource(R.string.container_editor_advanced_options),
                    trailing = {
                        Icon(
                            painter = painterResource(R.drawable.ic_expand_more),
                            contentDescription = stringResource(
                                if (advancedExpanded) R.string.container_editor_state_expanded
                                else R.string.container_editor_state_collapsed,
                            ),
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
                        SettingsItem(
                            title = stringResource(R.string.session_jit_cores),
                            summary = if (usingNativeExecutor) {
                                stringResource(R.string.container_editor_cores_native_disabled)
                            } else {
                                stringResource(
                                    R.string.container_editor_cores_summary,
                                    formatCoresLabel(context, cores, activeDeviceCores),
                                )
                            },
                            enabled = !working && !usingNativeExecutor,
                            onClick = { showCoresDialog = true },
                        )

                        SwitchSettingsItem(
                            title = stringResource(R.string.headless),
                            checked = headless,
                            enabled = !working,
                            onCheckedChange = { checked ->
                                headless = checked
                                if (editing) updateExisting { it.copy(headless = checked) }
                            },
                        )

                        if (editing) {
                            SettingsItem(
                                title = stringResource(R.string.container_editor_boot_logo),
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
                                    title = stringResource(R.string.container_editor_rootfs_key),
                                    summary = stringResource(
                                        if (decryptionKey.isEmpty()) R.string.container_editor_rootfs_key_auto
                                        else R.string.container_editor_rootfs_key_set,
                                    ),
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
                                    label = { Text(stringResource(R.string.container_editor_rootfs_key_optional)) },
                                    placeholder = { Text(stringResource(R.string.container_editor_rootfs_key_placeholder)) },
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
                    SettingsSectionHeader(title = stringResource(R.string.container_editor_section_actions))
                }
                item(key = "delete", contentType = "setting") {
                    SettingsItem(
                        title = stringResource(R.string.container_editor_delete_container),
                        titleColor = MaterialTheme.colorScheme.error,
                        enabled = !working,
                        onClick = {
                            val entry = original ?: return@SettingsItem
                            if (working || ContainerTasks.isBusy(entry.id)) {
                                showError(resources.getString(R.string.container_editor_delete_in_use))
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
            title = { Text(stringResource(R.string.container_editor_online_firmware_version)) },
            text = {
                LazyColumn(Modifier.fillMaxWidth().heightIn(max = 420.dp)) {
                    itemsIndexed(
                        items = releases,
                        key = { _, release -> "${release.build}:${release.url}" },
                        contentType = { _, _ -> "release" },
                    ) { index, release ->
                        DropdownMenuItem(
                            text = { Text(release.formatLabel(context)) },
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
                TextButton(onClick = { firmwareMenuExpanded = false }) { Text(stringResource(R.string.action_cancel)) }
            },
        )
    }

    if (showRenameDialog && editing) {
        EditTextDialog(
            title = stringResource(R.string.container_editor_rename_title),
            label = stringResource(R.string.container_editor_name),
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
            title = stringResource(R.string.container_editor_edit_key_title),
            label = stringResource(R.string.container_editor_rootfs_key),
            placeholder = stringResource(R.string.container_editor_edit_key_placeholder),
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
            title = stringResource(R.string.container_editor_storage_location),
            options = listOf(
                stringResource(R.string.container_editor_storage_app),
                stringResource(R.string.container_editor_storage_choose_folder),
            ),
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
        var folder by remember(uri) {
            mutableStateOf(folderNames[uri] ?: resources.getString(R.string.container_editor_selected_folder))
        }
        LaunchedEffect(uri) { if (uri != null) folder = folderName(uri) }
        val message = if (uri == null) {
            stringResource(R.string.container_editor_storage_change_to_app_message)
        } else {
            stringResource(R.string.container_editor_storage_change_to_folder_message, folder)
        }
        ConfirmDialog(
            title = stringResource(R.string.container_editor_storage_change_title),
            message = message,
            confirmText = stringResource(R.string.action_confirm),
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
                            if (entry.ready && tree.isNotEmpty()) {
                                statusText = resources.getString(R.string.container_editor_storage_syncing)
                            }
                            operation.start(
                                entry.id,
                                {
                                    val latest = repository.get(entry.id)
                                    if (latest.ready && tree.isNotEmpty()) {
                                        ContainerStorage(app).checkpoint(latest.copy(storageTree = tree))
                                    }
                                    repository.update(entry.id) { it.copy(storageTree = tree) }
                                },
                                kind = if (entry.ready && tree.isNotEmpty()) ContainerOperation.Kind.SYNC_STORAGE
                                else ContainerOperation.Kind.SAVE,
                            )
                        }
                    } catch (error: Exception) {
                        if (error is CancellationException) throw error
                        showError(resources.getString(R.string.container_editor_storage_change_failed, error.message))
                    } finally {
                        resolvingStorage = false
                    }
                }
            },
            onDismiss = { pendingStorageConfirm = null },
        )
    }

    if (showCoresDialog) {
        val options = remember(cores) {
            if (cores in CoreOverrideOptions) CoreOverrideOptions
            else (CoreOverrideOptions + cores).sorted()
        }
        SingleChoiceDialog(
            title = stringResource(R.string.session_jit_cores),
            options = options.map { formatCoresLabel(context, it, activeDeviceCores, recommendAuto = true) },
            selectedIndex = options.indexOf(cores).coerceAtLeast(0),
            onSelect = { idx ->
                val value = options[idx]
                cores = value
                if (editing) updateExisting { it.copy(cores = value) }
            },
            onDismiss = { showCoresDialog = false },
        )
    }

    if (showLogoDialog && editing) {
        AlertDialog(
            onDismissRequest = { showLogoDialog = false },
            title = { Text(stringResource(R.string.container_editor_boot_logo)) },
            text = {
                Column(modifier = Modifier.fillMaxWidth()) {
                    Text(
                        text = stringResource(R.string.container_editor_logo_choose_local),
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
                        text = stringResource(R.string.action_reset),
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
                                        val logo = ContainerLogo(app, repository.home(entry), firmwareStore.firmwareFile(entry))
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
                    Text(stringResource(R.string.action_cancel))
                }
            },
        )
    }

    if (showDeleteDialog && editing) {
        val entry = original
        if (entry != null) {
            ConfirmDialog(
                title = stringResource(R.string.container_delete_dialog_title, entry.name),
                message = stringResource(
                    if (entry.legacy) R.string.container_delete_legacy_message
                    else R.string.container_delete_message,
                ),
                confirmText = stringResource(R.string.action_delete),
                isDestructive = true,
                onConfirm = {
                    operation.start(
                        entry.id,
                        {
                            ContainerStorage(app).delete(repository.get(entry.id))
                            repository.removeOwned(entry.id)
                        },
                        {
                            Toast.makeText(app, app.getString(R.string.container_deleted, entry.name), Toast.LENGTH_SHORT).show()
                        },
                        kind = ContainerOperation.Kind.DELETE,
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
                Text(stringResource(R.string.action_confirm))
            }
        },
        dismissButton = {
            TextButton(onClick = onDismiss) {
                Text(stringResource(R.string.action_cancel))
            }
        },
    )
}
