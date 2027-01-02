// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Bundle
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.result.contract.ActivityResultContracts
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.withResumed
import com.xxiao.ilemu.containers.*
import com.xxiao.ilemu.firmware.FirmwareMetadata
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** Owns permission and process-wide session reservation, independent of screen layout. */
internal class SessionLauncher(private val activity: ComponentActivity) {
    private var preparing = false
    private var pendingArguments: Array<String>? = null
    private var pendingId: String? = null
    private val permission = activity.registerForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) {
        val arguments = pendingArguments; val id = pendingId
        pendingArguments = null; pendingId = null
        if (arguments != null) launch(arguments, id)
    }
    fun restore(state: Bundle?) {
        pendingArguments = state?.getStringArray("pendingArguments"); pendingId = state?.getString("pendingContainerId")
    }
    fun save(state: Bundle) {
        state.putStringArray("pendingArguments", pendingArguments); state.putString("pendingContainerId", pendingId)
    }
    fun launch(arguments: Array<String>, id: String? = null) {
        if (preparing || pendingArguments != null) return
        val prefs = activity.getSharedPreferences("MainActivity", 0)
        if (arguments.firstOrNull() == "boot" && activity.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) != PackageManager.PERMISSION_GRANTED &&
            !prefs.getBoolean("locationPermissionRequested", false)) {
            pendingArguments = arguments; pendingId = id
            prefs.edit().putBoolean("locationPermissionRequested", true).apply()
            permission.launch(arrayOf(Manifest.permission.ACCESS_FINE_LOCATION, Manifest.permission.ACCESS_COARSE_LOCATION)); return
        }
        if (arguments.firstOrNull() == "boot") {
            val settings = AppSettings(activity)
            val device = arguments.indexOf("--device").takeIf { it >= 0 }
                ?.let { arguments.getOrNull(it + 1) }
            val supportsMicrophone = device == null ||
                FirmwareMetadata.models().any { it.identifier == device && it.microphone }
            val hasCamera = activity.checkSelfPermission(Manifest.permission.CAMERA) ==
                PackageManager.PERMISSION_GRANTED
            val requestCamera = settings.useHostCamera && !hasCamera &&
                !prefs.getBoolean("cameraPermissionRequested", false)
            val requestAudio = settings.useHostMicrophone && supportsMicrophone &&
                activity.checkSelfPermission(Manifest.permission.RECORD_AUDIO) !=
                    PackageManager.PERMISSION_GRANTED &&
                !settings.microphonePermissionRequested
            if (requestCamera || requestAudio) {
                pendingArguments = arguments
                pendingId = id
                val permissions = mutableListOf<String>()
                val edit = prefs.edit()
                if (requestCamera) {
                    permissions.add(Manifest.permission.CAMERA)
                    edit.putBoolean("cameraPermissionRequested", true)
                }
                if (requestAudio) {
                    permissions.add(Manifest.permission.RECORD_AUDIO)
                    settings.microphonePermissionRequested = true
                }
                edit.apply()
                permission.launch(permissions.toTypedArray())
                return
            }
        }
        preparing = true
        activity.lifecycleScope.launch {
            var reserved = false
            var nativeReserved = false
            var launched = false
            try {
                if (id != null) {
                    check(ContainerTasks.reserve(id)) { activity.getString(R.string.error_container_in_use) }
                    reserved = true
                }
                val context = activity.applicationContext
                val intent = withContext(Dispatchers.IO) {
                    if (SessionExecutor.fromArguments(arguments) == SessionExecutor.NATIVE_A32)
                        SessionExecutor.nativeUnavailableReason(context)?.let { error(it) }
                    // Record ownership inside the worker so cancellation during the
                    // return to main still releases both reservations in finally.
                    check(NativeBridge.prepareSession(context.cacheDir, id)) {
                        context.getString(R.string.session_stopping)
                    }
                    nativeReserved = true
                    val entry = id?.let {
                        val repository = ContainerRepository(context)
                        val container = repository.prepareSession(it)
                        NativeBridge.useContainerCache(context, repository.ownedCache(container.id))
                        container
                    }
                    val device = entry?.device ?: arguments.indexOf("--device").takeIf { it >= 0 }
                        ?.let { arguments.getOrNull(it + 1) }
                    val model = FirmwareMetadata.models().firstOrNull { it.identifier == device }
                    val aspect = model?.let { it.width.toFloat() / it.height }
                        ?.takeIf { it.isFinite() && it > 0 } ?: (2f / 3f)
                    val iosMajor = entry?.version?.substringBefore('.')?.toIntOrNull() ?: 0
                    val deviceLabel = model?.name ?: device
                    val versionLabel = entry?.version?.takeIf { it.isNotEmpty() }?.let { "iOS $it" }
                    val subtitle = when {
                        deviceLabel != null && versionLabel != null ->
                            context.getString(R.string.emulator_subtitle_format, deviceLabel, versionLabel)
                        else -> deviceLabel ?: versionLabel.orEmpty()
                    }
                    Intent(context, EmulatorActivity::class.java)
                        .putExtra("arguments", arguments).putExtra("containerId", id)
                        .putExtra("device", device).putExtra("aspect", aspect)
                        .putExtra("edgeGestures", iosMajor >= 7)
                        .putExtra("title", entry?.name ?: context.getString(R.string.app_name))
                        .putExtra("subtitle", subtitle)
                }
                activity.lifecycle.withResumed {
                    if (!activity.isFinishing && !activity.isDestroyed) {
                        activity.startActivity(intent)
                        launched = true
                    }
                }
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (error: Throwable) {
                if (!activity.isFinishing && !activity.isDestroyed)
                    Toast.makeText(activity, error.message, Toast.LENGTH_LONG).show()
            } finally {
                if (!launched) {
                    if (nativeReserved) NativeBridge.releaseActivity()
                    if (reserved) ContainerTasks.release(requireNotNull(id))
                }
                preparing = false
            }
        }
    }
}
