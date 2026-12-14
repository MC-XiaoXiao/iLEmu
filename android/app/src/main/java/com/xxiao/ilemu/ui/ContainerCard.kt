package com.xxiao.ilemu.ui

import android.content.res.ColorStateList
import android.graphics.Rect
import android.graphics.drawable.GradientDrawable
import android.os.SystemClock
import android.text.TextUtils
import android.view.View
import android.widget.LinearLayout
import com.google.android.material.R as MaterialR
import com.google.android.material.button.MaterialButton
import com.google.android.material.card.MaterialCardView
import com.google.android.material.color.MaterialColors
import com.google.android.material.progressindicator.LinearProgressIndicator
import com.xxiao.ilemu.ContainerActions
import com.xxiao.ilemu.NativeBridge
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import com.xxiao.ilemu.containers.ContainerTasks
import com.xxiao.ilemu.firmware.DownloadState
import com.xxiao.ilemu.firmware.FirmwareMetadata

/** Container summary card with clear primary launch action and compact secondary tools. */
internal class ContainerCard(private val ui: ScreenUi, parent: LinearLayout, private val actions: ContainerActions) {
    enum class BadgeKind { NONE, RUNNING, PREPARING, SYNCING, PENDING, ERROR }
    data class Presentation(
        val name: String,
        val device: String,
        val version: String,
        val build: String,
        val headless: Boolean,
        val externalStorage: Boolean,
        val ready: Boolean,
        val canPrepare: Boolean,
        val busy: Boolean,
        val running: Boolean,
        val status: String,
        val progress: Int?,
        val badgeLabel: String,
        val badgeKind: BadgeKind,
        val showingWarning: Boolean,
        val hasError: Boolean
    )

    private val models = FirmwareMetadata.models().associate { it.identifier to it.name }
    private var rendered: Presentation? = null
    private var entry: Container? = null
    private val group = ui.column().also { parent.addView(it, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = ui.dp(12) }) }
    private val content = ui.card(group)
    private val card = content.parent as MaterialCardView

    private val title = ui.heading("", ScreenUi.Type.SUBTITLE).apply {
        textSize = 17f
        maxLines = 1
        ellipsize = TextUtils.TruncateAt.END
    }
    private val badge = ui.text("", ScreenUi.Type.CAPTION).apply {
        setPadding(ui.dp(8), ui.dp(2), ui.dp(8), ui.dp(2))
        maxLines = 1
        visibility = View.GONE
    }
    private val metadata = ui.text("", ScreenUi.Type.BODY, true).apply {
        maxLines = 2
        ellipsize = TextUtils.TruncateAt.END
    }
    private val status = ui.text("", ScreenUi.Type.CAPTION, true).apply {
        visibility = View.GONE
    }
    private val progress = LinearProgressIndicator(ui.context).apply {
        visibility = View.GONE
        max = 100
        trackCornerRadius = ui.dp(4)
    }
    private val primary = MaterialButton(ui.context, null, R.attr.ilemuFilledIconButtonStyle).apply {
        cornerRadius = ui.dp(24)
        iconGravity = MaterialButton.ICON_GRAVITY_TEXT_START
        setOnClickListener { entry?.let(actions::primary) }
    }
    private val specs = ui.text("", ScreenUi.Type.CAPTION, true).apply {
        maxLines = 1
        ellipsize = TextUtils.TruncateAt.END
    }
    private val rail = ui.row()
    private val logs = secondaryIcon(R.drawable.ic_logs, "日志") { actions.logs(it) }
    private val settings = secondaryIcon(R.drawable.ic_settings, "设置") { actions.settings(it) }
    private val delete = secondaryIcon(R.drawable.ic_delete, "删除") { actions.delete(it) }

    init {
        content.setPadding(ui.dp(16), ui.dp(14), ui.dp(12), ui.dp(6))
        content.importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
        listOf(title, badge, metadata, status, specs).forEach { it.importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO }

        val titleRow = ui.row().apply {
            addView(title, LinearLayout.LayoutParams(0, -2, 1f))
            addView(badge, LinearLayout.LayoutParams(-2, -2).apply { marginStart = ui.dp(8) })
        }
        val infoColumn = ui.column().apply {
            addView(titleRow, LinearLayout.LayoutParams(-1, -2))
            addView(metadata, LinearLayout.LayoutParams(-1, -2).apply { topMargin = ui.dp(3) })
        }
        val topRow = ui.row().apply {
            addView(infoColumn, LinearLayout.LayoutParams(0, -2, 1f).apply { marginEnd = ui.dp(12) })
            addView(primary, LinearLayout.LayoutParams(ui.dp(48), ui.dp(48)).apply { marginEnd = ui.dp(4) })
        }
        content.addView(topRow, LinearLayout.LayoutParams(-1, -2))
        content.addView(status, LinearLayout.LayoutParams(-1, -2).apply {
            topMargin = ui.dp(8)
            marginEnd = ui.dp(4)
        })
        content.addView(progress, LinearLayout.LayoutParams(-1, -2).apply {
            topMargin = ui.dp(8)
            marginEnd = ui.dp(4)
        })

        rail.addView(specs, LinearLayout.LayoutParams(0, -2, 1f).apply { marginEnd = ui.dp(8) })
        rail.addView(logs, LinearLayout.LayoutParams(ui.dp(48), ui.dp(48)))
        rail.addView(settings, LinearLayout.LayoutParams(ui.dp(48), ui.dp(48)))
        rail.addView(delete, LinearLayout.LayoutParams(ui.dp(48), ui.dp(48)))
        content.addView(rail, LinearLayout.LayoutParams(-1, -2).apply { topMargin = ui.dp(2) })
        (card.layoutParams as LinearLayout.LayoutParams).bottomMargin = 0

        card.isClickable = true
        card.isFocusable = true
        card.setOnClickListener { entry?.let(actions::settings) }
    }

    private fun secondaryIcon(resource: Int, label: String, action: (Container) -> Unit) =
        ui.iconButton(resource, label) { entry?.let(action) }.apply {
            setPaddingRelative(0, 0, 0, 0)
            iconSize = ui.dp(20)
            iconTint = ColorStateList.valueOf(ui.muted)
            iconGravity = MaterialButton.ICON_GRAVITY_TEXT_START
        }

    companion object {
        fun presentation(value: Container, repository: ContainerRepository): Presentation {
            val busy = ContainerTasks.isBusy(value.id)
            val running = value.ready && busy && NativeBridge.ownsRunningSession(value.id)
            val download = if (!value.ready || value.firmware != null) DownloadState.read(repository, value) else null
            val downloadError = !value.ready && !busy && download?.error?.isNotEmpty() == true
            val hasError = value.error.isNotEmpty() || downloadError
            val state = when {
                busy -> if (value.ready) (if (running) "运行中" else "正在同步数据…") else download!!.summary
                value.error.isNotEmpty() -> value.error
                value.dirty -> "数据等待同步"
                value.ready -> download?.warning.orEmpty()
                else -> download!!.summary
            }
            val (badgeLabel, badgeKind) = when {
                running -> "运行中" to BadgeKind.RUNNING
                busy && !value.ready -> "准备中" to BadgeKind.PREPARING
                busy && value.ready -> "同步中" to BadgeKind.SYNCING
                hasError -> "异常" to BadgeKind.ERROR
                value.dirty -> "待同步" to BadgeKind.SYNCING
                !value.ready -> "待准备" to BadgeKind.PENDING
                else -> "" to BadgeKind.NONE
            }
            return Presentation(
                name = value.name,
                device = value.device,
                version = value.version,
                build = value.build,
                headless = value.headless,
                externalStorage = value.storageTree.isNotEmpty(),
                ready = value.ready,
                canPrepare = value.firmware != null,
                busy = busy,
                running = running,
                status = state,
                progress = download?.progressPercent,
                badgeLabel = badgeLabel,
                badgeKind = badgeKind,
                showingWarning = value.ready && !busy && value.error.isEmpty() && !value.dirty && state.isNotEmpty(),
                hasError = hasError
            )
        }
    }

    private var warningSince: Long? = null

    // Called by the library refresh while resumed. Off-screen cards have not been read.
    fun checkWarning(repository: ContainerRepository) {
        val value = entry ?: return
        val presentation = rendered ?: return
        val visible = Rect()
        if (!presentation.showingWarning || !status.hasWindowFocus() ||
            !status.getGlobalVisibleRect(visible) || visible.height() < status.height) {
            warningSince = null
            return
        }
        val now = SystemClock.elapsedRealtime()
        val since = warningSince
        if (since == null) warningSince = now
        else if (now - since >= 6000L) {
            warningSince = null
            runCatching { DownloadState.clearWarning(repository, value, presentation.status) }
        }
    }

    fun resetWarningTimer() { warningSince = null }

    fun update(value: Container, presentation: Presentation) {
        val sameEntry = entry?.id == value.id
        if (!sameEntry || rendered != presentation) resetWarningTimer()
        entry = value
        if (rendered == presentation) return
        rendered = presentation
        val busy = presentation.busy
        val running = presentation.running
        val state = presentation.status

        title.text = value.name
        val modelLabel = models[value.device]?.let { "$it (${value.device})" } ?: value.device
        val osLabel = if (value.version.isNotEmpty() || value.build.isNotEmpty()) {
            "iOS ${value.version.ifEmpty { "—" }}" + value.build.takeIf { it.isNotEmpty() }?.let { " ($it)" }.orEmpty()
        } else ""
        metadata.text = if (osLabel.isNotEmpty()) "$modelLabel\n$osLabel" else modelLabel

        val specParts = buildList {
            if (value.headless) add("无画面")
            if (value.storageTree.isNotEmpty()) add("外部存储")
        }
        specs.text = specParts.joinToString("，")

        updateBadge(presentation.badgeLabel, presentation.badgeKind)

        val detailText = when {
            running && state == "运行中" -> ""
            !value.ready && !busy && state == "等待下载" -> "等待下载固件，点击右侧按钮开始"
            else -> state
        }
        status.text = detailText
        status.visibility = if (detailText.isEmpty()) View.GONE else View.VISIBLE
        status.setTextColor(when {
            presentation.hasError -> MaterialColors.getColor(ui.context, androidx.appcompat.R.attr.colorError, ui.ink)
            presentation.showingWarning -> MaterialColors.getColor(ui.context, MaterialR.attr.colorTertiary, ui.ink)
            else -> ui.muted
        })

        val preparing = busy && !value.ready
        if (!preparing) {
            progress.visibility = View.GONE
        } else {
            val pct = presentation.progress
            if (pct == null) {
                if (!progress.isIndeterminate) {
                    progress.visibility = View.INVISIBLE
                    progress.isIndeterminate = true
                }
                progress.visibility = View.VISIBLE
            } else {
                val wasIndeterminate = progress.isIndeterminate
                val wasHidden = progress.visibility != View.VISIBLE
                progress.visibility = View.VISIBLE
                progress.setProgressCompat(pct, sameEntry && !wasIndeterminate && !wasHidden && pct > progress.progress)
            }
            progress.contentDescription = state
        }

        card.contentDescription = listOf(value.name, metadata.text.toString().replace('\n', '，'), presentation.badgeLabel, detailText)
            .filter { it.isNotEmpty() }
            .joinToString("，")

        val (image, label, bgAttr, fgAttr) = when {
            running -> Quad(R.drawable.ic_stop, "停止", MaterialR.attr.colorErrorContainer, MaterialR.attr.colorOnErrorContainer)
            value.ready -> Quad(R.drawable.ic_play, "启动", androidx.appcompat.R.attr.colorPrimary, MaterialR.attr.colorOnPrimary)
            busy -> Quad(R.drawable.ic_pause, "暂停准备", MaterialR.attr.colorPrimaryContainer, MaterialR.attr.colorOnPrimaryContainer)
            else -> Quad(R.drawable.ic_download, "继续准备", MaterialR.attr.colorPrimaryContainer, MaterialR.attr.colorOnPrimaryContainer)
        }
        primary.iconSize = ui.dp(if (image == R.drawable.ic_play) 26 else 22)
        primary.setIconResource(image)
        primary.backgroundTintList = ColorStateList.valueOf(MaterialColors.getColor(ui.context, bgAttr, ui.ink))
        primary.iconTint = ColorStateList.valueOf(MaterialColors.getColor(ui.context, fgAttr, ui.ink))
        primary.contentDescription = "$label ${value.name}"
        primary.tooltipText = label
        primary.isEnabled = if (value.ready) !busy || running else busy || value.firmware != null
        primary.alpha = if (primary.isEnabled) 1f else 0.35f

        settings.isEnabled = !busy
        settings.alpha = if (settings.isEnabled) 1f else 0.35f
        settings.contentDescription = "设置 ${value.name}"
        logs.contentDescription = "日志 ${value.name}"
        delete.isEnabled = !busy
        delete.alpha = if (delete.isEnabled) 1f else 0.35f
        delete.contentDescription = "删除 ${value.name}"
    }

    private data class Quad(val icon: Int, val label: String, val bgAttr: Int, val fgAttr: Int)

    private fun updateBadge(label: String, kind: BadgeKind) {
        if (kind == BadgeKind.NONE || label.isEmpty()) {
            badge.visibility = View.GONE
            return
        }
        val (bgAttr, fgAttr) = when (kind) {
            BadgeKind.RUNNING -> MaterialR.attr.colorPrimaryContainer to MaterialR.attr.colorOnPrimaryContainer
            BadgeKind.PREPARING -> MaterialR.attr.colorPrimaryContainer to MaterialR.attr.colorOnPrimaryContainer
            BadgeKind.SYNCING -> MaterialR.attr.colorSecondaryContainer to MaterialR.attr.colorOnSecondaryContainer
            BadgeKind.ERROR -> MaterialR.attr.colorErrorContainer to MaterialR.attr.colorOnErrorContainer
            BadgeKind.PENDING -> MaterialR.attr.colorSurfaceContainerHighest to MaterialR.attr.colorOnSurfaceVariant
            BadgeKind.NONE -> return
        }
        badge.text = label
        badge.setTextColor(MaterialColors.getColor(ui.context, fgAttr, ui.ink))
        badge.background = GradientDrawable().apply {
            setColor(MaterialColors.getColor(ui.context, bgAttr, 0))
            cornerRadius = ui.dp(10).toFloat()
        }
        badge.visibility = View.VISIBLE
    }
}
