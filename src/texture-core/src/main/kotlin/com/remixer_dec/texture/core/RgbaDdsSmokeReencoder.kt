package com.remixer_dec.texture.core

/** Validates the harness before the real compressed-texture reencoder is connected. */
class RgbaDdsSmokeReencoder : TextureReencoder {
    override val implementationName = "RGBA DDS smoke adapter"

    override fun inspectDds(ddsBytes: ByteArray): List<TextureSelection> =
        DdsInspector.selections(DdsInspector.inspect(ddsBytes))

    override fun targets(ddsBytes: ByteArray, selection: TextureSelection): List<ReencodeTarget> {
        val info = DdsInspector.inspect(ddsBytes)
        return if (info.isUncompressedRgb && info.textureCount == 1) {
            listOf(ReencodeTarget(TARGET_RGBA8, "RGBA8 passthrough (harness smoke test)"))
        } else {
            emptyList()
        }
    }

    override fun decodeSource(ddsBytes: ByteArray, selection: TextureSelection): RgbaImage =
        decodeBaseLevel(ddsBytes, DdsInspector.inspect(ddsBytes), selection)

    override fun decodeReference(
        ddsBytes: ByteArray,
        selection: TextureSelection,
        target: ReencodeTarget,
    ): RgbaImage {
        require(target.id == TARGET_RGBA8) { "unsupported smoke-test target" }
        return decodeSource(ddsBytes, selection)
    }

    override fun reencode(
        ddsBytes: ByteArray,
        selection: TextureSelection,
        target: ReencodeTarget,
        options: ReencodeOptions,
    ): ReencodedTexture {
        require(target.id == TARGET_RGBA8) { "unsupported smoke-test target" }
        val image = decodeReference(ddsBytes, selection, target)
        return ReencodedTexture(
            texture = GpuTexture(
                format = GpuFormat("RGBA8", GL_RGBA, compressed = false),
                levels = listOf(GpuMipLevel(0, image.width, image.height, image.pixels.copyOf())),
            ),
            container = "raw",
            encodedBytes = image.pixels.size.toLong(),
            attributes = mapOf("adapter" to "smoke-test-only"),
        )
    }

    private fun decodeBaseLevel(bytes: ByteArray, info: DdsInfo, selection: TextureSelection): RgbaImage {
        require(selection.index == 0 && info.textureCount == 1) {
            "the smoke adapter supports one 2D texture only"
        }
        require(info.isUncompressedRgb) { "the smoke adapter supports RGB24/RGBA32 DDS only" }
        val required = info.payloadOffset.toLong() + info.rowPitch.toLong() * info.height
        require(required <= bytes.size) { "DDS base level is truncated" }
        val bytesPerPixel = info.bitsPerPixel / 8
        val output = ByteArray(info.width * info.height * 4)
        for (y in 0 until info.height) {
            for (x in 0 until info.width) {
                val sourceOffset = info.payloadOffset + y * info.rowPitch + x * bytesPerPixel
                var packed = 0L
                for (byteIndex in 0 until bytesPerPixel) {
                    packed = packed or ((bytes[sourceOffset + byteIndex].toLong() and 0xffL) shl (byteIndex * 8))
                }
                val outputOffset = (y * info.width + x) * 4
                output[outputOffset] = unpack(packed, info.redMask).toByte()
                output[outputOffset + 1] = unpack(packed, info.greenMask).toByte()
                output[outputOffset + 2] = unpack(packed, info.blueMask).toByte()
                output[outputOffset + 3] = if (info.alphaMask == 0) 0xff.toByte()
                else unpack(packed, info.alphaMask).toByte()
            }
        }
        return RgbaImage(info.width, info.height, output)
    }

    private fun unpack(value: Long, maskValue: Int): Int {
        val mask = maskValue.toLong() and 0xffffffffL
        if (mask == 0L) return 0
        val shift = java.lang.Long.numberOfTrailingZeros(mask)
        val maximum = mask ushr shift
        return (((value and mask) ushr shift) * 255L / maximum).toInt()
    }

    private companion object {
        const val TARGET_RGBA8 = "rgba8-smoke"
        const val GL_RGBA = 0x1908
    }
}
