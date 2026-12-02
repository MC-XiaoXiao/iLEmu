package com.xxiao.ilemu

import android.app.Application
import android.content.ComponentCallbacks2

class ILEmuApplication : Application() {
    companion object {
        // Reading NativeBridge itself initializes it and loads both libraries.
        // A trim before the first session must not load native code to free it.
        @Volatile internal var nativeLibrariesLoaded = false
    }

    override fun onCreate() {
        super.onCreate()
        AppSettings(this).applyAppearance()
    }

    @Suppress("DEPRECATION")
    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        // Includes UI_HIDDEN and the pressure notifications on older Android.
        // Activity pause/stop also occurs when Library launches the emulator.
        if (level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW) releaseNativeMemory()
    }

    @Suppress("DEPRECATION")
    override fun onLowMemory() {
        super.onLowMemory()
        releaseNativeMemory()
    }

    private fun releaseNativeMemory() {
        if (nativeLibrariesLoaded) NativeBridge.releaseSessionMemory()
    }
}
