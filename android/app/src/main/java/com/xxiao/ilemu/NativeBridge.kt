package com.xxiao.ilemu

import com.xxiao.ilemu.containers.ContainerTasks

internal object NativeBridge {
    init {
        System.loadLibrary("SDL2")
        System.loadLibrary("ilemu")
        ILEmuApplication.nativeLibrariesLoaded = true
    }

    // Accessed on the UI thread. SDL owns process-wide Java state until the
    // old Activity has finished onDestroy, even after SDL_main has returned.
    private var activityReserved = false
    private var activeContainerId: String? = null

    fun prepareSession(containerId: String? = null): Boolean {
        if (activityReserved || !prepare()) return false
        activityReserved = true
        activeContainerId = containerId
        return true
    }

    fun releaseActivity() { activityReserved = false; activeContainerId = null }

    fun ownsRunningSession(id: String): Boolean = activityReserved && activeContainerId == id && isRunning()

    fun releaseSessionMemory() {
        // Invalidating the epoch is constant-time even while a session quits;
        // its store must not refill the pool after this notification.
        suspendNativeSessionRetention()
        ContainerTasks.reclaimNativeSessionMemory()
    }

    external fun beginAndroidTouchBatch(): Boolean
    external fun annotateAndroidTouchSample(device: Int, finger: Int, action: Int,
        whenNs: Long, x: Float, y: Float)
    external fun endAndroidTouchBatch()
    external fun isRunning(): Boolean
    private external fun prepare(): Boolean
    private external fun suspendNativeSessionRetention()
    external fun reclaimNativeSessionRetention()
    external fun command(path: String, command: String, stop: Boolean): Boolean
}
