// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.containers

import android.content.ContentResolver
import android.content.Context
import android.graphics.Bitmap
import android.graphics.ImageDecoder
import android.net.Uri
import com.xxiao.ilemu.R
import java.io.File
import com.xxiao.ilemu.firmware.DeviceOption

internal class ContainerLogo(context: Context, private val home: File, private val firmwareArchive: File? = null) {
    private val context = context.applicationContext
    val firmware = File(home, "firmware-logo.png")
    val custom = File(home, "custom-logo.png")
    val canRecover get() = !firmware.isFile && firmwareArchive?.isFile == true
    val active get() = custom.takeIf { it.isFile } ?: firmware.takeIf { it.isFile }

    data class Preview(val summary: String, val canReset: Boolean, val thumbnail: Result<Bitmap?>)

    fun preview(ready: Boolean, model: DeviceOption?, size: Int): Preview {
        val customLogo = custom.isFile
        val summary = when {
            customLogo -> context.getString(R.string.container_logo_custom)
            firmware.isFile -> context.getString(R.string.container_logo_firmware)
            ready -> context.getString(R.string.container_logo_builtin)
            else -> context.getString(R.string.container_logo_auto_extract)
        }
        return Preview(summary, customLogo || (ready && canRecover), runCatching { model?.let { thumbnail(it, size) } })
    }

    private fun thumbnail(model: DeviceOption, size: Int): Bitmap {
        val pixels = FirmwareFiles.logoPreview(model.identifier, active?.path)
        // Trim the black panel margins so small boot images remain legible.
        var left = model.width
        var right = -1
        var top = model.height
        var bottom = -1
        for (y in 0 until model.height) {
            for (x in 0 until model.width) {
                if (pixels[y * model.width + x] == android.graphics.Color.BLACK) continue
                left = minOf(left, x)
                right = maxOf(right, x)
                top = minOf(top, y)
                bottom = y
            }
        }
        if (right < left) return Bitmap.createBitmap(1, 1, Bitmap.Config.ARGB_8888)
        val width = right - left + 1
        val height = bottom - top + 1
        val image = Bitmap.createBitmap(pixels, top * model.width + left, model.width,
            width, height, Bitmap.Config.ARGB_8888)
        val scale = size.toFloat() / maxOf(width, height)
        return Bitmap.createScaledBitmap(image, (width * scale).toInt().coerceAtLeast(1),
            (height * scale).toInt().coerceAtLeast(1), true).also { if (it !== image) image.recycle() }
    }

    fun reset() {
        check(!custom.exists() || custom.delete()) { context.getString(R.string.container_logo_reset_failed) }
    }

    fun select(resolver: ContentResolver, uri: Uri, width: Int, height: Int) {
        val bitmap = ImageDecoder.decodeBitmap(ImageDecoder.createSource(resolver, uri)) { decoder, info, _ ->
            val size = info.size
            val scale = minOf(1.0, width.toDouble() / size.width, height.toDouble() / size.height)
            decoder.setTargetSize((size.width * scale).toInt().coerceAtLeast(1), (size.height * scale).toInt().coerceAtLeast(1))
            decoder.allocator = ImageDecoder.ALLOCATOR_SOFTWARE
        }
        save(custom, bitmap)
    }

    fun install(bitmap: Bitmap) = save(firmware, bitmap)

    private fun save(target: File, bitmap: Bitmap) {
        val temp = File(home, target.name + ".tmp")
        try {
            check(home.isDirectory || home.mkdirs()) { context.getString(R.string.container_logo_save_failed) }
            temp.outputStream().use {
                check(bitmap.compress(Bitmap.CompressFormat.PNG, 100, it)) { context.getString(R.string.container_logo_save_failed) }
            }
            check(temp.renameTo(target)) { context.getString(R.string.container_logo_save_failed) }
        } finally {
            temp.delete()
            bitmap.recycle()
        }
    }
}
