package com.remixer_dec.texture.core

data class TextureSelection(
    val index: Int,
    val label: String,
    val width: Int,
    val height: Int,
    val mipCount: Int,
    val sourceFormat: String,
)

data class ReencodeTarget(
    val id: String,
    val label: String,
    // ASTC-specific encoder settings. `modes` is the set of ReencodeMode wire
    // names this format accepts (raw/guided/transcode) and `threads` the
    // allowed worker counts with 0 meaning auto. Non-ASTC formats just expose
    // raw + a single auto entry, so the UI can drive one pair of spinners
    // regardless of the selected format.
    val modes: List<String> = listOf("raw"),
    val threads: List<Int> = listOf(0),
)

// Settings chosen alongside the output format. Values are the wire spellings
// accepted by the API (`mode=raw|guided|transcode`, `threads=auto|1|2|4|8`).
data class ReencodeOptions(
    val mode: String = "raw",
    val threads: Int = 0,
)

data class RgbaImage(
    val width: Int,
    val height: Int,
    val pixels: ByteArray,
) {
    init {
        require(width > 0 && height > 0) { "image dimensions must be positive" }
        require(pixels.size.toLong() == width.toLong() * height.toLong() * 4L) {
            "RGBA payload size does not match its dimensions"
        }
    }
}

data class GpuFormat(
    val name: String,
    val glInternalFormat: Int,
    val compressed: Boolean,
    val blockWidth: Int = 1,
    val blockHeight: Int = 1,
    val colorSpace: String = "linear",
    val glUploadFormat: Int = 0x1908,
    val glUploadType: Int = 0x1401,
    // Non-zero routes the compressed payload through Vulkan. Vulkan expands
    // mip 0 into an RGBA8 AHardwareBuffer which the current GLES context
    // imports as an EGLImage; glInternalFormat describes that GLES view.
    val vulkanSourceFormat: Int = 0,
) {
    init {
        require(blockWidth > 0 && blockHeight > 0) { "GPU block dimensions must be positive" }
        require(colorSpace == "linear" || colorSpace == "srgb") { "GPU color space must be linear or srgb" }
    }
}

data class GpuMipLevel(
    val level: Int,
    val width: Int,
    val height: Int,
    val bytes: ByteArray,
)

data class GpuTexture(
    val format: GpuFormat,
    val levels: List<GpuMipLevel>,
) {
    init {
        require(levels.isNotEmpty()) { "GPU texture must contain at least one mip level" }
        require(levels.map { it.level } == levels.indices.toList()) { "mip levels must be contiguous" }
        levels.forEachIndexed { index, level ->
            require(level.width > 0 && level.height > 0 && level.bytes.isNotEmpty()) {
                "mip level dimensions and payload must be non-empty"
            }
            if (index > 0) {
                val previous = levels[index - 1]
                require(level.width == (previous.width / 2).coerceAtLeast(1) &&
                    level.height == (previous.height / 2).coerceAtLeast(1)) {
                    "mip level dimensions must halve at each level"
                }
            }
        }
    }

    val width: Int get() = levels.first().width
    val height: Int get() = levels.first().height
}

data class ReencodedTexture(
    val texture: GpuTexture,
    val container: String,
    val encodedBytes: Long,
    val attributes: Map<String, String> = emptyMap(),
)

interface TextureReencoder {
    val implementationName: String

    fun inspectDds(ddsBytes: ByteArray): List<TextureSelection>

    fun targets(ddsBytes: ByteArray, selection: TextureSelection): List<ReencodeTarget>

    fun decodeSource(ddsBytes: ByteArray, selection: TextureSelection): RgbaImage

    /** Returns the expected post-sampling RGBA values for the selected target. */
    fun decodeReference(
        ddsBytes: ByteArray,
        selection: TextureSelection,
        target: ReencodeTarget,
    ): RgbaImage

    fun reencode(
        ddsBytes: ByteArray,
        selection: TextureSelection,
        target: ReencodeTarget,
        options: ReencodeOptions = ReencodeOptions(),
    ): ReencodedTexture
}

data class SimilarityMetrics(
    val ratio: Double,
    val exactPixelRatio: Double,
    val meanAbsoluteError: Double,
    val maxChannelError: Int,
    val channelMeanAbsoluteError: DoubleArray,
    val channelMaxError: IntArray,
)

data class TextureProcessingResult(
    val selection: TextureSelection,
    val target: ReencodeTarget,
    val reference: RgbaImage,
    val reencoded: ReencodedTexture,
    val decodeMs: Long = 0,
    val encodeMs: Long = 0,
)

object Similarity {
    fun compare(reference: RgbaImage, rendered: RgbaImage): SimilarityMetrics {
        require(reference.width == rendered.width && reference.height == rendered.height) {
            "reference and rendered dimensions differ"
        }
        var absoluteError = 0L
        var maxError = 0
        val channelAbsoluteError = LongArray(4)
        val channelMaxError = IntArray(4)
        var exactPixels = 0L
        var pixelExact = true
        for (index in reference.pixels.indices) {
            val channel = index and 3
            val error = kotlin.math.abs(
                (reference.pixels[index].toInt() and 0xff) -
                    (rendered.pixels[index].toInt() and 0xff),
            )
            absoluteError += error
            channelAbsoluteError[channel] += error.toLong()
            if (error > maxError) maxError = error
            if (error > channelMaxError[channel]) channelMaxError[channel] = error
            if (error != 0) pixelExact = false
            if (index % 4 == 3) {
                if (pixelExact) exactPixels++
                pixelExact = true
            }
        }
        val channels = reference.pixels.size.toDouble()
        val pixels = reference.width.toDouble() * reference.height.toDouble()
        return SimilarityMetrics(
            ratio = 1.0 - absoluteError / (channels * 255.0),
            exactPixelRatio = exactPixels / pixels,
            meanAbsoluteError = absoluteError / channels,
            maxChannelError = maxError,
            channelMeanAbsoluteError = DoubleArray(4) { channelAbsoluteError[it] / pixels },
            channelMaxError = channelMaxError,
        )
    }
}

class TextureProcessor(private val reencoder: TextureReencoder) {
    val implementationName: String get() = reencoder.implementationName

    fun inspect(ddsBytes: ByteArray): List<TextureSelection> = reencoder.inspectDds(ddsBytes)

    fun targets(ddsBytes: ByteArray, selection: TextureSelection): List<ReencodeTarget> =
        reencoder.targets(ddsBytes, selection)

    fun decodeSource(ddsBytes: ByteArray, selectionIndex: Int): RgbaImage {
        val selection = inspect(ddsBytes).getOrNull(selectionIndex)
            ?: throw IllegalArgumentException("texture selection is out of range")
        return reencoder.decodeSource(ddsBytes, selection)
    }

    fun process(
        ddsBytes: ByteArray,
        selectionIndex: Int,
        targetId: String,
        options: ReencodeOptions = ReencodeOptions(),
    ): TextureProcessingResult {
        val selections = inspect(ddsBytes)
        val selection = selections.getOrNull(selectionIndex)
            ?: throw IllegalArgumentException("texture selection is out of range")
        val target = targets(ddsBytes, selection).firstOrNull { it.id == targetId }
            ?: throw IllegalArgumentException("reencode target is unavailable")
        val decodeStarted = System.nanoTime()
        val reference = reencoder.decodeReference(ddsBytes, selection, target)
        val decodeMs = (System.nanoTime() - decodeStarted) / 1_000_000L
        val encodeStarted = System.nanoTime()
        val output = reencoder.reencode(ddsBytes, selection, target, options)
        val encodeMs = (System.nanoTime() - encodeStarted) / 1_000_000L
        require(reference.width == output.texture.width && reference.height == output.texture.height) {
            "reencoded base level dimensions differ from the source"
        }
        return TextureProcessingResult(selection, target, reference, output, decodeMs, encodeMs)
    }
}
