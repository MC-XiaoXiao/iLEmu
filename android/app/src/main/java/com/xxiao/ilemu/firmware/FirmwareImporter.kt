// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import android.net.Uri
import androidx.documentfile.provider.DocumentFile
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.*
import java.io.File

internal class FirmwareImporter(context: Context) {
    private val context = context.applicationContext
    private val repository = ContainerRepository(context)

    fun importTree(container: Container, uri: Uri, progress: (DownloadPhase, Int?) -> Unit = { _, _ -> }) {
        val source = DocumentFile.fromTreeUri(context, uri) ?: error(context.getString(R.string.firmware_dir_unavailable))
        val storage = ContainerStorage(context)
        if (storage.snapshot(source) != null) {
            progress(DownloadPhase.RESTORING_SNAPSHOT, null)
            installPrepared(container) { storage.restore(source, it) }
            return
        }
        val root = findRoot(source)
        if (root != null) {
            progress(DownloadPhase.COPYING_ROOTFS, null)
            installPrepared(container) { target -> copy(root, target, 0) }
            return
        }
        val (directory, plist) = findManifest(source) ?: error(context.getString(R.string.firmware_manifest_missing))
        val manifest = FirmwareMetadata.document(context, context.contentResolver.openInputStream(plist.uri)!!)
        val identity = FirmwareMetadata.identity(context, manifest)
        val entry = container.copy(version = identity.version, build = identity.build)
        val preparation = FirmwarePreparation(context)
        val image = descend(directory, preparation.rootImage(manifest, entry.device).split('/'))
            ?: error(context.getString(R.string.firmware_dir_missing_image))
        preparation.prepareImage(entry, manifest, image.length(), { context.contentResolver.openInputStream(image.uri)!! }, progress = progress) {
            preparation.installLogo(entry, manifest, { prefix ->
                descend(directory, prefix.trimEnd('/').split('/'))?.listFiles().orEmpty().map { prefix + it.name }
            }) { path -> descend(directory, path.split('/'))?.let { context.contentResolver.openInputStream(it.uri) } }
        }
    }

    fun identity(uri: Uri): FirmwareIdentity {
        val tree = DocumentFile.fromTreeUri(context, uri) ?: error(context.getString(R.string.firmware_dir_unavailable))
        ContainerStorage(context).snapshot(tree)?.let { state ->
            val j = state.getJSONObject("container")
            return FirmwareIdentity(j.getString("version"), j.getString("build"), listOf(j.getString("device")))
        }
        val root = findRoot(tree)
        val plist = if (root != null) descend(root, listOf("System", "Library", "CoreServices", "SystemVersion.plist"))!!
            else findManifest(tree)?.second ?: error(context.getString(R.string.firmware_dir_missing_version_plist))
        return FirmwareMetadata.inspect(context, context.contentResolver.openInputStream(plist.uri)!!)
    }

    fun installPrepared(container: Container, onValidated: () -> Unit = {}, populate: (File) -> Unit) {
        check(!container.legacy) { context.getString(R.string.firmware_import_legacy_not_allowed) }
        val home = repository.home(container).apply { mkdirs() }
        val target = File(home, "rootfs")
        require(!target.exists()) { context.getString(R.string.firmware_container_already_has_rootfs) }
        val stage = File(home, "rootfs-import")
        PosixFiles.delete(stage)
        try {
            populate(stage)
            FirmwareFiles.prepare(stage.path)
            val identity = FirmwareMetadata.inspectRoot(context, stage)
            require(identity.accepts(container.device)) { context.getString(R.string.firmware_target_device_mismatch) }
            require(File(stage, "usr/lib/dyld").isFile && File(stage, "System/Library/LaunchDaemons").isDirectory) {
                context.getString(R.string.firmware_incomplete_rootfs)
            }
            if (container.version.isNotEmpty()) require(container.version == identity.version && container.build == identity.build) {
                context.getString(R.string.firmware_import_version_mismatch)
            }
            onValidated()
            check(stage.renameTo(target)) { context.getString(R.string.firmware_import_finish_failed) }
            val updated = container.copy(version = identity.version, build = identity.build, ready = true, error = "")
            // Commit the list entry only when the directory and chosen storage are complete.
            try {
                ContainerStorage(context).checkpoint(updated)
                repository.save(updated)
            } catch (error: Exception) { PosixFiles.delete(target); throw error }
        } finally {
            if (!target.exists()) ContainerLogo(context, home).firmware.delete()
            PosixFiles.delete(stage)
        }
    }

    private fun descend(root: DocumentFile, parts: List<String>): DocumentFile? {
        var node = root
        for (part in parts) node = node.findFile(part) ?: return null
        return node
    }
    private fun findRoot(root: DocumentFile, depth: Int = 0): DocumentFile? {
        if (descend(root, listOf("System", "Library", "CoreServices", "SystemVersion.plist")) != null) return root
        if (depth >= 3) return null
        return root.listFiles().filter { it.isDirectory }.firstNotNullOfOrNull { findRoot(it, depth + 1) }
    }
    private fun findManifest(root: DocumentFile, depth: Int = 0): Pair<DocumentFile, DocumentFile>? {
        (root.findFile("BuildManifest.plist") ?: root.findFile("Restore.plist"))?.let { return root to it }
        if (depth >= 3) return null
        return root.listFiles().filter { it.isDirectory }.firstNotNullOfOrNull { findManifest(it, depth + 1) }
    }
    private fun copy(source: DocumentFile, target: File, depth: Int) {
        require(depth <= 64) { context.getString(R.string.firmware_dir_too_deep) }
        check(target.mkdirs() || target.isDirectory) { context.getString(R.string.container_storage_create_dir_failed) }
        for (child in source.listFiles()) {
            val name = child.name ?: error(context.getString(R.string.firmware_filename_unavailable))
            require(name.isNotEmpty() && name != "." && name != ".." && '/' !in name) {
                context.getString(R.string.firmware_filename_unavailable)
            }
            val file = File(target, name)
            if (child.isDirectory) copy(child, file, depth + 1) else {
                require(target.usableSpace > child.length() + 64L * 1024 * 1024) { context.getString(R.string.error_insufficient_storage) }
                context.contentResolver.openInputStream(child.uri)!!.use { input -> file.outputStream().use { input.copyTo(it) } }
                // SAF cannot expose POSIX modes. Preserve the existing guest
                // executable default; prepare() records it before host modes
                // are reduced to owner read/write.
                file.setExecutable(true, true)
            }
        }
    }
}
