package com.xxiao.ilemu

import android.content.Context
import android.graphics.Rect
import android.os.Handler
import android.os.Looper
import android.view.View
import android.view.ViewGroup
import android.view.ViewTreeObserver
import android.widget.ScrollView
import android.widget.TextView
import com.xxiao.ilemu.containers.ContainerRepository
import java.io.File
import java.io.RandomAccessFile
import java.util.concurrent.Executors

internal object SessionLogs {
    data class Snapshot(val length: Long, val lastModified: Long, val text: String)

    fun file(context: Context, id: String?): File {
        if (id == null) return File(context.filesDir, "session.log")
        val repository = ContainerRepository(context)
        return File(repository.home(repository.get(id)), "session.log")
    }

    fun tail(file: File, maxBytes: Int = 64 * 1024): String = readSnapshot(file, maxBytes).text

    fun readIfChanged(file: File, maxBytes: Int, previous: Snapshot?): Snapshot? {
        val exists = file.isFile
        val length = if (exists) file.length() else -1L
        val modified = if (exists) file.lastModified() else -1L
        if (previous != null && previous.length >= -1L &&
            previous.length == length && previous.lastModified == modified) {
            return null
        }
        return readSnapshot(file, maxBytes)
    }

    fun readSnapshot(file: File, maxBytes: Int = 64 * 1024): Snapshot {
        if (!file.isFile) {
            return Snapshot(-1L, -1L, "尚无运行日志。启动此容器后，日志会显示在这里。")
        }
        val modified = file.lastModified()
        return runCatching {
            val limit = maxBytes.coerceAtLeast(1024).toLong()
            RandomAccessFile(file, "r").use { input ->
                val fileLen = input.length()
                val start = (fileLen - limit).coerceAtLeast(0)
                input.seek(start)
                val bytes = ByteArray((fileLen - start).toInt())
                input.readFully(bytes)
                var offset = 0
                if (start > 0) {
                    while (offset < bytes.size && (bytes[offset].toInt() and 0xC0) == 0x80) offset++
                }
                val content = String(bytes, offset, bytes.size - offset, Charsets.UTF_8)
                    .ifEmpty { "正在等待日志…" }
                Snapshot(fileLen, modified, content)
            }
        }.getOrElse { Snapshot(-2L, -2L, "日志读取失败：${it.message}") }
    }
}

/**
 * ScrollView that prevents a selectable TextView from snapping back to line 0
 * when receiving focus or resetting its text, while keeping drag-selection scrolling intact.
 */
internal class LogScrollView(context: Context) : ScrollView(context) {
    init {
        isFocusable = true
        isFocusableInTouchMode = true
        descendantFocusability = ViewGroup.FOCUS_BEFORE_DESCENDANTS
    }

    override fun requestChildFocus(child: View?, focused: View?) {
        if (focused !is TextView) super.requestChildFocus(child, focused)
    }

    override fun requestChildRectangleOnScreen(child: View, rectangle: Rect, immediate: Boolean): Boolean {
        val focused = findFocus()
        if (focused is TextView && !focused.hasSelection()) return false
        return super.requestChildRectangleOnScreen(child, rectangle, immediate)
    }
}

/**
 * Manages asynchronous log tailing, periodic auto-refresh, and jump-free scroll tracking.
 * Follows the bottom automatically when near the bottom, and preserves the user's reading
 * position when scrolled up or selecting text.
 */
internal class LogViewerController(
    private val scroll: ViewGroup,
    private val log: TextView,
    private val file: File,
    private val maxBytesProvider: () -> Int,
    private val intervalMs: Long = 1000L
) {
    private val main = Handler(Looper.getMainLooper())
    private val io = Executors.newSingleThreadExecutor()
    private val nearBottomPx = (48f * scroll.resources.displayMetrics.density).toInt()
    private var snapshot: SessionLogs.Snapshot? = null
    private var autoRefreshEnabled = false
    private var active = false
    private var closed = false
    private var inFlight = false
    private var pendingForce = false
    private var pendingScrollToBottom = false
    private var pendingPreDraw: ViewTreeObserver.OnPreDrawListener? = null

    private val tick = object : Runnable {
        override fun run() {
            if (!active || !autoRefreshEnabled || closed) return
            refresh(force = false, scrollToBottom = false)
            main.postDelayed(this, intervalMs)
        }
    }

    fun loadInitial() {
        val initial = SessionLogs.readSnapshot(file, maxBytesProvider())
        snapshot = initial
        clearNonSelectionFocus()
        log.text = initial.text
        scheduleScroll(scrollToBottom = true, savedY = 0)
    }

    fun setAutoRefresh(enabled: Boolean) {
        if (autoRefreshEnabled == enabled) return
        autoRefreshEnabled = enabled
        main.removeCallbacks(tick)
        if (enabled && active && !closed) {
            refresh(force = false, scrollToBottom = false)
            main.postDelayed(tick, intervalMs)
        }
    }

    fun start(refreshNow: Boolean = false) {
        if (closed) return
        active = true
        main.removeCallbacks(tick)
        if (refreshNow) refresh(force = false, scrollToBottom = false)
        if (autoRefreshEnabled) main.postDelayed(tick, intervalMs)
    }

    fun stop() {
        active = false
        main.removeCallbacks(tick)
    }

    fun close() {
        closed = true
        active = false
        main.removeCallbacks(tick)
        cancelPendingScroll()
        io.shutdownNow()
    }

    fun scrollToBottom() {
        if (closed) return
        val max = maxScrollY()
        if (scroll.height > 0) scroll.scrollTo(0, max)
        refresh(force = true, scrollToBottom = true)
    }

    fun refresh(force: Boolean = true, scrollToBottom: Boolean = false) {
        if (closed) return
        if (!force && log.hasSelection()) return
        if (inFlight) {
            if (force) pendingForce = true
            if (scrollToBottom) pendingScrollToBottom = true
            return
        }
        inFlight = true
        val prev = if (force) null else snapshot
        val maxBytes = maxBytesProvider()
        runCatching {
            io.execute {
                val next = if (prev == null) SessionLogs.readSnapshot(file, maxBytes)
                    else SessionLogs.readIfChanged(file, maxBytes, prev)
                main.post { applyResult(next, force, scrollToBottom) }
            }
        }.onFailure {
            inFlight = false
        }
    }

    private fun applyResult(next: SessionLogs.Snapshot?, force: Boolean, scrollToBottom: Boolean) {
        inFlight = false
        if (closed) return
        if (!force && log.hasSelection()) {
            flushPending()
            return
        }
        val wasUninitialized = snapshot == null
        val textChanged = next != null && next.text != snapshot?.text
        if (next != null) snapshot = next
        if (textChanged) {
            val oldMax = maxScrollY()
            val oldY = scroll.scrollY
            val wasAtBottom = wasUninitialized || oldMax <= 0 || (oldMax - oldY) <= nearBottomPx
            val targetBottom = scrollToBottom || wasAtBottom
            clearNonSelectionFocus(forceClearSelection = force)
            log.text = next!!.text
            scheduleScroll(targetBottom, oldY)
        } else if (scrollToBottom) {
            scheduleScroll(scrollToBottom = true, savedY = scroll.scrollY)
        }
        flushPending()
    }

    private fun flushPending() {
        if (!pendingForce && !pendingScrollToBottom) return
        val nextForce = pendingForce
        val nextBottom = pendingScrollToBottom
        pendingForce = false
        pendingScrollToBottom = false
        refresh(force = nextForce, scrollToBottom = nextBottom)
    }

    private fun clearNonSelectionFocus(forceClearSelection: Boolean = false) {
        if (log.hasFocus() && (forceClearSelection || !log.hasSelection())) {
            if (scroll.isFocusableInTouchMode) scroll.requestFocus() else log.clearFocus()
        }
    }

    private fun maxScrollY(): Int {
        val child = scroll.getChildAt(0) ?: return 0
        val lp = child.layoutParams as? ViewGroup.MarginLayoutParams
        val childSize = child.height + (lp?.topMargin ?: 0) + (lp?.bottomMargin ?: 0)
        val viewport = scroll.height - scroll.paddingTop - scroll.paddingBottom
        return (childSize - viewport).coerceAtLeast(0)
    }

    private fun scheduleScroll(scrollToBottom: Boolean, savedY: Int) {
        cancelPendingScroll()
        val listener = object : ViewTreeObserver.OnPreDrawListener {
            override fun onPreDraw(): Boolean {
                if (closed || !scroll.isAttachedToWindow) {
                    removePendingScroll(this)
                    return true
                }
                if (scroll.height <= 0) return true
                removePendingScroll(this)
                val max = maxScrollY()
                val target = if (scrollToBottom) max else savedY.coerceIn(0, max)
                if (scroll.scrollY != target) {
                    scroll.scrollTo(0, target)
                }
                return true
            }
        }
        pendingPreDraw = listener
        scroll.viewTreeObserver.addOnPreDrawListener(listener)
        // Ensure a frame is scheduled even if text didn't trigger a relayout.
        scroll.invalidate()
    }

    private fun cancelPendingScroll() {
        pendingPreDraw?.let { removePendingScroll(it) }
    }

    private fun removePendingScroll(listener: ViewTreeObserver.OnPreDrawListener) {
        if (pendingPreDraw === listener) pendingPreDraw = null
        val vto = scroll.viewTreeObserver
        if (vto.isAlive) vto.removeOnPreDrawListener(listener)
    }
}
