package com.remixer_dec.texture.core

data class DdsInfo(
    val width: Int,
    val height: Int,
    val mipCount: Int,
    val arraySize: Int,
    val faceCount: Int,
    val format: String,
    val payloadOffset: Int,
    val bitsPerPixel: Int,
    val redMask: Int,
    val greenMask: Int,
    val blueMask: Int,
    val alphaMask: Int,
    val rowPitch: Int,
) {
    val textureCount: Int get() = arraySize * faceCount
    val isUncompressedRgb: Boolean get() = bitsPerPixel == 24 || bitsPerPixel == 32
}

object DdsInspector {
    private const val DDS_HEADER_BYTES = 128
    private const val DDS_DX10_HEADER_BYTES = 20
    private const val PIXEL_FORMAT_RGB = 0x40
    private const val CAPS2_CUBEMAP = 0x200

    fun inspect(bytes: ByteArray): DdsInfo {
        require(bytes.size >= DDS_HEADER_BYTES && bytes.ascii(0, 4) == "DDS ") { "input is not a DDS file" }
        require(bytes.i32(4) == 124 && bytes.i32(76) == 32) { "DDS header is malformed" }
        val height = bytes.i32(12)
        val width = bytes.i32(16)
        val mipCount = bytes.i32(28).coerceAtLeast(1)
        require(width > 0 && height > 0 && width.toLong() * height <= MAX_PIXELS) {
            "DDS dimensions exceed the harness limit"
        }
        val pixelFlags = bytes.i32(80)
        val fourCc = bytes.ascii(84, 4)
        val hasDx10 = fourCc == "DX10"
        val payloadOffset = DDS_HEADER_BYTES + if (hasDx10) DDS_DX10_HEADER_BYTES else 0
        require(bytes.size >= payloadOffset) { "DDS DX10 header is truncated" }
        val arraySize = if (hasDx10) bytes.i32(140).coerceAtLeast(1) else 1
        val faceCount = if ((bytes.i32(112) and CAPS2_CUBEMAP) != 0) 6 else 1
        require(arraySize <= MAX_TEXTURES && arraySize * faceCount <= MAX_TEXTURES) {
            "DDS texture count exceeds the harness limit"
        }
        val bitsPerPixel = bytes.i32(88)
        val format = when {
            hasDx10 -> "DXGI_${bytes.i32(128)}"
            fourCc.any { it.code != 0 } -> fourCc.trimEnd('\u0000', ' ')
            (pixelFlags and PIXEL_FORMAT_RGB) != 0 -> "RGB$bitsPerPixel"
            else -> "UNKNOWN"
        }
        val minimumRowBytes = ((width.toLong() * bitsPerPixel + 7L) / 8L).toInt()
        val declaredPitch = bytes.i32(20)
        val rowPitch = if ((pixelFlags and PIXEL_FORMAT_RGB) != 0 && declaredPitch >= minimumRowBytes) {
            declaredPitch
        } else {
            minimumRowBytes
        }
        return DdsInfo(
            width = width,
            height = height,
            mipCount = mipCount,
            arraySize = arraySize,
            faceCount = faceCount,
            format = format,
            payloadOffset = payloadOffset,
            bitsPerPixel = bitsPerPixel,
            redMask = bytes.i32(92),
            greenMask = bytes.i32(96),
            blueMask = bytes.i32(100),
            alphaMask = bytes.i32(104),
            rowPitch = rowPitch,
        )
    }

    fun selections(info: DdsInfo): List<TextureSelection> = List(info.textureCount) { index ->
        val label = when {
            info.faceCount == 6 && info.arraySize > 1 -> "Array ${index / 6}, face ${index % 6}"
            info.faceCount == 6 -> "Cube face ${index % 6}"
            info.arraySize > 1 -> "Array layer $index"
            else -> "Texture 0"
        }
        TextureSelection(index, label, info.width, info.height, info.mipCount, info.format)
    }

    /** Returns mip 0 exactly as stored for the legacy BC1/2/3 DDS formats. */
    fun legacyBcBaseLevel(bytes: ByteArray, info: DdsInfo = inspect(bytes)): ByteArray {
        val bytesPerBlock = when (info.format) {
            "DXT1" -> 8
            "DXT3", "DXT5" -> 16
            else -> throw IllegalArgumentException("DDS format ${info.format} is not legacy BC1/2/3")
        }
        val byteCount = ((info.width + 3L) / 4L) * ((info.height + 3L) / 4L) * bytesPerBlock
        require(byteCount <= Int.MAX_VALUE && info.payloadOffset.toLong() + byteCount <= bytes.size) {
            "DDS base BC level is truncated"
        }
        return bytes.copyOfRange(info.payloadOffset, info.payloadOffset + byteCount.toInt())
    }

    private fun ByteArray.i32(offset: Int): Int {
        require(offset >= 0 && offset + 4 <= size) { "DDS header is truncated" }
        return (this[offset].toInt() and 0xff) or
            ((this[offset + 1].toInt() and 0xff) shl 8) or
            ((this[offset + 2].toInt() and 0xff) shl 16) or
            ((this[offset + 3].toInt() and 0xff) shl 24)
    }

    private fun ByteArray.ascii(offset: Int, length: Int): String {
        require(offset >= 0 && offset + length <= size) { "DDS header is truncated" }
        return String(this, offset, length, Charsets.US_ASCII)
    }

    private const val MAX_PIXELS = 67_108_864L
    private const val MAX_TEXTURES = 2048
}
