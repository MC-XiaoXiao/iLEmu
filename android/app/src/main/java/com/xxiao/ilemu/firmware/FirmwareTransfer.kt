// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import com.xxiao.ilemu.R
import java.io.File
import java.security.MessageDigest
import java.util.zip.ZipFile

internal object FirmwareTransfer {
    fun verify(context: Context, file: File, release: FirmwareRelease, canceled: () -> Boolean, onProgress: (Int) -> Unit = {}): String {
        require(file.length() == release.size) { context.getString(R.string.firmware_size_mismatch) }
        val total = release.size.coerceAtLeast(1L)
        var read = 0L
        var lastPercent = -1
        fun report(percent: Int) {
            val clamped = percent.coerceIn(0, 100)
            if (clamped != lastPercent) {
                lastPercent = clamped
                onProgress(clamped)
            }
        }
        report(0)
        val digest = MessageDigest.getInstance(release.algorithm)
        file.inputStream().buffered().use { input ->
            val bytes = ByteArray(256 * 1024)
            while (true) {
                check(!canceled()) { context.getString(R.string.firmware_verify_paused) }
                val count = input.read(bytes)
                if (count < 0) break
                digest.update(bytes, 0, count)
                read += count
                report(((read * 99L) / total).toInt())
            }
        }
        val actual = digest.digest().joinToString("") { "%02x".format(it) }
        ZipFile(file).use { zip ->
            val manifest = zip.getEntry("BuildManifest.plist") ?: zip.getEntry("Restore.plist")
                ?: error(context.getString(R.string.firmware_verify_missing_plist))
            val identity = FirmwareMetadata.inspect(context, zip.getInputStream(manifest))
            require(identity.version == release.version && identity.build == release.build && identity.accepts(release.device)) {
                context.getString(R.string.firmware_verify_mismatch)
            }
        }
        report(100)
        return if (actual.equals(release.digest, ignoreCase = true)) ""
            else context.getString(R.string.firmware_verify_digest_warning, release.algorithm)
    }
}
