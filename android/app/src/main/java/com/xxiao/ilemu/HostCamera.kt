package com.xxiao.ilemu

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.graphics.ImageFormat
import android.hardware.camera2.*
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.Image
import android.media.ImageReader
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Size
import java.nio.ByteBuffer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.TimeUnit
import kotlin.math.abs

/** Camera2 objects and all stream transitions belong to one callback thread. */
internal class HostCamera(context: Context) {
    private val app = context.applicationContext
    private val manager = app.getSystemService(CameraManager::class.java)

    // start/stop are serialized by the Activity lifecycle on Main. Only the next
    // camera thread waits for the prior session to relinquish its devices.
    private companion object {
        const val TAG = "HostCamera"
        const val CLOSE_TIMEOUT_MS = 3000L
        // Bound both the ImageReader queue and the native exposure pool.
        const val MAX_STREAM_PIXELS = 1920 * 1080
        var lastClose = CountDownLatch(0)
    }
    private val closed = CountDownLatch(1)
    // One token per accepted open, including devices still opening or closing.
    // All normal transitions happen on the camera looper.
    private val outstanding = mutableSetOf<CameraDevice.StateCallback>()
    private var stopping = false
    private val closeTimeout = Runnable {
        Log.w(TAG, "Camera2 close timed out with ${outstanding.size} pending devices")
        finishClose()
    }
    private val thread = HandlerThread("HostCamera")
    private lateinit var handler: Handler
    private val cameras = mutableMapOf<Int, Stream>()
    private data class Config(val size: Size, val fps: Int)
    private val requests = linkedMapOf<Stream, Config>()
    private var active: Stream? = null
    @Volatile private var running = false

    private external fun attach(microphoneAllowed: Boolean)
    private external fun detach()
    private external fun available(facing: Int, orientation: Int, width: Int, height: Int,
                                   autofocus: Boolean, flash: Boolean)
    private external fun streamClosed(facing: Int, failed: Boolean)
    private external fun frame(facing: Int, width: Int, height: Int, orientation: Int, timestamp: Long,
                               y: ByteBuffer, yStride: Int, u: ByteBuffer, v: ByteBuffer,
                               uvStride: Int, pixelStride: Int)

    fun start() {
        val service = manager ?: return
        if (running || thread.state != Thread.State.NEW) return
        if (app.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) return
        val previousClose = lastClose
        lastClose = closed
        thread.start()
        handler = Handler(thread.looper)
        running = true
        // Queue discovery before attaching, which may replay existing demand.
        val attached = CountDownLatch(1)
        handler.post {
            // Allow the previous handler its full onClosed timeout after close()
            // returns. This outer bound also recovers from a stuck camera looper.
            if (!previousClose.await(2 * CLOSE_TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                Log.w(TAG, "Previous camera looper did not complete teardown")
            }
            attached.await()
            if (!running) return@post
            try {
                for (id in service.cameraIdList) {
                    if (!running) break
                    try {
                        val info = service.getCameraCharacteristics(id)
                        val facing = when (info[CameraCharacteristics.LENS_FACING]) {
                            CameraCharacteristics.LENS_FACING_BACK -> 0
                            CameraCharacteristics.LENS_FACING_FRONT -> 1
                            else -> continue
                        }
                        if (facing in cameras) continue
                        val sizes = info[CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP]
                            ?.getOutputSizes(ImageFormat.YUV_420_888) ?: continue
                        val largest = sizes.maxByOrNull { it.width.toLong() * it.height } ?: continue
                        val usable = sizes.filter {
                            it.width % 2 == 0 && it.height % 2 == 0 &&
                                it.width.toLong() * it.height in 1L..MAX_STREAM_PIXELS.toLong()
                        }
                        if (usable.isEmpty()) continue
                        val stream = Stream(facing, id, info, usable)
                        cameras[facing] = stream
                        stream.report(largest)
                    } catch (e: Exception) {
                        Log.w(TAG, "Skipping camera $id", e)
                    }
                }
            } catch (e: Exception) {
                Log.w(TAG, "Discovery failed", e)
            }
        }
        try {
            attach(app.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED)
        } finally {
            attached.countDown()
        }
    }

    fun prepareStream(facing: Int, reqWidth: Int, reqHeight: Int, reqFps: Int) {
        if (running) handler.post {
            if (!running || requests.isNotEmpty() || outstanding.isNotEmpty()) return@post
            val stream = cameras[facing] ?: return@post
            // Leave an idle front camera alone until the next explicit start.
            if (active != null && active !== stream) return@post
            active = stream
            stream.prepare(stream.configFor(reqWidth, reqHeight, reqFps))
        }
    }

    fun openStream(facing: Int, reqWidth: Int, reqHeight: Int, reqFps: Int) {
        if (running) handler.post {
            if (!running) return@post
            val stream = cameras[facing] ?: return@post
            requests.remove(stream)
            requests[stream] = stream.configFor(reqWidth, reqHeight, reqFps)
            updateStream()
        }
    }

    fun closeStream(facing: Int) {
        if (running) handler.post {
            if (!running) return@post
            val stream = cameras[facing] ?: return@post
            if (requests.remove(stream) != null) updateStream()
        }
    }

    // iOS may acquire the new lens before releasing the old lease. Most
    // Camera2 devices cannot open both at once. Only debounce an idle close.
    private fun updateStream() {
        val next = requests.entries.lastOrNull()
        if (next == null) {
            active?.deferClose()
            return
        }
        if (active !== next.key) {
            active?.close()
            active = next.key
        }
        next.key.start(next.value)
    }

    fun requestStill(facing: Int, width: Int, height: Int) {
        if (running && width > 0 && height > 0) handler.post {
            if (running) active?.takeIf { it.facing == facing && it in requests }?.captureStill()
        }
    }

    fun stop() {
        if (!running) return
        running = false
        detach()
        // FIFO preserves the previousClose barrier even if stopped during startup.
        handler.post {
            try {
                cameras.values.forEach { it.close() }
                cameras.clear()
                requests.clear()
                active = null
            } finally {
                stopping = true
                if (outstanding.isEmpty()) finishClose()
                else handler.postDelayed(closeTimeout, CLOSE_TIMEOUT_MS)
            }
        }
    }

    private fun finishClose() {
        handler.removeCallbacks(closeTimeout)
        thread.quitSafely()
        closed.countDown()
    }

    private inner class Stream(
        val facing: Int, val id: String, val info: CameraCharacteristics, val sizes: List<Size>
    ) {
        private val orientation = info[CameraCharacteristics.SENSOR_ORIENTATION] ?: 0
        private val modes = info[CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES] ?: intArrayOf()
        private var device: CameraDevice? = null
        private var session: CameraCaptureSession? = null
        private var pendingPreview: CaptureRequest.Builder? = null
        private var reader: ImageReader? = null
        private var startupFrames = 0
        private val executor = Executor { task ->
            if (!handler.post(task)) task.run()
        }
        private var awaitingExposure = true
        private val closeRunnable = Runnable { close() }
        private var config: Config? = null
        private var waitingForClose = false
        private var retries = 0
        private val openRunnable = Runnable {
            waitingForClose = false
            if (running && active === this && reader == null) requests[this]?.let { open(it) }
        }
        private val autofocus = listOf(CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE,
            CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO, CaptureRequest.CONTROL_AF_MODE_AUTO)
            .firstOrNull { it in modes }

        fun report(largest: Size) {
            available(facing, orientation, largest.width, largest.height,
                autofocus != null,
                info[CameraCharacteristics.FLASH_INFO_AVAILABLE] == true)
        }

        fun configFor(width: Int, height: Int, fps: Int): Config {
            val w = width.coerceAtLeast(1).toDouble()
            val h = height.coerceAtLeast(1).toDouble()
            val rate = fps.coerceIn(1, 30)
            val map = info[CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP]
            val realtime = sizes.filter {
                val duration = try {
                    map?.getOutputMinFrameDuration(ImageFormat.YUV_420_888, it) ?: 0L
                } catch (_: IllegalArgumentException) {
                    // Some legacy devices advertise YUV sizes without timings.
                    0L
                }
                duration <= 1_000_000_000L / rate + 1_000_000L
            }
            // Penalize cropping, but don't pick a thumbnail just because its
            // aspect ratio is a slightly better match than a preview size.
            val size = realtime.ifEmpty { sizes }.minBy {
                val x = it.width / w
                val y = it.height / h
                abs(x - 1) + abs(y - 1) + abs(x - y)
            }
            return Config(size, rate)
        }

        // Overlap Camera2 setup with ISP calibration. No capture request
        // is submitted until the guest starts streaming. A probe that never
        // starts is bounded by the same idle timeout as a stopped stream.
        fun prepare(defaults: Config) {
            if (reader != null) return
            val request = config ?: defaults
            config = request
            open(request)
            deferClose()
        }

        fun start(request: Config) {
            handler.removeCallbacks(closeRunnable)
            if (config == request && reader != null) {
                startPreview()
                return
            }
            // A switch between photo and movie sizes only changes the
            // output surface. Keep the same sensor and its 3A state open.
            if (device != null) {
                closeSession()
                config = request
                retries = 0
                open(request)
                return
            }
            close()
            config = request
            retries = 0
            if (outstanding.isEmpty()) openRunnable.run()
            else {
                waitingForClose = true
                // Some HALs fail to send onClosed after a disconnect.
                handler.postDelayed(openRunnable, 500)
            }
        }

        fun previousClosed() {
            if (!waitingForClose) return
            handler.removeCallbacks(openRunnable)
            openRunnable.run()
        }

        fun deferClose() {
            handler.removeCallbacks(openRunnable)
            waitingForClose = false
            handler.removeCallbacks(closeRunnable)
            handler.postDelayed(closeRunnable, 1500)
        }

        private fun fail(retryable: Boolean = true) {
            val retry = retryable && running && active === this && this in requests && retries < 2
            close(failed = !retry)
            if (retry) {
                retries++
                handler.postDelayed(openRunnable, retries * 200L)
            }
        }

        fun close(failed: Boolean = false) {
            handler.removeCallbacks(openRunnable)
            waitingForClose = false
            handler.removeCallbacks(closeRunnable)
            val oldDevice = device
            device = null
            closeSession(failed)
            runCatching { oldDevice?.close() }
        }

        private fun closeSession(failed: Boolean = false) {
            val oldSession = session
            val oldReader = reader
            pendingPreview = null
            session = null
            reader = null
            if (running) streamClosed(facing, failed)
            runCatching { oldSession?.close() }
            runCatching { oldReader?.close() }
        }

        @Suppress("MissingPermission")
        private fun open(config: Config) {
            val (size, fps) = config
            try {
                // One callback copies and closes each image synchronously.
                // Two slots let acquireLatestImage discard a stale frame.
                val sink = ImageReader.newInstance(size.width, size.height, ImageFormat.YUV_420_888, 2)
                reader = sink
                startupFrames = 0
                awaitingExposure = true
                sink.setOnImageAvailableListener({ source ->
                    if (running && reader === source) readFrame(source)
                }, handler)
                device?.let {
                    configure(it, sink, fps)
                    return
                }
                val callback = object : CameraDevice.StateCallback() {
                    override fun onClosed(camera: CameraDevice) {
                        // After timeout the executor can run late callbacks inline.
                        if (Thread.currentThread() !== thread) return
                        outstanding.remove(this)
                        if (outstanding.isEmpty()) {
                            if (stopping) finishClose()
                            else if (running) active?.previousClosed()
                        }
                    }

                    override fun onOpened(camera: CameraDevice) {
                        if (!running || reader !== sink) {
                            camera.close()
                            return
                        }
                        device = camera
                        configure(camera, sink, fps)
                    }
                    override fun onDisconnected(camera: CameraDevice) = release(camera)
                    override fun onError(camera: CameraDevice, error: Int) {
                        Log.w(TAG, "Camera $id error $error")
                        release(camera)
                    }
                    private fun release(camera: CameraDevice) {
                        if (running && (device === camera || reader === sink)) fail()
                        camera.close()
                    }
                }
                outstanding.add(callback)
                try {
                    manager!!.openCamera(id, executor, callback)
                } catch (error: Exception) {
                    outstanding.remove(callback)
                    throw error
                }
            } catch (e: Exception) {
                Log.w(TAG, "Open failed for $id", e)
                fail(retryable = e !is SecurityException)
            }
        }

        private fun targetFps(fps: Int) =
            info[CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES]
                ?.filter { it.contains(fps) }
                ?.minByOrNull { it.upper - it.lower }

        // Submit a one-shot request to the existing YUV surface. The guest
        // owns output sizing, JPEG compression and the shutter sequence.
        fun captureStill() {
            val camera = device ?: return
            val sink = reader ?: return
            val current = session ?: return
            try {
                val request = camera.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE).apply {
                    addTarget(sink.surface)
                    autofocus?.let { set(CaptureRequest.CONTROL_AF_MODE, it) }
                    set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
                    config?.let { targetFps(it.fps) }?.let {
                        set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, it)
                    }
                }
                current.capture(request.build(), null, handler)
            } catch (e: Exception) {
                // Preview remains usable if the HAL rejects a still hint.
                Log.w(TAG, "Still request failed for $id", e)
            }
        }

        private fun startPreview() {
            val current = session ?: return
            val preview = pendingPreview ?: return
            if (this !in requests) return
            pendingPreview = null
            try {
                current.setRepeatingRequest(preview.build(), null, handler)
            } catch (e: Exception) {
                Log.w(TAG, "Preview failed", e)
                fail()
                return
            }
            if (autofocus == CaptureRequest.CONTROL_AF_MODE_AUTO) {
                try {
                    preview.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START)
                    current.capture(preview.build(), null, handler)
                } catch (e: Exception) {
                    Log.w(TAG, "Autofocus trigger failed for $id", e)
                }
            }
        }

        private fun configure(camera: CameraDevice, sink: ImageReader, fps: Int) {
            try {
                val preview = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).apply {
                    addTarget(sink.surface)
                    autofocus?.let { set(CaptureRequest.CONTROL_AF_MODE, it) }
                    if (info[CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES]?.contains(CaptureRequest.CONTROL_AE_MODE_ON) == true)
                        set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
                    if (info[CameraCharacteristics.CONTROL_AWB_AVAILABLE_MODES]?.contains(CaptureRequest.CONTROL_AWB_MODE_AUTO) == true)
                        set(CaptureRequest.CONTROL_AWB_MODE, CaptureRequest.CONTROL_AWB_MODE_AUTO)
                    targetFps(fps)?.let { set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, it) }
                }
                val callback = object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(value: CameraCaptureSession) {
                        if (!running || reader !== sink) {
                            value.close()
                            return
                        }
                        session = value
                        pendingPreview = preview
                        startPreview()
                    }
                    override fun onConfigureFailed(value: CameraCaptureSession) {
                        value.close()
                        if (reader === sink) fail()
                    }
                }
                // On HALs where the target FPS is a session key, announcing
                // it here avoids a second configuration on the first frame.
                val output = OutputConfiguration(sink.surface)
                val setup = SessionConfiguration(SessionConfiguration.SESSION_REGULAR,
                    listOf(output), executor, callback)
                if (info.availableSessionKeys?.contains(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE) == true)
                    setup.setSessionParameters(preview.build())
                camera.createCaptureSession(setup)
            } catch (e: Exception) {
                Log.w(TAG, "Configuration failed", e)
                fail()
            }
        }

        // Some sensors start with blank buffers while auto-exposure settles.
        // Admit an exposed first frame immediately. Even a genuinely dark
        // scene passes after six skipped frames (about 200 ms at 30 fps).
        private fun readyToReveal(image: Image, y: Image.Plane): Boolean {
            val bytes = y.buffer
            var sum = 0L
            var count = 0
            for (row in 0 until image.height step 16) {
                val start = bytes.position() + row * y.rowStride
                for (col in 0 until image.width step 16) {
                    sum += bytes.get(start + col).toInt() and 255
                    count++
                }
            }
            startupFrames++
            val mean = sum / count
            if (Log.isLoggable(TAG, Log.DEBUG))
                Log.d(TAG, "Camera $id startup frame $startupFrames mean Y=$mean")
            awaitingExposure = mean <= 16 && startupFrames <= 6
            return !awaitingExposure
        }

        private fun readFrame(source: ImageReader) {
            try {
                val image = source.acquireLatestImage() ?: return
                try {
                    val (y, u, v) = image.planes
                    if (y.pixelStride != 1 || u.rowStride != v.rowStride || u.pixelStride != v.pixelStride) return
                    if (awaitingExposure && !readyToReveal(image, y)) return
                    frame(facing, image.width, image.height, orientation, image.timestamp,
                        y.buffer.slice(), y.rowStride, u.buffer.slice(), v.buffer.slice(), u.rowStride, u.pixelStride)
                } finally {
                    image.close()
                }
            } catch (e: IllegalStateException) {
                Log.w(TAG, "Image unavailable", e)
            }
        }
    }
}
