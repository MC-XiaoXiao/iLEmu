package com.xxiao.ilemu

import android.app.Application
import android.content.ComponentCallbacks2
import android.system.Os
import com.google.android.material.color.DynamicColors
import com.google.android.material.color.DynamicColorsOptions

class ILEmuApplication : Application() {
    companion object {
        // Reading NativeBridge itself initializes it and loads both libraries.
        // A trim before the first session must not load native code to free it.
        @Volatile internal var nativeLibrariesLoaded = false
    }

    override fun onCreate() {
        super.onCreate()
        // libc++ defaults to /data/local/tmp, which app UIDs cannot write.
        // The dyld shared cache needs a writable directory for immutable views.
        Os.setenv("TMPDIR", cacheDir.absolutePath, true)

        // Initialize the process cache once before any Activity chooses its theme.
        val settings = AppSettings(this).apply { applyAppearance() }
        val colors = DynamicColorsOptions.Builder()
            .setPrecondition { activity, _ -> activity !is MainActivity && settings.followSystemColors }
            .build()
        DynamicColors.applyToActivitiesIfAvailable(this, colors)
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
