package com.xxiao.ilemu.firmware

import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.Adler32
import javax.crypto.Cipher
import javax.crypto.spec.IvParameterSpec
import javax.crypto.spec.SecretKeySpec

/** Decode legacy 8900/IMG2, IMG3 and raw iBootIm startup images. */
internal object AppleLogo {
    data class Image(val width: Int, val height: Int, val pixels: IntArray)

    fun decode(bytes: ByteArray, keys: () -> Pair<String, String>): Image {
        require(bytes.size >= 20)
        val input = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        when (input.getInt(0)) {
            0x30303938 -> return decode8900(input)
            0x496d6732 -> return decodeImg2(bytes)
            0x496d6733 -> return decodeImg3(input, keys)
            else -> return decodeImage(bytes)
        }
    }

    private fun decode8900(input: ByteBuffer): Image {
        val length = input.getInt(12)
        require(length in 1024..input.capacity() - 2048) { "8900 镜像长度无效" }
        val payload = ByteArray(length)
        input.position(2048)
        input.get(payload)
        when (input.get(7).toInt()) {
            3 -> {
                require(length % 16 == 0)
                // Apple's 8900 format uses the fixed 0x837 key and a zero IV.
                // See https://github.com/planetbeing/xpwn/blob/master/includes/xpwn/8900.h
                decrypt(payload, hex("188458A6D15034DFE386F23B61D43774"), ByteArray(16))
            }
            4 -> Unit // Unencrypted 1.0 firmware
            else -> error("不支持的 8900 镜像格式")
        }
        return decodeImg2(payload)
    }

    private fun decodeImg2(bytes: ByteArray): Image {
        require(bytes.size >= 1024)
        val header = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
        require(header.getInt(0) == 0x496d6732 && header.getInt(4) == 0x6c6f676f) { "IMG2 不是启动 Logo" }
        val padded = header.getInt(16)
        val length = header.getInt(20)
        require(padded in 64..bytes.size - 1024 && length in 64..padded) { "IMG2 长度无效" }
        return decodeImage(bytes.copyOfRange(1024, 1024 + length))
    }

    private fun decodeImg3(input: ByteBuffer, keys: () -> Pair<String, String>): Image {
        require(input.getInt(4) == input.capacity()) { "IMG3 长度不符" }
        input.position(20)
        while (input.remaining() >= 12) {
            val type = input.int
            val size = input.int
            val length = input.int
            require(size >= 12 && size - 12 <= input.remaining() && length in 0..size - 12)
            if (type == 0x44415441) { // DATA
                val payload = ByteArray(size - 12)
                input.get(payload)
                if (!isImage(payload)) {
                    val (key, iv) = keys()
                    decrypt(payload, hex(key), hex(iv))
                }
                return decodeImage(payload.copyOf(length))
            }
            input.position(input.position() + size - 12)
        }
        error("IMG3 缺少 Logo 数据")
    }

    private fun decrypt(payload: ByteArray, key: ByteArray, iv: ByteArray) {
        val cipher = Cipher.getInstance("AES/CBC/NoPadding")
        cipher.init(Cipher.DECRYPT_MODE, SecretKeySpec(key, "AES"), IvParameterSpec(iv))
        // Some IMG3 versions include the last encrypted block in tag padding.
        cipher.doFinal(payload, 0, payload.size / 16 * 16, payload, 0)
    }

    private fun hex(text: String): ByteArray {
        require(text.length in listOf(32, 48, 64))
        return ByteArray(text.length / 2) { text.substring(it * 2, it * 2 + 2).toInt(16).toByte() }
    }

    private fun isImage(data: ByteArray) = data.size >= 64 && String(data, 0, 8, Charsets.US_ASCII) == "iBootIm\u0000"

    private fun decodeImage(data: ByteArray): Image {
        require(isImage(data))
        val header = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
        val checksum = header.getInt(8)
        if (checksum != 0) {
            val actual = Adler32().apply { update(data, 12, data.size - 12) }
            require(actual.value.toInt() == checksum) { "Logo 校验失败" }
        }
        require(header.getInt(12) == 0x6c7a7373) // lzss
        val stride = when (header.getInt(16)) {
            0x67726579 -> 2 // grey
            0x61726762 -> 4 // argb
            else -> error("不支持的 Logo 颜色格式")
        }
        val width = header.getShort(20).toInt()
        val height = header.getShort(22).toInt()
        require(width in 1..4096 && height in 1..4096 && width * height <= 4 * 1024 * 1024)
        val raw = expand(data, width * height * stride)
        fun channel(i: Int) = raw[i].toInt() and 255
        return Image(width, height, IntArray(width * height) { index ->
            val i = index * stride
            val alpha = 255 - channel(i + stride - 1)
            val rgb = if (stride == 2) channel(i) * 0x010101
                else (channel(i + 2) shl 16) or (channel(i + 1) shl 8) or channel(i)
            (alpha shl 24) or rgb
        })
    }

    private fun expand(data: ByteArray, size: Int): ByteArray {
        val window = ByteArray(4096) { 0x20 }
        var cursor = 4096 - 18
        var source = 64
        val output = ByteArray(size)
        var count = 0
        fun next(): Int {
            require(source < data.size) { "Logo 数据不完整" }
            return data[source++].toInt() and 255
        }
        fun put(value: Byte) {
            output[count++] = value
            window[cursor] = value
            cursor = (cursor + 1) and 4095
        }
        while (count < size) {
            val flags = next()
            for (bit in 0..7) {
                if (count == size) break
                if (flags and (1 shl bit) != 0) put(next().toByte())
                else {
                    val low = next()
                    val high = next()
                    val offset = low or ((high and 0xf0) shl 4)
                    val length = (high and 15) + 3
                    require(length <= size - count)
                    repeat(length) { put(window[(offset + it) and 4095]) }
                }
            }
        }
        return output
    }
}
