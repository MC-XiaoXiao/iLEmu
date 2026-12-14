package com.xxiao.ilemu

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.graphics.Typeface
import android.os.Bundle
import android.view.MenuItem
import android.view.ViewGroup
import android.widget.Toast
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.core.widget.NestedScrollView
import com.google.android.material.appbar.AppBarLayout
import com.google.android.material.appbar.MaterialToolbar
import com.google.android.material.divider.MaterialDivider
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.ui.ScreenUi

class LogsActivity : AppCompatActivity() {
    private var controller: LogViewerController? = null
    private var hasPaused = false

    override fun onCreate(savedInstanceState: Bundle?) {
        AppSettings(this).applyAppearance()
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        val id = intent.getStringExtra("id") ?: run { finish(); return }
        val entry = runCatching { ContainerRepository(this).get(id) }.getOrElse { finish(); return }
        val logFile = SessionLogs.file(this, id)
        val ui = ScreenUi(this)
        val body = ui.screen(
            activity = this,
            title = "运行日志"
        )
        val appBar = findViewById<AppBarLayout>(R.id.host_app_bar)
        val scroll = findViewById<NestedScrollView>(R.id.host_scroll).apply {
            isFocusable = true
            isFocusableInTouchMode = true
            descendantFocusability = ViewGroup.FOCUS_BEFORE_DESCENDANTS
        }
        val toolbar = findViewById<MaterialToolbar>(R.id.host_toolbar).apply {
            subtitle = entry.name
            setSubtitleTextColor(ui.muted)
        }
        appBar.addView(MaterialDivider(this).apply { alpha = 0.6f })
        body.setPadding(ui.dp(16), ui.dp(14), ui.dp(16), ui.dp(24))
        val log = ui.text("", ScreenUi.Type.CAPTION).apply {
            typeface = Typeface.MONOSPACE
            setTextIsSelectable(true)
            setLineSpacing(0f, 1.2f)
        }
        body.addView(log)

        val viewer = LogViewerController(
            scroll = scroll,
            log = log,
            file = logFile,
            maxBytesProvider = { AppSettings(this).logTailBytes }
        )
        controller = viewer

        fun addMenuAction(icon: Int, label: String, showAsAction: Int, action: () -> Unit) {
            toolbar.menu.add(label).apply {
                this.icon = ContextCompat.getDrawable(this@LogsActivity, icon)?.mutate()?.apply {
                    setTint(ui.ink)
                }
                contentDescription = label
                tooltipText = label
                setShowAsAction(showAsAction)
                setOnMenuItemClickListener { action(); true }
            }
        }

        addMenuAction(R.drawable.ic_refresh, "刷新日志", MenuItem.SHOW_AS_ACTION_ALWAYS) {
            viewer.refresh(force = true, scrollToBottom = false)
        }
        addMenuAction(R.drawable.ic_scroll_bottom, "滚到底部", MenuItem.SHOW_AS_ACTION_IF_ROOM) {
            viewer.scrollToBottom()
        }
        addMenuAction(R.drawable.ic_copy, "复制日志", MenuItem.SHOW_AS_ACTION_IF_ROOM) {
            val content = log.text.toString()
            getSystemService(ClipboardManager::class.java)?.setPrimaryClip(
                ClipData.newPlainText("${entry.name} 运行日志", content)
            )
            Toast.makeText(this, "已复制日志到剪贴板", Toast.LENGTH_SHORT).show()
        }
        addMenuAction(R.drawable.ic_share, "分享日志", MenuItem.SHOW_AS_ACTION_IF_ROOM) {
            val shareIntent = Intent(Intent.ACTION_SEND).apply {
                type = "text/plain"
                putExtra(Intent.EXTRA_SUBJECT, "iLEmu 运行日志 - ${entry.name}")
                putExtra(Intent.EXTRA_TEXT, log.text.toString())
            }
            startActivity(Intent.createChooser(shareIntent, "分享运行日志"))
        }

        viewer.loadInitial()
        viewer.setAutoRefresh(true)
    }

    override fun onResume() {
        super.onResume()
        controller?.start(refreshNow = hasPaused)
        hasPaused = false
    }

    override fun onPause() {
        hasPaused = true
        controller?.stop()
        super.onPause()
    }

    override fun onDestroy() {
        controller?.close()
        controller = null
        super.onDestroy()
    }
}
