package com.remixer_dec.texture.core

import java.nio.ByteBuffer
import java.nio.ByteOrder

internal object NativeRetexcon {
    init {
        System.loadLibrary("texture_lab")
    }

    private external fun nativeConvert(inputPath: String, target: Int, quality: Int): ByteArray
    private external fun nativeDecode(inputPath: String): ByteArray
    private external fun nativeHasArmAstc(): Boolean
    private external fun nativeImplementationName(): String
    private external fun nativeLoadPlugin(path: String): String
    private external fun nativeResetPlugin()

    val implementationName: String get() = nativeImplementationName()
    val hasArmAstc: Boolean get() = nativeHasArmAstc()

    fun loadPlugin(path: String): String = nativeLoadPlugin(path)

    fun resetPlugin() = nativeResetPlugin()

    fun convert(inputPath: String, target: Int, quality: Int): List<GpuMipLevel> {
        val data = nativeConvert(inputPath, target, quality)
        val input = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
        requireMagic(input, "TCV1")
        require(readInt(input, "target") == target) { "native result target does not match the request" }
        val count = readInt(input, "mip count")
        require(count in 1..32) { "native result mip count is invalid" }
        val levels = List(count) { level ->
            val width = readInt(input, "mip width")
            val height = readInt(input, "mip height")
            val size = readInt(input, "mip byte count")
            require(width > 0 && height > 0 && size > 0 && size <= input.remaining()) {
                "native mip metadata is invalid"
            }
            GpuMipLevel(level, width, height, ByteArray(size).also { input.get(it) })
        }
        require(!input.hasRemaining()) { "native result contains trailing bytes" }
        return levels
    }

    fun decode(inputPath: String): RgbaImage {
        val data = nativeDecode(inputPath)
        val input = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
        requireMagic(input, "TDR1")
        val width = readInt(input, "decoded width")
        val height = readInt(input, "decoded height")
        val expected = width.toLong() * height.toLong() * 4L
        require(width > 0 && height > 0 && expected == input.remaining().toLong()) {
            "native decoded image size is invalid"
        }
        return RgbaImage(width, height, ByteArray(input.remaining()).also { input.get(it) })
    }

    private fun requireMagic(input: ByteBuffer, expected: String) {
        require(input.remaining() >= 4) { "native result is truncated" }
        val actual = ByteArray(4).also { input.get(it) }.toString(Charsets.US_ASCII)
        require(actual == expected) { "native result has invalid magic" }
    }

    private fun readInt(input: ByteBuffer, label: String): Int {
        require(input.remaining() >= 4) { "native result is truncated at $label" }
        return input.int
    }
}
