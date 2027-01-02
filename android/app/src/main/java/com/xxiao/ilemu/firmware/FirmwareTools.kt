// SPDX-License-Identifier: GPL-3.0-or-later
package com.xxiao.ilemu.firmware

import android.content.Context
import com.xxiao.ilemu.R
import com.xxiao.ilemu.containers.RootfsArchive
import java.io.File
import java.io.FilterInputStream
import java.io.InputStream
import java.io.RandomAccessFile
import java.util.concurrent.TimeUnit

internal class FirmwareTools(context: Context, private val work: File, private val canceled: () -> Boolean) {
    private val context = context.applicationContext
    private val libraries = File(this.context.applicationInfo.nativeLibraryDir)
    private val errorLog = File(work, "tool-error.log")

    private fun launch(tool: String, arguments: List<String>, output: File? = null): Process {
        val executable = File(libraries, "lib$tool.so")
        check(executable.canExecute()) { context.getString(R.string.firmware_tool_not_installed, tool) }
        val builder = ProcessBuilder(listOf(executable.path) + arguments).directory(work)
            .redirectError(errorLog)
        if (output != null) builder.redirectOutput(output)
        return builder.start()
    }

    fun run(tool: String, arguments: List<String>, onTick: () -> Unit = {}): String {
        val output = File(work, "tool-output.log")
        // File redirection lets the OS own output lifetime when cancellation
        // kills a tool; no pipe-reader thread can escape with a close error.
        val process = launch(tool, arguments, output)
        try {
            await(process, onTick)
            // dmg2img reports its partition listing on stderr even on success.
            return (output.readText() + errorLog.readText()).takeLast(65536)
        } finally {
            process.destroyForcibly()
            process.waitFor()
        }
    }

    fun readDmgPercent(): Int? = runCatching {
        if (!errorLog.isFile) return null
        val tail = RandomAccessFile(errorLog, "r").use { raf ->
            val len = raf.length()
            if (len <= 0L) return null
            val size = minOf(len, 256L).toInt()
            raf.seek(len - size)
            val buf = ByteArray(size)
            raf.readFully(buf)
            String(buf, Charsets.US_ASCII)
        }
        DMG_PERCENT.findAll(tail).lastOrNull()?.groupValues?.get(1)?.toIntOrNull()?.coerceIn(0, 100)
    }.getOrNull()

    fun extract(volume: File, target: File, onProgress: (Int) -> Unit = {}) {
        val estimate = estimateHfsArchive(volume)
        val process = launch("firmware_hfstar", listOf("-e", "-s", "--rsrc-ext", ".ilemu-rsrc",
            "--format", "pax", "--options", "xattrheader=LIBARCHIVE", volume.path, "-"))
        try {
            RootfsArchive.extract(
                TarProgressInputStream(
                    process.inputStream,
                    canceled,
                    context.getString(R.string.firmware_preparation_paused),
                    estimate,
                    onProgress,
                ),
                target,
            )
            await(process)
            if (estimate != null) onProgress(100)
        } finally {
            process.destroyForcibly()
        }
    }

    private fun await(process: Process, onTick: () -> Unit = {}) {
        while (!process.waitFor(200, TimeUnit.MILLISECONDS)) {
            check(!canceled()) { context.getString(R.string.firmware_preparation_paused) }
            check(work.usableSpace > 64L * 1024 * 1024) { context.getString(R.string.error_insufficient_storage) }
            onTick()
        }
        check(process.exitValue() == 0) {
            val raw = runCatching { errorLog.readText().takeLast(16384) }.getOrDefault("")
            context.getString(R.string.firmware_tool_failed, process.exitValue(), cleanErrorOutput(raw).takeLast(4096))
        }
    }

    private data class HfsEstimate(val totalEntries: Long, val estimatedBytes: Long)

    private class TarProgressInputStream(
        input: InputStream,
        private val canceled: () -> Boolean,
        private val pausedMessage: String,
        private val estimate: HfsEstimate?,
        private val onProgress: (Int) -> Unit
    ) : FilterInputStream(input) {
        private val header = ByteArray(512)
        private var headerPos = 0
        private var remainingData = 0L
        private var totalBytes = 0L
        private var entriesDone = 0L
        private var syncLost = false
        private var lastPercent = -1
        private val single = ByteArray(1)

        init {
            if (estimate != null) emit(0)
        }

        override fun read(): Int {
            val n = read(single, 0, 1)
            return if (n < 0) -1 else single[0].toInt() and 0xff
        }

        override fun read(b: ByteArray, off: Int, len: Int): Int {
            check(!canceled()) { pausedMessage }
            val n = super.read(b, off, len)
            if (n > 0 && estimate != null) {
                totalBytes += n
                if (!syncLost) scan(b, off, n)
                updateProgress(estimate)
            }
            return n
        }

        private fun scan(b: ByteArray, off: Int, len: Int) {
            var pos = off
            val end = off + len
            while (pos < end) {
                if (remainingData > 0L) {
                    val skip = minOf(remainingData, (end - pos).toLong()).toInt()
                    pos += skip
                    remainingData -= skip
                    continue
                }
                val need = 512 - headerPos
                val take = minOf(need, end - pos)
                System.arraycopy(b, pos, header, headerPos, take)
                pos += take
                headerPos += take
                if (headerPos == 512) {
                    headerPos = 0
                    if (!isZeroBlock(header)) {
                        if (!hasUstarMagic(header)) {
                            syncLost = true
                            return
                        }
                        val type = header[156].toInt().toChar()
                        val size = parseTarSize(header)
                        if (size < 0L) {
                            syncLost = true
                            return
                        }
                        if (type != 'x' && type != 'g' && type != 'L' && type != 'K') {
                            entriesDone++
                        }
                        remainingData = ((size + 511L) / 512L) * 512L
                    }
                }
            }
        }

        private fun updateProgress(est: HfsEstimate) {
            val byteFraction = (totalBytes.toDouble() / est.estimatedBytes).coerceIn(0.0, 1.0)
            val fraction = if (syncLost) byteFraction else {
                val entryFraction = (entriesDone.toDouble() / est.totalEntries).coerceIn(0.0, 1.0)
                0.5 * entryFraction + 0.5 * byteFraction
            }
            val percent = (fraction * 99.0).toInt().coerceIn(0, 99)
            if (percent > lastPercent) emit(percent)
        }

        private fun emit(percent: Int) {
            lastPercent = percent
            onProgress(percent)
        }
    }

    companion object {
        private val DMG_PERCENT = Regex("(\\d{1,3})\\.\\d{2}%")

        private fun cleanErrorOutput(raw: String): String {
            val out = StringBuilder(raw.length)
            for (ch in raw) {
                if (ch == '\b') {
                    if (out.isNotEmpty() && out[out.length - 1] != '\n') out.deleteCharAt(out.length - 1)
                } else {
                    out.append(ch)
                }
            }
            return out.toString().trim()
        }

        private fun estimateHfsArchive(volume: File): HfsEstimate? = runCatching {
            if (volume.length() < 1536L) return null
            val header = ByteArray(512)
            RandomAccessFile(volume, "r").use { raf ->
                raf.seek(1024L)
                raf.readFully(header)
            }
            val sig = ((header[0].toInt() and 0xff) shl 8) or (header[1].toInt() and 0xff)
            if (sig != 0x482B && sig != 0x4858) return null
            fun u32(off: Int): Long =
                ((header[off].toLong() and 0xffL) shl 24) or
                ((header[off + 1].toLong() and 0xffL) shl 16) or
                ((header[off + 2].toLong() and 0xffL) shl 8) or
                (header[off + 3].toLong() and 0xffL)
            val fileCount = u32(32)
            val folderCount = u32(36)
            val blockSize = u32(40)
            val totalBlocks = u32(44)
            val freeBlocks = u32(48)
            if (blockSize == 0L || totalBlocks == 0L) return null
            val metaBlocks = u32(124) + u32(204) + u32(284) + u32(364) + u32(444)
            val usedBlocks = (totalBlocks - freeBlocks).coerceAtLeast(1L)
            val dataBlocks = (usedBlocks - metaBlocks).coerceAtLeast(usedBlocks / 2L).coerceAtLeast(1L)
            val totalEntries = (fileCount + folderCount + 1L).coerceAtLeast(1L)
            val estimatedBytes = (dataBlocks * blockSize + totalEntries * 1536L).coerceAtLeast(1L)
            HfsEstimate(totalEntries, estimatedBytes)
        }.getOrNull()

        private fun isZeroBlock(block: ByteArray): Boolean {
            for (byte in block) if (byte.toInt() != 0) return false
            return true
        }

        private fun hasUstarMagic(header: ByteArray): Boolean =
            header[257] == 'u'.code.toByte() &&
            header[258] == 's'.code.toByte() &&
            header[259] == 't'.code.toByte() &&
            header[260] == 'a'.code.toByte() &&
            header[261] == 'r'.code.toByte()

        private fun parseTarSize(header: ByteArray): Long {
            val first = header[124].toInt() and 0xff
            if ((first and 0x80) != 0) {
                var value = (first and 0x7f).toLong()
                for (i in 125 until 136) {
                    value = (value shl 8) or (header[i].toLong() and 0xffL)
                }
                return value
            }
            var value = 0L
            var seen = false
            for (i in 124 until 136) {
                val c = header[i].toInt() and 0xff
                if (c == 0 || c == ' '.code) {
                    if (seen) break else continue
                }
                if (c !in '0'.code..'7'.code) return -1L
                seen = true
                value = (value shl 3) or (c - '0'.code).toLong()
            }
            return value
        }
    }
}
