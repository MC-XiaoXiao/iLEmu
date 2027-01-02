// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu

import android.system.Os
import java.io.File
import java.io.FileOutputStream
import java.io.IOException

// Callers serialize writes per destination. Keep AtomicFile.openRead for
// recovery of legacy backups, but never rely on its unchecked finishWrite.
internal fun File.replaceCommitted(bytes: ByteArray) {
    val directory = requireNotNull(parentFile)
    if (!directory.isDirectory && !directory.mkdirs() && !directory.isDirectory) {
        throw IOException("Cannot create $directory")
    }
    val staging = File(directory, "$name.tmp")
    try {
        FileOutputStream(staging).use { output ->
            output.write(bytes)
            output.flush()
            output.fd.sync()
        }
        // Same-directory POSIX rename is atomic and throws on failure.
        Os.rename(staging.path, path)
        if (staging.exists() || !isFile || length() != bytes.size.toLong()) {
            throw IOException("Cannot verify replacement of $path")
        }
    } finally {
        staging.delete()
    }
}
