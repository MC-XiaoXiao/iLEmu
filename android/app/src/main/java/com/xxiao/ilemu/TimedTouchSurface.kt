package com.xxiao.ilemu

import android.content.Context
import android.hardware.Sensor
import android.os.Build
import android.view.InputDevice
import android.view.MotionEvent
import android.view.View
import org.libsdl.app.SDLActivity
import org.libsdl.app.SDLSurface

internal class TimedTouchSurface(context: Context) : SDLSurface(context) {
    private companion object {
        const val CANCELLED_PRESSURE = -1f
        const val STRIDE = 6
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
        when (action) {
            MotionEvent.ACTION_MOVE -> {
                for (h in 0 until event.historySize) {
                    val ns = if (Build.VERSION.SDK_INT >= 34) event.getHistoricalEventTimeNanos(h)
                        else event.getHistoricalEventTime(h) * 1_000_000L
                    movePointers(device, event, ns, history = h)
                }
                movePointers(device, event, timeNs)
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
        flush()
        return true
    }

    private fun movePointers(device: Int, event: MotionEvent, timeNs: Long,
        history: Int = -1, except: Int = -1) {
        for (index in 0 until event.pointerCount) {
            if (index == except) continue
            val slot = find(device, event.getPointerId(index))
            if (slot < 0) continue
            val x = if (history < 0) event.getX(index) else event.getHistoricalX(index, history)
            val y = if (history < 0) event.getY(index) else event.getHistoricalY(index, history)
            val pressure = if (history < 0) event.getPressure(index)
                else event.getHistoricalPressure(index, history)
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
