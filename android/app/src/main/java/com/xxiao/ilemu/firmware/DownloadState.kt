// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import android.util.AtomicFile
import androidx.annotation.StringRes
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.replaceCommitted
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import org.json.JSONObject
import java.io.File
import java.util.concurrent.ConcurrentHashMap

internal enum class DownloadPhase(
    val id: String,
    @get:StringRes val labelRes: Int,
    val isStageProgress: Boolean = false,
    @get:StringRes private val stageActionRes: Int = labelRes,
) {
    WAITING("waiting", R.string.download_phase_waiting),
    CONNECTING("connecting", R.string.download_phase_connecting),
    DOWNLOADING("downloading", R.string.download_phase_downloading),
    PAUSED("paused", R.string.download_phase_paused),
    VERIFYING("verifying", R.string.download_phase_verifying, isStageProgress = true, stageActionRes = R.string.download_phase_verifying_action),
    SAVING_FIRMWARE("saving_firmware", R.string.download_phase_saving_firmware, isStageProgress = true),
    EXTRACTING_IMAGE("extracting_image", R.string.download_phase_extracting_image, isStageProgress = true),
    FETCHING_KEYS("fetching_keys", R.string.download_phase_fetching_keys, isStageProgress = true),
    DECRYPTING_IMAGE("decrypting_image", R.string.download_phase_decrypting_image, isStageProgress = true),
    EXPANDING_DMG("expanding_dmg", R.string.download_phase_expanding_dmg, isStageProgress = true),
    UNPACKING_ROOTFS("unpacking_rootfs", R.string.download_phase_unpacking_rootfs, isStageProgress = true),
    EXTRACTING_LOGO("extracting_logo", R.string.download_phase_extracting_logo, isStageProgress = true),
    RESTORING_SNAPSHOT("restoring_snapshot", R.string.download_phase_restoring_snapshot, isStageProgress = true),
    COPYING_ROOTFS("copying_rootfs", R.string.download_phase_copying_rootfs, isStageProgress = true),
    READY("ready", R.string.download_phase_ready),
    DOWNLOAD_FAILED("download_failed", R.string.download_phase_download_failed),
    PREPARATION_FAILED("preparation_failed", R.string.download_phase_preparation_failed);

    fun label(context: Context): String = context.getString(labelRes)

    fun formatStage(context: Context, percent: Int?): String {
        if (!isStageProgress) return context.getString(labelRes)
        val action = context.getString(stageActionRes)
        return if (percent != null && percent in 0..100) {
            context.getString(R.string.download_stage_progress_percent, action, percent)
        } else {
            context.getString(R.string.download_stage_progress, action)
        }
    }

    companion object {
        private val byId = entries.associateBy { it.id }

        // Frozen compatibility table for legacy download.json files persisted before enum IDs.
        private val legacyJsonValues = mapOf(
            "等待下载" to WAITING,
            "连接中" to CONNECTING,
            "下载中" to DOWNLOADING,
            "已暂停" to PAUSED,
            "校验中" to VERIFYING,
            "保存固件" to SAVING_FIRMWARE,
            "提取系统镜像" to EXTRACTING_IMAGE,
            "获取系统镜像解密信息" to FETCHING_KEYS,
            "解密系统镜像" to DECRYPTING_IMAGE,
            "展开 DMG 分区" to EXPANDING_DMG,
            "解包运行固件" to UNPACKING_ROOTFS,
            "提取启动 Logo" to EXTRACTING_LOGO,
            "固件已就绪" to READY,
            "下载失败" to DOWNLOAD_FAILED,
            "固件准备失败" to PREPARATION_FAILED,
        )

        fun fromJsonValue(raw: String): DownloadPhase =
            byId[raw] ?: legacyJsonValues[raw] ?: WAITING
    }
}

internal data class DownloadState(
    val phase: DownloadPhase = DownloadPhase.WAITING,
    val bytes: Long = 0,
    val total: Long = 0,
    val connections: Int = 0,
    val resumed: Boolean = false,
    val error: String = "",
    val warning: String = "",
    val stagePercent: Int = -1,
) {
    val progressPercent: Int?
        get() = when {
            phase == DownloadPhase.DOWNLOADING && total > 0 ->
                (bytes.toDouble() / total * 100).toInt().coerceIn(0, 100)
            phase.isStageProgress && stagePercent in 0..100 -> stagePercent
            else -> null
        }
    fun summary(context: Context): String = (when (phase) {
        DownloadPhase.CONNECTING -> context.getString(R.string.download_summary_connecting)
        DownloadPhase.DOWNLOADING -> if (total > 0) {
            val transferred = DownloadedFirmwareStore.formatSize(bytes)
            val size = DownloadedFirmwareStore.formatSize(total)
            val percent = progressPercent ?: 0
            context.getString(R.string.download_summary_downloading_progress, transferred, size, percent)
        } else context.getString(R.string.download_summary_downloading)
        DownloadPhase.PAUSED -> if (total > 0 && bytes > 0 && bytes < total) {
            val transferred = DownloadedFirmwareStore.formatSize(bytes)
            val size = DownloadedFirmwareStore.formatSize(total)
            val percent = (bytes.toDouble() / total * 100).toInt().coerceIn(0, 100)
            context.getString(R.string.download_summary_paused_progress, transferred, size, percent)
        } else phase.label(context)
        DownloadPhase.VERIFYING,
        DownloadPhase.SAVING_FIRMWARE,
        DownloadPhase.EXTRACTING_IMAGE,
        DownloadPhase.FETCHING_KEYS,
        DownloadPhase.DECRYPTING_IMAGE,
        DownloadPhase.EXPANDING_DMG,
        DownloadPhase.UNPACKING_ROOTFS,
        DownloadPhase.EXTRACTING_LOGO,
        DownloadPhase.RESTORING_SNAPSHOT,
        DownloadPhase.COPYING_ROOTFS -> phase.formatStage(context, stagePercent)
        DownloadPhase.WAITING,
        DownloadPhase.READY,
        DownloadPhase.DOWNLOAD_FAILED,
        DownloadPhase.PREPARATION_FAILED -> phase.label(context)
    }) + if (error.isNotEmpty()) "\n$error" else ""
    fun json() = JSONObject().put("phase", phase.id).put("bytes", bytes).put("total", total)
        .put("connections", connections).put("resumed", resumed).put("error", error).put("warning", warning)
        .put("stagePercent", stagePercent)
    override fun toString() = "${phase.id} ${bytes / (1024 * 1024)} / ${total / (1024 * 1024)} MB" +
        (if (connections > 0) ", $connections connections" else "") + (if (resumed) ", resumed" else "") +
        (if (error.isNotEmpty()) "\n$error" else "") + (if (warning.isNotEmpty()) "\n$warning" else "")
    companion object {
        private val cache = ConcurrentHashMap<String, DownloadState>()
        private val version = MutableStateFlow(0L)
        val changes = version.asStateFlow()

        @Synchronized fun forget(id: String) { cache.remove(id) }

        fun read(repository: ContainerRepository, container: Container): DownloadState =
            cache[container.id] ?: cache.computeIfAbsent(container.id) { load(repository, container) }

        private fun load(repository: ContainerRepository, container: Container): DownloadState {
            val file = AtomicFile(File(repository.home(container), "download.json"))
            return runCatching {
                val j = JSONObject(file.openRead().use { it.readBytes().toString(Charsets.UTF_8) })
                DownloadState(
                    DownloadPhase.fromJsonValue(j.getString("phase")),
                    j.getLong("bytes"),
                    j.getLong("total"),
                    j.getInt("connections"),
                    j.getBoolean("resumed"),
                    j.optString("error"),
                    j.optString("warning"),
                    j.optInt("stagePercent", -1),
                )
            }.getOrElse { DownloadState(total = container.firmware?.json()?.optLong("size") ?: 0) }
        }
        @Synchronized fun clearWarning(repository: ContainerRepository, container: Container, expected: String) {
            val current = read(repository, container)
            if (current.phase == DownloadPhase.READY && current.warning == expected && expected.isNotEmpty())
                write(repository, container, current.copy(warning = ""))
        }
        @Synchronized fun write(repository: ContainerRepository, container: Container, state: DownloadState) {
            // Prime the old snapshot even for a first write. Readers never wait
            // for fsync and a failed commit cannot emit speculative progress.
            val previous = read(repository, container)
            File(repository.home(container), "download.json").replaceCommitted(state.json().toString().toByteArray())
            if (state != previous) {
                cache[container.id] = state
                version.value++
            }
        }
    }
}
