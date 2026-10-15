package com.remixer_dec.texture.lab

import android.provider.DocumentsContract
import com.remixer_dec.texture.core.ReencodeOptions
import com.remixer_dec.texture.core.ReencodeTarget
import com.remixer_dec.texture.core.TextureSelection
import java.io.BufferedOutputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.InputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.URI
import java.net.URLDecoder
import java.security.MessageDigest
import java.util.Locale
import java.util.concurrent.ExecutionException
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import kotlin.concurrent.thread

class TextureLabServer(
    private val engine: TextureLabEngine,
    private val authToken: String,
    private val application: TextureLabApplication,
    private val bindHost: String,
) : AutoCloseable {
    private val open = AtomicBoolean(true)
    private val requestCount = AtomicLong()
    private val resultNumber = AtomicLong()
    private val jobs = TextureLabJobManager(engine)
    private val jobResultIds = mutableMapOf<String, String>()
    private val server = ServerSocket(PORT, 8, InetAddress.getByName(bindHost))
    private val clients = Executors.newFixedThreadPool(2) { runnable ->
        Thread(runnable, "texture-lab-http-client").apply { isDaemon = true }
    }
    private val screenshots = object : LinkedHashMap<String, ByteArray>(16, 0.75f, false) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, ByteArray>?): Boolean =
            size > MAX_SCREENSHOTS
    }

    fun start() {
        thread(name = "texture-lab-http", isDaemon = true) {
            while (open.get()) {
                try {
                    val socket = server.accept()
                    clients.execute { handle(socket) }
                } catch (error: Exception) {
                    if (open.get()) close()
                }
            }
        }
    }

    private fun handle(socket: Socket) {
        socket.use { connection ->
            connection.soTimeout = SOCKET_TIMEOUT_MS
            try {
                val request = readRequest(connection)
                requestCount.incrementAndGet()
                authenticate(request.headers["authorization"])
                val response = route(request)
                writeResponse(connection, response)
            } catch (failure: ApiFailure) {
                writeResponse(connection, Response.json(failure.status, errorJson(failure.code, failure.message)))
            } catch (failure: Exception) {
                writeResponse(connection, Response.json(500, errorJson("INTERNAL_ERROR", safeMessage(failure))))
            }
        }
    }

    private fun route(request: Request): Response {
        val uri = try {
            URI(request.target)
        } catch (error: Exception) {
            throw ApiFailure(400, "INVALID_TARGET", "request target is invalid")
        }
        val query = parseQuery(uri.rawQuery)
        return when {
            request.method == "GET" && uri.path == "/v1/status" -> Response.json(
                200,
                jsonObject(
                    "status" to jsonString(if (engine.rendererAttached()) "ready" else "renderer_unavailable"),
                    "adapter" to jsonString(engine.implementationName),
                    "bind_host" to jsonString(bindHost),
                    "endpoint" to jsonString("http://$bindHost:$PORT"),
                    "folder_access" to (application.apiFolderUri != null).toString(),
                    "plugin" to pluginJson(application.loadedPlugin),
                    "requests" to requestCount.get().toString(),
                ),
            )
            request.method == "GET" && uri.path == "/v1/reencoder" ->
                Response.json(200, jsonObject("plugin" to pluginJson(application.loadedPlugin)))
            request.method == "POST" && uri.path == "/v1/reencoder" -> {
                if (request.body.isEmpty()) throw ApiFailure(400, "EMPTY_PLUGIN", "plugin body is empty")
                val plugin = try {
                    application.loadReencoderPlugin(request.body)
                } catch (error: IllegalArgumentException) {
                    throw ApiFailure(400, "INVALID_PLUGIN", safeMessage(error))
                } catch (error: Exception) {
                    throw ApiFailure(422, "PLUGIN_LOAD_FAILED", safeMessage(error))
                }
                Response.json(200, jsonObject("plugin" to pluginJson(plugin)))
            }
            request.method == "DELETE" && uri.path == "/v1/reencoder" -> {
                application.resetReencoderPlugin()
                Response.json(200, jsonObject("plugin" to "null", "adapter" to jsonString(engine.implementationName)))
            }
            request.method == "POST" && uri.path == "/v1/inspect" -> {
                val source = sourceBytes(request, query)
                Response.json(200, inspectionJson(source))
            }
            request.method == "POST" && uri.path == "/v1/render" -> {
                render(sourceBytes(request, query), query)
            }
            request.method == "POST" && uri.path == "/v1/render-path" -> {
                val path = request.body.toString(Charsets.UTF_8).trim()
                if (path.isEmpty() || path.length > MAX_PATH_LENGTH) {
                    throw ApiFailure(400, "INVALID_PATH", "device path is invalid")
                }
                val file = File(path).canonicalFile
                if (!file.isFile || !file.canRead()) {
                    throw ApiFailure(400, "PATH_UNREADABLE", "device path is not a readable file")
                }
                render(readBounded(file.inputStream(), file.length()), query)
            }
            request.method == "POST" && uri.path == "/v1/render-granted-path" -> {
                val relativePath = request.body.toString(Charsets.UTF_8).trim()
                render(readGrantedFile(relativePath), query)
            }
            request.method == "POST" && uri.path == "/v1/jobs" -> queueJob(sourceBytes(request, query), query)
            request.method == "GET" && uri.path.matches(Regex("/v1/jobs/[0-9]+")) -> {
                pollJob(uri.path.substringAfterLast('/'))
            }
            request.method == "POST" && uri.path.matches(Regex("/v1/jobs/[0-9]+/retry")) -> {
                retryJob(uri.path.split('/')[3])
            }
            request.method == "GET" && uri.path.matches(Regex("/v1/results/[0-9]+/screenshot\\.png")) -> {
                val id = uri.path.split('/')[3]
                val png = synchronized(screenshots) { screenshots[id]?.copyOf() }
                    ?: throw ApiFailure(404, "RESULT_NOT_FOUND", "screenshot result is unavailable")
                Response(200, "image/png", png)
            }
            else -> throw ApiFailure(404, "ROUTE_NOT_FOUND", "route is not available")
        }
    }

    private fun sourceBytes(request: Request, query: Map<String, String>): ByteArray {
        if (query["path"] != null) {
            throw ApiFailure(400, "PATH_ROUTE_REQUIRED", "use /v1/render-path for an on-device path")
        }
        if (request.body.isEmpty()) throw ApiFailure(400, "EMPTY_DDS", "request body is empty")
        return request.body
    }

    private fun readGrantedFile(relativePath: String): ByteArray {
        val treeUri = application.apiFolderUri
            ?: throw ApiFailure(403, "FOLDER_ACCESS_NOT_GRANTED", "choose an API folder in Texture Lab first")
        val components = relativePath.replace('\\', '/').split('/').filter { it.isNotEmpty() }
        if (relativePath.length > MAX_PATH_LENGTH || components.isEmpty() || components.size > MAX_FOLDER_COMPONENTS || components.any { it == "." || it == ".." || it.contains(':') }) {
            throw ApiFailure(400, "INVALID_RELATIVE_PATH", "folder path must stay inside the granted folder")
        }
        return try {
            var documentId = DocumentsContract.getTreeDocumentId(treeUri)
            for (component in components) {
                val children = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, documentId)
                var nextDocumentId: String? = null
                application.contentResolver.query(
                    children,
                    arrayOf(DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME),
                    null,
                    null,
                    null,
                )?.use { cursor ->
                    val idColumn = cursor.getColumnIndexOrThrow(DocumentsContract.Document.COLUMN_DOCUMENT_ID)
                    val nameColumn = cursor.getColumnIndexOrThrow(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
                    while (cursor.moveToNext()) {
                        if (cursor.getString(nameColumn) == component) {
                            nextDocumentId = cursor.getString(idColumn)
                            break
                        }
                    }
                }
                documentId = nextDocumentId
                    ?: throw ApiFailure(404, "FILE_NOT_FOUND", "file is not present in the granted folder")
            }
            val documentUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, documentId)
            application.contentResolver.openInputStream(documentUri)?.let(::readBounded)
                ?: throw ApiFailure(404, "FILE_UNREADABLE", "file could not be opened")
        } catch (error: SecurityException) {
            throw ApiFailure(403, "FOLDER_ACCESS_REVOKED", "the granted folder permission is no longer available")
        }
    }

    private fun buildJobRequest(source: ByteArray, query: Map<String, String>): TextureLabJobManager.Request {
        val selectionIndex = query["texture"]?.toIntOrNull() ?: 0
        val selections = apiCall { engine.inspect(source) }
        val selection = selections.getOrNull(selectionIndex)
            ?: throw ApiFailure(400, "TEXTURE_OUT_OF_RANGE", "texture selection is out of range")
        val targets = apiCall { engine.targets(source, selection) }
        val targetId = query["target"] ?: targets.firstOrNull()?.id
            ?: throw ApiFailure(503, "REENCODER_UNAVAILABLE", "adapter exposes no target for this DDS")
        if (targets.none { it.id == targetId }) {
            throw ApiFailure(400, "TARGET_UNAVAILABLE", "reencode target is unavailable")
        }
        val target = targets.first { it.id == targetId }
        val mode = query["mode"]?.lowercase() ?: "raw"
        if (mode !in target.modes) {
            throw ApiFailure(400, "INVALID_MODE", "mode must be one of ${target.modes.joinToString("/")}")
        }
        val threads = when (val raw = query["threads"]?.lowercase()) {
            null, "", "auto" -> 0
            else -> raw.toIntOrNull() ?: throw ApiFailure(400, "INVALID_THREADS", "threads must be auto or a number")
        }
        if (threads !in target.threads) {
            throw ApiFailure(400, "INVALID_THREADS", "threads must be one of ${target.threads.map { if (it == 0) "auto" else "$it" }.joinToString("/")}")
        }
        val options = ReencodeOptions(mode = mode, threads = threads)
        val instances = query["instances"]?.toIntOrNull() ?: 1
        if (instances !in TextureLabEngine.INSTANCE_COUNTS) {
            throw ApiFailure(400, "INVALID_INSTANCES", "instances must be 1, 1000, 10000, or 100000")
        }
        val zoom = query["zoom"]?.toFloatOrNull() ?: 1f
        if (zoom !in TextureLabEngine.ZOOM_LEVELS) {
            throw ApiFailure(400, "INVALID_ZOOM", "zoom must be 1, 2, 4, or 10")
        }
        val accuracy = try {
            AccuracyMode.parse(query["accuracy"])
        } catch (error: IllegalArgumentException) {
            throw ApiFailure(400, "INVALID_ACCURACY", error.message ?: "accuracy must be global or zoomed")
        }
        return TextureLabJobManager.Request(source, selectionIndex, targetId, instances, zoom, accuracy, options)
    }

    private fun queueJob(source: ByteArray, query: Map<String, String>): Response {
        val jobRequest = buildJobRequest(source, query)
        val id = jobs.submit(jobRequest)
        return Response.json(
            202,
            jsonObject(
                "id" to jsonString(id),
                "status" to jsonString("queued"),
                "adapter" to jsonString(engine.implementationName),
                "accuracy" to jsonString(jobRequest.accuracy.wireName),
                "poll_url" to jsonString("/v1/jobs/$id"),
            ),
        )
    }

    private fun pollJob(id: String): Response {
        val snapshot = jobs.snapshot(id)
            ?: throw ApiFailure(404, "JOB_NOT_FOUND", "job is unavailable")
        val result = snapshot.result
        if (result == null) {
            return Response.json(
                200,
                jsonObject(
                    "id" to jsonString(snapshot.id),
                    "status" to jsonString(snapshot.status),
                    "attempts" to snapshot.attempts.toString(),
                    "adapter" to jsonString(engine.implementationName),
                    "error" to (snapshot.error?.let(::jsonString) ?: "null"),
                ),
            )
        }
        val resultId = synchronized(jobResultIds) {
            jobResultIds.getOrPut(id) {
                val created = resultNumber.incrementAndGet().toString()
                synchronized(screenshots) { screenshots[created] = result.frame.png.copyOf() }
                created
            }
        }
        return Response.json(200, resultJson(resultId, result, snapshot.status, snapshot.attempts))
    }

    private fun retryJob(id: String): Response {
        val retryId = try {
            jobs.retry(id)
        } catch (error: IllegalArgumentException) {
            throw ApiFailure(404, "JOB_NOT_FOUND", safeMessage(error))
        }
        return Response.json(
            202,
            jsonObject(
                "id" to jsonString(retryId),
                "status" to jsonString("queued"),
                "retry_of" to jsonString(id),
                "poll_url" to jsonString("/v1/jobs/$retryId"),
            ),
        )
    }

    private fun inspectionJson(source: ByteArray): String {
        val selections = apiCall { engine.inspect(source) }
        return jsonObject(
            "adapter" to jsonString(engine.implementationName),
            "textures" to jsonArray(selections.map { selection ->
                val targets = apiCall { engine.targets(source, selection) }
                selectionJson(selection, targets)
            }),
        )
    }

    private fun render(source: ByteArray, query: Map<String, String>): Response {
        val request = buildJobRequest(source, query)
        val future = engine.submit(
            request.source,
            request.selectionIndex,
            request.targetId,
            request.instances,
            request.zoom,
            request.accuracy,
            request.options,
        )
        val result = try {
            future.get(RENDER_TIMEOUT_SECONDS, TimeUnit.SECONDS)
        } catch (error: ExecutionException) {
            val cause = error.cause ?: error
            throw ApiFailure(422, "RENDER_FAILED", safeMessage(cause))
        } catch (error: java.util.concurrent.TimeoutException) {
            future.cancel(true)
            throw ApiFailure(504, "RENDER_TIMEOUT", "texture render timed out")
        }
        val id = resultNumber.incrementAndGet().toString()
        synchronized(screenshots) { screenshots[id] = result.frame.png.copyOf() }
        return Response.json(200, resultJson(id, result, "succeeded", 1))
    }

    private fun resultJson(id: String, result: LabResult, status: String, attempts: Int): String {
        val output = result.processing.reencoded
        return jsonObject(
                "id" to jsonString(id),
                "status" to jsonString(status),
                "attempts" to attempts.toString(),
                "adapter" to jsonString(engine.implementationName),
                "selection" to selectionJson(result.processing.selection, listOf(result.processing.target)),
                "output" to jsonObject(
                    "container" to jsonString(output.container),
                    "format" to jsonString(output.texture.format.name),
                    "gl_internal_format" to jsonString("0x${output.texture.format.glInternalFormat.toString(16)}"),
                    "vulkan_source_format" to if (output.texture.format.vulkanSourceFormat == 0) {
                        "null"
                    } else {
                        output.texture.format.vulkanSourceFormat.toString()
                    },
                    "compressed" to output.texture.format.compressed.toString(),
                    "block_width" to output.texture.format.blockWidth.toString(),
                    "block_height" to output.texture.format.blockHeight.toString(),
                    "color_space" to jsonString(output.texture.format.colorSpace),
                    "width" to output.texture.width.toString(),
                    "height" to output.texture.height.toString(),
                    "mip_count" to output.texture.levels.size.toString(),
                    "mips" to jsonArray(output.texture.levels.map { level ->
                        jsonObject(
                            "level" to level.level.toString(),
                            "width" to level.width.toString(),
                            "height" to level.height.toString(),
                            "bytes" to level.bytes.size.toString(),
                        )
                    }),
                    "encoded_bytes" to output.encodedBytes.toString(),
                    "attributes" to jsonMap(output.attributes),
                ),
                "similarity" to jsonObject(
                    "mode" to jsonString(result.accuracy.wireName),
                    "ratio" to jsonNumber(result.similarity.ratio),
                    "exact_pixel_ratio" to jsonNumber(result.similarity.exactPixelRatio),
                    "mean_absolute_error" to jsonNumber(result.similarity.meanAbsoluteError),
                    "max_channel_error" to result.similarity.maxChannelError.toString(),
                    "channel_mean_absolute_error" to rgbaJson(result.similarity.channelMeanAbsoluteError, ::jsonNumber),
                    "channel_max_error" to rgbaJson(result.similarity.channelMaxError) { it.toString() },
                ),
                "renderer" to jsonMap(result.frame.renderer),
                "memory" to memoryJson(result.frame.memory),
                "elapsed_ms" to result.elapsedMs.toString(),
                "decode_ms" to result.processing.decodeMs.toString(),
                "encode_ms" to result.processing.encodeMs.toString(),
                "render_ms" to result.renderMs.toString(),
                "similarity_ms" to result.similarityMs.toString(),
                "timing" to jsonObject(
                    "total_ms" to result.elapsedMs.toString(),
                    "decode_ms" to result.processing.decodeMs.toString(),
                    "encode_ms" to result.processing.encodeMs.toString(),
                    "render_ms" to result.renderMs.toString(),
                    "render_upload_ms" to result.frame.memory.uploadMs.toString(),
                    "render_scene_ms" to result.frame.memory.sceneMs.toString(),
                    "render_comparison_ms" to result.frame.memory.comparisonMs.toString(),
                    "render_draw_ms" to result.frame.memory.drawMs.toString(),
                    "render_memory_snapshot_ms" to result.frame.memory.memoryMs.toString(),
                    "render_png_ms" to result.frame.memory.pngMs.toString(),
                    "similarity_ms" to result.similarityMs.toString(),
                ),
                "screenshot_url" to jsonString("/v1/results/$id/screenshot.png"),
        )
    }

    private fun memoryJson(memory: RenderMemoryStats): String = jsonObject(
        "instances" to memory.instances.toString(),
        "uploaded_texture_objects" to memory.uploadedTextureObjects.toString(),
        "gpu_payload_bytes" to memory.gpuPayloadBytes.toString(),
        "gpu_payload_bytes_if_duplicated" to memory.duplicatedPayloadBytes.toString(),
        "upload_ms" to memory.uploadMs.toString(),
        "draw_ms" to memory.drawMs.toString(),
        "before_upload" to snapshotJson(memory.beforeUpload),
        "after_upload" to snapshotJson(memory.afterUpload),
        "before_scene_draw" to snapshotJson(memory.beforeSceneDraw),
        "after_draw" to snapshotJson(memory.afterDraw),
        "scene_framebuffer_bytes" to memory.sceneFramebufferBytes.toString(),
        "comparison_framebuffer_bytes" to memory.comparisonFramebufferBytes.toString(),
        "pss_delta_after_upload_kb" to (memory.afterUpload.totalPssKb - memory.beforeUpload.totalPssKb).toString(),
        "pss_delta_after_scene_kb" to (memory.afterDraw.totalPssKb - memory.beforeSceneDraw.totalPssKb).toString(),
        "measurement_note" to jsonString("GPU payload is the exact uploaded mip payload; PSS is a median diagnostic and does not measure driver GPU allocation"),
    )

    private fun <T> rgbaJson(values: Array<T>, encode: (T) -> String): String = jsonObject(
        "r" to encode(values[0]),
        "g" to encode(values[1]),
        "b" to encode(values[2]),
        "a" to encode(values[3]),
    )

    private fun rgbaJson(values: DoubleArray, encode: (Double) -> String): String =
        rgbaJson(values.toTypedArray(), encode)

    private fun rgbaJson(values: IntArray, encode: (Int) -> String): String =
        rgbaJson(values.toTypedArray(), encode)

    private fun snapshotJson(snapshot: MemorySnapshot): String = jsonObject(
        "total_pss_kb" to snapshot.totalPssKb.toString(),
        "private_dirty_kb" to snapshot.privateDirtyKb.toString(),
        "native_pss_kb" to snapshot.nativePssKb.toString(),
        "graphics_kb" to (snapshot.graphicsKb?.toString() ?: "null"),
        "native_heap_allocated_bytes" to snapshot.nativeHeapAllocatedBytes.toString(),
        "java_heap_used_bytes" to snapshot.javaHeapUsedBytes.toString(),
        "sample_count" to snapshot.sampleCount.toString(),
    )

    private fun pluginJson(plugin: LoadedReencoderPlugin?): String = plugin?.let {
        jsonObject(
            "id" to jsonString(it.id),
            "name" to jsonString(it.name),
            "size" to it.size.toString(),
        )
    } ?: "null"

    private fun selectionJson(selection: TextureSelection, targets: List<ReencodeTarget>): String = jsonObject(
        "index" to selection.index.toString(),
        "label" to jsonString(selection.label),
        "width" to selection.width.toString(),
        "height" to selection.height.toString(),
        "mip_count" to selection.mipCount.toString(),
        "source_format" to jsonString(selection.sourceFormat),
        "targets" to jsonArray(targets.map { target ->
            jsonObject(
                "id" to jsonString(target.id),
                "label" to jsonString(target.label),
                "modes" to jsonArray(target.modes.map(::jsonString)),
                "threads" to jsonArray(target.threads.map { if (it == 0) jsonString("auto") else jsonString(it.toString()) }),
            )
        }),
    )

    private fun authenticate(header: String?) {
        val expected = "Bearer $authToken".toByteArray(Charsets.US_ASCII)
        val actual = header?.toByteArray(Charsets.US_ASCII) ?: ByteArray(0)
        if (!MessageDigest.isEqual(expected, actual)) {
            throw ApiFailure(401, "UNAUTHORIZED", "bearer token is missing or invalid")
        }
    }

    override fun close() {
        if (!open.compareAndSet(true, false)) return
        runCatching { server.close() }
        clients.shutdownNow()
        jobs.close()
    }

    private data class Request(
        val method: String,
        val target: String,
        val headers: Map<String, String>,
        val body: ByteArray,
    )

    private data class Response(val status: Int, val contentType: String, val body: ByteArray) {
        companion object {
            fun json(status: Int, body: String) = Response(status, "application/json", body.toByteArray(Charsets.UTF_8))
        }
    }

    private class ApiFailure(val status: Int, val code: String, override val message: String) : Exception(message)

    companion object {
        const val PORT = 49322
        private const val MAX_HEADER_BYTES = 16 * 1024
        private const val MAX_REQUEST_BYTES = 64 * 1024 * 1024
        private const val MAX_PATH_LENGTH = 4096
        private const val MAX_FOLDER_COMPONENTS = 64
        private const val MAX_SCREENSHOTS = 8
        private const val SOCKET_TIMEOUT_MS = 70_000
        private const val RENDER_TIMEOUT_SECONDS = 65L

        private fun readRequest(socket: Socket): Request {
            val input = socket.getInputStream()
            val headerBytes = ByteArrayOutputStream()
            var matched = 0
            while (headerBytes.size() < MAX_HEADER_BYTES) {
                val value = input.read()
                if (value < 0) throw ApiFailure(400, "TRUNCATED_HEADERS", "request headers are truncated")
                headerBytes.write(value)
                matched = when {
                    matched == 0 && value == '\r'.code -> 1
                    matched == 1 && value == '\n'.code -> 2
                    matched == 2 && value == '\r'.code -> 3
                    matched == 3 && value == '\n'.code -> 4
                    value == '\r'.code -> 1
                    else -> 0
                }
                if (matched == 4) break
            }
            if (matched != 4) throw ApiFailure(431, "HEADERS_TOO_LARGE", "request headers exceed the limit")
            val lines = headerBytes.toString(Charsets.US_ASCII.name()).split("\r\n")
            val requestLine = lines.firstOrNull()?.split(' ')
            if (requestLine?.size != 3 || requestLine[2] != "HTTP/1.1") {
                throw ApiFailure(400, "INVALID_REQUEST_LINE", "HTTP/1.1 request line is required")
            }
            val headers = linkedMapOf<String, String>()
            for (line in lines.drop(1).filter { it.isNotEmpty() }) {
                val separator = line.indexOf(':')
                if (separator <= 0) throw ApiFailure(400, "INVALID_HEADER", "request header is malformed")
                val name = line.substring(0, separator).trim().lowercase(Locale.ROOT)
                if (name in headers) throw ApiFailure(400, "DUPLICATE_HEADER", "duplicate request header")
                headers[name] = line.substring(separator + 1).trim()
            }
            if (headers["transfer-encoding"] != null) {
                throw ApiFailure(400, "TRANSFER_ENCODING_UNSUPPORTED", "chunked requests are unsupported")
            }
            val contentLength = headers["content-length"]?.toLongOrNull() ?: 0L
            if (contentLength !in 0..MAX_REQUEST_BYTES.toLong()) {
                throw ApiFailure(413, "REQUEST_TOO_LARGE", "request body exceeds the limit")
            }
            val body = readExact(input, contentLength.toInt())
            return Request(requestLine[0], requestLine[1], headers, body)
        }

        private fun readExact(input: InputStream, length: Int): ByteArray {
            val result = ByteArray(length)
            var offset = 0
            while (offset < length) {
                val read = input.read(result, offset, length - offset)
                if (read < 0) throw ApiFailure(400, "TRUNCATED_BODY", "request body is truncated")
                offset += read
            }
            return result
        }

        private fun readBounded(input: InputStream, declaredLength: Long): ByteArray = input.use {
            if (declaredLength !in 1..MAX_REQUEST_BYTES.toLong()) {
                throw ApiFailure(413, "FILE_TOO_LARGE", "DDS file exceeds the limit")
            }
            readExact(it, declaredLength.toInt())
        }

        private fun readBounded(input: InputStream): ByteArray = input.use {
            val output = ByteArrayOutputStream()
            val buffer = ByteArray(64 * 1024)
            while (true) {
                val count = it.read(buffer)
                if (count < 0) break
                if (output.size().toLong() + count > MAX_REQUEST_BYTES) {
                    throw ApiFailure(413, "FILE_TOO_LARGE", "file exceeds the 64 MiB limit")
                }
                output.write(buffer, 0, count)
            }
            if (output.size() == 0) throw ApiFailure(400, "EMPTY_DDS", "file is empty")
            output.toByteArray()
        }

        private fun writeResponse(socket: Socket, response: Response) {
            runCatching {
                val reason = when (response.status) {
                    200 -> "OK"
                    202 -> "Accepted"
                    400 -> "Bad Request"
                    401 -> "Unauthorized"
                    404 -> "Not Found"
                    413 -> "Payload Too Large"
                    422 -> "Unprocessable Content"
                    431 -> "Request Header Fields Too Large"
                    503 -> "Service Unavailable"
                    504 -> "Gateway Timeout"
                    else -> "Internal Server Error"
                }
                val output = BufferedOutputStream(socket.getOutputStream())
                output.write(
                    "HTTP/1.1 ${response.status} $reason\r\n".toByteArray(Charsets.US_ASCII),
                )
                output.write("Content-Type: ${response.contentType}\r\n".toByteArray(Charsets.US_ASCII))
                output.write("Content-Length: ${response.body.size}\r\n".toByteArray(Charsets.US_ASCII))
                output.write("Connection: close\r\n\r\n".toByteArray(Charsets.US_ASCII))
                output.write(response.body)
                output.flush()
            }
        }

        private fun parseQuery(rawQuery: String?): Map<String, String> {
            if (rawQuery.isNullOrEmpty()) return emptyMap()
            return rawQuery.split('&').associate { part ->
                val separator = part.indexOf('=')
                val key = if (separator >= 0) part.substring(0, separator) else part
                val value = if (separator >= 0) part.substring(separator + 1) else ""
                URLDecoder.decode(key, "UTF-8") to URLDecoder.decode(value, "UTF-8")
            }
        }

        private fun jsonObject(vararg entries: Pair<String, String>): String = entries.joinToString(
            separator = ",", prefix = "{", postfix = "}",
        ) { (key, value) -> "${jsonString(key)}:$value" }

        private fun jsonArray(values: List<String>): String = values.joinToString(",", "[", "]")

        private fun jsonMap(values: Map<String, String>): String = jsonObject(
            *values.toSortedMap().map { (key, value) -> key to jsonString(value) }.toTypedArray(),
        )

        private fun jsonString(value: String): String = buildString {
            append('"')
            for (character in value) {
                when (character) {
                    '"' -> append("\\\"")
                    '\\' -> append("\\\\")
                    '\n' -> append("\\n")
                    '\r' -> append("\\r")
                    '\t' -> append("\\t")
                    in '\u0000'..'\u001f' -> append("\\u%04x".format(character.code))
                    else -> append(character)
                }
            }
            append('"')
        }

        private fun jsonNumber(value: Double): String = String.format(Locale.US, "%.9f", value)

        private fun errorJson(code: String, message: String): String = jsonObject(
            "error" to jsonObject("code" to jsonString(code), "message" to jsonString(message)),
        )

        private fun safeMessage(error: Throwable): String =
            error.message?.take(256)?.ifBlank { null } ?: error.javaClass.simpleName

        private fun <T> apiCall(block: () -> T): T = try {
            block()
        } catch (error: IllegalArgumentException) {
            throw ApiFailure(400, "INVALID_DDS", safeMessage(error))
        } catch (error: IllegalStateException) {
            throw ApiFailure(503, "HARNESS_UNAVAILABLE", safeMessage(error))
        }
    }
}
