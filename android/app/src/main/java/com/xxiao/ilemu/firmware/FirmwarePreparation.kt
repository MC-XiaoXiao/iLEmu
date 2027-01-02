// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import android.graphics.Bitmap
import android.util.Log
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.*
import org.json.JSONObject
import java.io.File
import java.io.InputStream
import java.io.RandomAccessFile
import java.net.HttpURLConnection
import java.net.URL
import java.util.zip.ZipFile

// System image processing stays in upstream tools. Logos are separate host assets.
internal class FirmwarePreparation(context: Context) {
    private val context = context.applicationContext
    private val repository = ContainerRepository(context)

    fun prepare(container: Container, archive: File, canceled: () -> Boolean, progress: (DownloadPhase, Int?) -> Unit) {
        ZipFile(archive).use { zip ->
            val entry = zip.getEntry("BuildManifest.plist") ?: zip.getEntry("Restore.plist")
                ?: error(context.getString(R.string.firmware_ipsw_missing_plist))
            val manifest = FirmwareMetadata.document(context, zip.getInputStream(entry))
            val path = rootImage(manifest, container.device)
            val image = zip.getEntry(path) ?: error(context.getString(R.string.firmware_ipsw_missing_image, path))
            prepareImage(container, manifest, image.size, { zip.getInputStream(image) }, canceled, progress) {
                installArchiveLogo(container, manifest, zip)
            }
        }
    }

    fun recoverLogo(container: Container) {
        val archive = DownloadedFirmwareStore(context).firmwareFile(container)?.takeIf { it.isFile }
            ?: error(context.getString(R.string.firmware_downloaded_file_not_found))
        val lockName = archive.name
        check(DownloadedFirmwareStore.reserve(lockName)) { context.getString(R.string.firmware_file_in_use_wait) }
        try {
            ZipFile(archive).use { zip ->
                val entry = zip.getEntry("BuildManifest.plist") ?: zip.getEntry("Restore.plist")
                    ?: error(context.getString(R.string.firmware_ipsw_missing_plist))
                val manifest = FirmwareMetadata.document(context, zip.getInputStream(entry))
                val identity = FirmwareMetadata.identity(context, manifest)
                require(identity.accepts(container.device) && identity.build == container.build) {
                    context.getString(R.string.firmware_container_mismatch)
                }
                installArchiveLogo(container, manifest, zip)
                check(ContainerLogo(context, repository.home(container), archive).firmware.isFile) {
                    context.getString(R.string.firmware_logo_extract_failed)
                }
            }
        } finally {
            DownloadedFirmwareStore.release(lockName)
        }
    }

    private fun installArchiveLogo(container: Container, manifest: JSONObject, zip: ZipFile) {
        installLogo(container, manifest, { prefix ->
            zip.entries().asSequence().map { it.name }.filter { it.startsWith(prefix) }.toList()
        }) { name -> zip.getEntry(name)?.let(zip::getInputStream) }
    }

    private fun matchingImages(manifest: JSONObject, device: String): List<JSONObject> {
        val board = FirmwareMetadata.models().first { it.identifier == device }.board
        val array = manifest.getJSONArray("RootFilesystems")
        return (0 until array.length()).map { array.getJSONObject(it) }
            .filter { it.optString("board").isEmpty() || it.optString("board").equals(board, true) }
    }

    fun rootImage(manifest: JSONObject, device: String): String {
        val paths = matchingImages(manifest, device).map { it.getString("path") }.distinct()
        require(paths.size == 1) { context.getString(R.string.firmware_plist_ambiguous_image) }
        return paths.single().also { path ->
            require(!path.startsWith('/') && path.split('/').none { it.isEmpty() || it == ".." || it == "." }) {
                context.getString(R.string.firmware_invalid_image_path)
            }
        }
    }

    fun prepareImage(container: Container, manifest: JSONObject, size: Long, open: () -> InputStream,
        canceled: () -> Boolean = { false }, progress: (DownloadPhase, Int?) -> Unit = { _, _ -> }, installLogo: () -> Unit) {
        val identity = FirmwareMetadata.identity(context, manifest)
        require(identity.accepts(container.device)) { context.getString(R.string.firmware_target_device_mismatch) }
        val work = File(repository.home(container), "preparation")
        PosixFiles.delete(work)
        check(work.mkdirs()) { context.getString(R.string.container_storage_create_dir_failed) }
        val tool = FirmwareTools(context, work, canceled)
        try {
            progress(DownloadPhase.EXTRACTING_IMAGE, if (size > 0) 0 else null)
            val source = File(work, "system.dmg")
            require(size >= 0 && work.usableSpace > size + RESERVE) { context.getString(R.string.firmware_image_insufficient_storage) }
            var written = 0L
            var lastCopyPercent = -1
            open().use { input -> source.outputStream().use { output ->
                val buffer = ByteArray(256 * 1024)
                while (true) {
                    check(!canceled()) { context.getString(R.string.firmware_preparation_paused) }
                    val count = input.read(buffer)
                    if (count < 0) break
                    check(work.usableSpace > count + RESERVE) { context.getString(R.string.error_insufficient_storage) }
                    output.write(buffer, 0, count)
                    written += count
                    if (size > 0) {
                        val percent = ((written * 100L) / size).toInt().coerceIn(0, 100)
                        if (percent != lastCopyPercent) {
                            lastCopyPercent = percent
                            progress(DownloadPhase.EXTRACTING_IMAGE, percent)
                        }
                    }
                }
            } }
            var decoded = source
            if (signature(source, 0, 8) == "encrcdsa" || signature(source, (source.length() - 8).coerceAtLeast(0), 8) == "cdsaencr") {
                progress(DownloadPhase.FETCHING_KEYS, null)
                val key = rootKey(container, rootImage(manifest, container.device))
                val expected = (source.length() - 4096L).coerceAtLeast(1L)
                var lastDecryptPercent = 0
                progress(DownloadPhase.DECRYPTING_IMAGE, 0)
                decoded = File(work, "decrypted.dmg")
                tool.run("firmware_decrypt", listOf("-i", source.path, "-o", decoded.path, "-k", key)) {
                    val percent = ((decoded.length() * 99L) / expected).toInt().coerceIn(0, 99)
                    if (percent > lastDecryptPercent) {
                        lastDecryptPercent = percent
                        progress(DownloadPhase.DECRYPTING_IMAGE, percent)
                    }
                }
                check(decoded.length() > 0) { context.getString(R.string.firmware_decrypt_failed) }
                progress(DownloadPhase.DECRYPTING_IMAGE, 100)
                source.delete()
            }
            var volume = decoded
            if (decoded.length() >= 512 && signature(decoded, decoded.length() - 512, 4) == "koly") {
                progress(DownloadPhase.EXPANDING_DMG, null)
                val listing = tool.run("firmware_dmg", listOf("-l", decoded.path))
                val partitions = Regex("(?m)^\\s*partition (\\d+):.*Apple_HFSX?").findAll(listing).map { it.groupValues[1] }.toList()
                require(partitions.size == 1) { context.getString(R.string.firmware_no_unique_hfs_partition) }
                volume = File(work, "system.hfs")
                var lastDmgPercent = 0
                progress(DownloadPhase.EXPANDING_DMG, 0)
                tool.run("firmware_dmg", listOf("-p", partitions.single(), decoded.path, volume.path)) {
                    val percent = tool.readDmgPercent()?.coerceIn(0, 99) ?: return@run
                    if (percent > lastDmgPercent) {
                        lastDmgPercent = percent
                        progress(DownloadPhase.EXPANDING_DMG, percent)
                    }
                }
                progress(DownloadPhase.EXPANDING_DMG, 100)
                decoded.delete()
            }
            val magic = signature(volume, 1024, 2)
            require(magic == "H+" || magic == "HX") { context.getString(R.string.firmware_unsupported_hfs_format) }
            progress(DownloadPhase.UNPACKING_ROOTFS, null)
            FirmwareImporter(context).installPrepared(container, onValidated = {
                progress(DownloadPhase.EXTRACTING_LOGO, null)
                installLogo()
                check(!canceled()) { context.getString(R.string.firmware_preparation_paused) }
            }) { target ->
                tool.extract(volume, target) { percent -> progress(DownloadPhase.UNPACKING_ROOTFS, percent) }
                check(!canceled()) { context.getString(R.string.firmware_preparation_paused) }
            }
            progress(DownloadPhase.READY, null)
        } finally { PosixFiles.delete(work) }
    }

    private fun rootKey(container: Container, path: String): String {
        container.decryptionKey.takeIf { it.isNotEmpty() }?.let { return it }
        return componentKey(container, path)?.getString("key")
            ?.also { require(it.matches(Regex("[0-9a-fA-F]{72}"))) { context.getString(R.string.firmware_invalid_decryption_info) } }
            ?: error(context.getString(R.string.firmware_no_public_rootfs_key))
    }

    fun installLogo(container: Container, manifest: JSONObject, list: (String) -> List<String>,
        open: (String) -> InputStream?) {
        try {
            val board = FirmwareMetadata.models().first { it.identifier == container.device }.board.lowercase()
            val paths = matchingImages(manifest, container.device).map { it.optString("logo") }
                .filter { it.isNotEmpty() }.distinct()
            val path = paths.singleOrNull() ?: run {
                // Restore.plist on early devices has no BuildIdentities.
                val prefix = "Firmware/all_flash/all_flash.$board.production/"
                list(prefix).singleOrNull {
                    it.startsWith(prefix + "applelogo") && (it.endsWith(".img2") || it.endsWith(".img3"))
                } ?: return
            }
            require(path.split('/').none { it.isEmpty() || it == "." || it == ".." }) {
                context.getString(R.string.firmware_invalid_image_path)
            }
            val bytes = PosixFiles.readLimited(context, open(path) ?: return, 8 * 1024 * 1024)
            val image = AppleLogo.decode(context, bytes) {
                val entry = componentKey(container, path) ?: error(context.getString(R.string.firmware_no_logo_decryption_info))
                entry.getString("key") to entry.getString("iv")
            }
            ContainerLogo(context, repository.home(container)).install(
                Bitmap.createBitmap(image.pixels, image.width, image.height, Bitmap.Config.ARGB_8888))
        } catch (error: Exception) {
            Log.w("FirmwarePreparation", "Could not extract firmware logo; falling back to built-in image", error)
        }
    }

    private val keyCache = mutableMapOf<String, List<JSONObject>>()

    private fun componentKey(container: Container, path: String): JSONObject? {
        val id = "${container.device}/${container.build}"
        val keys = keyCache.getOrPut(id) { fetchKeys(id) }
        return keys.firstOrNull { it.optString("filename") == path }
            ?: keys.singleOrNull { it.optString("filename") == path.substringAfterLast('/') }
    }

    private fun fetchKeys(id: String): List<JSONObject> {
        val url = URL("https://api.ipsw.me/v4/keys/ipsw/$id")
        val connection = url.openConnection() as HttpURLConnection
        connection.connectTimeout = 15000
        connection.readTimeout = 30000
        try {
            check(connection.responseCode == 200) { context.getString(R.string.firmware_fetch_keys_failed) }
            val json = JSONObject(connection.inputStream.use { PosixFiles.readLimited(context, it, 4 * 1024 * 1024) }.toString(Charsets.UTF_8))
            val keys = json.getJSONArray("keys")
            return (0 until keys.length()).map { keys.getJSONObject(it) }
        } finally { connection.disconnect() }
    }

    private fun signature(file: File, offset: Long, size: Int): String = RandomAccessFile(file, "r").use {
        if (offset < 0 || offset + size > it.length()) return@use ""
        it.seek(offset)
        val bytes = ByteArray(size)
        it.readFully(bytes)
        bytes.toString(Charsets.US_ASCII)
    }
    companion object { private const val RESERVE = 64L * 1024 * 1024 }
}
