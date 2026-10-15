package com.remixer_dec.texture.lab

import android.content.Context
import android.graphics.Bitmap
import android.opengl.GLES30
import android.opengl.GLSurfaceView
import android.os.Debug
import android.os.SystemClock
import com.remixer_dec.texture.core.GpuTexture
import com.remixer_dec.texture.core.VulkanTextureInterop
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.FloatBuffer
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import javax.microedition.khronos.egl.EGLConfig
import javax.microedition.khronos.opengles.GL10

enum class PreviewBackground {
    BLACK,
    WHITE,
    CHECKERBOARD,
}

class TexturePreviewView(context: Context) : GLSurfaceView(context), TextureOutputRenderer {
    private val textureRenderer = PreviewRenderer()

    init {
        // The game creates a GLES2 context, so format acceptance must be tested
        // against that same profile rather than a more permissive GLES3 context.
        setEGLContextClientVersion(2)
        preserveEGLContextOnPause = true
        setRenderer(textureRenderer)
        renderMode = RENDERMODE_WHEN_DIRTY
    }

    fun setBackground(background: PreviewBackground) {
        textureRenderer.background = background
        requestRender()
    }

    override fun renderAndCapture(
        texture: GpuTexture,
        instances: Int,
        zoom: Float,
        accuracy: AccuracyMode,
    ): RenderedFrame {
        val request = textureRenderer.enqueue(texture, instances, zoom, accuracy)
        requestRender()
        try {
            if (!request.completed.await(RENDER_TIMEOUT_SECONDS, TimeUnit.SECONDS)) {
                textureRenderer.cancel(request)
                throw IllegalStateException("OpenGL render timed out")
            }
        } catch (error: InterruptedException) {
            textureRenderer.cancel(request)
            Thread.currentThread().interrupt()
            throw IllegalStateException("OpenGL render was interrupted", error)
        }
        request.failure.get()?.let { throw it }
        return request.result.get() ?: throw IllegalStateException("OpenGL render returned no frame")
    }

    private class RenderRequest(
        val texture: GpuTexture,
        val instances: Int,
        val zoom: Float,
        val accuracy: AccuracyMode,
    ) {
        val completed = CountDownLatch(1)
        val result = AtomicReference<RenderedFrame?>()
        val failure = AtomicReference<RuntimeException?>()
    }

    private class PreviewRenderer : Renderer {
        private val pending = AtomicReference<RenderRequest?>()
        private val vertices: FloatBuffer = ByteBuffer.allocateDirect(VERTICES.size * 4)
            .order(ByteOrder.nativeOrder()).asFloatBuffer().apply { put(VERTICES).position(0) }
        private var program = 0
        private var positionLocation = 0
        private var uvLocation = 0
        private var scaleLocation = 0
        private var compositeLocation = 0
        private var backgroundLocation = 0
        private var zoomLocation = 0
        private var gpuTexture = 0
        private var activeTexture: GpuTexture? = null
        private var activeInstances = 1
        private var activeZoom = 1f
        private var activeUploadPath = "not uploaded"
        @Volatile
        var background = PreviewBackground.BLACK
        private var surfaceWidth = 1
        private var surfaceHeight = 1
        private var glVersion = "unavailable"
        private var glRenderer = "unavailable"
        private var glExtensions = emptySet<String>()

        fun enqueue(texture: GpuTexture, instances: Int, zoom: Float, accuracy: AccuracyMode): RenderRequest {
            val request = RenderRequest(texture, instances, zoom, accuracy)
            check(pending.compareAndSet(null, request)) { "another OpenGL render is already pending" }
            return request
        }

        fun cancel(request: RenderRequest) {
            pending.compareAndSet(request, null)
        }

        override fun onSurfaceCreated(unused: GL10?, config: EGLConfig?) {
            program = createProgram(VERTEX_SHADER, FRAGMENT_SHADER)
            positionLocation = GLES30.glGetAttribLocation(program, "aPosition")
            uvLocation = GLES30.glGetAttribLocation(program, "aUv")
            scaleLocation = GLES30.glGetUniformLocation(program, "uScale")
            compositeLocation = GLES30.glGetUniformLocation(program, "uComposite")
            backgroundLocation = GLES30.glGetUniformLocation(program, "uBackgroundMode")
            zoomLocation = GLES30.glGetUniformLocation(program, "uZoom")
            glVersion = GLES30.glGetString(GLES30.GL_VERSION) ?: "unknown"
            glRenderer = GLES30.glGetString(GLES30.GL_RENDERER) ?: "unknown"
            glExtensions = (GLES30.glGetString(GLES30.GL_EXTENSIONS) ?: "")
                .split(' ').filter { it.isNotBlank() }.toSet()
            gpuTexture = 0
            activeTexture = null
            GLES30.glClearColor(0f, 0f, 0f, 1f)
        }

        override fun onSurfaceChanged(unused: GL10?, width: Int, height: Int) {
            surfaceWidth = width.coerceAtLeast(1)
            surfaceHeight = height.coerceAtLeast(1)
        }

        override fun onDrawFrame(unused: GL10?) {
            val request = pending.getAndSet(null)
            if (request != null) {
                try {
                    if (gpuTexture != 0) {
                        GLES30.glDeleteTextures(1, intArrayOf(gpuTexture), 0)
                        gpuTexture = 0
                    }
                    var memoryNs = 0L
                    fun sampledMemory(): MemorySnapshot {
                        val started = System.nanoTime()
                        val snapshot = memorySnapshot()
                        memoryNs += System.nanoTime() - started
                        return snapshot
                    }
                    GLES30.glFinish()
                    val beforeUpload = sampledMemory()
                    val uploadStarted = System.nanoTime()
                    upload(request.texture)
                    GLES30.glFinish()
                    val uploadMs = (System.nanoTime() - uploadStarted) / 1_000_000L
                    val afterUpload = sampledMemory()
                    activeInstances = request.instances
                    activeZoom = request.zoom
                    val sceneStarted = System.nanoTime()
                    val sceneCapture = renderOffscreen(SCENE_WIDTH, SCENE_HEIGHT, request.zoom, composite = true)
                    val sceneMs = (System.nanoTime() - sceneStarted) / 1_000_000L
                    val comparisonStarted = System.nanoTime()
                    val comparisonCapture = renderOffscreen(
                        request.texture.width,
                        request.texture.height,
                        if (request.accuracy == AccuracyMode.ZOOMED) request.zoom else 1f,
                        composite = false,
                    )
                    val comparisonMs = (System.nanoTime() - comparisonStarted) / 1_000_000L
                    val beforeSceneDraw = sampledMemory()
                    val drawStarted = System.nanoTime()
                    drawPreview()
                    GLES30.glFinish()
                    val drawMs = (System.nanoTime() - drawStarted) / 1_000_000L
                    val afterDraw = sampledMemory()
                    val payloadBytes = if (request.texture.format.vulkanSourceFormat != 0) {
                        request.texture.width.toLong() * request.texture.height * 4L
                    } else {
                        request.texture.levels.sumOf { it.bytes.size.toLong() }
                    }
                    val pngStarted = System.nanoTime()
                    val scenePng = encodePng(sceneCapture.width, sceneCapture.height, sceneCapture.rgba)
                    val pngMs = (System.nanoTime() - pngStarted) / 1_000_000L
                    request.result.set(
                        RenderedFrame(
                            sceneCapture.width,
                            sceneCapture.height,
                            sceneCapture.rgba,
                            scenePng,
                            comparisonCapture.width,
                            comparisonCapture.height,
                            comparisonCapture.rgba,
                            mapOf(
                                "gl_version" to glVersion,
                                "gl_renderer" to glRenderer,
                                "context_profile" to "game-compatible GLES2",
                                "zoom" to "${request.zoom}x",
                                "zoom_anchor" to "center (0.5, 0.5)",
                                "scene_dimensions" to "${sceneCapture.width}x${sceneCapture.height}",
                                "comparison_dimensions" to "${comparisonCapture.width}x${comparisonCapture.height}",
                                "format" to request.texture.format.name,
                                "format_supported" to formatSupportedLabel(request.texture),
                                "upload_path" to activeUploadPath,
                            ),
                            RenderMemoryStats(
                                instances = request.instances,
                                uploadedTextureObjects = 1,
                                gpuPayloadBytes = payloadBytes,
                                duplicatedPayloadBytes = payloadBytes * request.instances,
                                beforeUpload = beforeUpload,
                                afterUpload = afterUpload,
                                beforeSceneDraw = beforeSceneDraw,
                                afterDraw = afterDraw,
                                sceneFramebufferBytes = SCENE_WIDTH.toLong() * SCENE_HEIGHT * 4L,
                                comparisonFramebufferBytes = request.texture.width.toLong() * request.texture.height * 4L,
                                uploadMs = uploadMs,
                                drawMs = drawMs,
                                sceneMs = sceneMs,
                                comparisonMs = comparisonMs,
                                memoryMs = memoryNs / 1_000_000L,
                                pngMs = pngMs,
                            ),
                        ),
                    )
                } catch (error: RuntimeException) {
                    request.failure.set(error)
                } finally {
                    request.completed.countDown()
                }
            }
            drawPreview()
        }

        private fun upload(texture: GpuTexture) {
            val maximumSize = IntArray(1)
            GLES30.glGetIntegerv(GLES30.GL_MAX_TEXTURE_SIZE, maximumSize, 0)
            require(texture.width <= maximumSize[0] && texture.height <= maximumSize[0]) {
                "texture exceeds GL_MAX_TEXTURE_SIZE=${maximumSize[0]}"
            }
            val names = IntArray(1)
            GLES30.glGenTextures(1, names, 0)
            gpuTexture = names[0]
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, gpuTexture)
            GLES30.glPixelStorei(GLES30.GL_UNPACK_ALIGNMENT, 1)
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_LINEAR)
            GLES30.glTexParameteri(
                GLES30.GL_TEXTURE_2D,
                GLES30.GL_TEXTURE_MIN_FILTER,
                if (texture.levels.size > 1) GLES30.GL_LINEAR_MIPMAP_LINEAR else GLES30.GL_LINEAR,
            )
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_S, GLES30.GL_CLAMP_TO_EDGE)
            GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_WRAP_T, GLES30.GL_CLAMP_TO_EDGE)
            clearGlErrors()
            if (texture.format.vulkanSourceFormat != 0) {
                val level = texture.levels.single()
                activeUploadPath = VulkanTextureInterop.uploadBcToCurrentGl(
                    gpuTexture,
                    texture.format.vulkanSourceFormat,
                    level.width,
                    level.height,
                    level.bytes,
                )
                checkGl("bind Vulkan AHardwareBuffer EGLImage")
                activeTexture = texture
                return
            }
            for (level in texture.levels) {
                val payload = ByteBuffer.allocateDirect(level.bytes.size).put(level.bytes).apply { position(0) }
                if (texture.format.compressed) {
                    GLES30.glCompressedTexImage2D(
                        GLES30.GL_TEXTURE_2D,
                        level.level,
                        texture.format.glInternalFormat,
                        level.width,
                        level.height,
                        0,
                        level.bytes.size,
                        payload,
                    )
                } else {
                    GLES30.glTexImage2D(
                        GLES30.GL_TEXTURE_2D,
                        level.level,
                        texture.format.glInternalFormat,
                        level.width,
                        level.height,
                        0,
                        texture.format.glUploadFormat,
                        texture.format.glUploadType,
                        payload,
                    )
                }
                checkGl("upload mip ${level.level}")
            }
            activeUploadPath = if (texture.format.compressed) {
                "GLES glCompressedTexImage2D"
            } else {
                "GLES glTexImage2D"
            }
            activeTexture = texture
        }

        private data class Capture(val width: Int, val height: Int, val rgba: ByteArray)

        private fun renderOffscreen(width: Int, height: Int, zoom: Float, composite: Boolean): Capture {
            val framebuffer = IntArray(1)
            val colorTexture = IntArray(1)
            GLES30.glGenFramebuffers(1, framebuffer, 0)
            GLES30.glGenTextures(1, colorTexture, 0)
            try {
                GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, colorTexture[0])
                GLES30.glTexImage2D(
                    GLES30.GL_TEXTURE_2D, 0, GLES30.GL_RGBA, width, height, 0,
                    GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, null,
                )
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MIN_FILTER, GLES30.GL_NEAREST)
                GLES30.glTexParameteri(GLES30.GL_TEXTURE_2D, GLES30.GL_TEXTURE_MAG_FILTER, GLES30.GL_NEAREST)
                GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, framebuffer[0])
                GLES30.glFramebufferTexture2D(
                    GLES30.GL_FRAMEBUFFER,
                    GLES30.GL_COLOR_ATTACHMENT0,
                    GLES30.GL_TEXTURE_2D,
                    colorTexture[0],
                    0,
                )
                check(GLES30.glCheckFramebufferStatus(GLES30.GL_FRAMEBUFFER) == GLES30.GL_FRAMEBUFFER_COMPLETE) {
                    "OpenGL capture framebuffer is incomplete"
                }
                GLES30.glViewport(0, 0, width, height)
                val (scaleX, scaleY) = fitScale(width, height)
                drawTexture(scaleX, scaleY, composite = composite, zoom = zoom)
                val bottomUp = ByteBuffer.allocateDirect(width * height * 4)
                GLES30.glReadPixels(0, 0, width, height, GLES30.GL_RGBA, GLES30.GL_UNSIGNED_BYTE, bottomUp)
                checkGl("capture texture")
                val output = ByteArray(width * height * 4)
                val rowBytes = width * 4
                for (y in 0 until height) {
                    bottomUp.position((height - 1 - y) * rowBytes)
                    bottomUp.get(output, y * rowBytes, rowBytes)
                }
                return Capture(width, height, output)
            } finally {
                GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, 0)
                GLES30.glDeleteFramebuffers(1, framebuffer, 0)
                GLES30.glDeleteTextures(1, colorTexture, 0)
            }
        }

        private fun drawPreview() {
            GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, 0)
            GLES30.glViewport(0, 0, surfaceWidth, surfaceHeight)
            when (background) {
                PreviewBackground.BLACK -> GLES30.glClearColor(0f, 0f, 0f, 1f)
                PreviewBackground.WHITE -> GLES30.glClearColor(1f, 1f, 1f, 1f)
                PreviewBackground.CHECKERBOARD -> GLES30.glClearColor(0.25f, 0.25f, 0.25f, 1f)
            }
            GLES30.glClear(GLES30.GL_COLOR_BUFFER_BIT)
            val texture = activeTexture ?: return
            val columns = kotlin.math.ceil(kotlin.math.sqrt(activeInstances.toDouble())).toInt()
            val rows = (activeInstances + columns - 1) / columns
            for (instance in 0 until activeInstances) {
                val column = instance % columns
                val row = instance / columns
                val cellWidth = surfaceWidth / columns
                val cellHeight = surfaceHeight / rows
                GLES30.glViewport(column * cellWidth, surfaceHeight - (row + 1) * cellHeight, cellWidth, cellHeight)
                val textureAspect = texture.width.toFloat() / texture.height
                val cellAspect = cellWidth.toFloat() / cellHeight
                val scaleX = if (textureAspect > cellAspect) 1f else textureAspect / cellAspect
                val scaleY = if (textureAspect > cellAspect) cellAspect / textureAspect else 1f
                drawTexture(scaleX, scaleY, clear = false, composite = true, zoom = activeZoom)
            }
        }

        private fun fitScale(viewportWidth: Int, viewportHeight: Int): Pair<Float, Float> {
            val texture = activeTexture ?: return 1f to 1f
            val textureAspect = texture.width.toFloat() / texture.height
            val viewportAspect = viewportWidth.toFloat() / viewportHeight
            return if (textureAspect > viewportAspect) {
                1f to viewportAspect / textureAspect
            } else {
                textureAspect / viewportAspect to 1f
            }
        }

        private fun drawTexture(
            scaleX: Float,
            scaleY: Float,
            clear: Boolean = true,
            composite: Boolean = true,
            zoom: Float = 1f,
        ) {
            if (clear) GLES30.glClear(GLES30.GL_COLOR_BUFFER_BIT)
            GLES30.glUseProgram(program)
            GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, gpuTexture)
            vertices.position(0)
            GLES30.glVertexAttribPointer(positionLocation, 2, GLES30.GL_FLOAT, false, 16, vertices)
            GLES30.glEnableVertexAttribArray(positionLocation)
            vertices.position(2)
            GLES30.glVertexAttribPointer(uvLocation, 2, GLES30.GL_FLOAT, false, 16, vertices)
            GLES30.glEnableVertexAttribArray(uvLocation)
            GLES30.glUniform2f(scaleLocation, scaleX, scaleY)
            GLES30.glUniform1i(compositeLocation, if (composite) 1 else 0)
            GLES30.glUniform1i(backgroundLocation, background.ordinal)
            GLES30.glUniform1f(zoomLocation, zoom)
            GLES30.glDrawArrays(GLES30.GL_TRIANGLE_STRIP, 0, 4)
            GLES30.glDisableVertexAttribArray(positionLocation)
            GLES30.glDisableVertexAttribArray(uvLocation)
        }

        private fun formatSupportedLabel(texture: GpuTexture): String {
            if (texture.format.vulkanSourceFormat != 0) return "Vulkan BC blit + RGBA8 EGLImage"
            if (!texture.format.compressed) return "core"
            val name = texture.format.name.uppercase()
            return when {
                name.startsWith("ETC2") && glVersion.contains("OpenGL ES 3") -> "OpenGL ES 3 core"
                name.startsWith("ETC2") -> "accepted by GLES2 driver"
                name.startsWith("ETC1") && "GL_OES_compressed_ETC1_RGB8_texture" in glExtensions -> "extension"
                name.startsWith("ASTC") && glExtensions.any { "texture_compression_astc" in it.lowercase() } -> "extension"
                else -> "accepted by driver"
            }
        }

        private fun memorySnapshot(): MemorySnapshot {
            val samples = ArrayList<MemorySample>(MEMORY_SAMPLE_COUNT)
            repeat(MEMORY_SAMPLE_COUNT) { index ->
                val info = Debug.MemoryInfo()
                Debug.getMemoryInfo(info)
                samples += MemorySample(
                    totalPssKb = info.totalPss,
                    privateDirtyKb = info.totalPrivateDirty,
                    nativePssKb = info.nativePss,
                    graphicsKb = info.getMemoryStat("summary.graphics").toIntOrNull(),
                    nativeHeapAllocatedBytes = Debug.getNativeHeapAllocatedSize(),
                    javaHeapUsedBytes = Runtime.getRuntime().totalMemory() - Runtime.getRuntime().freeMemory(),
                )
                if (index + 1 < MEMORY_SAMPLE_COUNT) SystemClock.sleep(MEMORY_SAMPLE_INTERVAL_MS)
            }
            fun median(values: List<Int>): Int = values.sorted()[values.size / 2]
            fun medianLong(values: List<Long>): Long = values.sorted()[values.size / 2]
            val graphics = samples.mapNotNull { it.graphicsKb }.takeIf { it.isNotEmpty() }
            return MemorySnapshot(
                totalPssKb = median(samples.map { it.totalPssKb }),
                privateDirtyKb = median(samples.map { it.privateDirtyKb }),
                nativePssKb = median(samples.map { it.nativePssKb }),
                graphicsKb = graphics?.let(::median),
                nativeHeapAllocatedBytes = medianLong(samples.map { it.nativeHeapAllocatedBytes }),
                javaHeapUsedBytes = medianLong(samples.map { it.javaHeapUsedBytes }),
                sampleCount = samples.size,
            )
        }

        private data class MemorySample(
            val totalPssKb: Int,
            val privateDirtyKb: Int,
            val nativePssKb: Int,
            val graphicsKb: Int?,
            val nativeHeapAllocatedBytes: Long,
            val javaHeapUsedBytes: Long,
        )

        private fun clearGlErrors() {
            while (GLES30.glGetError() != GLES30.GL_NO_ERROR) Unit
        }

        private fun checkGl(operation: String) {
            val error = GLES30.glGetError()
            check(error == GLES30.GL_NO_ERROR) { "$operation failed with GL error 0x${error.toString(16)}" }
        }

        private fun createProgram(vertexSource: String, fragmentSource: String): Int {
            val vertex = compileShader(GLES30.GL_VERTEX_SHADER, vertexSource)
            val fragment = compileShader(GLES30.GL_FRAGMENT_SHADER, fragmentSource)
            val result = GLES30.glCreateProgram()
            GLES30.glAttachShader(result, vertex)
            GLES30.glAttachShader(result, fragment)
            GLES30.glLinkProgram(result)
            val status = IntArray(1)
            GLES30.glGetProgramiv(result, GLES30.GL_LINK_STATUS, status, 0)
            val log = GLES30.glGetProgramInfoLog(result)
            GLES30.glDeleteShader(vertex)
            GLES30.glDeleteShader(fragment)
            check(status[0] == GLES30.GL_TRUE) { "OpenGL program link failed: $log" }
            return result
        }

        private fun compileShader(type: Int, source: String): Int {
            val shader = GLES30.glCreateShader(type)
            GLES30.glShaderSource(shader, source)
            GLES30.glCompileShader(shader)
            val status = IntArray(1)
            GLES30.glGetShaderiv(shader, GLES30.GL_COMPILE_STATUS, status, 0)
            val log = GLES30.glGetShaderInfoLog(shader)
            check(status[0] == GLES30.GL_TRUE) { "OpenGL shader compile failed: $log" }
            return shader
        }

        private fun encodePng(width: Int, height: Int, rgba: ByteArray): ByteArray {
            val colors = IntArray(width * height)
            for (index in colors.indices) {
                val offset = index * 4
                colors[index] = ((rgba[offset + 3].toInt() and 0xff) shl 24) or
                    ((rgba[offset].toInt() and 0xff) shl 16) or
                    ((rgba[offset + 1].toInt() and 0xff) shl 8) or
                    (rgba[offset + 2].toInt() and 0xff)
            }
            val bitmap = Bitmap.createBitmap(colors, width, height, Bitmap.Config.ARGB_8888)
            return try {
                ByteArrayOutputStream().use { output ->
                    check(bitmap.compress(Bitmap.CompressFormat.PNG, 100, output)) { "PNG encoding failed" }
                    output.toByteArray()
                }
            } finally {
                bitmap.recycle()
            }
        }
    }

    private companion object {
        const val RENDER_TIMEOUT_SECONDS = 60L
        const val SCENE_WIDTH = 1024
        const val SCENE_HEIGHT = 1024
        const val MEMORY_SAMPLE_COUNT = 5
        const val MEMORY_SAMPLE_INTERVAL_MS = 2L
        val VERTICES = floatArrayOf(
            -1f, -1f, 0f, 1f,
            1f, -1f, 1f, 1f,
            -1f, 1f, 0f, 0f,
            1f, 1f, 1f, 0f,
        )
        const val VERTEX_SHADER = """
            attribute vec2 aPosition;
            attribute vec2 aUv;
            uniform vec2 uScale;
            uniform float uZoom;
            varying vec2 vUv;
            void main() {
                gl_Position = vec4(aPosition * uScale * uZoom, 0.0, 1.0);
                vUv = aUv;
            }
        """
        const val FRAGMENT_SHADER = """
            precision mediump float;
            varying vec2 vUv;
            uniform sampler2D uTexture;
            uniform int uComposite;
            uniform int uBackgroundMode;
            uniform float uZoom;
            void main() {
                vec4 textureColor = texture2D(uTexture, vUv);
                if (uComposite == 0) {
                    gl_FragColor = textureColor;
                } else {
                    vec3 background = vec3(0.0);
                    if (uBackgroundMode == 1) {
                        background = vec3(1.0);
                    } else if (uBackgroundMode == 2) {
                        float square = mod(floor(gl_FragCoord.x / 16.0) + floor(gl_FragCoord.y / 16.0), 2.0);
                        background = mix(vec3(0.25), vec3(0.45), square);
                    }
                    gl_FragColor = vec4(mix(background, textureColor.rgb, textureColor.a), 1.0);
                }
            }
        """
    }
}
