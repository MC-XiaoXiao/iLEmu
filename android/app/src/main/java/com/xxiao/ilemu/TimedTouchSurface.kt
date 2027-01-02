// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.content.Context
import android.hardware.Sensor
import android.os.Build
import android.os.SystemClock
import android.view.InputDevice
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.View
import org.libsdl.app.SDLActivity
import org.libsdl.app.SDLSurface
import kotlin.math.sqrt

internal class TimedTouchSurface(context: Context, device: String?) : SDLSurface(context) {
    override fun surfaceCreated(holder: SurfaceHolder) {
        super.surfaceCreated(holder)
        NativeBridge.setSurfaceAvailable(true)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        // Stop presentation before SDL releases its ANativeWindow.
        NativeBridge.setSurfaceAvailable(false)
        super.surfaceDestroyed(holder)
    }

    private companion object {
        const val CANCELLED_PRESSURE = -1f
        const val STRIDE = 6
        // iPhone 5 scans at 60 Hz (WWDC 2015, Advanced Touch Input on iOS).
        const val SCAN_NS = 1_000_000_000L / 60
        const val MILLIS_NS = 1_000_000L
        const val PANEL_WIDTH = 640f
        const val PANEL_HEIGHT = 1136f
    }

    // HostSensors owns the accelerometer. SDL's default listener also polls
    // rotation on main at SENSOR_DELAY_GAME, even with no SDL joystick open.
    override fun enableSensor(sensortype: Int, enabled: Boolean) {
        if (sensortype != Sensor.TYPE_ACCELEROMETER) super.enableSensor(sensortype, enabled)
    }

    // UI-thread scratch space. Keep contacts in down order across devices.
    private val devices = IntArray(128)
    private val fingers = IntArray(devices.size)
    private val xs = FloatArray(devices.size)
    private val ys = FloatArray(devices.size)
    private var active = 0
    private val times = LongArray(1024)
    private val samples = IntArray(times.size * STRIDE)
    private var count = 0

    // After the initial pan samples, keep the newest point of a straight
    // single-finger run across consecutive MotionEvents. Unbuffered
    // dispatch often delivers just one point per batch. If motion stops,
    // publish the endpoint on the next scan even without an Up.
    private val sampleFinger = device == "iPhone5,1" || device == "iPhone5,2"
    private var nextScanNs = 0L
    private var initialMoves = 0
    private var sentX = 0f
    private var sentY = 0f
    private var sentNs = 0L
    private var heldNs = 0L
    private var heldPressure = 0f
    private var pathError = 0f
    private var scanPending = false
    private val scan = Runnable {
        scanPending = false
        if (heldNs != 0L) {
            // New samples may have advanced the scan clock while posted.
            if (SystemClock.uptimeMillis() * MILLIS_NS >= nextScanNs) drainMove()
            else scheduleScan()
            flush()
        }
    }

    private fun scheduleScan() {
        if (scanPending) return
        val due = (nextScanNs + MILLIS_NS - 1) / MILLIS_NS
        scanPending = postDelayed(scan, (due - SystemClock.uptimeMillis()).coerceAtLeast(0))
        if (!scanPending) drainMove()
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(scan)
        scanPending = false
        heldNs = 0L
        super.onDetachedFromWindow()
    }

    private fun drainMove() {
        if (heldNs == 0L) return
        sendMove(heldNs, heldPressure)
        nextScanNs = sentNs + SCAN_NS
    }

    private fun sendMove(timeNs: Long, pressure: Float) {
        heldNs = 0L
        pathError = 0f
        sentX = xs[0]
        sentY = ys[0]
        sentNs = timeNs
        submit(0, MotionEvent.ACTION_MOVE, timeNs, pressure)
    }

    // A fast straight path can still contain a sudden stop or acceleration.
    // Keep the intermediate sample if linear interpolation at its original
    // timestamp misses it by more than one pixel on the guest panel.
    private fun extendMove(x: Float, y: Float, timeNs: Long): Boolean {
        if (timeNs < heldNs || timeNs - sentNs >= 2 * SCAN_NS) return false
        val dx = (xs[0] - sentX) * PANEL_WIDTH
        val dy = (ys[0] - sentY) * PANEL_HEIGHT
        val stepX = (x - xs[0]) * PANEL_WIDTH
        val stepY = (y - ys[0]) * PANEL_HEIGHT
        val dot = dx * stepX + dy * stepY
        val cross = dx * stepY - dy * stepX
        if (dot <= 0f || cross * cross > dot * dot / 16f) return false
        val fraction = (heldNs - sentNs).toFloat() / (timeNs - sentNs)
        val errorX = dx - (dx + stepX) * fraction
        val errorY = dy - (dy + stepY) * fraction
        // Both segments start at sentNs, so their largest separation up
        // to heldNs is at heldNs itself. Bound the total deviation of all
        // earlier samples, even when several fit in one scan interval.
        pathError += sqrt(errorX * errorX + errorY * errorY)
        return pathError <= 1f
    }

    private fun singleMove(x: Float, y: Float, timeNs: Long, pressure: Float) {
        if (x == xs[0] && y == ys[0] && timeNs == maxOf(sentNs, heldNs)) return
        if (heldNs != 0L && !extendMove(x, y, timeNs)) drainMove()
        xs[0] = x
        ys[0] = y
        // Advance the scan clock, not a minimum gap between reports. Otherwise
        // e.g. a 90 Hz host would be rounded down to 45 Hz. SDL timestamps and
        // pre-API 34 event times have millisecond resolution.
        if (initialMoves < 2 || timeNs <= sentNs || timeNs >= nextScanNs + SCAN_NS) {
            if (initialMoves < 2) initialMoves++
            nextScanNs = timeNs + SCAN_NS
        } else if (timeNs + MILLIS_NS >= nextScanNs) {
            nextScanNs += SCAN_NS
        } else {
            heldNs = timeNs
            heldPressure = pressure
            return
        }
        sendMove(timeNs, pressure)
    }

    private fun find(device: Int, finger: Int): Int {
        for (i in 0 until active)
            if (devices[i] == device && fingers[i] == finger) return i
        return -1
    }

    private fun remove(index: Int) {
        active--
        for (i in index until active) {
            devices[i] = devices[i + 1]
            fingers[i] = fingers[i + 1]
            xs[i] = xs[i + 1]
            ys[i] = ys[i + 1]
        }
    }

    override fun onTouch(view: View, event: MotionEvent): Boolean {
        val action = event.actionMasked
        if (event.source != InputDevice.SOURCE_TOUCHSCREEN ||
            (action != MotionEvent.ACTION_CANCEL && (mWidth <= 0f || mHeight <= 0f)))
            return super.onTouch(view, event)

        if (action == MotionEvent.ACTION_DOWN) requestUnbufferedDispatch(event)
        val deviceId = event.deviceId
        val device = if (deviceId < 0) deviceId - 1 else deviceId
        val timeNs = if (Build.VERSION.SDK_INT >= 34) event.eventTimeNanos
            else event.eventTime * 1_000_000L
        count = 0
        val sample = sampleFinger && action == MotionEvent.ACTION_MOVE &&
            active == 1 && event.pointerCount == 1 && devices[0] == device &&
            fingers[0] == event.getPointerId(0) &&
            (event.getToolType(0) == MotionEvent.TOOL_TYPE_FINGER ||
                event.getToolType(0) == MotionEvent.TOOL_TYPE_UNKNOWN)
        if (!sample) {
            if (action == MotionEvent.ACTION_CANCEL) heldNs = 0L else drainMove()
            initialMoves = 0
        }
        when (action) {
            MotionEvent.ACTION_MOVE -> {
                for (h in 0 until event.historySize) {
                    val ns = if (Build.VERSION.SDK_INT >= 34) event.getHistoricalEventTimeNanos(h)
                        else event.getHistoricalEventTime(h) * 1_000_000L
                    movePointers(device, event, ns, history = h, sample = sample)
                }
                movePointers(device, event, timeNs, sample = sample)
                if (heldNs != 0L) scheduleScan()
            }
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (action == MotionEvent.ACTION_DOWN) cancel(device, timeNs)
                val index = event.actionIndex
                val finger = event.getPointerId(index)
                movePointers(device, event, timeNs, except = index)
                if (find(device, finger) < 0 && active < devices.size) {
                    devices[active] = device
                    fingers[active] = finger
                    xs[active] = event.getX(index) / mWidth
                    ys[active] = event.getY(index) / mHeight
                    submit(active, MotionEvent.ACTION_DOWN, timeNs, event.getPressure(index))
                    active++
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val index = event.actionIndex
                movePointers(device, event, timeNs, except = index)
                val slot = find(device, event.getPointerId(index))
                if (slot >= 0) {
                    if (Build.VERSION.SDK_INT >= 33 && (event.flags and MotionEvent.FLAG_CANCELED) != 0) {
                        cancelPointer(slot, timeNs)
                    } else {
                        val x = event.getX(index) / mWidth
                        val y = event.getY(index) / mHeight
                        val pressure = event.getPressure(index)
                        // Deliver final displacement while the contact is still down.
                        if (x != xs[slot] || y != ys[slot]) {
                            xs[slot] = x
                            ys[slot] = y
                            submit(slot, MotionEvent.ACTION_MOVE, timeNs, pressure)
                        }
                        submit(slot, MotionEvent.ACTION_UP, timeNs, pressure)
                    }
                    remove(slot)
                }
                if (action == MotionEvent.ACTION_UP) cancel(device, timeNs)
            }
            MotionEvent.ACTION_CANCEL -> {
                val synthetic = deviceId == 0 && event.downTime == event.eventTime
                if (synthetic || (!cancel(device, timeNs) && deviceId <= 0)) {
                    // Preserve SparseArray's descending device order for a global cancel.
                    while (active > 0) {
                        var lastDevice = devices[0]
                        for (i in 1 until active) lastDevice = maxOf(lastDevice, devices[i])
                        cancel(lastDevice, timeNs)
                    }
                }
            }
        }
        if (heldNs == 0L && scanPending) {
            removeCallbacks(scan)
            scanPending = false
        }
        flush()
        return true
    }

    private fun movePointers(device: Int, event: MotionEvent, timeNs: Long,
        history: Int = -1, except: Int = -1, sample: Boolean = false) {
        for (index in 0 until event.pointerCount) {
            if (index == except) continue
            val slot = find(device, event.getPointerId(index))
            if (slot < 0) continue
            val x = if (history < 0) event.getX(index) else event.getHistoricalX(index, history)
            val y = if (history < 0) event.getY(index) else event.getHistoricalY(index, history)
            val pressure = if (history < 0) event.getPressure(index)
                else event.getHistoricalPressure(index, history)
            if (sample) {
                singleMove(x / mWidth, y / mHeight, timeNs, pressure)
                continue
            }
            xs[slot] = x / mWidth
            ys[slot] = y / mHeight
            submit(slot, MotionEvent.ACTION_MOVE, timeNs, pressure)
        }
    }

    private fun cancel(device: Int, timeNs: Long): Boolean {
        val before = active
        var i = 0
        while (i < active) {
            if (devices[i] == device) {
                cancelPointer(i, timeNs)
                remove(i)
            } else i++
        }
        return active != before
    }

    private fun cancelPointer(slot: Int, timeNs: Long) {
        xs[slot] = 0f
        ys[slot] = 0f
        submit(slot, MotionEvent.ACTION_UP, timeNs, CANCELLED_PRESSURE, cancelled = true)
    }

    private fun submit(slot: Int, action: Int, timeNs: Long, pressure: Float, cancelled: Boolean = false) {
        // Bound scratch memory even for arbitrarily long synthetic histories.
        if (count == times.size) flush()
        val offset = count * STRIDE
        samples[offset] = devices[slot]
        samples[offset + 1] = fingers[slot]
        samples[offset + 2] = action
        samples[offset + 3] = xs[slot].toRawBits()
        samples[offset + 4] = ys[slot].toRawBits()
        samples[offset + 5] = (if (cancelled) CANCELLED_PRESSURE else pressure.coerceIn(0f, 1f)).toRawBits()
        times[count++] = timeNs
    }

    private fun flush() {
        if (count > 0) NativeBridge.submitAndroidTouchBatch(SDLActivity::class.java, samples, times, count)
        count = 0
    }
}
