package com.xxiao.ilemu

import android.content.Context
import android.os.Build
import android.util.SparseArray
import android.view.InputDevice
import android.view.MotionEvent
import android.view.View
import org.libsdl.app.SDLActivity
import org.libsdl.app.SDLSurface

internal class TimedTouchSurface(context: Context) : SDLSurface(context) {
    private companion object {
        // Matches android_touch_timing::cancelled_pressure.
        const val CANCELLED_PRESSURE = -1f
    }

    private class Pointer(var x: Float, var y: Float)

    private val activePointers = SparseArray<MutableMap<Int, Pointer>>()

    override fun onTouch(view: View, event: MotionEvent): Boolean {
        val action = event.actionMasked
        if (event.source != InputDevice.SOURCE_TOUCHSCREEN ||
            (action != MotionEvent.ACTION_CANCEL && (mWidth <= 0f || mHeight <= 0f)))
            return super.onTouch(view, event)

        if (action == MotionEvent.ACTION_DOWN) requestUnbufferedDispatch(event)

        // Match SDLSurface's remapping of negative Android device IDs.
        val deviceId = event.deviceId
        val device = if (deviceId < 0) deviceId - 1 else deviceId
        val timeNs = if (Build.VERSION.SDK_INT >= 34) event.eventTimeNanos
            else event.eventTime * 1_000_000L
        val timed = NativeBridge.beginAndroidTouchBatch()
        try {
            when (action) {
                MotionEvent.ACTION_MOVE -> {
                    val pointers = activePointers[device] ?: return true
                    // Forward all pointers in each historical sample before the next sample.
                    for (history in 0 until event.historySize) {
                        val historyTimeNs = if (Build.VERSION.SDK_INT >= 34)
                            event.getHistoricalEventTimeNanos(history)
                        else event.getHistoricalEventTime(history) * 1_000_000L
                        movePointers(device, pointers, event, historyTimeNs, timed, history = history)
                    }
                    movePointers(device, pointers, event, timeNs, timed)
                }
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    if (action == MotionEvent.ACTION_DOWN) cancelDevice(device, timeNs, timed)
                    val pointers = activePointers[device] ?: mutableMapOf<Int, Pointer>().also {
                        activePointers.put(device, it)
                    }
                    val index = event.actionIndex
                    val finger = event.getPointerId(index)
                    movePointers(device, pointers, event, timeNs, timed, except = index)
                    if (finger !in pointers) {
                        val x = event.getX(index) / mWidth
                        val y = event.getY(index) / mHeight
                        pointers[finger] = Pointer(x, y)
                        submit(device, finger, MotionEvent.ACTION_DOWN, timeNs, timed,
                            x, y, event.getPressure(index))
                    }
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                    val pointers = activePointers[device] ?: return true
                    val index = event.actionIndex
                    val finger = event.getPointerId(index)
                    movePointers(device, pointers, event, timeNs, timed, except = index)
                    val cancelled = Build.VERSION.SDK_INT >= 33 &&
                        (event.flags and MotionEvent.FLAG_CANCELED) != 0
                    val pointer = pointers.remove(finger)
                    if (pointer != null) {
                        if (cancelled) cancelPointer(device, finger, timeNs, timed)
                        else {
                            val x = event.getX(index) / mWidth
                            val y = event.getY(index) / mHeight
                            val pressure = event.getPressure(index)
                            // Android can deliver the last displacement with UP. Let the
                            // guest recognizer see it while the contact is still active.
                            if (x != pointer.x || y != pointer.y)
                                submit(device, finger, MotionEvent.ACTION_MOVE, timeNs, timed, x, y, pressure)
                            submit(device, finger, MotionEvent.ACTION_UP, timeNs, timed, x, y, pressure)
                        }
                    }
                    if (action == MotionEvent.ACTION_UP) cancelDevice(device, timeNs, timed)
                    else if (pointers.isEmpty()) activePointers.remove(device)
                }
                MotionEvent.ACTION_CANCEL -> {
                    // ViewGroup uses device 0 and equal down/event times for a fabricated cancellation.
                    val synthetic = deviceId == 0 && event.downTime == event.eventTime
                    if (synthetic || (deviceId <= 0 && activePointers[device] == null)) {
                        for (index in activePointers.size() - 1 downTo 0)
                            cancelDevice(activePointers.keyAt(index), timeNs, timed)
                    } else cancelDevice(device, timeNs, timed)
                }
            }
        } finally {
            if (timed) NativeBridge.endAndroidTouchBatch()
        }
        return true
    }

    private fun movePointers(device: Int, pointers: Map<Int, Pointer>, event: MotionEvent,
        timeNs: Long, timed: Boolean, history: Int = -1, except: Int = -1) {
        for (index in 0 until event.pointerCount) {
            if (index == except) continue
            val finger = event.getPointerId(index)
            val pointer = pointers[finger] ?: continue
            val x = if (history < 0) event.getX(index) else event.getHistoricalX(index, history)
            val y = if (history < 0) event.getY(index) else event.getHistoricalY(index, history)
            val pressure = if (history < 0) event.getPressure(index)
                else event.getHistoricalPressure(index, history)
            pointer.x = x / mWidth
            pointer.y = y / mHeight
            submit(device, finger, MotionEvent.ACTION_MOVE, timeNs, timed, pointer.x, pointer.y, pressure)
        }
    }

    private fun cancelDevice(device: Int, timeNs: Long, timed: Boolean) {
        val pointers = activePointers[device] ?: return
        activePointers.remove(device)
        for (finger in pointers.keys) cancelPointer(device, finger, timeNs, timed)
    }

    private fun cancelPointer(device: Int, finger: Int, timeNs: Long, timed: Boolean) {
        if (timed)
            NativeBridge.annotateAndroidTouchSample(device, finger, MotionEvent.ACTION_UP, timeNs, 0f, 0f)
        SDLActivity.onNativeTouch(device, finger, MotionEvent.ACTION_UP, 0f, 0f, CANCELLED_PRESSURE)
    }

    private fun submit(device: Int, finger: Int, action: Int, timeNs: Long, timed: Boolean,
        x: Float, y: Float, pressure: Float) {
        if (timed)
            NativeBridge.annotateAndroidTouchSample(device, finger, action, timeNs, x, y)
        SDLActivity.onNativeTouch(device, finger, action, x, y, pressure.coerceIn(0f, 1f))
    }
}
