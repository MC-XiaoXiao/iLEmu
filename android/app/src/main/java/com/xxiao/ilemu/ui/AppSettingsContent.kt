package com.xxiao.ilemu.ui

import android.content.ActivityNotFoundException
import android.content.Intent
import android.graphics.Typeface
import android.net.Uri
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.color.DynamicColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.textview.MaterialTextView
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.BuildConfig
import com.xxiao.ilemu.FirmwareManagerActivity
import com.xxiao.ilemu.R
import com.xxiao.ilemu.SessionExecutor
import com.xxiao.ilemu.firmware.DownloadedFirmwareStore
import java.util.concurrent.Executors

/** Preference content shared with the main settings destination. */
internal class AppSettingsContent(private val activity: AppCompatActivity, body: LinearLayout) {
    private val ui = ScreenUi(activity)
    private val executor = Executors.newSingleThreadExecutor()
    private val firmwareSummary: MaterialTextView

    init {
        ui.settingsBody(body)
        val prefs = AppSettings(activity)

        val interaction = ui.section(body, "交互")
        ui.switchPreference(interaction, "运行时保持屏幕常亮", null, prefs.keepAwake) { prefs.keepAwake = it }
        ui.switchPreference(interaction, "按键振动反馈", null, prefs.haptics) { prefs.haptics = it }
        ui.switchPreference(interaction, "使用主机相机", "关闭时相机取景将显示彩条测试画面", prefs.useHostCamera) { prefs.useHostCamera = it }

        val execution = ui.section(body, activity.getString(R.string.session_execution_settings))
        val unavailable = SessionExecutor.nativeUnavailableReason(activity)
        val effectiveExecutor = if (unavailable == null) prefs.sessionExecutor else SessionExecutor.JIT
        val executors = SessionExecutor.entries.filter { it == SessionExecutor.JIT || unavailable == null }
        val executorLabels = executors.map { activity.getString(it.label) }.toTypedArray()
        fun executorSummary(executor: SessionExecutor): String = when (executor) {
            SessionExecutor.JIT -> {
                val base = activity.getString(R.string.session_executor_jit_default)
                if (unavailable != null) "$base\n$unavailable" else base
            }
            SessionExecutor.NATIVE_A32 ->
                "${activity.getString(R.string.session_executor_native_a32)}\n${SessionExecutor.nativeStatusDescription(activity)}"
        }
        ui.preference(execution, activity.getString(R.string.session_executor), executorSummary(effectiveExecutor)) { summary ->
            if (unavailable != null) {
                Toast.makeText(activity, unavailable, Toast.LENGTH_SHORT).show()
                return@preference
            }
            MaterialAlertDialogBuilder(activity).setTitle(R.string.session_executor)
                .setSingleChoiceItems(executorLabels, executors.indexOf(prefs.sessionExecutor).coerceAtLeast(0)) { dialog, which ->
                    val chosen = executors[which]
                    prefs.sessionExecutor = chosen
                    summary.text = executorSummary(chosen)
                    dialog.dismiss()
                }.setNegativeButton("取消", null).show()
        }
        val logTailOptions = AppSettings.LOG_TAIL_OPTIONS_KIB
        val logTailLabels = logTailOptions.map(AppSettings::formatLogTail).toTypedArray()
        ui.preference(execution, "日志读取上限", AppSettings.formatLogTail(prefs.logTailKiB)) { summary ->
            MaterialAlertDialogBuilder(activity).setTitle("日志读取上限")
                .setSingleChoiceItems(logTailLabels, logTailOptions.indexOf(prefs.logTailKiB)) { dialog, which ->
                    val chosen = logTailOptions[which]
                    prefs.logTailKiB = chosen
                    summary.text = AppSettings.formatLogTail(chosen)
                    dialog.dismiss()
                }.setNegativeButton("取消", null).show()
        }

        val defaults = ui.section(body, "JIT 默认设置")
        ui.numberPreference(defaults, "CPU 核数", (1..8).toList(), prefs.defaultCores) { prefs.defaultCores = it }
        ui.numberPreference(defaults, "每执行器 JIT 缓存", listOf(8, 16, 32, 64, 128), prefs.defaultJit, " MiB") { prefs.defaultJit = it }

        val downloads = ui.section(body, "下载")
        ui.numberPreference(downloads, "下载线程数", (1..8).toList(), prefs.downloadThreads) { prefs.downloadThreads = it }

        firmwareSummary = ui.preference(downloads, "固件管理", "正在读取…") {
            activity.startActivity(Intent(activity, FirmwareManagerActivity::class.java))
        }
        refresh()

        val appearance = ui.section(body, "外观")
        val modes = listOf(-1, 1, 2)
        val appearances = arrayOf("跟随系统", "浅色", "深色")
        ui.preference(appearance, "主题模式", appearances[modes.indexOf(prefs.appearance).coerceAtLeast(0)]) { summary ->
            MaterialAlertDialogBuilder(activity).setTitle("主题模式")
                .setSingleChoiceItems(appearances, modes.indexOf(prefs.appearance)) { dialog, which ->
                    dialog.dismiss()
                    summary.text = appearances[which]
                    prefs.appearance = modes[which]
                }.setNegativeButton("取消", null).show()
        }

        if (DynamicColors.isDynamicColorAvailable()) {
            ui.switchPreference(appearance, "跟随系统颜色", null, prefs.followSystemColors) { enabled ->
                prefs.followSystemColors = enabled
                activity.recreate()
            }
        }

        val about = ui.section(body, "关于")
        ui.preference(about, "iLEmu", BuildConfig.VERSION_NAME)
        ui.preference(about, activity.getString(R.string.github_repository), "MC-XiaoXiao/iLEmu") { _ ->
            try {
                activity.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(activity.getString(R.string.github_repository_url))))
            } catch (_: ActivityNotFoundException) {
                Toast.makeText(activity, "没有可用的浏览器", Toast.LENGTH_SHORT).show()
            }
        }
        ui.preference(about, "开源许可", "查看第三方组件许可协议") { _ ->
            showLicenses()
        }
    }

    private fun collectLicenseAssets(root: String = "licenses"): List<String> {
        val result = mutableListOf<String>()
        fun walk(path: String) {
            val children = runCatching { activity.assets.list(path) }.getOrNull().orEmpty().sorted()
            if (children.isEmpty()) result += path
            else children.forEach { walk("$path/$it") }
        }
        val top = runCatching { activity.assets.list(root) }.getOrNull().orEmpty().sorted()
        top.forEach { walk("$root/$it") }
        return result
    }

    private fun showLicenses() {
        val files = collectLicenseAssets()
        if (files.isEmpty()) {
            Toast.makeText(activity, "未找到开源许可文件", Toast.LENGTH_SHORT).show()
            return
        }
        val labels = files.map { it.removePrefix("licenses/") }.toTypedArray()
        MaterialAlertDialogBuilder(activity)
            .setTitle("开源许可")
            .setItems(labels) { _, which ->
                val path = files[which]
                val title = labels[which]
                executor.execute {
                    val text = runCatching {
                        activity.assets.open(path).bufferedReader().use { it.readText() }
                    }.getOrElse { "无法读取许可文件：${it.message}" }
                    activity.runOnUiThread {
                        if (activity.isDestroyed) return@runOnUiThread
                        val content = ui.text(text, ScreenUi.Type.CAPTION).apply {
                            typeface = Typeface.MONOSPACE
                            setTextIsSelectable(true)
                            setPadding(ui.dp(20), ui.dp(12), ui.dp(20), ui.dp(12))
                        }
                        MaterialAlertDialogBuilder(activity)
                            .setTitle(title)
                            .setView(ScrollView(activity).apply { addView(content) })
                            .setPositiveButton("关闭", null)
                            .show()
                    }
                }
            }
            .setNegativeButton("关闭", null)
            .show()
    }

    fun refresh() {
        if (executor.isShutdown) return
        executor.execute {
            val (count, totalBytes) = DownloadedFirmwareStore(activity).summary()
            val summary = if (count == 0) "暂无已下载固件"
                else "共 $count 个固件（${DownloadedFirmwareStore.formatSize(totalBytes)}）"
            activity.runOnUiThread {
                if (!activity.isDestroyed) firmwareSummary.text = summary
            }
        }
    }

    fun destroy() {
        executor.shutdown()
    }
}
