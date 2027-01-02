// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import android.util.AtomicFile
import com.xxiao.ilemu.R
import org.json.JSONObject
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

internal data class FirmwareRelease(val device: String, val version: String, val build: String,
    val url: String, val size: Long, val algorithm: String, val digest: String) {
    fun formatLabel(context: Context): String =
        context.getString(R.string.firmware_release_label, version, build, DownloadedFirmwareStore.formatSize(size))
    override fun toString() = "iOS $version ($build), ${DownloadedFirmwareStore.formatSize(size)}"
    fun json() = JSONObject().put("device", device).put("version", version).put("build", build)
        .put("url", url).put("size", size).put("algorithm", algorithm).put("digest", digest)

    // ipsw.me lists an incorrect SHA-1 for this restore image. Use the SHA-256
    // of Apple's iPhone3,1_4.2.1_8C148_Restore.ipsw only for that exact record.
    fun correctedDigest(): FirmwareRelease =
        if (device == "iPhone3,1" && version == "4.2.1" && build == "8C148" &&
            size == 654550096L && algorithm == "SHA-1" &&
            digest.equals("b8b485c111fc25515487dbada0f2e630b66ccdb1", ignoreCase = true))
            copy(algorithm = "SHA-256", digest = "76a796a246e8ed39b95dc6aefe92d82eada444d651fbe9af3180a773854d1195")
        else this

    companion object {
        fun fromJson(j: JSONObject) = FirmwareRelease(j.getString("device"), j.getString("version"),
            j.getString("build"), j.getString("url"), j.getLong("size"), j.getString("algorithm"), j.getString("digest"))
            .correctedDigest()
    }
}

internal class FirmwareCatalog(context: Context) {
    private val context = context.applicationContext
    private val cache = File(this.context.cacheDir, "firmware-catalog").apply { mkdirs() }
    fun releases(device: String): List<FirmwareRelease> {
        require(FirmwareMetadata.models().any { it.identifier == device }) { context.getString(R.string.firmware_device_unsupported) }
        val file = AtomicFile(File(cache, "$device.json"))
        val json = try {
            val connection = URL("https://api.ipsw.me/v4/device/$device?type=ipsw").openConnection() as HttpURLConnection
            connection.connectTimeout = 15000
            connection.readTimeout = 30000
            try {
                check(connection.responseCode == 200) { context.getString(R.string.firmware_catalog_http_error, connection.responseCode) }
                val bytes = com.xxiao.ilemu.containers.PosixFiles.readLimited(context, connection.inputStream, 4 * 1024 * 1024)
                JSONObject(bytes.toString(Charsets.UTF_8)).also {
                    val output = file.startWrite()
                    try { output.write(bytes); file.finishWrite(output) } catch (e: Exception) { file.failWrite(output); throw e }
                }
            } finally { connection.disconnect() }
        } catch (error: Exception) {
            if (!file.baseFile.exists()) throw error
            JSONObject(file.openRead().use { it.readBytes().toString(Charsets.UTF_8) })
        }
        val firmware = json.getJSONArray("firmwares")
        return (0 until firmware.length()).mapNotNull { index ->
            val j = firmware.getJSONObject(index)
            val sha256 = j.optString("sha256sum")
            val sha1 = j.optString("sha1sum")
            val algorithm = if (sha256.matches(Regex("[a-fA-F0-9]{64}"))) "SHA-256" else "SHA-1"
            val digest = if (algorithm == "SHA-256") sha256 else sha1
            if (!digest.matches(Regex("[a-fA-F0-9]{40}|[a-fA-F0-9]{64}"))) return@mapNotNull null
            val url = URL(j.getString("url").replaceFirst(Regex("^http:"), "https:"))
            if (url.protocol != "https") return@mapNotNull null
            FirmwareRelease(device, j.getString("version"), j.getString("buildid"), url.toString(),
                j.getLong("filesize"), algorithm, digest).correctedDigest()
        }.distinctBy { it.build to it.url }
    }
}
