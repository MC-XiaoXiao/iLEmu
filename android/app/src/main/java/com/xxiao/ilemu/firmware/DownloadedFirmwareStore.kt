package com.xxiao.ilemu.firmware

import android.content.Context
import android.net.Uri
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.containers.ContainerTasks
import java.io.File
import java.util.Locale

internal data class DownloadedFirmware(
    val file: File,
    val containerId: String,
    val hasContainer: Boolean,
    val filename: String,
    val relativePath: String,
    val sizeBytes: Long,
    val lastModified: Long,
    val partial: Boolean,
    val containerReady: Boolean,
    val releaseUrl: String?,
    val busy: Boolean
)

internal class DownloadedFirmwareStore(context: Context) {
    private val context = context.applicationContext
    val directory = File(this.context.filesDir, "containers")

    data class Summary(val count: Int, val totalBytes: Long)

    fun summary(): Summary {
        var count = 0
        var totalBytes = 0L
        for (dir in directory.listFiles().orEmpty()) {
            if (!dir.isDirectory) continue
            for (name in filenames) {
                val file = File(dir, name)
                if (!file.isFile) continue
                count++
                totalBytes += file.length()
            }
        }
        return Summary(count, totalBytes)
    }

    fun list(): List<DownloadedFirmware> {
        val containers = runCatching { ContainerRepository(context).list().associateBy { it.id } }
            .getOrDefault(emptyMap())
        val items = mutableListOf<DownloadedFirmware>()
        for (dir in directory.listFiles().orEmpty()) {
            if (!dir.isDirectory) continue
            val container = containers[dir.name]
            val url = container?.firmware?.optString("url")?.takeIf { it.isNotEmpty() }
            for (name in filenames) {
                val file = File(dir, name)
                if (!file.isFile) continue
                items += DownloadedFirmware(
                    file = file, containerId = dir.name, hasContainer = container != null,
                    filename = url?.let { Uri.parse(it).lastPathSegment }?.takeIf { it.isNotEmpty() } ?: name,
                    relativePath = "${dir.name}/$name", sizeBytes = file.length(), lastModified = file.lastModified(),
                    partial = name == PARTIAL, containerReady = container?.ready == true,
                    releaseUrl = url, busy = ContainerTasks.isBusy(dir.name)
                )
            }
        }
        return items.sortedWith(compareByDescending<DownloadedFirmware> { it.lastModified }.thenBy { it.relativePath })
    }

    fun delete(item: DownloadedFirmware) {
        val file = item.file
        val parent = requireNotNull(file.parentFile)
        require(file.name in filenames && file.canonicalFile.parentFile?.parentFile == directory.canonicalFile)
        require(parent == File(directory, item.containerId) && parent.name == item.containerId &&
            file.canonicalFile == File(directory.canonicalFile, item.relativePath))
        check(ContainerTasks.reserve(item.containerId)) { "固件正在下载或容器正在使用中，暂不可删除" }
        try {
            val repository = ContainerRepository(context)
            val container = repository.list().firstOrNull { it.id == item.containerId }
            if (file.exists()) check(file.isFile && file.delete()) { "无法删除固件文件" }
            if (item.partial && !item.releaseUrl.isNullOrEmpty()) {
                FirmwareDownloadService.clearBreakpoint(context, item.releaseUrl, parent.path, PARTIAL)
            }
            if (container == null) {
                if (parent.listFiles()?.isEmpty() == true) parent.delete()
            } else if (!container.ready && filenames.none { File(repository.home(container), it).exists() }) {
                DownloadState.write(repository, container, DownloadState(total = container.firmware?.optLong("size") ?: 0))
            }
        } finally {
            ContainerTasks.release(item.containerId)
        }
    }

    companion object {
        private const val PARTIAL = "firmware.ipsw.part"
        private val filenames = setOf("firmware.ipsw", PARTIAL)

        fun formatSize(bytes: Long): String = when {
            bytes < 1024 -> "$bytes B"
            bytes < 1024 * 1024 -> String.format(Locale.US, "%.1f KB", bytes / 1024.0)
            bytes < 1024 * 1024 * 1024 -> String.format(Locale.US, "%.1f MB", bytes / (1024.0 * 1024))
            else -> String.format(Locale.US, "%.2f GB", bytes / (1024.0 * 1024 * 1024))
        }
    }
}
