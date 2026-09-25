package com.remixer_dec.texture.lab

import com.remixer_dec.texture.core.ReencodeTarget
import com.remixer_dec.texture.core.GpuFormat
import com.remixer_dec.texture.core.GpuMipLevel
import com.remixer_dec.texture.core.GpuTexture
import com.remixer_dec.texture.core.RgbaImage
import com.remixer_dec.texture.core.Similarity
import com.remixer_dec.texture.core.SimilarityMetrics
import com.remixer_dec.texture.core.TextureProcessingResult
import com.remixer_dec.texture.core.TextureProcessor
import com.remixer_dec.texture.core.TextureSelection
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.Future
import java.util.concurrent.atomic.AtomicReference

enum class AccuracyMode(val wireName: String) {
    GLOBAL("global"),
    ZOOMED("zoomed"),
    ;

    companion object {
        fun parse(value: String?): AccuracyMode = when (value?.lowercase()) {
            null, "", "global" -> GLOBAL
            "zoomed" -> ZOOMED
            else -> throw IllegalArgumentException("accuracy must be global or zoomed")
        }
    }
}

data class RenderedFrame(
    val width: Int,
    val height: Int,
    val rgba: ByteArray,
    val png: ByteArray,
    val comparisonWidth: Int,
    val comparisonHeight: Int,
    val comparisonRgba: ByteArray,
    val renderer: Map<String, String>,
    val memory: RenderMemoryStats,
)

data class MemorySnapshot(
    val totalPssKb: Int,
    val privateDirtyKb: Int,
    val nativePssKb: Int,
    val graphicsKb: Int?,
    val nativeHeapAllocatedBytes: Long,
    val javaHeapUsedBytes: Long,
    val sampleCount: Int,
)

data class RenderMemoryStats(
    val instances: Int,
    val uploadedTextureObjects: Int,
    val gpuPayloadBytes: Long,
    val duplicatedPayloadBytes: Long,
    val beforeUpload: MemorySnapshot,
    val afterUpload: MemorySnapshot,
    val beforeSceneDraw: MemorySnapshot,
    val afterDraw: MemorySnapshot,
    val sceneFramebufferBytes: Long,
    val comparisonFramebufferBytes: Long,
    val uploadMs: Long,
    val drawMs: Long,
    // Render-stage breakdown so encode/render wall time is attributable:
    // sceneMs/comparisonMs are the offscreen draws plus glReadPixels (the real
    // GL scene work), memoryMs is Debug.getMemoryInfo sampling + sleeps, and
    // pngMs is the scene PNG encode. renderMs = the rest + these.
    val sceneMs: Long = 0,
    val comparisonMs: Long = 0,
    val memoryMs: Long = 0,
    val pngMs: Long = 0,
)

data class LabResult(
    val processing: TextureProcessingResult,
    val frame: RenderedFrame,
    val similarity: SimilarityMetrics,
    val accuracy: AccuracyMode,
    val elapsedMs: Long,
    val renderMs: Long,
    val similarityMs: Long,
)

data class OriginalResult(
    val image: RgbaImage,
    val texture: GpuTexture,
    val frame: RenderedFrame,
)

interface TextureOutputRenderer {
    fun renderAndCapture(
        texture: com.remixer_dec.texture.core.GpuTexture,
        instances: Int,
        zoom: Float,
        accuracy: AccuracyMode = AccuracyMode.GLOBAL,
    ): RenderedFrame
}

class TextureLabEngine(context: android.content.Context) : AutoCloseable {
    private val processor = TextureProcessor(TextureComponents.createReencoder(context))
    private val renderer = AtomicReference<TextureOutputRenderer?>()
    private val executor: ExecutorService = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "texture-lab-engine").apply { isDaemon = true }
    }

    val implementationName: String get() = processor.implementationName

    fun attachRenderer(value: TextureOutputRenderer) {
        renderer.set(value)
    }

    fun detachRenderer(value: TextureOutputRenderer) {
        renderer.compareAndSet(value, null)
    }

    fun rendererAttached(): Boolean = renderer.get() != null

    fun inspect(bytes: ByteArray): List<TextureSelection> = processor.inspect(bytes)

    fun targets(bytes: ByteArray, selection: TextureSelection): List<ReencodeTarget> =
        processor.targets(bytes, selection)

    fun submitOriginal(bytes: ByteArray, selectionIndex: Int, zoom: Float = 1f): Future<OriginalResult> = executor.submit<OriginalResult> {
        val image = processor.decodeSource(bytes, selectionIndex)
        val texture = GpuTexture(
            GpuFormat("Source RGBA8", 0x1908, compressed = false),
            listOf(GpuMipLevel(0, image.width, image.height, image.pixels.copyOf())),
        )
        val activeRenderer = renderer.get()
            ?: throw IllegalStateException("OpenGL renderer is unavailable; keep Texture Lab open")
        OriginalResult(image, texture, activeRenderer.renderAndCapture(texture, 1, zoom, AccuracyMode.GLOBAL))
    }

    fun display(texture: GpuTexture, instances: Int = 1, zoom: Float = 1f): Future<RenderedFrame> = executor.submit<RenderedFrame> {
        require(instances in INSTANCE_COUNTS && zoom in ZOOM_LEVELS) { "scene parameters are unsupported" }
        val activeRenderer = renderer.get()
            ?: throw IllegalStateException("OpenGL renderer is unavailable; keep Texture Lab open")
        activeRenderer.renderAndCapture(texture, instances, zoom, AccuracyMode.GLOBAL)
    }

    fun submit(
        bytes: ByteArray,
        selectionIndex: Int,
        targetId: String,
        instances: Int = 1,
        zoom: Float = 1f,
        accuracy: AccuracyMode = AccuracyMode.GLOBAL,
        options: com.remixer_dec.texture.core.ReencodeOptions = com.remixer_dec.texture.core.ReencodeOptions(),
    ): Future<LabResult> =
        executor.submit<LabResult> {
            require(instances in INSTANCE_COUNTS && zoom in ZOOM_LEVELS) { "scene parameters are unsupported" }
            val started = System.nanoTime()
            val processed = processor.process(bytes, selectionIndex, targetId, options)
            val activeRenderer = renderer.get()
                ?: throw IllegalStateException("OpenGL renderer is unavailable; keep Texture Lab open")
            val renderStarted = System.nanoTime()
            val frame = activeRenderer.renderAndCapture(processed.reencoded.texture, instances, zoom, accuracy)
            val renderMs = (System.nanoTime() - renderStarted) / 1_000_000L
            val renderCompleted = System.nanoTime()
            val rendered = com.remixer_dec.texture.core.RgbaImage(
                frame.comparisonWidth,
                frame.comparisonHeight,
                frame.comparisonRgba,
            )
            val reference = if (accuracy == AccuracyMode.ZOOMED) {
                zoomReference(processed.reference, zoom)
            } else {
                processed.reference
            }
            val similarity = Similarity.compare(reference, rendered)
            val similarityMs = (System.nanoTime() - renderCompleted) / 1_000_000L
            LabResult(
                processing = processed,
                frame = frame,
                similarity = similarity,
                accuracy = accuracy,
                elapsedMs = (System.nanoTime() - started) / 1_000_000L,
                renderMs = renderMs,
                similarityMs = similarityMs,
            )
        }

    private fun zoomReference(image: RgbaImage, zoom: Float): RgbaImage {
        if (zoom == 1f) return image
        val pixels = ByteArray(image.pixels.size)
        val width = image.width
        val height = image.height
        for (y in 0 until height) for (x in 0 until width) {
            val sourceX = ((x + 0.5f) / width - 0.5f) / zoom * width + (width / 2f) - 0.5f
            val sourceY = ((y + 0.5f) / height - 0.5f) / zoom * height + (height / 2f) - 0.5f
            val x0 = kotlin.math.floor(sourceX).toInt().coerceIn(0, width - 1)
            val y0 = kotlin.math.floor(sourceY).toInt().coerceIn(0, height - 1)
            val x1 = (x0 + 1).coerceAtMost(width - 1)
            val y1 = (y0 + 1).coerceAtMost(height - 1)
            val xWeight = (sourceX - kotlin.math.floor(sourceX)).coerceIn(0f, 1f)
            val yWeight = (sourceY - kotlin.math.floor(sourceY)).coerceIn(0f, 1f)
            val destination = (y * width + x) * 4
            for (channel in 0..3) {
                val topLeft = image.pixels[(y0 * width + x0) * 4 + channel].toInt() and 0xff
                val topRight = image.pixels[(y0 * width + x1) * 4 + channel].toInt() and 0xff
                val bottomLeft = image.pixels[(y1 * width + x0) * 4 + channel].toInt() and 0xff
                val bottomRight = image.pixels[(y1 * width + x1) * 4 + channel].toInt() and 0xff
                val top = topLeft + (topRight - topLeft) * xWeight
                val bottom = bottomLeft + (bottomRight - bottomLeft) * xWeight
                pixels[destination + channel] = (top + (bottom - top) * yWeight).toInt().coerceIn(0, 255).toByte()
            }
        }
        return RgbaImage(width, height, pixels)
    }

    override fun close() {
        executor.shutdownNow()
    }

    companion object {
        val INSTANCE_COUNTS = setOf(1, 1_000, 10_000, 100_000)
        val ZOOM_LEVELS = setOf(1f, 2f, 4f, 10f)
    }
}
