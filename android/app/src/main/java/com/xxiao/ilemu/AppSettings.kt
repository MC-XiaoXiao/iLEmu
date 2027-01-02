// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.content.Context
import androidx.appcompat.app.AppCompatDelegate

internal class AppSettings private constructor(context: Context) {
    private val preferences = context.applicationContext.getSharedPreferences("app-settings", Context.MODE_PRIVATE)
    var appearance: Int
        get() = preferences.getInt("appearance", AppCompatDelegate.MODE_NIGHT_FOLLOW_SYSTEM)
        set(value) { preferences.edit().putInt("appearance", value).apply(); AppCompatDelegate.setDefaultNightMode(value) }
    var followSystemColors: Boolean
        get() = preferences.getBoolean("followSystemColors", false)
        set(value) { preferences.edit().putBoolean("followSystemColors", value).apply() }
    var keepAwake: Boolean
        get() = preferences.getBoolean("keepAwake", true)
        set(value) { preferences.edit().putBoolean("keepAwake", value).apply() }
    var simulateScreenBrightness: Boolean
        get() = preferences.getBoolean("simulateScreenBrightness", true)
        set(value) { preferences.edit().putBoolean("simulateScreenBrightness", value).apply() }
    var useHostCamera: Boolean
        get() = preferences.getBoolean("useHostCamera", true)
        set(value) { preferences.edit().putBoolean("useHostCamera", value).apply() }
    var useHostMicrophone: Boolean
        get() = preferences.getBoolean("useHostMicrophone", true)
        set(value) {
            val edit = preferences.edit().putBoolean("useHostMicrophone", value)
            if (value) edit.remove("microphonePermissionRequested")
            edit.apply()
        }
    var microphonePermissionRequested: Boolean
        get() = preferences.getBoolean("microphonePermissionRequested", false)
        set(value) { preferences.edit().putBoolean("microphonePermissionRequested", value).apply() }
    var syncHostBattery: Boolean
        get() = preferences.getBoolean("syncHostBattery", false)
        set(value) { preferences.edit().putBoolean("syncHostBattery", value).apply() }
    init {
        // Preserve the previous camera audio policy and any prior denial.
        if (!preferences.contains("useHostMicrophone")) {
            val legacy = context.getSharedPreferences("MainActivity", Context.MODE_PRIVATE)
            preferences.edit()
                .putBoolean("useHostMicrophone", useHostCamera)
                .putBoolean("microphonePermissionRequested", legacy.getBoolean("cameraAudioPermissionRequested", false))
                .apply()
        }
    }
    var networkAccess: Boolean
        get() = preferences.getBoolean("networkAccess", true)
        set(value) { preferences.edit().putBoolean("networkAccess", value).apply() }
    var haptics: Boolean
        get() = preferences.getBoolean("haptics", true)
        set(value) { preferences.edit().putBoolean("haptics", value).apply() }
    var bindVolumeKeys: Boolean
        get() = preferences.getBoolean("bindVolumeKeys", false)
        set(value) { preferences.edit().putBoolean("bindVolumeKeys", value).apply() }
    var sessionExecutor: SessionExecutor
        get() {
            val selected = preferences.getString("sessionExecutor", null)
            return SessionExecutor.entries.firstOrNull { it.argument == selected } ?: SessionExecutor.JIT
        }
        set(value) { preferences.edit().putString("sessionExecutor", value.argument).apply() }
    var downloadThreads: Int
        get() = preferences.getInt("downloadThreads", 4).coerceIn(1, 8)
        set(value) { preferences.edit().putInt("downloadThreads", value.coerceIn(1, 8)).apply() }
    var containerSortOrder: Int
        get() = preferences.getInt("containerSortOrder", 0).coerceIn(0, 2)
        set(value) { preferences.edit().putInt("containerSortOrder", value.coerceIn(0, 2)).apply() }
    var emulatorBorderless: Boolean
        get() = preferences.getBoolean("emulatorBorderless", false)
        set(value) { preferences.edit().putBoolean("emulatorBorderless", value).apply() }
    var logTailKiB: Int
        get() = preferences.getInt("logTailKiB", 64).takeIf { it in LOG_TAIL_OPTIONS_KIB } ?: 64
        set(value) { preferences.edit().putInt("logTailKiB", value).apply() }
    val logTailBytes: Int get() = logTailKiB * 1024
    fun applyAppearance() { if (AppCompatDelegate.getDefaultNightMode() != appearance) AppCompatDelegate.setDefaultNightMode(appearance) }

    companion object {
        @Volatile private var instance: AppSettings? = null

        operator fun invoke(context: Context): AppSettings = instance ?: synchronized(this) {
            instance ?: AppSettings(context.applicationContext).also { instance = it }
        }

        val LOG_TAIL_OPTIONS_KIB = listOf(32, 64, 128, 256, 512, 1024)
        fun formatLogTail(kib: Int): String = if (kib >= 1024 && kib % 1024 == 0) "${kib / 1024} MB" else "$kib KB"
    }
}
