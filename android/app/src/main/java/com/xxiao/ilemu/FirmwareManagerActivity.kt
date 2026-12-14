package com.xxiao.ilemu

import android.content.res.ColorStateList
import android.os.Bundle
import android.text.TextUtils
import android.util.TypedValue
import android.view.MenuItem
import android.widget.LinearLayout
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.isVisible
import androidx.core.view.updatePadding
import com.google.android.material.R as MaterialR
import com.google.android.material.checkbox.MaterialCheckBox
import com.google.android.material.color.MaterialColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.xxiao.ilemu.databinding.ActivityFirmwareManagerBinding
import com.xxiao.ilemu.firmware.DownloadedFirmware
import com.xxiao.ilemu.firmware.DownloadedFirmwareStore
import com.xxiao.ilemu.firmware.DownloadedFirmwareStore.Companion.formatSize
import com.xxiao.ilemu.ui.ScreenUi
import com.xxiao.ilemu.ui.ScreenUi.Type
import java.util.concurrent.Executors

class FirmwareManagerActivity : AppCompatActivity() {
    private lateinit var binding: ActivityFirmwareManagerBinding
    private lateinit var ui: ScreenUi
    private lateinit var selectAllAction: MenuItem
    private lateinit var manageAction: MenuItem
    private val rowBackground by lazy {
        val value = TypedValue()
        theme.resolveAttribute(android.R.attr.selectableItemBackground, value, true)
        value.resourceId
    }
    private val executor = Executors.newSingleThreadExecutor()
    private val store by lazy { DownloadedFirmwareStore(applicationContext) }
    private var items = emptyList<DownloadedFirmware>()
    private var managing = false
    private var deleting = false
    private val selectedIds = mutableSetOf<String>()
    private val checks = mutableMapOf<String, MaterialCheckBox>()
    private var bottomInset = 0

    override fun onCreate(savedInstanceState: Bundle?) {
        AppSettings(this).applyAppearance()
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        binding = ActivityFirmwareManagerBinding.inflate(layoutInflater)
        setContentView(binding.root)
        ui = ScreenUi(this)
        ui.systemBars(this)
        managing = savedInstanceState?.getBoolean("managing") == true
        selectedIds.addAll(savedInstanceState?.getStringArrayList("selectedIds").orEmpty())

        binding.firmwareToolbar.apply {
            setNavigationIconTint(ui.ink)
            setNavigationOnClickListener { onBackPressedDispatcher.onBackPressed() }
            manageAction = menu.add("批量选择").apply {
                icon = ContextCompat.getDrawable(this@FirmwareManagerActivity, R.drawable.ic_checklist)?.mutate()?.apply {
                    setTint(ui.ink)
                }
                contentDescription = "批量选择"
                tooltipText = "批量选择"
                setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS)
                setOnMenuItemClickListener {
                    managing = true
                    selectedIds.clear()
                    renderRows()
                    true
                }
            }
            selectAllAction = menu.add("全选").apply {
                setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS)
                setOnMenuItemClickListener {
                    val available = items.filterNot { it.busy }
                    if (selectedIds.size == available.size) selectedIds.clear()
                    else available.mapTo(selectedIds) { it.id }
                    updateSelection()
                    true
                }
            }
        }
        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                when {
                    deleting -> toast("正在删除，请稍候")
                    managing -> {
                        managing = false
                        selectedIds.clear()
                        renderRows()
                    }
                    else -> finish()
                }
            }
        })
        binding.deleteSelected.setOnClickListener { confirmDelete(selectedItems()) }
        binding.selectionBar.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ -> updateClearance() }
        ViewCompat.setOnApplyWindowInsetsListener(binding.root) { root, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout())
            root.updatePadding(left = bars.left, right = bars.right)
            binding.firmwareAppBar.updatePadding(top = bars.top)
            bottomInset = bars.bottom
            binding.selectionBar.updatePadding(bottom = bottomInset)
            updateClearance()
            insets
        }
        updateSelection()
    }

    private fun updateClearance() {
        binding.firmwareScroll.updatePadding(bottom = if (managing) binding.selectionBar.height else bottomInset)
    }

    override fun onResume() {
        super.onResume()
        if (!deleting) reload()
    }

    private fun reload() {
        if (executor.isShutdown) return
        executor.execute {
            val directory = store.directory.path
            val loaded = store.list()
            runOnUiThread {
                if (isDestroyed || deleting) return@runOnUiThread
                items = loaded
                binding.firmwarePath.text = "存放目录：$directory"
                binding.firmwareSummary.text = if (items.isEmpty()) {
                    "暂无已下载固件"
                } else {
                    "共 ${items.size} 个固件（${formatSize(items.sumOf { it.sizeBytes })}）"
                }
                val available = items.filterNot { it.busy }.map { it.id }
                selectedIds.retainAll(available.toSet())
                if (available.isEmpty()) managing = false
                renderRows()
            }
        }
    }

    private fun enterManagement(item: DownloadedFirmware) {
        managing = true
        selectedIds.add(item.id)
        renderRows()
    }

    private fun selectedItems() = items.filter { it.id in selectedIds }

    private fun updateSelection() {
        val count = selectedIds.size
        val available = items.count { !it.busy }
        binding.firmwareToolbar.apply {
            title = if (managing) "已选 $count 项" else "固件管理"
            setNavigationIcon(if (managing) R.drawable.ic_close else R.drawable.ic_back)
            navigationContentDescription = if (managing) "退出管理" else "返回"
        }
        manageAction.isVisible = !managing && available > 0
        manageAction.isEnabled = !deleting
        selectAllAction.isVisible = managing && available > 0
        selectAllAction.isEnabled = !deleting
        selectAllAction.title = if (count == available) "取消全选" else "全选"
        checks.forEach { (key, box) -> box.isChecked = key in selectedIds }
        binding.selectionBar.isVisible = managing
        binding.selectionSummary.text = "已选 $count 项（${formatSize(selectedItems().sumOf { it.sizeBytes })}）"
        binding.deleteSelected.isEnabled = count > 0 && !deleting
        updateClearance()
    }

    private fun renderRows() {
        val rows = binding.firmwareRows
        rows.removeAllViews()
        checks.clear()
        if (items.isEmpty()) ui.inset(rows, ui.text("暂无已下载固件", Type.BODY, true), 16)
        items.forEach { addRow(it) }
        updateSelection()
    }

    private fun addRow(item: DownloadedFirmware) {
        val enabled = !item.busy && !deleting
        val errorColor = MaterialColors.getColor(this, androidx.appcompat.R.attr.colorError, 0xffba1a1a.toInt())
        val primaryColor = MaterialColors.getColor(this, androidx.appcompat.R.attr.colorPrimary, ui.ink)
        val row = ui.row().apply {
            minimumHeight = ui.dp(64)
            setBackgroundResource(rowBackground)
            setPaddingRelative(ui.settingsInset, ui.dp(14), ui.dp(if (managing) 16 else 12), ui.dp(14))
        }
        val details = ui.column()
        details.addView(ui.text(item.filename).apply {
            setTextAppearance(MaterialR.style.TextAppearance_Material3_BodyLarge)
            setTextColor(ui.ink)
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.MIDDLE
        })
        details.addView(
            ui.text(formatSize(item.sizeBytes), Type.BODY, true),
            LinearLayout.LayoutParams(-1, -2).apply { topMargin = ui.dp(2) }
        )
        val status = when {
            item.partial && item.busy -> "下载中" to primaryColor
            item.busy -> "使用中" to primaryColor
            item.partial -> "未完成下载" to ui.muted
            else -> null
        }
        if (status != null) {
            details.addView(
                ui.text(status.first, Type.CAPTION).apply { setTextColor(status.second) },
                LinearLayout.LayoutParams(-1, -2).apply { topMargin = ui.dp(2) }
            )
        }

        row.addView(details, LinearLayout.LayoutParams(0, -2, 1f).apply { marginEnd = ui.dp(12) })
        if (managing) {
            val box = MaterialCheckBox(this).apply {
                isEnabled = enabled
                isClickable = false
                isFocusable = false
            }
            checks[item.id] = box
            row.addView(box)
            if (enabled) row.setOnClickListener {
                if (!selectedIds.add(item.id)) selectedIds.remove(item.id)
                updateSelection()
            }
        } else {
            row.addView(ui.iconButton(R.drawable.ic_delete, "删除 ${item.filename}") { confirmDelete(listOf(item)) }.apply {
                iconTint = ColorStateList.valueOf(errorColor)
                isEnabled = enabled
                if (!enabled) alpha = 0.3f
            })
            if (enabled) row.setOnLongClickListener { enterManagement(item); true }
        }
        binding.firmwareRows.addView(row, LinearLayout.LayoutParams(-1, -2))
    }

    private fun confirmDelete(targets: List<DownloadedFirmware>) {
        if (deleting || targets.isEmpty()) return
        val size = formatSize(targets.sumOf { it.sizeBytes })
        val single = targets.singleOrNull()
        val message = if (single != null) {
            "将删除 ${single.filename}，释放 $size。"
        } else {
            "将删除所选 ${targets.size} 个固件文件，共释放 $size。"
        }
        val errorColor = MaterialColors.getColor(this, androidx.appcompat.R.attr.colorError, 0xffba1a1a.toInt())
        MaterialAlertDialogBuilder(this)
            .setTitle(if (single != null) "删除固件？" else "删除 ${targets.size} 个固件？")
            .setMessage(message)
            .setNegativeButton("取消", null)
            .setPositiveButton("删除") { _, _ -> delete(targets) }
            .show()
            .also { dialog ->
                dialog.getButton(AlertDialog.BUTTON_POSITIVE)?.setTextColor(errorColor)
            }
    }

    private fun delete(targets: List<DownloadedFirmware>) {
        if (executor.isShutdown || deleting) return
        deleting = true
        renderRows()
        executor.execute {
            var removed = 0
            var bytes = 0L
            var error: String? = null
            for (item in targets) {
                try {
                    store.delete(item)
                    removed++
                    bytes += item.sizeBytes
                } catch (failure: Exception) {
                    if (error == null) error = failure.message ?: "无法删除固件文件"
                }
            }
            runOnUiThread {
                if (isDestroyed) return@runOnUiThread
                deleting = false
                managing = false
                selectedIds.clear()
                toast(if (error == null) "已删除 $removed 个固件，释放 ${formatSize(bytes)}"
                    else "已删除 $removed 个，${targets.size - removed} 个失败：$error")
                reload()
            }
        }
    }

    private fun toast(message: String) = Toast.makeText(this, message, Toast.LENGTH_SHORT).show()

    override fun onSaveInstanceState(outState: Bundle) {
        outState.putBoolean("managing", managing)
        outState.putStringArrayList("selectedIds", ArrayList(selectedIds))
        super.onSaveInstanceState(outState)
    }

    override fun onDestroy() {
        executor.shutdown()
        super.onDestroy()
    }
}
