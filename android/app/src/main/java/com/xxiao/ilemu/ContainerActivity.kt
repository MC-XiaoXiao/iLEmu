package com.xxiao.ilemu

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.os.SystemClock
import android.widget.Toast
import androidx.activity.addCallback
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.widget.doAfterTextChanged
import androidx.documentfile.provider.DocumentFile
import androidx.lifecycle.ViewModelProvider
import com.google.android.material.color.MaterialColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.xxiao.ilemu.containers.*
import com.xxiao.ilemu.firmware.*
import com.xxiao.ilemu.ui.ContainerEditor
import java.util.concurrent.Executors

class ContainerActivity : AppCompatActivity() {
    private lateinit var binding: ContainerEditor
    private lateinit var repository: ContainerRepository
    private val firmwareStore by lazy { DownloadedFirmwareStore(applicationContext) }
    private var original: Container? = null
    private var storageTree = ""
    private var sourceUri: Uri? = null
    private var localMode = false
    private var identity: FirmwareIdentity? = null
    private var models = emptyList<DeviceOption>()
    private var releases = emptyList<FirmwareRelease>()
    private val executor = Executors.newSingleThreadExecutor()
    private var catalogGeneration = 0
    private var working = false
    private var savedFirmwareBuild: String? = null
    private var userEditedName = false
    private var lastSuggestedName = ""
    private var updatingSuggestedName = false
    private lateinit var operation: ContainerOperation
    private val jitSizes = listOf(8, 16, 32, 64, 128)

    private val logoPicker = registerForActivityResult(ActivityResultContracts.GetContent()) { uri ->
        val entry = original ?: return@registerForActivityResult
        if (uri != null && !working) {
            val model = models.first { it.identifier == entry.device }
            val logo = ContainerLogo(repository.home(entry), firmwareStore.firmwareFile(entry))
            val resolver = applicationContext.contentResolver
            binding.status.text = ""
            operation.start(entry.id, { logo.select(resolver, uri, model.width, model.height) })
        }
    }
    private val sourcePicker = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null) {
            try {
                contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
                localMode = true
                sourceUri = uri
                inspectSource(uri)
            } catch (error: Exception) { showError(error.message ?: "无法访问所选文件夹") }
        }
    }
    private val storagePicker = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null && uri.toString() != storageTree) confirmStorage(uri)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        AppSettings(this).applyAppearance()
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        binding = ContainerEditor(this, intent.hasExtra("id"))
        repository = ContainerRepository(this)
        operation = ViewModelProvider(this)[ContainerOperation::class.java]
        try {
            original = intent.getStringExtra("id")?.let(repository::get)
            original?.let { check(!ContainerTasks.isBusy(it.id) || operation.state.value?.working == true) { "容器正在使用中" } }
            models = FirmwareMetadata.models()
        } catch (error: Exception) { binding.status.text = error.message; binding.setBusy(true); return }
        storageTree = original?.storageTree ?: savedInstanceState?.getString("storage") ?: ""
        sourceUri = savedInstanceState?.getString("source")?.let(Uri::parse)
        localMode = savedInstanceState?.getBoolean("localMode") ?: (sourceUri != null)
        savedFirmwareBuild = savedInstanceState?.getString("releaseBuild")
        userEditedName = savedInstanceState?.getBoolean("userEditedName") == true
        lastSuggestedName = savedInstanceState?.getString("lastSuggestedName").orEmpty()

        binding.device.setOptions(models)
        val entry = original
        if (entry == null) {
            binding.name.setText(savedInstanceState?.getString("name"))
            binding.name.doAfterTextChanged { text ->
                if (!updatingSuggestedName) {
                    val value = text?.toString()?.trim().orEmpty()
                    userEditedName = value.isNotEmpty() && value != lastSuggestedName
                }
            }
        }
        binding.device.select(models.indexOfFirst { it.identifier == entry?.device }.coerceAtLeast(0))
        val defaults = AppSettings(this)
        val cores = savedInstanceState?.getInt("coreCount") ?: entry?.cores ?: defaults.defaultCores
        val jit = savedInstanceState?.getInt("jitCacheMiB") ?: entry?.jitCacheMiB ?: defaults.defaultJit
        binding.setRuntimeOptions(cores.coerceIn(1, 8), jit.takeIf { it in jitSizes } ?: jitSizes.first(), jitSizes)
        if (entry?.ready != true) {
            binding.showDecryptionKey(savedInstanceState?.getString("key") ?: entry?.decryptionKey.orEmpty())
        }
        binding.headless.isChecked = savedInstanceState?.getBoolean("headless") ?: entry?.headless ?: false
        binding.setAdvancedExpanded(savedInstanceState?.getBoolean("advancedExpanded") == true)
        if (entry != null) {
            binding.source.text = "iOS ${entry.version} (${entry.build})，" + if (entry.ready) "已就绪" else "等待导入运行固件"
        }
        val fixedModel = entry?.takeIf { it.ready || it.firmware != null }?.let { current ->
            models.firstOrNull { it.identifier == current.device }?.toString() ?: current.device
        }
        binding.showFirmware(fixedModel, entry?.ready == true, entry?.firmware != null)
        binding.device.onSelection = {
            suggestName()
            if (entry?.ready != true && entry?.firmware == null && !localMode) loadCatalog()
        }
        binding.firmware.onSelection = { suggestName() }
        binding.reload.setOnClickListener { loadCatalog() }
        binding.onSourceModeChanged = { local ->
            localMode = local
            if (!local) {
                sourceUri = null
                identity = null
                binding.source.text = "可导入 rootfs、解包的 IPSW 或容器快照，自动识别版本。"
                binding.status.text = ""
                if (entry?.firmware == null) loadCatalog()
            } else if (sourceUri == null) {
                binding.source.text = "可导入 rootfs、解包的 IPSW 或容器快照，自动识别版本。"
                binding.status.text = ""
            }
            showSourceMode()
            suggestName()
        }
        binding.importDirectory.setOnClickListener { sourcePicker.launch(sourceUri) }
        binding.onAdvancedOpened = { original?.let(::refreshLogo) }
        binding.onSelectLogo = { if (!working) logoPicker.launch("image/*") }
        binding.onResetLogo = {
            if (!working && entry != null) {
                val logo = ContainerLogo(repository.home(entry), firmwareStore.firmwareFile(entry))
                val recover = entry.ready && logo.canRecover
                val app = applicationContext
                binding.status.text = ""
                operation.start(entry.id, {
                    if (recover) FirmwarePreparation(app).recoverLogo(entry)
                    logo.reset()
                })
            }
        }
        binding.onStorage = { if (!working) chooseStorage() }
        binding.onChange = ::update
        binding.onRename = {
            if (!working) original?.let { current ->
                binding.editValue("容器名称", current.name, validate = ::nameError) { name ->
                    update { it.copy(name = name) }
                }
            }
        }
        binding.onKey = {
            if (!working) original?.let { current ->
                binding.editValue("RootFS 解密密钥", current.decryptionKey, true, ::keyError) { key ->
                    update { it.copy(decryptionKey = key) }
                }
            }
        }
        binding.onDelete = { if (!working) original?.let(::confirmDelete) }
        savedInstanceState?.let {
            binding.device.select(it.getInt("device", binding.device.selectedIndex))
        }
        binding.prepare.setOnClickListener { prepareFirmware() }
        showStorage()
        showSourceMode()
        if (sourceUri != null && entry?.ready != true) inspectSource(sourceUri!!)
        else if (entry?.ready != true && entry?.firmware == null && !localMode) loadCatalog()
        else suggestName()

        onBackPressedDispatcher.addCallback(this) {
            if (working) Toast.makeText(this@ContainerActivity, "正在保存，请稍候", Toast.LENGTH_SHORT).show()
            else finish()
        }
        var restoreLogoDialog = savedInstanceState?.getBoolean("logoDialog") == true
        operation.state.observe(this) { state ->
            working = state.working
            original?.let {
                refreshLogo(it)
                if (restoreLogoDialog && !working) binding.openLogoDialog()
                restoreLogoDialog = false
            }
            binding.setBusy(working)
            if (working && state.progress != null) {
                binding.status.text = state.progress
            }
            if (state.completed) {
                finish()
                return@observe
            }
            if (!working) {
                original?.let {
                    val current = try {
                        repository.get(it.id)
                    } catch (error: Exception) {
                        showError("无法读取容器：${error.message}")
                        finish()
                        return@observe
                    }
                    original = current
                    binding.render(current)
                    if (storageTree != current.storageTree) {
                        storageTree = current.storageTree
                        showStorage()
                        binding.status.text = ""
                    }
                }
                state.error?.let { showError("保存失败：${it.message}") }
            }
        }
    }

    private fun suggestName() {
        if (original != null || userEditedName) return
        val model = models.getOrNull(binding.device.selectedIndex) ?: return
        val version = when {
            localMode -> identity?.version
            else -> releases.getOrNull(binding.firmware.selectedIndex)?.version
        }
        val candidate = if (!version.isNullOrBlank()) "${model.name} iOS $version" else model.name
        if (binding.name.text.toString() == candidate) return
        updatingSuggestedName = true
        lastSuggestedName = candidate
        binding.name.setText(candidate)
        binding.name.setSelection(candidate.length)
        updatingSuggestedName = false
    }

    private fun confirmDelete(entry: Container) {
        if (working || ContainerTasks.isBusy(entry.id)) {
            showError("容器正在使用中，暂不可删除")
            return
        }
        MaterialAlertDialogBuilder(this)
            .setTitle("删除“${entry.name}”？")
            .setMessage(if (entry.legacy) "移除列表项，保留原有固件目录。" else "此容器的运行固件和数据将被删除，已下载的固件包会保留。")
            .setNegativeButton("取消", null)
            .setPositiveButton("删除") { _, _ ->
                val app = applicationContext
                val store = repository
                operation.start(entry.id, {
                    ContainerStorage(app).delete(entry)
                    store.removeOwned(entry.id)
                }, {
                    Toast.makeText(app, "已删除 ${entry.name}", Toast.LENGTH_SHORT).show()
                })
            }
            .show()
            .also { dialog ->
                dialog.getButton(AlertDialog.BUTTON_POSITIVE)?.setTextColor(
                    MaterialColors.getColor(this, androidx.appcompat.R.attr.colorError, 0xffba1a1a.toInt())
                )
            }
    }

    private var previewGeneration = 0

    private fun refreshLogo(entry: Container) {
        val logo = ContainerLogo(repository.home(entry), firmwareStore.firmwareFile(entry))
        binding.showLogo(logo, entry.ready, working)
        if (working || !binding.advancedExpanded) return
        val generation = ++previewGeneration
        val model = models.firstOrNull { it.identifier == entry.device } ?: return
        val thumbnailSize = (48 * resources.displayMetrics.density).toInt()
        executor.execute {
            val result = runCatching { logo.thumbnail(model, thumbnailSize) }
            runOnUiThread {
                if (isDestroyed || generation != previewGeneration) return@runOnUiThread
                binding.showLogoPreview(result.getOrNull())
                if (result.isFailure) showError("无法预览启动 Logo")
            }
        }
    }

    private fun showError(message: String) {
        binding.status.text = message
        binding.showSnackbar(message)
    }

    private fun update(change: (Container) -> Container) {
        val current = original ?: return
        if (working) {
            binding.render(current)
            Toast.makeText(this, "正在保存，请稍候", Toast.LENGTH_SHORT).show()
            return
        }
        binding.status.text = ""
        val store = repository
        operation.start(current.id, { store.update(current.id, change) })
    }

    private fun showStorage() {
        binding.storage.text = if (storageTree.isEmpty()) "App 存储" else folderName(Uri.parse(storageTree))
    }

    private fun chooseStorage() {
        MaterialAlertDialogBuilder(this).setTitle("存储位置")
            .setSingleChoiceItems(arrayOf("App 存储", "选择文件夹…"), if (storageTree.isEmpty()) 0 else 1) { dialog, which ->
                dialog.dismiss()
                if (which == 1) storagePicker.launch(storageTree.takeIf { it.isNotEmpty() }?.let(Uri::parse))
                else if (storageTree.isNotEmpty()) confirmStorage(null)
            }.setNegativeButton("取消", null).show()
    }

    private fun confirmStorage(uri: Uri?) {
        val message = if (uri == null) "切换后将停止同步到原文件夹。卸载 App 会同时删除 App 内的容器。"
        else "将固件和数据同步到「${folderName(uri)}」。停止运行后会自动同步，文件夹和 App 内的运行副本都会占用空间。"
        MaterialAlertDialogBuilder(this).setTitle("更改存储位置？").setMessage(message)
            .setNegativeButton("取消", null).setPositiveButton("确定") { _, _ ->
                try {
                    if (uri != null) contentResolver.takePersistableUriPermission(uri,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION)
                    val tree = uri?.toString().orEmpty()
                    val entry = original
                    if (entry == null) {
                        storageTree = tree
                        showStorage()
                    } else {
                        val app = applicationContext
                        val store = repository
                        if (entry.ready && tree.isNotEmpty()) binding.status.text = "正在同步到所选文件夹…"
                        operation.start(entry.id, {
                            val latest = store.get(entry.id)
                            if (latest.ready && tree.isNotEmpty()) ContainerStorage(app).checkpoint(latest.copy(storageTree = tree))
                            store.update(entry.id) { it.copy(storageTree = tree) }
                        })
                    }
                } catch (error: Exception) { showError("无法更改存储位置：${error.message}") }
            }.show()
    }

    private fun folderName(uri: Uri): String = runCatching {
        DocumentFile.fromTreeUri(this, uri)?.name
    }.getOrNull() ?: "所选文件夹"

    private fun loadCatalog() {
        val generation = ++catalogGeneration
        val device = models[binding.device.selectedIndex].identifier
        releases = emptyList()
        binding.firmware.setOptions(listOf("正在获取固件版本…"))
        binding.firmware.isEnabled = false
        executor.execute {
            val result = runCatching { FirmwareCatalog(this).releases(device) }
            runOnUiThread {
                if (isDestroyed || generation != catalogGeneration) return@runOnUiThread
                releases = result.getOrDefault(emptyList())
                binding.firmware.setOptions(if (releases.isEmpty()) listOf("暂无可校验的固件") else releases)
                binding.firmware.isEnabled = releases.isNotEmpty()
                savedFirmwareBuild?.let { build ->
                    releases.indexOfFirst { it.build == build }.takeIf { it >= 0 }?.let(binding.firmware::select)
                    savedFirmwareBuild = null
                }
                suggestName()
                if (result.isFailure && !working) binding.status.text = "获取固件失败：${result.exceptionOrNull()?.message}；可切换至「本地导入」。"
            }
        }
    }

    private fun showSourceMode() {
        if (original?.ready == true) return
        binding.showSourceMode(localMode, sourceUri != null)
    }

    private fun inspectSource(uri: Uri) {
        identity = null
        showSourceMode()
        binding.source.text = "正在识别所选文件夹中的固件 plist…"
        binding.status.text = ""
        executor.execute {
            val result = runCatching { FirmwareImporter(this).identity(uri) }
            runOnUiThread {
                if (isDestroyed || sourceUri != uri) return@runOnUiThread
                identity = result.getOrNull()
                binding.source.text = identity?.let { "已识别：iOS ${it.version} (${it.build})\n文件夹：${folderName(uri)}" }
                    ?: "目录识别失败：${result.exceptionOrNull()?.message ?: "未找到有效的固件信息"}"
                identity?.devices?.firstOrNull()?.let { device ->
                    val index = models.indexOfFirst { it.identifier == device }
                    if (index >= 0 && binding.device.isEnabled) binding.device.select(index)
                }
                suggestName()
            }
        }
    }

    private fun nameError(name: String) = if (name.length in 1..80) null else "请输入容器名称（1–80 个字符）"
    private fun keyError(key: String) = if (key.isEmpty() || key.matches(Regex("[a-fA-F0-9]{72}"))) null
        else "RootFS 密钥应为 72 位十六进制字符串"

    private fun prepareFirmware() {
        if (working || original?.ready == true) return
        binding.showNameError(null)
        binding.showKeyError(null)
        try {
            val name = original?.name ?: binding.name.text.toString().trim()
            nameError(name)?.let {
                binding.showNameError(it)
                return
            }
            val device = original?.device?.takeUnless { binding.device.isEnabled } ?: models[binding.device.selectedIndex].identifier
            val key = binding.decryptionKey?.text?.toString()?.trim()
            keyError(key ?: original?.decryptionKey.orEmpty())?.let {
                binding.showKeyError(it)
                return
            }
            val source = if (localMode) sourceUri else null
            if (localMode) {
                require(source != null) { "请先选择要导入的固件文件夹" }
                require(identity != null && identity!!.accepts(device)) { "请先完成目录识别，并选择匹配的设备" }
            }
            val selected = if (!localMode && original?.firmware == null && original?.ready != true)
                releases.getOrNull(binding.firmware.selectedIndex) else null
            require(original?.firmware != null || source != null || selected != null) { "请选择固件版本或切换到本地导入" }
            val entry = (original ?: Container(name = name, device = device)).copy(
                name = name, device = device,
                storageTree = storageTree, decryptionKey = key ?: original?.decryptionKey.orEmpty(), headless = binding.headless.isChecked,
                cores = binding.cores, jitCacheMiB = binding.jitCacheMiB,
                version = selected?.version ?: original?.version ?: "",
                build = selected?.build ?: original?.build ?: "",
                firmware = original?.firmware ?: selected?.json()
            )
            binding.status.text = if (source != null) "正在导入固件，请保持此页面打开…" else "正在保存容器…"
            val app = applicationContext
            val store = repository
            var lastImportPublishAt = 0L
            var lastImportPhase = ""
            var lastImportPercent: Int? = null
            operation.start(entry.id, {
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
                } else store.save(entry)
            }, {
                if (source == null && !entry.ready && entry.firmware != null) FirmwareDownloadService.start(app, entry.id)
            })
        } catch (error: Exception) { showError(error.message ?: "无法准备固件") }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        if (original == null) outState.putString("name", binding.name.text.toString())
        binding.decryptionKey?.let { outState.putString("key", it.text.toString()) }
        outState.putBoolean("headless", binding.headless.isChecked)
        outState.putInt("coreCount", binding.cores)
        outState.putInt("jitCacheMiB", binding.jitCacheMiB)
        outState.putBoolean("advancedExpanded", binding.advancedExpanded)
        outState.putBoolean("logoDialog", binding.logoDialogOpen)
        outState.putInt("device", binding.device.selectedIndex)
        releases.getOrNull(binding.firmware.selectedIndex)?.let { outState.putString("releaseBuild", it.build) }
        outState.putString("storage", storageTree)
        outState.putBoolean("localMode", localMode)
        outState.putBoolean("userEditedName", userEditedName)
        outState.putString("lastSuggestedName", lastSuggestedName)
        sourceUri?.let { outState.putString("source", it.toString()) }
        super.onSaveInstanceState(outState)
    }

    override fun onDestroy() { executor.shutdown(); super.onDestroy() }
}
