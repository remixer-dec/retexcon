package com.remixer_dec.texture.core

import android.content.Context
import java.io.File

class NativeRetexconReencoder(context: Context) : TextureReencoder {
    private val cacheDirectory = context.cacheDir

    override val implementationName: String get() = NativeRetexcon.implementationName

    override fun inspectDds(ddsBytes: ByteArray): List<TextureSelection> {
        val info = DdsInspector.inspect(ddsBytes)
        require(info.textureCount == 1) { "retexcon supports one ordinary 2D DDS surface" }
        require(info.format in SUPPORTED_SOURCE_FORMATS) { "retexcon does not support DDS format ${info.format}" }
        return listOf(TextureSelection(0, "Texture 0", info.width, info.height, info.mipCount, info.format))
    }

    override fun targets(ddsBytes: ByteArray, selection: TextureSelection): List<ReencodeTarget> {
        require(selection.index == 0) { "retexcon supports one ordinary 2D DDS surface" }
        val targets = TARGETS.toMutableList()
        VULKAN_BC_TARGETS[selection.sourceFormat]?.let(targets::add)
        if (NativeRetexcon.hasArmAstc) targets += ARM_TARGETS
        if (decodeSource(ddsBytes, selection).pixels.hasAlpha()) targets += RGBA4444_TARGET
        return targets.map { ReencodeTarget(it.id, it.label, it.modes, it.threads) }
    }

    override fun decodeSource(ddsBytes: ByteArray, selection: TextureSelection): RgbaImage =
        withTemporaryDds(ddsBytes) { file -> NativeRetexcon.decode(file.absolutePath) }

    override fun decodeReference(
        ddsBytes: ByteArray,
        selection: TextureSelection,
        target: ReencodeTarget,
    ): RgbaImage {
        val decoded = decodeSource(ddsBytes, selection)
        return when (target.id) {
            "etc1-rgb8" -> RgbaImage(decoded.width, decoded.height, decoded.pixels.copyOf().also { pixels ->
                for (index in 3 until pixels.size step 4) pixels[index] = 0xff.toByte()
            })
            "etc2-rgb8a1" -> RgbaImage(decoded.width, decoded.height, decoded.pixels.copyOf().also { pixels ->
                for (index in pixels.indices step 4) {
                    if ((pixels[index + 3].toInt() and 0xff) < 128) {
                        pixels[index] = 0
                        pixels[index + 1] = 0
                        pixels[index + 2] = 0
                        pixels[index + 3] = 0
                    } else {
                        pixels[index + 3] = 0xff.toByte()
                    }
                }
            })
            "etc1-rgba4444" -> quantizeRgba4444(decoded)
            else -> decoded
        }
    }

    override fun reencode(
        ddsBytes: ByteArray,
        selection: TextureSelection,
        target: ReencodeTarget,
        options: ReencodeOptions,
    ): ReencodedTexture {
        require(selection.index == 0) { "retexcon supports one ordinary 2D DDS surface" }
        VULKAN_BC_TARGETS[selection.sourceFormat]?.takeIf { it.id == target.id }?.let { vulkanTarget ->
            val info = DdsInspector.inspect(ddsBytes)
            val baseLevel = DdsInspector.legacyBcBaseLevel(ddsBytes, info)
            val level = GpuMipLevel(
                level = 0,
                width = info.width,
                height = info.height,
                bytes = baseLevel,
            )
            return ReencodedTexture(
                texture = GpuTexture(vulkanTarget.format, listOf(level)),
                container = "original DDS BC base level",
                encodedBytes = baseLevel.size.toLong(),
                attributes = mapOf(
                    "encoder" to "none",
                    "upload_path" to "Vulkan BC blit -> RGBA8 AHardwareBuffer -> EGLImage",
                    "generated_missing_mips" to "false",
                    "mip_policy" to "experimental base level only",
                ),
            )
        }
        if (target.id == RGBA4444_TARGET.id) {
            val decoded = decodeSource(ddsBytes, selection)
            require(decoded.pixels.hasAlpha()) { "RGBA4444 fallback is only exposed for textures with alpha" }
            return ReencodedTexture(
                texture = packRgba4444(decoded),
                container = "raw RGBA4444 mip chain",
                encodedBytes = packedMipBytes(decoded.width, decoded.height),
                attributes = mapOf(
                    "encoder" to implementationName,
                    "astc_backend" to "none",
                    "quality" to "lossless decode + 4-bit channel quantization",
                    "alpha_fallback" to "ETC1 cannot store alpha; using RGBA4444",
                ),
            )
        }
        val nativeTarget = (TARGETS + ARM_TARGETS).firstOrNull { it.id == target.id }
            ?: throw IllegalArgumentException("unknown retexcon target")
        val request = reencodeRequest(nativeTarget, options)
        val levels = withTemporaryDds(ddsBytes) { file ->
            NativeRetexcon.convert(file.absolutePath, request, QUALITY_BALANCED)
        }
        return ReencodedTexture(
            texture = GpuTexture(nativeTarget.format, levels),
            container = "streamed GPU mip chain",
            encodedBytes = levels.sumOf { it.bytes.size.toLong() },
            attributes = mapOf(
                "encoder" to implementationName,
                "astc_backend" to nativeTarget.backend,
                "quality" to "balanced",
                "mode" to reinterpretMode(nativeTarget, options),
                "threads" to (if (options.threads == 0) "auto" else options.threads.toString()),
                "generated_missing_mips" to "true",
            ),
        )
    }

    // Pack the format, ASTC mode and thread count into the ABI 2 request the JNI
    // and hot-swap plugin decode with rtc::reencode_spec_from_request.
    private fun reencodeRequest(target: Target, options: ReencodeOptions): Int {
        val mode = when (reinterpretMode(target, options)) {
            "guided" -> 1
            "transcode" -> 2
            else -> 0
        }
        val threadCode = when (options.threads) {
            1 -> 1
            2 -> 2
            4 -> 3
            8 -> 4
            else -> 0
        }
        val backend = if (target.backend == "arm") 1 else 0
        return (target.formatIndex and 0xf) or (mode shl 4) or (threadCode shl 6) or (backend shl 9)
    }

    // Arm targets and non-4x4 footprints only accept the raw full encoder; the
    // Soft/Transcode pathways are 4x4 native-only.
    private fun reinterpretMode(target: Target, options: ReencodeOptions): String {
        if (target.backend == "arm" || "guided" !in target.modes) return "raw"
        return if (options.mode in target.modes) options.mode else "raw"
    }

    private inline fun <T> withTemporaryDds(bytes: ByteArray, operation: (File) -> T): T {
        val file = File.createTempFile("texture-lab-", ".dds", cacheDirectory)
        return try {
            file.outputStream().use { it.write(bytes) }
            operation(file)
        } finally {
            file.delete()
        }
    }

    private fun packRgba4444(image: RgbaImage): GpuTexture {
        val levels = mutableListOf<GpuMipLevel>()
        var width = image.width
        var height = image.height
        var pixels = image.pixels
        var level = 0
        while (true) {
            val packed = ByteArray(width * height * 2)
            for (pixel in 0 until width * height) {
                val source = pixel * 4
                val value = ((pixels[source].toInt() and 0xff) shr 4 shl 12) or
                    ((pixels[source + 1].toInt() and 0xff) shr 4 shl 8) or
                    ((pixels[source + 2].toInt() and 0xff) shr 4 shl 4) or
                    (pixels[source + 3].toInt() and 0xff shr 4)
                packed[pixel * 2] = value.toByte()
                packed[pixel * 2 + 1] = (value ushr 8).toByte()
            }
            levels += GpuMipLevel(level, width, height, packed)
            if (width == 1 && height == 1) break
            val nextWidth = (width / 2).coerceAtLeast(1)
            val nextHeight = (height / 2).coerceAtLeast(1)
            val next = ByteArray(nextWidth * nextHeight * 4)
            for (y in 0 until nextHeight) for (x in 0 until nextWidth) {
                val x0 = (x * 2).coerceAtMost(width - 1)
                val y0 = (y * 2).coerceAtMost(height - 1)
                val x1 = (x0 + 1).coerceAtMost(width - 1)
                val y1 = (y0 + 1).coerceAtMost(height - 1)
                val destination = (y * nextWidth + x) * 4
                for (channel in 0..3) {
                    val sum = listOf(
                        pixels[(y0 * width + x0) * 4 + channel].toInt() and 0xff,
                        pixels[(y0 * width + x1) * 4 + channel].toInt() and 0xff,
                        pixels[(y1 * width + x0) * 4 + channel].toInt() and 0xff,
                        pixels[(y1 * width + x1) * 4 + channel].toInt() and 0xff,
                    ).sum()
                    next[destination + channel] = (sum / 4).toByte()
                }
            }
            pixels = next
            width = nextWidth
            height = nextHeight
            level++
        }
        return GpuTexture(
            GpuFormat("RGBA4444", 0x8056, compressed = false, glUploadFormat = 0x1908, glUploadType = 0x8033),
            levels,
        )
    }

    private fun packedMipBytes(width: Int, height: Int): Long {
        var total = 0L
        var currentWidth = width
        var currentHeight = height
        while (true) {
            total += currentWidth.toLong() * currentHeight * 2L
            if (currentWidth == 1 && currentHeight == 1) return total
            currentWidth = (currentWidth / 2).coerceAtLeast(1)
            currentHeight = (currentHeight / 2).coerceAtLeast(1)
        }
    }

    private fun quantizeRgba4444(image: RgbaImage): RgbaImage = RgbaImage(
        image.width,
        image.height,
        image.pixels.copyOf().also { pixels ->
            for (index in pixels.indices) {
                val value = pixels[index].toInt() and 0xff
                pixels[index] = ((value shr 4 shl 4) or (value shr 4)).toByte()
            }
        },
    )

    private fun ByteArray.hasAlpha(): Boolean = indices.step(4).any { this[it + 3].toInt() and 0xff != 255 }

    private data class Target(
        val id: String,
        val label: String,
        val formatIndex: Int,
        val format: GpuFormat,
        val backend: String = "native",
        val modes: List<String> = listOf("raw"),
        val threads: List<Int> = THREADS,
    )

    private companion object {
        const val QUALITY_BALANCED = 1
        val THREADS = listOf(0, 1, 2, 4, 8)
        val ASTC4_MODES = listOf("raw", "guided", "transcode")
        val SUPPORTED_SOURCE_FORMATS = setOf("DXT1", "DXT3", "DXT5", "RGB24", "RGB32")
        val VULKAN_BC_TARGETS = mapOf(
            "DXT1" to Target(
                "vulkan-bc-eglimage",
                "Vulkan native BC1 -> RGBA8 EGLImage (experimental)",
                -1,
                GpuFormat("BC1 via Vulkan/EGLImage", 0x1908, true, 4, 4, vulkanSourceFormat = 133),
                "vulkan-interop",
            ),
            "DXT3" to Target(
                "vulkan-bc-eglimage",
                "Vulkan native BC2 -> RGBA8 EGLImage (experimental)",
                -1,
                GpuFormat("BC2 via Vulkan/EGLImage", 0x1908, true, 4, 4, vulkanSourceFormat = 135),
                "vulkan-interop",
            ),
            "DXT5" to Target(
                "vulkan-bc-eglimage",
                "Vulkan native BC3 -> RGBA8 EGLImage (experimental)",
                -1,
                GpuFormat("BC3 via Vulkan/EGLImage", 0x1908, true, 4, 4, vulkanSourceFormat = 137),
                "vulkan-interop",
            ),
        )
        val TARGETS = listOf(
            Target("astc-4x4", "ASTC 4×4", 0, GpuFormat("ASTC 4×4 RGBA", 0x93B0, true, 4, 4), modes = ASTC4_MODES),
            Target("astc-6x6", "ASTC 6×6", 1, GpuFormat("ASTC 6×6 RGBA", 0x93B4, true, 6, 6)),
            Target("astc-8x8", "ASTC 8×8", 2, GpuFormat("ASTC 8×8 RGBA", 0x93B7, true, 8, 8)),
            Target("astc-10x10", "ASTC 10×10", 3, GpuFormat("ASTC 10×10 RGBA", 0x93BB, true, 10, 10)),
            Target("etc2-rgb8a1", "ETC2 RGB8A1", 4, GpuFormat("ETC2 RGB8A1", 0x9276, true, 4, 4)),
            Target("etc1-rgb8", "ETC1 RGB8", 5, GpuFormat("ETC1 RGB8", 0x8D64, true, 4, 4)),
        )
        val ARM_TARGETS = listOf(
            Target("astc-4x4-arm", "ASTC 4×4 (Arm)", 0, GpuFormat("ASTC 4×4 RGBA (Arm)", 0x93B0, true, 4, 4), "arm"),
            Target("astc-6x6-arm", "ASTC 6×6 (Arm)", 1, GpuFormat("ASTC 6×6 RGBA (Arm)", 0x93B4, true, 6, 6), "arm"),
            Target("astc-8x8-arm", "ASTC 8×8 (Arm)", 2, GpuFormat("ASTC 8×8 RGBA (Arm)", 0x93B7, true, 8, 8), "arm"),
            Target("astc-10x10-arm", "ASTC 10×10 (Arm)", 3, GpuFormat("ASTC 10×10 RGBA (Arm)", 0x93BB, true, 10, 10), "arm"),
        )
        val RGBA4444_TARGET = Target(
            "etc1-rgba4444",
            "RGBA4444 (ETC1 alpha fallback)",
            -1,
            GpuFormat("RGBA4444", 0x8056, compressed = false, glUploadFormat = 0x1908, glUploadType = 0x8033),
            "rgba4444-fallback",
        )
    }
}
