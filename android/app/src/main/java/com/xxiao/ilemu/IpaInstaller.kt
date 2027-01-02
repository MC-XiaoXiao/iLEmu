// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.content.Context
import android.net.Uri
import com.xxiao.ilemu.containers.PosixFiles
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import java.io.File
import java.io.InputStream
import java.nio.file.Files
import java.util.zip.CRC32
import java.util.zip.ZipException
import java.util.zip.ZipFile

/** The picker supplies a stream, possibly from a remote provider. Stage it outside the guest. */
internal object IpaInstaller {
    private const val MAX_BYTES = 4L * 1024 * 1024 * 1024
    private const val MAX_ENTRIES = 100_000
    private const val RESERVE = 64L * 1024 * 1024

    suspend fun install(context: Context, uri: Uri, publishing: () -> Unit): String =
        withContext(Dispatchers.IO) {
            val session = NativeBridge.sessions.value
            // Installed files keep the Android group of the staging directory after rename.
            // Keep them on the same private data volume as the firmware, outside the cache.
            val stage = Files.createTempDirectory(context.noBackupFilesDir.toPath(), "ipa-").toFile()
            try {
                val archive = File(stage, "package.ipa")
                val input = context.contentResolver.openInputStream(uri)
                    ?: error(context.getString(R.string.ipa_read_failed))
                val buffer = ByteArray(128 * 1024)
                input.use { copy(context, it, archive, buffer, MAX_BYTES) }
                val bundle = ZipFile(archive).use { extract(context, it, stage, buffer) }
                Files.delete(archive.toPath())
                withContext(Dispatchers.Main) { publishing() }
                currentCoroutineContext().ensureActive()
                check(session != null && NativeBridge.sessions.value === session) {
                    context.getString(R.string.ipa_not_ready)
                }
                // The session owner selects the rootfs, validates Info.plist and the Mach-O,
                // then publishes the staged bundle at a guest scheduling boundary.
                when (NativeBridge.installApplication(stage.path)) {
                    0 -> context.getString(R.string.ipa_installed, bundle.removeSuffix(".app"))
                    1 -> error(context.getString(R.string.ipa_invalid))
                    2 -> error(context.getString(R.string.ipa_encrypted))
                    3 -> error(context.getString(R.string.ipa_incompatible))
                    4 -> error(context.getString(R.string.ipa_busy))
                    5 -> error(context.getString(R.string.ipa_not_ready))
                    6 -> error(context.getString(R.string.ipa_unavailable))
                    7 -> context.getString(R.string.ipa_refresh_failed)
                    9 -> error(context.getString(R.string.ipa_too_large))
                    else -> error(context.getString(R.string.ipa_write_failed))
                }
            } catch (_: ZipException) {
                error(context.getString(R.string.ipa_invalid))
            } finally {
                PosixFiles.delete(stage)
            }
        }

    private suspend fun extract(context: Context, zip: ZipFile, stage: File, buffer: ByteArray): String {
        val invalid = context.getString(R.string.ipa_invalid)
        require(zip.size() <= MAX_ENTRIES) { context.getString(R.string.ipa_too_large) }
        var bundle: String? = null
        var remaining = MAX_BYTES
        val seen = HashSet<String>()
        for (entry in zip.entries().asSequence()) {
            currentCoroutineContext().ensureActive()
            val name = entry.name
            if (!name.startsWith("Payload/")) continue
            val relative = name.removePrefix("Payload/").removeSuffix("/")
            if (relative.isEmpty()) continue
            val app = relative.substringBefore('/')
            if (!app.endsWith(".app")) continue
            require(app.length > 4 && (bundle == null || bundle == app)) { invalid }
            bundle = app
            require(relative.length <= 4096 && '\\' !in relative && '\u0000' !in relative &&
                relative.split('/').none { it.isEmpty() || it == "." || it == ".." } &&
                seen.add(relative)) { invalid }
            // Never recreate archive links or honor host attributes. Every file is new
            // and every parent is an ordinary directory in this private staging tree.
            val target = File(stage, relative)
            if (entry.isDirectory) {
                Files.createDirectories(target.toPath())
                continue
            }
            require('/' in relative && entry.size >= 0 && entry.crc >= 0) { invalid }
            require(entry.size <= remaining) { context.getString(R.string.ipa_too_large) }
            Files.createDirectories(target.parentFile!!.toPath())
            val crc = CRC32()
            val size = zip.getInputStream(entry).use { copy(context, it, target, buffer, entry.size, crc) }
            require(size == entry.size && crc.value == entry.crc) { invalid }
            remaining -= size
        }
        return requireNotNull(bundle) { invalid }
    }

    private suspend fun copy(context: Context, input: InputStream, target: File, buffer: ByteArray,
                             limit: Long, crc: CRC32? = null): Long {
        var total = 0L
        val job = currentCoroutineContext()
        check(target.createNewFile()) { context.getString(R.string.ipa_invalid) }
        target.outputStream().use { output ->
            while (true) {
                job.ensureActive()
                val count = input.read(buffer)
                if (count < 0) break
                require(count <= limit - total) { context.getString(R.string.ipa_too_large) }
                if (total == 0L || total / (8 * 1024 * 1024) != (total + count) / (8 * 1024 * 1024)) {
                    check(target.usableSpace > RESERVE + count) { context.getString(R.string.ipa_not_enough_space) }
                }
                output.write(buffer, 0, count)
                crc?.update(buffer, 0, count)
                total += count
            }
        }
        return total
    }
}
