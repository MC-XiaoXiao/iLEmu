package com.xxiao.ilemu.ui

import android.content.res.ColorStateList
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.widget.ImageView
import android.widget.LinearLayout
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.coordinatorlayout.widget.CoordinatorLayout
import androidx.core.view.ViewCompat
import androidx.core.view.updatePadding
import androidx.core.widget.NestedScrollView
import androidx.core.widget.doAfterTextChanged
import com.google.android.material.R as MaterialR
import com.google.android.material.button.MaterialButton
import com.google.android.material.button.MaterialButtonToggleGroup
import com.google.android.material.color.MaterialColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.snackbar.Snackbar
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textfield.TextInputLayout
import com.google.android.material.textview.MaterialTextView
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerLogo

internal class ContainerEditor(private val activity: AppCompatActivity, private val editing: Boolean) {
    private val ui = ScreenUi(activity)
    private val hostRoot: CoordinatorLayout
    private val hostScroll: NestedScrollView
    private val form = ui.settingsBody(ui.screen(activity, if (editing) "容器设置" else "添加容器")).also {
        hostRoot = activity.findViewById(R.id.host_root)
        hostScroll = activity.findViewById(R.id.host_scroll)
    }
    private val basic = ui.section(form, "基本信息")
    val name = ui.edit("例如：我的 iPhone", 80)
    private var nameLayout: TextInputLayout? = null
    private val nameSummary = if (editing) ui.preference(basic, "容器名称", "") { onRename() } else null
    val device = ui.choices()
    private val sourceGroup = ui.group(basic)

    private val sourceToggle = MaterialButtonToggleGroup(activity).apply {
        isSingleSelection = true
        isSelectionRequired = true
    }
    private val onlineSegment = segmentButton("在线下载")
    private val localSegment = segmentButton("本地导入")
    private val onlinePanel = ui.column()
    private val localPanel = ui.column()

    val firmware = ui.choices()
    val reload = ui.iconButton(R.drawable.ic_refresh, "刷新版本列表") {}.apply {
        setPaddingRelative(0, 0, 0, 0)
        iconSize = ui.dp(22)
        iconTint = ColorStateList.valueOf(ui.muted)
        iconGravity = MaterialButton.ICON_GRAVITY_TEXT_START
    }
    val importDirectory = ui.tonalButton("选择固件文件夹") {}
    val source = ui.text("可导入 rootfs、解包的 IPSW 或容器快照，自动识别版本。", ScreenUi.Type.BODY, true)
    private val onlineHint = ui.text("在线下载后自动校验并解包运行固件。", ScreenUi.Type.CAPTION, true)
    val prepare = ui.button(if (editing) "准备固件" else "创建并下载", true) {}
    private var bottomBar: LinearLayout? = null

    val storage = ui.preference(basic, "存储位置", "") { onStorage() }
    private val advanced = ui.section(form, "运行参数")
    private val runtime = ui.group(advanced)
    var cores = 1
        private set
    var jitCacheMiB = 16
        private set
    private lateinit var cpuSummary: MaterialTextView
    private lateinit var jitSummary: MaterialTextView
    private var keySummary: MaterialTextView? = null
    var onRename: () -> Unit = {}
    var onStorage: () -> Unit = {}
    var onKey: () -> Unit = {}
    var onChange: ((Container) -> Container) -> Unit = {}
    var onSourceModeChanged: (Boolean) -> Unit = {}
    var onDelete: () -> Unit = {}
    private var suppressModeCallback = false

    private val extra = ui.column()
    private val arrow = ImageView(activity).apply {
        setImageResource(R.drawable.ic_expand_more)
        setColorFilter(ui.muted)
    }
    private val disclosure = ui.settingsRow(advanced, "高级选项", widget = arrow).root
    private var restoring = false
    val headless = ui.switchPreference(extra, "无画面诊断", null, false) { checked ->
        if (!restoring) onChange { it.copy(headless = checked) }
    }
    var onAdvancedOpened: () -> Unit = {}
    var onSelectLogo: () -> Unit = {}
    var onResetLogo: () -> Unit = {}
    private val thumbnail = if (editing) ImageView(activity).apply {
        layoutParams = LinearLayout.LayoutParams(ui.dp(48), ui.dp(48))
        scaleType = ImageView.ScaleType.FIT_CENTER
        val inset = ui.dp(6)
        setPadding(inset, inset, inset, inset)
        background = GradientDrawable().apply {
            setColor(Color.BLACK)
            cornerRadius = ui.dp(8).toFloat()
        }
        clipToOutline = true
        importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
    } else null
    private val logoRow = if (editing) ui.settingsRow(extra, "启动 Logo", "", thumbnail) else null
    private var logoDialog: AlertDialog? = null
    val logoDialogOpen get() = logoDialog?.isShowing == true
    private var canResetLogo = false
    private var deleteRow: View? = null

    private fun segmentButton(label: String): MaterialButton {
        val checkedBg = MaterialColors.getColor(activity, MaterialR.attr.colorSecondaryContainer, 0)
        val checkedFg = MaterialColors.getColor(activity, MaterialR.attr.colorOnSecondaryContainer, ui.ink)
        val uncheckedFg = MaterialColors.getColor(activity, MaterialR.attr.colorOnSurface, ui.ink)
        val outline = MaterialColors.getColor(activity, MaterialR.attr.colorOutline, ui.muted)
        val states = arrayOf(intArrayOf(android.R.attr.state_checked), intArrayOf())
        return MaterialButton(activity, null, MaterialR.attr.materialButtonOutlinedStyle).apply {
            id = View.generateViewId()
            text = label
            isCheckable = true
            minHeight = ui.dp(44)
            insetTop = 0
            insetBottom = 0
            backgroundTintList = ColorStateList(states, intArrayOf(checkedBg, Color.TRANSPARENT))
            setTextColor(ColorStateList(states, intArrayOf(checkedFg, uncheckedFg)))
            strokeColor = ColorStateList.valueOf(outline)
            strokeWidth = ui.dp(1)
        }
    }

    fun openLogoDialog() {
        if (logoDialogOpen) return
        val actions = ui.column()
        val select = ui.settingsRow(actions, "选择本地图像")
        val reset = ui.settingsRow(actions, "重置")
        reset.root.isEnabled = canResetLogo
        reset.root.alpha = if (canResetLogo) 1f else 0.5f
        select.root.setOnClickListener {
            logoDialog?.dismiss()
            onSelectLogo()
        }
        reset.root.setOnClickListener {
            logoDialog?.dismiss()
            onResetLogo()
        }
        logoDialog = MaterialAlertDialogBuilder(activity).setTitle("启动 Logo")
            .setView(actions).setOnDismissListener { logoDialog = null }.show()
    }

    fun showLogo(logo: ContainerLogo, ready: Boolean, busy: Boolean) {
        logoRow?.root?.isEnabled = !busy
        logoRow?.settingSummary?.text = when {
            logo.custom.isFile -> "自定义图像"
            logo.firmware.isFile -> "固件原图"
            ready -> "内置图像"
            else -> "准备固件时自动提取"
        }
        canResetLogo = logo.custom.isFile || (ready && logo.canRecover)
    }

    fun showLogoPreview(bitmap: Bitmap?) {
        thumbnail?.setImageBitmap(bitmap)
    }

    val advancedExpanded get() = extra.visibility == View.VISIBLE
    var decryptionKey: TextInputEditText? = null
        private set
    private var keyLayout: TextInputLayout? = null
    val status = ui.notice(ui.group(form).apply { setPadding(ui.settingsInset, ui.dp(8), ui.settingsInset, 0) })

    init {
        sourceToggle.addView(onlineSegment, LinearLayout.LayoutParams(0, -2, 1f))
        sourceToggle.addView(localSegment, LinearLayout.LayoutParams(0, -2, 1f))
        sourceToggle.addOnButtonCheckedListener { _, checkedId, isChecked ->
            if (!isChecked || suppressModeCallback) return@addOnButtonCheckedListener
            onSourceModeChanged(checkedId == localSegment.id)
        }
        name.doAfterTextChanged { nameLayout?.error = null }
        logoRow?.root?.setOnClickListener { openLogoDialog() }
        disclosure.setOnClickListener { setAdvancedExpanded(!advancedExpanded) }
        advanced.addView(extra)
        setAdvancedExpanded(false)

        if (editing) {
            val danger = ui.section(form, "容器操作")
            val row = ui.settingsRow(danger, "删除容器", "移除此容器及其运行固件和数据")
            val errorColor = MaterialColors.getColor(activity, androidx.appcompat.R.attr.colorError, ui.ink)
            row.settingTitle.setTextColor(errorColor)
            row.root.setOnClickListener { onDelete() }
            deleteRow = row.root
        }
    }

    fun setBusy(busy: Boolean) {
        prepare.isEnabled = !busy
        deleteRow?.isEnabled = !busy
        deleteRow?.alpha = if (busy) 0.4f else 1f
    }

    fun setAdvancedExpanded(expanded: Boolean) {
        extra.visibility = if (expanded) View.VISIBLE else View.GONE
        if (expanded) onAdvancedOpened()
        arrow.rotation = if (expanded) 180f else 0f
        ViewCompat.setStateDescription(disclosure, if (expanded) "已展开" else "已收起")
    }

    fun showFirmware(model: String?, ready: Boolean, hasExistingFirmware: Boolean) {
        if (!editing) {
            sourceGroup.setPadding(0, ui.dp(8), 0, 0)
            nameLayout = ui.field(sourceGroup, "容器名称", name) as TextInputLayout
        }
        if (model != null) {
            device.isEnabled = false
            ui.preference(sourceGroup, "设备型号", model)
        } else {
            ui.field(sourceGroup, "设备型号", device)
        }
        if (ready) {
            ui.preference(sourceGroup, "运行固件", source.text.toString())
            return
        }

        if (hasExistingFirmware) {
            onlineSegment.text = "已有在线固件"
        }
        sourceGroup.addView(sourceToggle, LinearLayout.LayoutParams(-1, -2).apply {
            setMargins(ui.settingsInset, ui.dp(12), ui.settingsInset, ui.dp(8))
        })

        if (hasExistingFirmware) {
            ui.inset(onlinePanel, ui.text(source.text.toString(), ScreenUi.Type.BODY, true), 4)
        } else {
            firmware.hint = "在线固件版本"
            val firmwareRow = ui.row().apply {
                addView(firmware, LinearLayout.LayoutParams(0, -2, 1f))
                addView(reload, LinearLayout.LayoutParams(ui.dp(48), ui.dp(48)).apply { marginStart = ui.dp(4) })
            }
            onlinePanel.addView(firmwareRow, LinearLayout.LayoutParams(-1, -2).apply {
                setMargins(ui.settingsInset, ui.dp(4), ui.settingsInset - ui.dp(4), ui.dp(4))
            })
            ui.inset(onlinePanel, onlineHint, 4)
        }
        sourceGroup.addView(onlinePanel, LinearLayout.LayoutParams(-1, -2))

        ui.inset(localPanel, importDirectory, 4)
        source.apply {
            setPadding(ui.dp(12), ui.dp(10), ui.dp(12), ui.dp(10))
            background = GradientDrawable().apply {
                setColor(MaterialColors.getColor(activity, MaterialR.attr.colorSurfaceContainer, 0))
                cornerRadius = ui.dp(12).toFloat()
            }
        }
        ui.inset(localPanel, source, 6)
        sourceGroup.addView(localPanel, LinearLayout.LayoutParams(-1, -2))

        attachBottomActionBar()
    }

    private fun attachBottomActionBar() {
        if (bottomBar != null) return
        val bar = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(MaterialColors.getColor(activity, MaterialR.attr.colorSurfaceContainer, 0))
            val inner = LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(ui.dp(16), ui.dp(12), ui.dp(16), ui.dp(12))
                addView(prepare, LinearLayout.LayoutParams(-1, -2))
            }
            addView(inner, LinearLayout.LayoutParams(-1, -2))
        }
        hostRoot.addView(bar, CoordinatorLayout.LayoutParams(-1, -2).apply {
            gravity = Gravity.BOTTOM
        })
        bar.addOnLayoutChangeListener { view, _, _, _, _, _, _, _, _ ->
            hostScroll.updatePadding(bottom = view.height)
        }
        bottomBar = bar
    }

    fun showSourceMode(local: Boolean, hasSelectedFolder: Boolean) {
        suppressModeCallback = true
        sourceToggle.check(if (local) localSegment.id else onlineSegment.id)
        suppressModeCallback = false
        onlinePanel.visibility = if (local) View.GONE else View.VISIBLE
        localPanel.visibility = if (local) View.VISIBLE else View.GONE
        importDirectory.text = if (hasSelectedFolder) "重新选择固件文件夹" else "选择固件文件夹"
        prepare.text = when {
            editing && local -> "导入固件"
            editing -> "准备固件"
            local -> "创建并导入"
            else -> "创建并下载"
        }
    }

    fun showNameError(message: String?) {
        nameLayout?.error = message
        if (message != null) {
            name.requestFocus()
            hostScroll.smoothScrollTo(0, 0)
        }
    }

    fun showKeyError(message: String?) {
        if (message != null && !advancedExpanded) setAdvancedExpanded(true)
        keyLayout?.error = message
        if (message != null) {
            decryptionKey?.requestFocus()
        }
    }

    fun showSnackbar(message: String) {
        val bar = Snackbar.make(hostRoot, message, Snackbar.LENGTH_LONG)
        bottomBar?.let { bar.setAnchorView(it) }
        bar.show()
    }

    fun setRuntimeOptions(coreCount: Int, jitSize: Int, jitSizes: List<Int>) {
        cores = coreCount
        jitCacheMiB = jitSize
        cpuSummary = ui.numberPreference(runtime, "CPU 核数", (1..8).toList(), cores) { value ->
            cores = value
            onChange { it.copy(cores = value) }
        }
        jitSummary = ui.numberPreference(runtime, "每执行器 JIT 缓存", jitSizes, jitCacheMiB, " MiB") { value ->
            jitCacheMiB = value
            onChange { it.copy(jitCacheMiB = value) }
        }
    }

    fun render(entry: Container) {
        nameSummary?.text = entry.name
        cores = entry.cores
        jitCacheMiB = entry.jitCacheMiB
        cpuSummary.text = cores.toString()
        jitSummary.text = "$jitCacheMiB MiB"
        restoring = true
        headless.isChecked = entry.headless
        restoring = false
        keySummary?.text = if (entry.decryptionKey.isEmpty()) "自动获取" else "已设置"
    }

    fun showDecryptionKey(value: String) {
        if (editing) {
            keySummary = ui.preference(extra, "RootFS 解密密钥", "") { onKey() }
        } else {
            decryptionKey = ui.edit("自动获取失败时填写", 72).also { edit ->
                keyLayout = ui.field(extra, "RootFS 解密密钥（可选）", edit) as TextInputLayout
                edit.setText(value)
                edit.doAfterTextChanged { keyLayout?.error = null }
            }
        }
    }

    fun editValue(label: String, current: String, secret: Boolean = false, validate: (String) -> String?, apply: (String) -> Unit) {
        val input = ui.edit(if (secret) "留空自动获取" else "", if (secret) 72 else 80)
        if (secret) input.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
        input.setText(current)
        input.setSelectAllOnFocus(true)
        val body = ui.column().apply { setPadding(0, ui.dp(16), 0, 0) }
        val layout = ui.field(body, label, input) as TextInputLayout
        input.doAfterTextChanged { layout.error = null }
        val dialog = MaterialAlertDialogBuilder(activity).setTitle("修改$label").setView(body)
            .setNegativeButton("取消", null).setPositiveButton("确定", null).show()
        dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setOnClickListener {
            val value = input.text.toString().trim()
            val error = validate(value)
            if (error != null) layout.error = error
            else {
                dialog.dismiss()
                if (value != current) apply(value)
            }
        }
    }
}
