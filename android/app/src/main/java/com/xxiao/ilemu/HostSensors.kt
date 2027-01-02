// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.Manifest
import android.app.Activity
import android.content.pm.PackageManager
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.hardware.display.DisplayManager
import android.location.Location
import android.location.LocationListener
import android.location.LocationManager
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.Process
import android.os.SystemClock
import android.view.Surface
import kotlin.math.abs

/** Collects only available foreground hardware. Firmware owns sensor fusion. */
internal class HostSensors(private val context: Activity, private val rotationChanged: () -> Unit) :
    SensorEventListener, LocationListener {
    private val thread = HandlerThread("ilemu-sensors", Process.THREAD_PRIORITY_BACKGROUND)
    private lateinit var handler: Handler
    private val manager by lazy { context.getSystemService(SensorManager::class.java) }
    private val locations by lazy { context.getSystemService(LocationManager::class.java) }
    private val displays = context.getSystemService(DisplayManager::class.java)
    private val types = intArrayOf(Sensor.TYPE_ACCELEROMETER, Sensor.TYPE_GYROSCOPE, Sensor.TYPE_MAGNETIC_FIELD)
    private val providers = mutableSetOf<String>()
    // All rate changes run on the sensor handler. Keep all three sources
    // registered, including on devices without a hardware FIFO.
    private var quiet = false
    private var lastMovement = 0L
    private val activeSensors = mutableListOf<Sensor>()
    private fun setQuiet(value: Boolean) {
        if (quiet == value || !started) return
        quiet = value
        val service = manager ?: return
        for (sensor in activeSensors) {
            // Android ignores duplicate registrations for an active handle.
            service.unregisterListener(this, sensor)
            val registered = service.registerListener(this, sensor, if (quiet) 80_000 else 20_000, handler) ||
                service.registerListener(this, sensor, 20_000, handler)
            reportAvailability(types.indexOf(sensor.type), registered)
        }
    }

    private val lastTime = LongArray(3)
    private val lastAccuracy = IntArray(3)
    private val lastRotation = IntArray(3)
    private val last = FloatArray(9)
    private val epsilon = floatArrayOf(0.005f, 0.003f, 0.25f) // g, rad/s, µT
    @Volatile private var started = false
    @Volatile private var rotation = Surface.ROTATION_0

    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) = updateRotation()
        override fun onDisplayRemoved(displayId: Int) = updateRotation()
        override fun onDisplayChanged(displayId: Int) = updateRotation()
    }

    @Suppress("DEPRECATION")
    private fun updateRotation() {
        if (!started) return
        val current = context.windowManager.defaultDisplay.rotation
        if (current != rotation) {
            rotation = current
            if (::handler.isInitialized) handler.post {
                lastMovement = SystemClock.elapsedRealtimeNanos()
                setQuiet(false)
            }
            rotationChanged()
        }
    }

    // One instance per boot. Activity lifecycle and display changes run on main.
    fun start() {
        if (thread.state != Thread.State.NEW) return
        started = true
        displays?.registerDisplayListener(displayListener, null)
        updateRotation()
        thread.start()
        handler = Handler(thread.looper)
        handler.post {
            val service = manager
            types.forEachIndexed { kind, type ->
                if (!started) return@post
                val sensor = service?.getDefaultSensor(type)
                val registered = service != null && sensor != null &&
                    service.registerListener(this, sensor, 20_000, handler)
                if (registered) activeSensors.add(sensor)
                reportAvailability(kind, registered)
            }
            if (started) startLocation()
        }
    }

    @Synchronized private fun reportAvailability(kind: Int, value: Boolean) {
        if (started) available(kind, value)
    }

    private fun startLocation() {
        val fine = context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
        val coarse = context.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED
        if (!fine && !coarse) return
        val service = locations ?: return
        // Network works with approximate permission; GPS is used only with
        // precise permission. Do not synthesize a fix when providers are off.
        val candidates = if (fine) listOf(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER)
            else listOf(LocationManager.NETWORK_PROVIDER)
        candidates.forEach { provider ->
            try {
                if (provider in service.allProviders) {
                    service.requestLocationUpdates(provider, 10_000L, 10f, this, handler.looper)
                    if (service.isProviderEnabled(provider)) {
                        providers.add(provider)
                        service.getLastKnownLocation(provider)?.let(::onLocationChanged)
                    }
                }
            } catch (_: SecurityException) {
                providers.remove(provider)
            } catch (_: IllegalArgumentException) {
                providers.remove(provider)
            }
        }
        reportAvailability(3, providers.isNotEmpty())
    }

    fun stop() {
        // Fence JNI writes before the next session resets the shared mailbox.
        // Never wait for a provider Binder call while holding this monitor.
        synchronized(this) {
            if (!started) return
            started = false
            for (kind in 0..3) available(kind, false)
        }
        displays?.unregisterDisplayListener(displayListener)
        handler.post {
            try {
                manager?.unregisterListener(this)
                locations?.removeUpdates(this)
            } catch (_: SecurityException) {
                // Location permission may have been revoked during the session.
            } finally {
                providers.clear()
                thread.quitSafely()
            }
        }
    }

    override fun onSensorChanged(event: SensorEvent) {
        if (!started || event.values.size < 3) return
        val kind = types.indexOf(event.sensor.type)
        if (kind < 0) return
        // Android reports proper acceleration; Apple's gravity convention
        // has the opposite sign. Rotate natural host coordinates into the
        // portrait display basis (also supports naturally landscape tablets).
        val scale = if (kind == 0) -1f / SensorManager.GRAVITY_EARTH else 1f
        val rotation = this.rotation
        val x = event.values[0]
        val y = event.values[1]
        val displayX = when (rotation) {
            Surface.ROTATION_90 -> -y
            Surface.ROTATION_180 -> -x
            Surface.ROTATION_270 -> y
            else -> x
        }
        val displayY = when (rotation) {
            Surface.ROTATION_90 -> x
            Surface.ROTATION_180 -> -y
            Surface.ROTATION_270 -> -x
            else -> y
        }
        val dx = displayX * scale
        val dy = displayY * scale
        val dz = event.values[2] * scale
        val i = kind * 3
        // Hysteresis above sensor noise. Check before publication filtering
        // so the first moving sample immediately restores the 50 Hz stream.
        val moving = when (kind) {
            0 -> maxOf(abs(dx - last[i]), abs(dy - last[i + 1]), abs(dz - last[i + 2])) > 0.025f
            1 -> maxOf(abs(dx), abs(dy), abs(dz)) > 0.04f
            else -> maxOf(abs(dx - last[i]), abs(dy - last[i + 1]), abs(dz - last[i + 2])) > 3f
        }
        if (moving || lastTime[kind] == 0L) {
            lastMovement = event.timestamp
            setQuiet(false)
        } else if (event.timestamp - lastMovement > 2_000_000_000L) {
            setQuiet(true)
        }
        // Compare against the last *published* sample so slow motion accumulates.
        // Native expires a stationary sample after two seconds.
        if (lastTime[kind] != 0L && event.timestamp - lastTime[kind] < 200_000_000L &&
            rotation == lastRotation[kind] && event.accuracy == lastAccuracy[kind] &&
            abs(dx - last[i]) < epsilon[kind] && abs(dy - last[i + 1]) < epsilon[kind] &&
            abs(dz - last[i + 2]) < epsilon[kind]) return
        last[i] = dx
        last[i + 1] = dy
        last[i + 2] = dz
        lastTime[kind] = event.timestamp
        lastAccuracy[kind] = event.accuracy
        lastRotation[kind] = rotation
        synchronized(this) {
            if (started) motion(kind, dx, dy, dz, event.timestamp, event.accuracy)
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit

    @Synchronized override fun onLocationChanged(fix: Location) {
        if (!started || !fix.hasAccuracy() || fix.provider !in providers) return
        val age = SystemClock.elapsedRealtimeNanos() - fix.elapsedRealtimeNanos
        if (age < 0 || age > 30_000_000_000L) return
        available(3, true)
        val fields = (if (fix.hasAltitude()) 1 else 0) or
            (if (fix.hasVerticalAccuracy()) 2 else 0) or
            (if (fix.hasSpeed()) 4 else 0) or (if (fix.hasBearing()) 8 else 0)
        location(fix.latitude, fix.longitude, fix.accuracy.toDouble(), fix.time / 1000.0,
            fix.elapsedRealtimeNanos, fields, fix.altitude, fix.verticalAccuracyMeters.toDouble(),
            fix.speed.toDouble(), fix.bearing.toDouble())
    }

    override fun onProviderEnabled(provider: String) {
        if (!started) return
        providers.add(provider)
        reportAvailability(3, true)
    }

    override fun onProviderDisabled(provider: String) {
        if (!started) return
        providers.remove(provider)
        reportAvailability(3, providers.isNotEmpty())
    }

    @Deprecated("Required by older LocationListener implementations")
    override fun onStatusChanged(provider: String?, status: Int, extras: Bundle?) = Unit

    private external fun available(kind: Int, available: Boolean)
    private external fun motion(kind: Int, x: Float, y: Float, z: Float, timestamp: Long, accuracy: Int)
    private external fun location(latitude: Double, longitude: Double, accuracy: Double,
        unixTime: Double, timestamp: Long, fields: Int, altitude: Double,
        verticalAccuracy: Double, speed: Double, bearing: Double)
}
