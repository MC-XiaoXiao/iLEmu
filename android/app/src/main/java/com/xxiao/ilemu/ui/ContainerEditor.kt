package com.xxiao.ilemu.ui

import android.text.InputType
import android.view.Gravity
import android.view.View
import android.widget.ImageView
import android.widget.LinearLayout
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.widget.Toolbar
import androidx.core.view.ViewCompat
import com.google.android.material.appbar.MaterialToolbar
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textview.MaterialTextView
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerLogo

internal class ContainerEditor(private val activity: AppCompatActivity, private val editing: Boolean) {
    private val ui = ScreenUi(activity)
    private val form = ui.settingsBody(ui.screen(activity, if (editing) "容器设置" else "添加容器"))
    private val basic = ui.section(form, "基本信息")
    val name = ui.edit("例如：我的 iPhone", 80)
    private val nameSummary = if (editing) ui.preference(basic, "容器名称", "") { onRename() } else null
    val device = ui.choices()
    private val sourceGroup = ui.group(basic)
    val firmware = ui.choices()
    val reload = ui.textButton("刷新版本列表")
    val useOnline = ui.textButton("改用在线固件")
    val importDirectory = ui.button("从文件夹导入固件") {}
    val source = ui.text("可导入 rootfs、解包的 IPSW 或容器快照，自动识别版本。", ScreenUi.Type.BODY, true)
    val prepare = if (editing) ui.button("准备固件", true) {} else ui.textButton("创建")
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
    val status = ui.notice(ui.group(form).apply { setPadding(ui.settingsInset, 0, ui.settingsInset, 0) })

    init {
        if (!editing) activity.findViewById<MaterialToolbar>(R.id.host_toolbar).addView(
            prepare, Toolbar.LayoutParams(-2, -2, Gravity.END or Gravity.CENTER_VERTICAL)
        )
        logoRow?.root?.setOnClickListener { openLogoDialog() }
        disclosure.setOnClickListener { setAdvancedExpanded(!advancedExpanded) }
        advanced.addView(extra)
        setAdvancedExpanded(false)
    }

    fun setAdvancedExpanded(expanded: Boolean) {
        extra.visibility = if (expanded) View.VISIBLE else View.GONE
        if (expanded) onAdvancedOpened()
        arrow.rotation = if (expanded) 180f else 0f
        ViewCompat.setStateDescription(disclosure, if (expanded) "已展开" else "已收起")
    }

    fun showFirmware(model: String?, ready: Boolean) {
        if (!editing) {
            sourceGroup.setPadding(0, ui.dp(8), 0, 0)
            ui.field(sourceGroup, "容器名称", name)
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
        ui.field(sourceGroup, "在线固件", firmware)
        ui.inset(sourceGroup, reload)
        ui.inset(sourceGroup, importDirectory)
        ui.inset(sourceGroup, useOnline)
        ui.inset(sourceGroup, source, 8)
        if (editing) ui.inset(sourceGroup, prepare, 4)
    }

    fun setRuntimeOptions(coreCount: Int, jitSize: Int, jitSizes: List<Int>) {
        cores = coreCount
        jitCacheMiB = jitSize
        cpuSummary = ui.numberPreference(runtime, activity.getString(R.string.session_jit_cores), (1..8).toList(), cores) { value ->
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
            decryptionKey = ui.edit("自动获取失败时填写", 72).also {
                ui.field(extra, "RootFS 解密密钥（可选）", it)
                it.setText(value)
            }
        }
    }

    fun editValue(label: String, current: String, secret: Boolean = false, validate: (String) -> String?, apply: (String) -> Unit) {
        val input = ui.edit(if (secret) "留空自动获取" else "", if (secret) 72 else 80)
        if (secret) input.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
        input.setText(current)
        input.setSelectAllOnFocus(true)
        val body = ui.column().apply { setPadding(0, ui.dp(16), 0, 0) }
        ui.field(body, label, input)
        val dialog = MaterialAlertDialogBuilder(activity).setTitle("修改$label").setView(body)
            .setNegativeButton("取消", null).setPositiveButton("确定", null).show()
        dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setOnClickListener {
            val value = input.text.toString().trim()
            val error = validate(value)
            if (error != null) input.error = error
            else {
                dialog.dismiss()
                if (value != current) apply(value)
            }
        }
    }
}
