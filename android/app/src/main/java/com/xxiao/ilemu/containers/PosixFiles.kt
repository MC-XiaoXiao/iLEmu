// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.containers

import android.content.Context
import com.xxiao.ilemu.R
import java.io.File
import java.io.InputStream
import java.io.ByteArrayOutputStream

internal object PosixFiles {
    fun delete(file: File) = FirmwareFiles.remove(file.path)
    fun readLimited(context: Context, input: InputStream, limit: Int): ByteArray = input.use {
        val output = ByteArrayOutputStream()
        val bytes = ByteArray(8192)
        while (true) {
            val count = it.read(bytes)
            if (count < 0) break
            require(output.size() + count <= limit) { context.getString(R.string.error_metadata_too_large) }
            output.write(bytes, 0, count)
        }
        output.toByteArray()
    }
}
