package com.remixer_dec.texture.core

fun main() {
    val dds = rgbaDds(
        2,
        2,
        intArrayOf(
            0xffff0000.toInt(),
            0xff00ff00.toInt(),
            0xff0000ff.toInt(),
            0x80ffffff.toInt(),
        ),
    )
    val info = DdsInspector.inspect(dds)
    check(info.width == 2 && info.height == 2 && info.mipCount == 1)
    check(info.format == "RGB32" && info.isUncompressedRgb)

    val adapter = RgbaDdsSmokeReencoder()
    val selection = adapter.inspectDds(dds).single()
    val target = adapter.targets(dds, selection).single()
    val reference = adapter.decodeReference(dds, selection, target)
    check(reference.pixels.contentEquals(byteArrayOf(
        0xff.toByte(), 0, 0, 0xff.toByte(),
        0, 0xff.toByte(), 0, 0xff.toByte(),
        0, 0, 0xff.toByte(), 0xff.toByte(),
        0xff.toByte(), 0xff.toByte(), 0xff.toByte(), 0x80.toByte(),
    )))

    val output = adapter.reencode(dds, selection, target, ReencodeOptions())
    check(output.texture.format.name == "RGBA8")
    check(output.texture.levels.single().bytes.contentEquals(reference.pixels))
    check(Similarity.compare(reference, reference).ratio == 1.0)

    val changed = RgbaImage(2, 2, reference.pixels.copyOf().also { it[0] = 0 })
    val metrics = Similarity.compare(reference, changed)
    check(metrics.ratio < 1.0 && metrics.exactPixelRatio == 0.75 && metrics.maxChannelError == 255)
    check(metrics.channelMeanAbsoluteError.contentEquals(doubleArrayOf(63.75, 0.0, 0.0, 0.0)))
    check(metrics.channelMaxError.contentEquals(intArrayOf(255, 0, 0, 0)))
    check(runCatching { DdsInspector.inspect(ByteArray(128)) }.isFailure)

    val bc1Payload = ByteArray(32) { (it * 7).toByte() }
    val bc1 = legacyBcDds(7, 5, "DXT1", bc1Payload)
    check(DdsInspector.legacyBcBaseLevel(bc1).contentEquals(bc1Payload))
    check(runCatching { DdsInspector.legacyBcBaseLevel(bc1.copyOf(bc1.size - 1)) }.isFailure)
}

private fun legacyBcDds(width: Int, height: Int, fourCc: String, payload: ByteArray): ByteArray {
    check(fourCc.length == 4)
    val bytes = ByteArray(128 + payload.size)
    bytes[0] = 'D'.code.toByte()
    bytes[1] = 'D'.code.toByte()
    bytes[2] = 'S'.code.toByte()
    bytes[3] = ' '.code.toByte()
    bytes.putInt(4, 124)
    bytes.putInt(12, height)
    bytes.putInt(16, width)
    bytes.putInt(28, 1)
    bytes.putInt(76, 32)
    bytes.putInt(80, 0x4)
    fourCc.forEachIndexed { index, character -> bytes[84 + index] = character.code.toByte() }
    payload.copyInto(bytes, 128)
    return bytes
}

private fun rgbaDds(width: Int, height: Int, pixels: IntArray): ByteArray {
    check(pixels.size == width * height)
    val bytes = ByteArray(128 + pixels.size * 4)
    bytes[0] = 'D'.code.toByte()
    bytes[1] = 'D'.code.toByte()
    bytes[2] = 'S'.code.toByte()
    bytes[3] = ' '.code.toByte()
    bytes.putInt(4, 124)
    bytes.putInt(12, height)
    bytes.putInt(16, width)
    bytes.putInt(20, width * 4)
    bytes.putInt(28, 1)
    bytes.putInt(76, 32)
    bytes.putInt(80, 0x41)
    bytes.putInt(88, 32)
    bytes.putInt(92, 0x00ff0000)
    bytes.putInt(96, 0x0000ff00)
    bytes.putInt(100, 0x000000ff)
    bytes.putInt(104, 0xff000000.toInt())
    pixels.forEachIndexed { index, pixel -> bytes.putInt(128 + index * 4, pixel) }
    return bytes
}

private fun ByteArray.putInt(offset: Int, value: Int) {
    this[offset] = value.toByte()
    this[offset + 1] = (value ushr 8).toByte()
    this[offset + 2] = (value ushr 16).toByte()
    this[offset + 3] = (value ushr 24).toByte()
}
