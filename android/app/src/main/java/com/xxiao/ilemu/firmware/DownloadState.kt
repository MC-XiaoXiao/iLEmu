package com.xxiao.ilemu.firmware

import android.util.AtomicFile
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import org.json.JSONObject
import java.io.File

internal data class DownloadState(val phase: String = "等待下载", val bytes: Long = 0, val total: Long = 0,
    val connections: Int = 0, val resumed: Boolean = false, val error: String = "", val warning: String = "",
    val stagePercent: Int = -1) {
    val progressPercent: Int?
        get() = when {
            phase == "下载中" && total > 0 -> (bytes.toDouble() / total * 100).toInt().coerceIn(0, 100)
            phase in STAGE_PHASES && stagePercent in 0..100 -> stagePercent
            else -> null
        }
    val summary: String
        get() = (when (phase) {
            "连接中" -> "正在连接…"
            "下载中" -> if (total > 0) {
                val transferred = DownloadedFirmwareStore.formatSize(bytes)
                val size = DownloadedFirmwareStore.formatSize(total)
                val percent = progressPercent ?: 0
                "正在下载固件 $transferred / $size ($percent%)"
            } else "正在下载固件…"
            "已暂停" -> if (total > 0 && bytes > 0 && bytes < total) {
                val transferred = DownloadedFirmwareStore.formatSize(bytes)
                val size = DownloadedFirmwareStore.formatSize(total)
                val percent = (bytes.toDouble() / total * 100).toInt().coerceIn(0, 100)
                "已暂停 $transferred / $size ($percent%)"
            } else phase
            "校验中" -> formatStage("校验固件", stagePercent)
            "保存固件", "提取系统镜像", "获取系统镜像解密信息", "解密系统镜像", "展开 DMG 分区", "解包运行固件", "提取启动 Logo" ->
                formatStage(phase, stagePercent)
            else -> phase
        }) + if (error.isNotEmpty()) "\n$error" else ""
    fun json() = JSONObject().put("phase", phase).put("bytes", bytes).put("total", total)
        .put("connections", connections).put("resumed", resumed).put("error", error).put("warning", warning)
        .put("stagePercent", stagePercent)
    override fun toString() = "$phase ${bytes / (1024 * 1024)} / ${total / (1024 * 1024)} MB" +
        (if (connections > 0) "，$connections 连接" else "") + (if (resumed) "，续传" else "") +
        (if (error.isNotEmpty()) "\n$error" else "") + (if (warning.isNotEmpty()) "\n$warning" else "")
    companion object {
        private val STAGE_PHASES = setOf(
            "校验中", "保存固件", "提取系统镜像", "获取系统镜像解密信息",
            "解密系统镜像", "展开 DMG 分区", "解包运行固件", "提取启动 Logo"
        )
        fun formatStage(label: String, percent: Int?): String =
            if (percent != null && percent in 0..100) "正在$label ($percent%)" else "正在$label…"
        @Synchronized fun read(repository: ContainerRepository, container: Container): DownloadState {
            val file = AtomicFile(File(repository.home(container), "download.json"))
            return runCatching {
                val j = JSONObject(file.openRead().use { it.readBytes().toString(Charsets.UTF_8) })
                DownloadState(j.getString("phase"), j.getLong("bytes"), j.getLong("total"), j.getInt("connections"), j.getBoolean("resumed"), j.optString("error"), j.optString("warning"), j.optInt("stagePercent", -1))
            }.getOrElse { DownloadState(total = container.firmware?.optLong("size") ?: 0) }
        }
        @Synchronized fun clearWarning(repository: ContainerRepository, container: Container, expected: String) {
            val current = read(repository, container)
            if (current.phase == "固件已就绪" && current.warning == expected && expected.isNotEmpty())
                write(repository, container, current.copy(warning = ""))
        }
        @Synchronized fun write(repository: ContainerRepository, container: Container, state: DownloadState) {
            repository.home(container).mkdirs()
            val file = AtomicFile(File(repository.home(container), "download.json"))
            val output = file.startWrite()
            try { output.write(state.json().toString().toByteArray()); file.finishWrite(output) }
            catch (error: Exception) { file.failWrite(output); throw error }
        }
    }
}
