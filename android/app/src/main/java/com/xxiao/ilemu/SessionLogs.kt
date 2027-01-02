// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.content.Context
import android.graphics.Rect
import android.os.Handler
import android.os.Looper
import android.system.Os
import android.system.StructStat
import android.system.StructTimespec
import android.view.View
import android.view.ViewGroup
import android.view.ViewTreeObserver
import android.widget.ScrollView
import android.widget.TextView
import com.xxiao.ilemu.containers.Container
import com.xxiao.ilemu.containers.ContainerRepository
import java.io.File
import java.io.RandomAccessFile
import java.util.concurrent.Executors

internal object SessionLogs {
    data class Stamp(val device: Long, val inode: Long, val length: Long, val modified: StructTimespec, val limit: Int)
    data class Snapshot(val stamp: Stamp?, val bytes: ByteArray, val completeUtf8: Boolean)
    data class Update(
        val snapshot: Snapshot,
        val text: String,
        val append: Boolean = false,
        val discardedChars: Int = 0,
    )

    fun file(context: Context, id: String?): File {
        if (id == null) return File(context.filesDir, "session.log")
        val repository = ContainerRepository(context)
        return File(repository.home(repository.get(id)), "session.log")
    }

    fun file(context: Context, entry: Container): File =
        File(ContainerRepository(context).home(entry), "session.log")

    private fun StructStat.stamp(limit: Int) = Stamp(st_dev, st_ino, st_size, st_mtim, limit)

    // Retain at most one configured tail. Compare the actual overlapping bytes
    // on the worker so a truncate/rewrite with an identical suffix cannot splice sessions.
    fun readIfChanged(context: Context, file: File, maxBytes: Int, previous: Snapshot?, force: Boolean = false): Update? {
        val limit = maxBytes.coerceAtLeast(1024)
        val stamp = runCatching { Os.stat(file.path).stamp(limit) }.getOrNull()
        if (!force && previous != null && stamp == previous.stamp) return null
        if (stamp == null) {
            return Update(Snapshot(null, byteArrayOf(), false), context.getString(R.string.logs_empty))
        }
        return runCatching {
            RandomAccessFile(file, "r").use { input ->
                // Recheck the open descriptor in case the log rotated after stat().
                val current = Os.fstat(input.fd).stamp(limit)
                val start = (current.length - limit).coerceAtLeast(0)
                input.seek(start)
                val raw = ByteArray((current.length - start).toInt())
                input.readFully(raw)
                var skip = 0
                if (start > 0) {
                    while (skip < raw.size && (raw[skip].toInt() and 0xC0) == 0x80) skip++
                }
                val bytes = if (skip == 0) raw else raw.copyOfRange(skip, raw.size)
                val old = previous?.stamp
                val growth = old != null && old.device == current.device && old.inode == current.inode &&
                    old.limit == limit && old.length > 0 && current.length > old.length
                val overlap = if (growth) requireNotNull(old).length - start - skip else 0L
                val retained = if (previous != null && overlap > 0 && overlap <= previous.bytes.size &&
                    previous.bytes.matchesTail(bytes, overlap.toInt())) overlap.toInt() else 0
                val append = retained > 0 && retained == previous?.bytes?.size && previous.completeUtf8
                val offset = if (append) retained else 0
                val text = String(bytes, offset, bytes.size - offset, Charsets.UTF_8)
                val discarded = if (!append && retained > 0 && previous != null) {
                    String(previous.bytes, 0, previous.bytes.size - retained, Charsets.UTF_8).length
                } else 0
                val next = Snapshot(current, bytes, !text.endsWith('\uFFFD'))
                Update(next, text.ifEmpty { context.getString(R.string.logs_waiting) }, append, discarded)
            }
        }.getOrElse {
            // Retry a transient read error on the next tick.
            Update(Snapshot(stamp.copy(length = -1), byteArrayOf(), false), context.getString(R.string.logs_read_failed, it.message))
        }
    }

    private fun ByteArray.matchesTail(next: ByteArray, count: Int): Boolean {
        val start = size - count
        for (i in 0 until count) if (this[start + i] != next[i]) return false
        return true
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
    file: () -> File,
    private val maxBytesProvider: () -> Int,
    private val onInitialLoad: () -> Unit = {},
    private val intervalMs: Long = 1000L
) {
    private val context = scroll.context.applicationContext
    private val file by lazy(file)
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
        if (snapshot == null || refreshNow) refresh(force = false, scrollToBottom = false)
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
        val prev = snapshot
        val maxBytes = maxBytesProvider()
        runCatching {
            io.execute {
                val next = try {
                    SessionLogs.readIfChanged(context, file, maxBytes, prev, force)
                } catch (error: Exception) {
                    // The session may have disappeared before its log path was resolved.
                    SessionLogs.Update(SessionLogs.Snapshot(null, byteArrayOf(), false), context.getString(R.string.logs_read_failed, error.message))
                }
                main.post { applyResult(next, force, scrollToBottom) }
            }
        }.onFailure {
            inFlight = false
        }
    }

    private fun applyResult(next: SessionLogs.Update?, force: Boolean, scrollToBottom: Boolean) {
        inFlight = false
        if (closed) return
        if (!active || (!force && log.hasSelection())) {
            flushPending()
            return
        }
        val wasUninitialized = snapshot == null
        if (next != null) {
            snapshot = next.snapshot
            val oldMax = maxScrollY()
            val oldY = scroll.scrollY
            val wasAtBottom = wasUninitialized || oldMax <= 0 || (oldMax - oldY) <= nearBottomPx
            val targetBottom = scrollToBottom || wasAtBottom
            val anchor = if (!targetBottom && next.discardedChars > 0) {
                readingAnchor(oldY, next.discardedChars)
            } else null
            clearNonSelectionFocus(forceClearSelection = force)
            if (next.append) log.append(next.text)
            else log.setText(next.text, TextView.BufferType.EDITABLE)
            scheduleScroll(targetBottom, oldY, anchor)
            if (wasUninitialized) onInitialLoad()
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

    private data class Anchor(val offset: Int, val lineDelta: Int)

    // TextView offsets count UTF-16 units. Use the layout on both sides of
    // replacement to account for wrapping and the partially visible first line.
    private fun readingAnchor(y: Int, discarded: Int): Anchor? {
        val layout = log.layout ?: return null
        val line = layout.getLineForVertical((y - log.totalPaddingTop).coerceAtLeast(0))
        val offset = layout.getLineStart(line) - discarded
        if (offset < 0) return Anchor(0, -log.totalPaddingTop)
        return Anchor(offset, y - log.totalPaddingTop - layout.getLineTop(line))
    }

    private fun scheduleScroll(scrollToBottom: Boolean, savedY: Int, anchor: Anchor? = null) {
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
                val layout = log.layout
                val target = when {
                    scrollToBottom -> max
                    anchor != null && layout != null -> {
                        val line = layout.getLineForOffset(anchor.offset.coerceAtMost(log.length()))
                        log.totalPaddingTop + layout.getLineTop(line) + anchor.lineDelta
                    }
                    else -> savedY
                }.coerceIn(0, max)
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
