package com.xxiao.ilemu

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.graphics.ImageFormat
import android.hardware.camera2.*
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
    @Volatile private var running = false

    private external fun attach()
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
                        val largest = sizes.maxByOrNull { it.width * it.height } ?: continue
                        val stream = Stream(facing, id, info, sizes)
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
            attach()
        } finally {
            attached.countDown()
        }
    }

    fun openStream(facing: Int, reqWidth: Int, reqHeight: Int, reqFps: Int) {
        if (running) handler.post { if (running) cameras[facing]?.open(reqWidth, reqHeight, reqFps) }
    }

    fun closeStream(facing: Int) {
        if (running) handler.post { if (running) cameras[facing]?.deferClose() }
    }

    // H1 takes its still from the continuous YUV stream without reconfiguration.
    @Suppress("UNUSED_PARAMETER")
    fun requestStill(facing: Int, width: Int, height: Int) = Unit

    fun stop() {
        if (!running) return
        running = false
        detach()
        // FIFO preserves the previousClose barrier even if stopped during startup.
        handler.post {
            try {
                cameras.values.forEach { it.close() }
                cameras.clear()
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
        val facing: Int, val id: String, val info: CameraCharacteristics, val sizes: Array<Size>
    ) {
        private val orientation = info[CameraCharacteristics.SENSOR_ORIENTATION] ?: 0
        private val modes = info[CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES] ?: intArrayOf()
        private var device: CameraDevice? = null
        private var session: CameraCaptureSession? = null
        private var reader: ImageReader? = null
        private var startupFrames = 0
        private var awaitingExposure = true
        private val closeRunnable = Runnable { close() }

        fun report(largest: Size) {
            available(facing, orientation, largest.width, largest.height,
                modes.any { it == CaptureRequest.CONTROL_AF_MODE_AUTO ||
                    it == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE },
                info[CameraCharacteristics.FLASH_INFO_AVAILABLE] == true)
        }

        private fun chooseSize(width: Int, height: Int): Size {
            val preferred = sizes.filter { it.width * 3 == it.height * 4 &&
                it.width in 800..1600 && it.height in 600..1200 }
            return preferred.minByOrNull { it.width } ?: sizes.minWith(
                compareBy<Size> { abs(it.width.toDouble() / it.height - 4.0 / 3) }
                    .thenBy { abs(it.width - width.coerceIn(800, 1600)) +
                        abs(it.height - height.coerceIn(600, 1200)) })
        }

        fun deferClose() {
            handler.removeCallbacks(closeRunnable)
            handler.postDelayed(closeRunnable, 1500)
        }

        fun close(failed: Boolean = false) {
            handler.removeCallbacks(closeRunnable)
            val oldSession = session
            val oldDevice = device
            val oldReader = reader
            session = null
            device = null
            reader = null
            if (running) streamClosed(facing, failed)
            runCatching { oldSession?.close() }
            runCatching { oldDevice?.close() }
            runCatching { oldReader?.close() }
        }

        @Suppress("MissingPermission")
        fun open(width: Int, height: Int, fps: Int) {
            handler.removeCallbacks(closeRunnable)
            if (reader != null) return
            try {
                val size = chooseSize(width, height)
                val sink = ImageReader.newInstance(size.width, size.height, ImageFormat.YUV_420_888, 3)
                reader = sink
                startupFrames = 0
                awaitingExposure = true
                sink.setOnImageAvailableListener({ source ->
                    if (running && reader === source) readFrame(source)
                }, handler)
                // Late open notifications must still release their device after shutdown.
                val executor = Executor { task ->
                    if (!handler.post(task)) task.run()
                }
                val callback = object : CameraDevice.StateCallback() {
                    override fun onClosed(camera: CameraDevice) {
                        // After timeout the executor can run late callbacks inline.
                        if (Thread.currentThread() !== thread) return
                        outstanding.remove(this)
                        if (stopping && outstanding.isEmpty()) finishClose()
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
                        if (running && reader === sink) close(failed = true)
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
                close(failed = true)
            }
        }

        @Suppress("DEPRECATION")
        private fun configure(camera: CameraDevice, sink: ImageReader, fps: Int) {
            try {
                val request = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).apply {
                    addTarget(sink.surface)
                    if (CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE in modes)
                        set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE)
                    if (info[CameraCharacteristics.CONTROL_AE_AVAILABLE_MODES]?.contains(CaptureRequest.CONTROL_AE_MODE_ON) == true)
                        set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
                    if (info[CameraCharacteristics.CONTROL_AWB_AVAILABLE_MODES]?.contains(CaptureRequest.CONTROL_AWB_MODE_AUTO) == true)
                        set(CaptureRequest.CONTROL_AWB_MODE, CaptureRequest.CONTROL_AWB_MODE_AUTO)
                    info[CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES]
                        ?.filter { it.contains(fps) }
                        ?.minByOrNull { it.upper - it.lower }
                        ?.let { set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, it) }
                }.build()
                camera.createCaptureSession(listOf(sink.surface), object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(value: CameraCaptureSession) {
                        if (!running || reader !== sink) {
                            value.close()
                            return
                        }
                        session = value
                        try {
                            value.setRepeatingRequest(request, null, handler)
                        } catch (e: Exception) {
                            Log.w(TAG, "Preview failed", e)
                            close(failed = true)
                        }
                    }
                    override fun onConfigureFailed(value: CameraCaptureSession) {
                        value.close()
                        if (reader === sink) close(failed = true)
                    }
                }, handler)
            } catch (e: Exception) {
                Log.w(TAG, "Configuration failed", e)
                close(failed = true)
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
