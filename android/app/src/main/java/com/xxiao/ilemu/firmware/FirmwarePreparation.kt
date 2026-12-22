package com.xxiao.ilemu.firmware

import android.content.Context
import android.graphics.Bitmap
import android.util.Log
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

    fun prepare(container: Container, archive: File, canceled: () -> Boolean, progress: (String, Int?) -> Unit) {
        ZipFile(archive).use { zip ->
            val entry = zip.getEntry("BuildManifest.plist") ?: zip.getEntry("Restore.plist") ?: error("IPSW 缺少固件 plist")
            val manifest = FirmwareMetadata.document(zip.getInputStream(entry))
            val path = rootImage(manifest, container.device)
            val image = zip.getEntry(path) ?: error("IPSW 缺少 plist 指定的系统镜像：$path")
            prepareImage(container, manifest, image.size, { zip.getInputStream(image) }, canceled, progress) {
                installArchiveLogo(container, manifest, zip)
            }
        }
    }

    fun recoverLogo(container: Container) {
        val archive = DownloadedFirmwareStore(context).firmwareFile(container)?.takeIf { it.isFile }
            ?: error("未找到已下载的固件文件")
        val lockName = archive.name
        check(DownloadedFirmwareStore.reserve(lockName)) { "固件文件正在使用中，请稍候" }
        try {
            ZipFile(archive).use { zip ->
                val entry = zip.getEntry("BuildManifest.plist") ?: zip.getEntry("Restore.plist") ?: error("IPSW 缺少固件 plist")
                val manifest = FirmwareMetadata.document(zip.getInputStream(entry))
                val identity = FirmwareMetadata.identity(manifest)
                require(identity.accepts(container.device) && identity.build == container.build) { "固件与容器不符" }
                installArchiveLogo(container, manifest, zip)
                check(ContainerLogo(repository.home(container), archive).firmware.isFile) { "未能提取固件 Logo，请检查网络或固件格式" }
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
        require(paths.size == 1) { "plist 未能为所选设备确定唯一系统镜像" }
        return paths.single().also { path ->
            require(!path.startsWith('/') && path.split('/').none { it.isEmpty() || it == ".." || it == "." }) { "固件镜像路径无效" }
        }
    }

    fun prepareImage(container: Container, manifest: JSONObject, size: Long, open: () -> InputStream,
        canceled: () -> Boolean = { false }, progress: (String, Int?) -> Unit = { _, _ -> }, installLogo: () -> Unit) {
        val identity = FirmwareMetadata.identity(manifest)
        require(identity.accepts(container.device)) { "固件目标设备与容器不符" }
        val work = File(repository.home(container), "preparation")
        PosixFiles.delete(work)
        check(work.mkdirs())
        val tool = FirmwareTools(context, work, canceled)
        try {
            progress("提取系统镜像", if (size > 0) 0 else null)
            val source = File(work, "system.dmg")
            require(size >= 0 && work.usableSpace > size + RESERVE) { "系统镜像所需空间不足" }
            var written = 0L
            var lastCopyPercent = -1
            open().use { input -> source.outputStream().use { output ->
                val buffer = ByteArray(256 * 1024)
                while (true) {
                    check(!canceled()) { "已暂停固件准备" }
                    val count = input.read(buffer)
                    if (count < 0) break
                    check(work.usableSpace > count + RESERVE) { "存储空间不足" }
                    output.write(buffer, 0, count)
                    written += count
                    if (size > 0) {
                        val percent = ((written * 100L) / size).toInt().coerceIn(0, 100)
                        if (percent != lastCopyPercent) {
                            lastCopyPercent = percent
                            progress("提取系统镜像", percent)
                        }
                    }
                }
            } }
            var decoded = source
            if (signature(source, 0, 8) == "encrcdsa" || signature(source, (source.length() - 8).coerceAtLeast(0), 8) == "cdsaencr") {
                progress("获取系统镜像解密信息", null)
                val key = rootKey(container, rootImage(manifest, container.device))
                val expected = (source.length() - 4096L).coerceAtLeast(1L)
                var lastDecryptPercent = 0
                progress("解密系统镜像", 0)
                decoded = File(work, "decrypted.dmg")
                tool.run("firmware_decrypt", listOf("-i", source.path, "-o", decoded.path, "-k", key)) {
                    val percent = ((decoded.length() * 99L) / expected).toInt().coerceIn(0, 99)
                    if (percent > lastDecryptPercent) {
                        lastDecryptPercent = percent
                        progress("解密系统镜像", percent)
                    }
                }
                check(decoded.length() > 0) { "系统镜像解密失败" }
                progress("解密系统镜像", 100)
                source.delete()
            }
            var volume = decoded
            if (decoded.length() >= 512 && signature(decoded, decoded.length() - 512, 4) == "koly") {
                progress("展开 DMG 分区", null)
                val listing = tool.run("firmware_dmg", listOf("-l", decoded.path))
                val partitions = Regex("(?m)^\\s*partition (\\d+):.*Apple_HFSX?").findAll(listing).map { it.groupValues[1] }.toList()
                require(partitions.size == 1) { "系统镜像未包含唯一 HFS+ 系统分区" }
                volume = File(work, "system.hfs")
                var lastDmgPercent = 0
                progress("展开 DMG 分区", 0)
                tool.run("firmware_dmg", listOf("-p", partitions.single(), decoded.path, volume.path)) {
                    val percent = tool.readDmgPercent()?.coerceIn(0, 99) ?: return@run
                    if (percent > lastDmgPercent) {
                        lastDmgPercent = percent
                        progress("展开 DMG 分区", percent)
                    }
                }
                progress("展开 DMG 分区", 100)
                decoded.delete()
            }
            val magic = signature(volume, 1024, 2)
            require(magic == "H+" || magic == "HX") { "系统镜像不是工具支持的 HFS+ 格式" }
            progress("解包运行固件", null)
            FirmwareImporter(context).installPrepared(container, onValidated = {
                progress("提取启动 Logo", null)
                installLogo()
                check(!canceled()) { "已暂停固件准备" }
            }) { target ->
                tool.extract(volume, target) { percent -> progress("解包运行固件", percent) }
                check(!canceled()) { "已暂停固件准备" }
            }
            progress("固件已就绪", null)
        } finally { PosixFiles.delete(work) }
    }

    private fun rootKey(container: Container, path: String): String {
        container.decryptionKey.takeIf { it.isNotEmpty() }?.let { return it }
        return componentKey(container, path)?.getString("key")
            ?.also { require(it.matches(Regex("[0-9a-fA-F]{72}"))) { "解密信息无效" } }
            ?: error("此固件暂无公开系统镜像密钥；可在设置中填写 RootFS Key")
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
            require(path.split('/').none { it.isEmpty() || it == "." || it == ".." })
            val bytes = PosixFiles.readLimited(open(path) ?: return, 8 * 1024 * 1024)
            val image = AppleLogo.decode(bytes) {
                val entry = componentKey(container, path) ?: error("没有可用的 Logo 解密信息")
                entry.getString("key") to entry.getString("iv")
            }
            ContainerLogo(repository.home(container)).install(
                Bitmap.createBitmap(image.pixels, image.width, image.height, Bitmap.Config.ARGB_8888))
        } catch (error: Exception) {
            Log.w("FirmwarePreparation", "无法提取固件 Logo，将使用内置图像", error)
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
            check(connection.responseCode == 200) { "暂时无法获取解密信息；可在容器设置中填写公开的 RootFS Key 后重试" }
            val json = JSONObject(connection.inputStream.use { PosixFiles.readLimited(it, 4 * 1024 * 1024) }.toString(Charsets.UTF_8))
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
