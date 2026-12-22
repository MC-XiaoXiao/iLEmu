package com.xxiao.ilemu.firmware

import java.io.File
import java.security.MessageDigest
import java.util.zip.ZipFile

internal object FirmwareTransfer {
    fun verify(file: File, release: FirmwareRelease, canceled: () -> Boolean, onProgress: (Int) -> Unit = {}): String {
        require(file.length() == release.size) { "固件大小不匹配" }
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
                check(!canceled()) { "已暂停校验" }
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
                ?: error("IPSW 中未找到固件 plist")
            val identity = FirmwareMetadata.inspect(zip.getInputStream(manifest))
            require(identity.version == release.version && identity.build == release.build && identity.accepts(release.device)) { "IPSW 版本或设备与所选固件不符" }
        }
        report(100)
        return if (actual.equals(release.digest, ignoreCase = true)) ""
            else "固件 ${release.algorithm} 与目录记录不一致，已继续准备。"
    }
}
