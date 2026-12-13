package com.xxiao.ilemu.ui

import android.content.ActivityNotFoundException
import android.content.Intent
import android.net.Uri
import android.widget.LinearLayout
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.color.DynamicColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.textview.MaterialTextView
import com.xxiao.ilemu.AppSettings
import com.xxiao.ilemu.BuildConfig
import com.xxiao.ilemu.FirmwareManagerActivity
import com.xxiao.ilemu.SessionExecutor
import com.xxiao.ilemu.R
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

        val defaults = ui.section(body, "默认值")
        val unavailable = SessionExecutor.nativeUnavailableReason(activity)
        val executors = SessionExecutor.entries.filter { it == SessionExecutor.JIT || unavailable == null }
        val executorLabels = executors.map { activity.getString(it.label) }.toTypedArray()
        fun executorSummary(executor: SessionExecutor) = activity.getString(when (executor) {
            SessionExecutor.JIT -> R.string.session_executor_jit_default
            SessionExecutor.NATIVE_A32 -> R.string.session_executor_native_a32_description
        })
        unavailable?.let { defaults.addView(ui.text(it, ScreenUi.Type.BODY, true)) }
        ui.preference(defaults, activity.getString(R.string.session_executor), executorSummary(prefs.sessionExecutor)) { summary ->
            MaterialAlertDialogBuilder(activity).setTitle(R.string.session_executor)
                .setSingleChoiceItems(executorLabels, executors.indexOf(prefs.sessionExecutor)) { dialog, which ->
                    prefs.sessionExecutor = executors[which]
                    summary.text = executorSummary(executors[which])
                    dialog.dismiss()
                }.setNegativeButton("取消", null).show()
        }
        ui.numberPreference(defaults, activity.getString(R.string.session_jit_cores), (1..8).toList(), prefs.defaultCores) { prefs.defaultCores = it }
        ui.numberPreference(defaults, "每执行器 JIT 缓存", listOf(8,16,32,64,128), prefs.defaultJit, " MiB") { prefs.defaultJit = it }

        val downloads = ui.section(body, "下载")
        ui.numberPreference(downloads, "下载线程数", (1..8).toList(), prefs.downloadThreads) { prefs.downloadThreads = it }

        firmwareSummary = ui.preference(downloads, "固件管理", "正在读取…") {
            activity.startActivity(Intent(activity, FirmwareManagerActivity::class.java))
        }
        refresh()

        val appearance = ui.section(body, "外观")
        val modes = listOf(-1, 1, 2)
        val appearances = arrayOf("跟随系统", "浅色", "深色")
        ui.preference(appearance, "主题模式", appearances[modes.indexOf(prefs.appearance).coerceAtLeast(0)]) { _ ->
            MaterialAlertDialogBuilder(activity).setTitle("主题模式")
                .setSingleChoiceItems(appearances, modes.indexOf(prefs.appearance)) { dialog, which ->
                    dialog.dismiss(); prefs.appearance = modes[which]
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
    }

    fun refresh() {
        if (executor.isShutdown) return
        executor.execute {
            val (count, totalBytes) = DownloadedFirmwareStore(activity).summary()
            val summary = if (count == 0) "暂无已下载固件"
                else "共 $count 个固件 (${DownloadedFirmwareStore.formatSize(totalBytes)})"
            activity.runOnUiThread {
                if (!activity.isDestroyed) firmwareSummary.text = summary
            }
        }
    }

    fun destroy() {
        executor.shutdown()
    }
}
