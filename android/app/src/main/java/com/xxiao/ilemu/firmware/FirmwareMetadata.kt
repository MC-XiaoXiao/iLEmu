// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import com.xxiao.ilemu.R
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.InputStream

internal data class DeviceOption(
    val identifier: String, val name: String, val board: String,
    val width: Int, val height: Int, val microphone: Boolean, val cores: Int,
) {
    override fun toString() = "$name ($identifier)"
}
internal data class FirmwareIdentity(val version: String, val build: String, val devices: List<String>) {
    fun accepts(device: String) = devices.isEmpty() || device in devices
}

internal object FirmwareMetadata {
    init { System.loadLibrary("SDL2"); System.loadLibrary("ilemu") }
    private external fun readPlist(bytes: ByteArray): String?
    private external fun deviceModels(): String
    private val modelCache by lazy {
        val list = JSONArray(deviceModels())
        List(list.length()) { list.getJSONObject(it).let { j ->
            DeviceOption(j.getString("identifier"), j.getString("name"), j.getString("board"),
                j.getInt("width"), j.getInt("height"), j.getBoolean("microphone"),
                j.optInt("cores", 1).coerceAtLeast(1))
        } }
    }
    fun models(): List<DeviceOption> {
        return modelCache
    }
    fun inspect(context: Context, input: InputStream): FirmwareIdentity {
        return identity(context, document(context, input))
    }
    fun document(context: Context, input: InputStream): JSONObject {
        val bytes = com.xxiao.ilemu.containers.PosixFiles.readLimited(context, input, 4 * 1024 * 1024)
        return JSONObject(readPlist(bytes) ?: error(context.getString(R.string.firmware_plist_parse_failed)))
    }
    fun identity(context: Context, j: JSONObject): FirmwareIdentity {
        val devices = j.optJSONArray("SupportedProductTypes")?.let { a -> List(a.length()) { a.getString(it) } }
            ?: j.optString("ProductType").takeIf { it.isNotEmpty() }?.let { listOf(it) } ?: emptyList()
        return FirmwareIdentity(j.optString("ProductVersion"), j.optString("ProductBuildVersion"), devices).also {
            require(it.version.isNotBlank() && it.build.isNotBlank()) { context.getString(R.string.firmware_plist_missing_version) }
        }
    }
    fun inspectRoot(context: Context, root: File) =
        inspect(context, File(root, "System/Library/CoreServices/SystemVersion.plist").inputStream())
}
