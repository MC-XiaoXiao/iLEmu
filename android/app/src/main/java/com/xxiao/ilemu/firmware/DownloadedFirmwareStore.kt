// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import android.net.Uri
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.containers.ContainerTasks
import java.io.File
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap

internal data class DownloadedFirmware(
    val file: File,
    val id: String,
    val filename: String,
    val sizeBytes: Long,
    val lastModified: Long,
    val partial: Boolean,
    val busy: Boolean
)

internal class DownloadedFirmwareStore(context: Context) {
    private val context = context.applicationContext
    val directory by lazy { File(this.context.filesDir, DIRECTORY_NAME) }

    data class Summary(val count: Int, val totalBytes: Long)

    fun firmwareFile(release: FirmwareRelease): File = File(directory, filenameFor(release))

    fun partialFile(release: FirmwareRelease): File = File(directory, partialFilenameFor(release))

    fun firmwareFile(container: Container): File? {
        migrateLegacy()
        val json = container.firmware ?: return null
        val release = runCatching { FirmwareRelease.fromJson(json.json()) }.getOrNull() ?: return null
        return firmwareFile(release)
    }

    fun migrateLegacy() {
        if (legacyMigrated) return
        synchronized(migrationLock) {
            if (legacyMigrated) return
            val legacyRoot = File(context.filesDir, "containers")
            if (!legacyRoot.isDirectory) {
                legacyMigrated = true
                return
            }
            val dirs = legacyRoot.listFiles().orEmpty().filter { it.isDirectory }
            val hasLegacyFiles = dirs.any { dir ->
                File(dir, LEGACY_FILENAME).isFile || File(dir, LEGACY_PARTIAL).isFile
            }
            if (!hasLegacyFiles) {
                legacyMigrated = true
                return
            }
            directory.mkdirs()
            val containers = runCatching { ContainerRepository(context).list().associateBy { it.id } }
                .getOrDefault(emptyMap())
            var allHandled = true
            for (dir in dirs) {
                val legacyFile = File(dir, LEGACY_FILENAME)
                val legacyPart = File(dir, LEGACY_PARTIAL)
                if (!legacyFile.isFile && !legacyPart.isFile) continue
                if (ContainerTasks.isBusy(dir.name)) {
                    allHandled = false
                    continue
                }
                val release = containers[dir.name]?.firmware?.let {
                    runCatching { FirmwareRelease.fromJson(it.json()) }.getOrNull()
                }
                val baseName = release?.let(::filenameFor) ?: "${dir.name}$IPSW_SUFFIX"
                if (!reserve(baseName)) {
                    allHandled = false
                    continue
                }
                try {
                    val target = File(directory, baseName)
                    if (legacyFile.isFile) {
                        when {
                            !target.exists() -> if (!legacyFile.renameTo(target)) allHandled = false
                            target.isFile && target.length() == legacyFile.length() -> legacyFile.delete()
                            else -> allHandled = false
                        }
                    }
                    if (legacyPart.isFile) {
                        if (release != null) {
                            FirmwareDownloadService.clearBreakpoint(context, release.url, dir.path, LEGACY_PARTIAL)
                        }
                        val targetPart = File(directory, "$baseName$PARTIAL_SUFFIX")
                        when {
                            target.isFile || targetPart.exists() -> legacyPart.delete()
                            else -> if (!legacyPart.renameTo(targetPart)) allHandled = false
                        }
                    }
                } finally {
                    release(baseName)
                }
            }
            if (allHandled) legacyMigrated = true
        }
    }

    fun summary(): Summary {
        migrateLegacy()
        val canonicalDir = runCatching { directory.canonicalFile }.getOrNull() ?: return Summary(0, 0L)
        var count = 0
        var totalBytes = 0L
        for (file in managedFiles(canonicalDir)) {
            count++
            totalBytes += file.length()
        }
        return Summary(count, totalBytes)
    }

    fun list(): List<DownloadedFirmware> {
        migrateLegacy()
        val canonicalDir = runCatching { directory.canonicalFile }.getOrNull() ?: return emptyList()
        return managedFiles(canonicalDir).map { file ->
            val name = file.name
            val partial = isPartialFilename(name)
            val displayName = if (partial) name.dropLast(PARTIAL_SUFFIX.length) else name
            DownloadedFirmware(
                file = file,
                id = name,
                filename = displayName,
                sizeBytes = file.length(),
                lastModified = file.lastModified(),
                partial = partial,
                busy = isBusy(name)
            )
        }.sortedWith(compareByDescending<DownloadedFirmware> { it.lastModified }.thenBy { it.id })
    }

    fun delete(item: DownloadedFirmware) {
        val file = item.file
        val canonicalDir = directory.canonicalFile
        val canonicalFile = file.canonicalFile
        require(isManagedFilename(file.name) &&
            canonicalFile.parentFile == canonicalDir &&
            canonicalFile == File(canonicalDir, file.name)) { context.getString(R.string.firmware_delete_failed) }
        val key = lockKey(file.name)
        check(reserve(key)) { context.getString(R.string.firmware_file_in_use_delete) }
        try {
            if (file.exists()) check(file.isFile && file.delete()) { context.getString(R.string.firmware_delete_failed) }
            cleanupReferences(file.name, item.partial)
        } finally {
            release(key)
        }
    }

    private fun cleanupReferences(deletedName: String, partial: Boolean) {
        val baseName = lockKey(deletedName)
        val repository = ContainerRepository(context)
        val containers = runCatching { repository.list() }.getOrDefault(emptyList())
        val clearedUrls = mutableSetOf<String>()
        for (container in containers) {
            val release = container.firmware?.let {
                runCatching { FirmwareRelease.fromJson(it.json()) }.getOrNull()
            } ?: continue
            if (filenameFor(release) != baseName) continue
            if (partial && clearedUrls.add(release.url)) {
                FirmwareDownloadService.clearBreakpoint(context, release.url, directory.path, deletedName)
            }
            if (!container.ready && !ContainerTasks.isBusy(container.id) &&
                !firmwareFile(release).exists() && !partialFile(release).exists()
            ) {
                DownloadState.write(repository, container, DownloadState(total = release.size))
            }
        }
    }

    private fun managedFiles(canonicalDir: File): List<File> =
        directory.listFiles().orEmpty().filter { file ->
            file.isFile &&
                isManagedFilename(file.name) &&
                runCatching { file.canonicalFile.parentFile == canonicalDir }.getOrDefault(false)
        }

    companion object {
        private const val DIRECTORY_NAME = "firmwares"
        private const val IPSW_SUFFIX = ".ipsw"
        private const val PARTIAL_SUFFIX = ".part"
        private const val IPSW_PARTIAL_SUFFIX = "$IPSW_SUFFIX$PARTIAL_SUFFIX"
        private const val LEGACY_FILENAME = "firmware.ipsw"
        private const val LEGACY_PARTIAL = "firmware.ipsw.part"

        private val activeFiles = ConcurrentHashMap.newKeySet<String>()
        private val migrationLock = Any()
        @Volatile private var legacyMigrated = false

        private fun sanitize(token: String): String =
            token.replace(Regex("[^A-Za-z0-9._,-]"), "_").ifEmpty { "unknown" }

        private fun isValidIpswName(name: String): Boolean =
            name.isNotEmpty() &&
                !name.startsWith('.') &&
                '/' !in name &&
                '\\' !in name &&
                ".." !in name &&
                name.endsWith(IPSW_SUFFIX, ignoreCase = true)

        private fun isPartialFilename(name: String): Boolean =
            name.endsWith(IPSW_PARTIAL_SUFFIX, ignoreCase = true)

        private fun isManagedFilename(name: String): Boolean =
            name.isNotEmpty() &&
                !name.startsWith('.') &&
                '/' !in name &&
                '\\' !in name &&
                ".." !in name &&
                (name.endsWith(IPSW_SUFFIX, ignoreCase = true) || isPartialFilename(name))

        private fun lockKey(filename: String): String =
            if (filename.endsWith(PARTIAL_SUFFIX, ignoreCase = true)) {
                filename.dropLast(PARTIAL_SUFFIX.length)
            } else {
                filename
            }

        fun filenameFor(release: FirmwareRelease): String {
            val segment = runCatching { Uri.parse(release.url).lastPathSegment }.getOrNull()
            if (segment != null && isValidIpswName(segment)) return segment
            return "${sanitize(release.device)}_${sanitize(release.version)}_${sanitize(release.build)}_Restore$IPSW_SUFFIX"
        }

        fun partialFilenameFor(release: FirmwareRelease): String =
            "${filenameFor(release)}$PARTIAL_SUFFIX"

        fun isBusy(filename: String): Boolean = activeFiles.contains(lockKey(filename))

        fun reserve(filename: String): Boolean = activeFiles.add(lockKey(filename))

        fun release(filename: String) {
            activeFiles.remove(lockKey(filename))
        }

        fun formatSize(bytes: Long): String = when {
            bytes < 1024 -> "$bytes B"
            bytes < 1024 * 1024 -> String.format(Locale.US, "%.1f KB", bytes / 1024.0)
            bytes < 1024 * 1024 * 1024 -> String.format(Locale.US, "%.1f MB", bytes / (1024.0 * 1024))
            else -> String.format(Locale.US, "%.2f GB", bytes / (1024.0 * 1024 * 1024))
        }
    }
}
