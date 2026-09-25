package com.remixer_dec.texture.lab

import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.view.MotionEvent
import android.view.Gravity
import android.view.ViewGroup
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Spinner
import android.widget.TextView
import com.remixer_dec.texture.core.ReencodeOptions
import com.remixer_dec.texture.core.ReencodeTarget
import com.remixer_dec.texture.core.TextureSelection
import java.io.ByteArrayOutputStream
import java.util.concurrent.ExecutionException

class MainActivity : Activity() {
    private lateinit var preview: TexturePreviewView
    private lateinit var status: TextView
    private lateinit var timingOverlay: TextView
    private lateinit var textureSpinner: Spinner
    private lateinit var targetSpinner: Spinner
    private lateinit var modeSpinner: Spinner
    private lateinit var threadsSpinner: Spinner
    private lateinit var instancesSpinner: Spinner
    private lateinit var zoomSpinner: Spinner
    private lateinit var renderButton: Button
    private lateinit var originalButton: Button
    private lateinit var serverButton: Button
    private lateinit var backgroundSpinner: Spinner
    private lateinit var apiHostSpinner: Spinner
    private lateinit var labApplication: TextureLabApplication
    private var apiHostOptions = emptyList<TextureLabNetworkInterface>()
    private var apiHostInitialized = false
    private var sourceBytes: ByteArray? = null
    private var sourceName = ""
    private var selections = emptyList<TextureSelection>()
    private var targets = emptyList<ReencodeTarget>()
    private var modeValues = listOf("raw")
    private var threadValues = listOf(0)
    private var originalTexture: com.remixer_dec.texture.core.GpuTexture? = null
    private var outputTexture: com.remixer_dec.texture.core.GpuTexture? = null
    private val pluginLogListener: (List<PluginLogEntry>) -> Unit = { entries ->
        runOnUiThread { onPluginLogChanged(entries) }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        labApplication = application as TextureLabApplication
        preview = TexturePreviewView(this)
        status = TextView(this).apply {
            textSize = 14f
            setPadding(24, 16, 24, 16)
            text = labApplication.statusText()
        }
        timingOverlay = TextView(this).apply {
            setTextColor(android.graphics.Color.WHITE)
            setShadowLayer(1f, 1f, 1f, android.graphics.Color.BLACK)
            typeface = android.graphics.Typeface.MONOSPACE
            textSize = 13f
            gravity = Gravity.END
            setPadding(dp(10), dp(6), dp(10), dp(6))
            text = timingPlaceholder()
        }
        apiHostSpinner = Spinner(this).apply {
            onItemSelectedListener = SimpleItemSelectedListener {
                if (!apiHostInitialized) return@SimpleItemSelectedListener
                apiHostOptions.getOrNull(selectedItemPosition)?.let { option ->
                    if (option.address != labApplication.apiBindHost) labApplication.saveApiBindHost(option.address)
                    status.text = labApplication.statusText()
                }
            }
        }
        refreshApiHosts()
        textureSpinner = Spinner(this).apply {
            onItemSelectedListener = SimpleItemSelectedListener { refreshTargets() }
        }
        targetSpinner = Spinner(this).apply {
            onItemSelectedListener = SimpleItemSelectedListener { refreshSettingsSpinners() }
        }
        modeSpinner = Spinner(this)
        threadsSpinner = Spinner(this)
        refreshSettingsSpinners()
        originalButton = Button(this).apply {
            text = "Hold to show original"
            isEnabled = false
            setOnTouchListener { _, event ->
                val original = originalTexture
                val output = outputTexture
                if (original == null || output == null) return@setOnTouchListener false
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        alpha = 0.55f
                        labApplication.engine.display(original, selectedInstances(), selectedZoom())
                        true
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        alpha = 1f
                        labApplication.engine.display(output, selectedInstances(), selectedZoom())
                        true
                    }
                    else -> true
                }
            }
        }
        backgroundSpinner = Spinner(this).apply {
            adapter = spinnerAdapter(listOf("Black", "White", "Checkerboard"))
            onItemSelectedListener = SimpleItemSelectedListener {
                preview.setBackground(PreviewBackground.values()[selectedItemPosition.coerceIn(0, 2)])
            }
        }
        instancesSpinner = Spinner(this).apply {
            adapter = spinnerAdapter(listOf("1", "1,000", "10,000", "100,000"))
            onItemSelectedListener = SimpleItemSelectedListener {
                val texture = outputTexture ?: originalTexture ?: return@SimpleItemSelectedListener
                labApplication.engine.display(texture, selectedInstances(), selectedZoom())
            }
        }
        zoomSpinner = Spinner(this).apply {
            adapter = spinnerAdapter(listOf("1×", "2×", "4×", "10×"))
            onItemSelectedListener = SimpleItemSelectedListener {
                val texture = outputTexture ?: originalTexture ?: return@SimpleItemSelectedListener
                labApplication.engine.display(texture, selectedInstances(), selectedZoom())
            }
        }
        renderButton = Button(this).apply {
            text = "Convert and render"
            isEnabled = false
            setOnClickListener { renderSelected() }
        }
        val pickButton = Button(this).apply {
            text = "Pick DDS file"
            setOnClickListener { pickFile() }
        }
        val grantFolderButton = Button(this).apply {
            text = "Grant API folder"
            setOnClickListener { grantApiFolder() }
        }
        val copyTokenButton = Button(this).apply {
            text = "Copy API token"
            setOnClickListener {
                val clipboard = getSystemService(CLIPBOARD_SERVICE) as android.content.ClipboardManager
                clipboard.setPrimaryClip(android.content.ClipData.newPlainText("Texture Lab API token", labApplication.authToken))
                status.text = "API token copied to clipboard\n\n${labApplication.statusText()}"
            }
        }
        serverButton = Button(this).apply {
            text = serverButtonLabel()
            setOnClickListener {
                val enable = !labApplication.apiServerEnabled
                labApplication.apiServerEnabled = enable
                if (enable) TextureLabApiService.start(this@MainActivity)
                else TextureLabApiService.stop(this@MainActivity)
                text = serverButtonLabel()
                status.text = (if (enable) "API server starting…\n\n" else "API server stopped\n\n") +
                    labApplication.statusText()
            }
        }
        val controls = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(16, 12, 16, 8)
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(pickButton, LinearLayout.LayoutParams(0, -2, 1f))
                addView(grantFolderButton, LinearLayout.LayoutParams(0, -2, 1f))
            }, matchWidth())
            addView(label("API interface"), matchWidth())
            addView(apiHostSpinner, matchWidth())
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(copyTokenButton, LinearLayout.LayoutParams(0, -2, 1f))
                addView(serverButton, LinearLayout.LayoutParams(0, -2, 1f))
            }, matchWidth())
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(originalButton, LinearLayout.LayoutParams(0, -2, 1f))
                addView(backgroundSpinner, LinearLayout.LayoutParams(0, -2, 1f))
            }, matchWidth())
            addView(label("Texture"), matchWidth())
            addView(textureSpinner, matchWidth())
            addView(label("Output format"), matchWidth())
            addView(targetSpinner, matchWidth())
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(optionColumn("ASTC mode", modeSpinner), LinearLayout.LayoutParams(0, -2, 1f))
                addView(optionColumn("Threads", threadsSpinner), LinearLayout.LayoutParams(0, -2, 1f))
            }, matchWidth())
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(optionColumn("Instances", instancesSpinner), LinearLayout.LayoutParams(0, -2, 1f))
                addView(optionColumn("Zoom", zoomSpinner), LinearLayout.LayoutParams(0, -2, 1f))
            }, matchWidth())
            addView(renderButton, matchWidth())
        }
        val statusScroll = ScrollView(this).apply {
            addView(status, ViewGroup.LayoutParams(-1, -2))
        }
        val previewFrame = android.widget.FrameLayout(this).apply {
            addView(preview, android.widget.FrameLayout.LayoutParams(-1, -1))
            val overlayParams = android.widget.FrameLayout.LayoutParams(-2, -2, Gravity.END or Gravity.BOTTOM)
            overlayParams.setMargins(dp(8), dp(8), dp(8), dp(8))
            addView(timingOverlay, overlayParams)
        }
        setContentView(
            LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.TOP
                addView(controls, ViewGroup.LayoutParams(-1, -2))
                addView(previewFrame, LinearLayout.LayoutParams(-1, 0, 1f))
                addView(statusScroll, LinearLayout.LayoutParams(-1, dp(170)))
            },
        )
    }

    override fun onResume() {
        super.onResume()
        preview.onResume()
        labApplication.engine.attachRenderer(preview)
        refreshApiHosts()
        labApplication.addPluginLogListener(pluginLogListener)
        if (::serverButton.isInitialized) serverButton.text = serverButtonLabel()
        if (sourceBytes == null) status.text = labApplication.statusText()
    }

    override fun onPause() {
        labApplication.removePluginLogListener(pluginLogListener)
        super.onPause()
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == PICK_API_FOLDER) {
            if (resultCode != RESULT_OK) return
            val uri = data?.data ?: return
            runCatching {
                contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
                labApplication.saveApiFolderUri(uri)
                status.text = "API folder granted\n${uri.lastPathSegment ?: uri}\n\n${labApplication.statusText()}"
            }.onFailure { showFailure(it) }
            return
        }
        if (requestCode != PICK_DDS || resultCode != RESULT_OK) return
        val uri = data?.data ?: return
        runCatching {
            contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        loadFile(uri)
    }

    private fun pickFile() {
        startActivityForResult(
            Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*"
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
            },
            PICK_DDS,
        )
    }

    private fun grantApiFolder() {
        startActivityForResult(
            Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
            },
            PICK_API_FOLDER,
        )
    }

    private fun refreshApiHosts() {
        apiHostOptions = TextureLabNetwork.interfaces()
        if (apiHostOptions.none { it.address == "127.0.0.1" }) {
            apiHostOptions = listOf(TextureLabNetworkInterface("Local only", "127.0.0.1")) + apiHostOptions
        }
        apiHostSpinner.adapter = spinnerAdapter(apiHostOptions.map { it.label })
        val configuredHost = labApplication.apiBindHost
        val configuredIndex = apiHostOptions.indexOfFirst { it.address == configuredHost }
        val selected = configuredIndex.coerceAtLeast(0)
        if (configuredIndex < 0) labApplication.saveApiBindHost(apiHostOptions[selected].address)
        apiHostInitialized = false
        apiHostSpinner.setSelection(selected)
        apiHostInitialized = true
    }

    private fun loadFile(uri: Uri) {
        setBusy("Loading DDS…")
        Thread({
            try {
                val bytes = contentResolver.openInputStream(uri)?.use { input ->
                    val output = ByteArrayOutputStream()
                    val buffer = ByteArray(64 * 1024)
                    while (true) {
                        val count = input.read(buffer)
                        if (count < 0) break
                        if (output.size().toLong() + count > MAX_DDS_BYTES) {
                            throw IllegalArgumentException("DDS exceeds the 64 MiB harness limit")
                        }
                        output.write(buffer, 0, count)
                    }
                    output.toByteArray()
                } ?: throw IllegalArgumentException("selected file could not be opened")
                val inspected = labApplication.engine.inspect(bytes)
                runOnUiThread {
                    sourceBytes = bytes
                    sourceName = uri.lastPathSegment ?: "selected.dds"
                    originalTexture = null
                    outputTexture = null
                    originalButton.isEnabled = false
                    selections = inspected
                    textureSpinner.adapter = spinnerAdapter(inspected.map { it.label })
                    textureSpinner.setSelection(0)
                    refreshTargets()
                    status.text = buildString {
                        append("$sourceName (${formatBytes(bytes.size.toLong())})\n")
                        append("Textures: ${inspected.size}\n")
                        append(labApplication.statusText())
                    }
                    renderOriginal(bytes)
                }
            } catch (error: Exception) {
                runOnUiThread { showFailure(error) }
            }
        }, "texture-lab-file").start()
    }

    private fun refreshTargets() {
        val bytes = sourceBytes ?: return
        val selection = selections.getOrNull(textureSpinner.selectedItemPosition) ?: return
        try {
            targets = labApplication.engine.targets(bytes, selection)
            targetSpinner.adapter = spinnerAdapter(targets.map { it.label })
            refreshSettingsSpinners()
            renderButton.isEnabled = targets.isNotEmpty()
            if (targets.isEmpty()) {
                status.text = "${selection.label}: ${selection.sourceFormat}, ${selection.width}×${selection.height}, " +
                    "${selection.mipCount} mip(s)\n\nThe current adapter exposes no target for this DDS. " +
                    "Connect the custom reencoder in TextureComponents.kt."
            }
        } catch (error: Exception) {
            showFailure(error)
        }
    }

    private fun refreshSettingsSpinners() {
        val target = targets.getOrNull(targetSpinner.selectedItemPosition)
        modeValues = target?.modes ?: listOf("raw")
        threadValues = target?.threads ?: listOf(0)
        modeSpinner.adapter = spinnerAdapter(modeValues.map(::modeLabel))
        threadsSpinner.adapter = spinnerAdapter(threadValues.map(::threadLabel))
        modeSpinner.isEnabled = modeValues.size > 1
        threadsSpinner.isEnabled = threadValues.size > 1
    }

    private fun modeLabel(mode: String): String = when (mode) {
        "guided" -> "Guided (Soft)"
        "transcode" -> "Transcode (lossy)"
        else -> "Raw"
    }

    private fun threadLabel(threads: Int): String = if (threads == 0) "Auto" else threads.toString()

    // Bottom-right overlay. `render` and `total` exclude the harness-only stages
    // (RSS sampling and PNG encoding) so they reflect useful work; the residual
    // decode/encode/render/similarity accounting is folded into `others`. Fixed
    // label and value columns keep the block from moving between renders.
    private fun timingText(result: LabResult): String {
        val technical = result.frame.memory.memoryMs + result.frame.memory.pngMs
        val total = (result.elapsedMs - technical).coerceAtLeast(0)
        val render = (result.renderMs - technical).coerceAtLeast(0)
        val others = (total - result.processing.decodeMs - result.processing.encodeMs - render).coerceAtLeast(0)
        return listOf(
            timingLine("total", total),
            timingLine("decode", result.processing.decodeMs),
            timingLine("encode", result.processing.encodeMs),
            timingLine("render", render),
            timingLine("others", others),
        ).joinToString("\n")
    }

    private fun timingLine(label: String, value: Long): String =
        label.padEnd(7) + value.toString().padStart(6) + " ms"

    private fun timingPlaceholder(): String =
        listOf("total", "decode", "encode", "render", "others").joinToString("\n") { timingLine(it, 0) }

    private fun onPluginLogChanged(entries: List<PluginLogEntry>) {
        if (sourceBytes != null) refreshTargets()
        status.text = labApplication.statusText()
    }

    private fun renderSelected() {
        val bytes = sourceBytes ?: return
        val selectionIndex = textureSpinner.selectedItemPosition
        val target = targets.getOrNull(targetSpinner.selectedItemPosition) ?: return
        setBusy("Converting and rendering…")
        val instances = selectedInstances()
        val options = ReencodeOptions(
            mode = modeValues.getOrElse(modeSpinner.selectedItemPosition) { "raw" },
            threads = threadValues.getOrElse(threadsSpinner.selectedItemPosition) { 0 },
        )
        val future = labApplication.engine.submit(bytes, selectionIndex, target.id, instances, selectedZoom(), options = options)
        Thread({
            try {
                val result = future.get()
                runOnUiThread {
                    renderButton.isEnabled = true
                    outputTexture = result.processing.reencoded.texture
                    timingOverlay.text = timingText(result)
                    originalButton.isEnabled = originalTexture != null
                    val output = result.processing.reencoded
                    status.text = buildString {
                        append("$sourceName\n")
                        append("${result.processing.selection.label}: ${result.processing.selection.sourceFormat}\n")
                        append("Output: ${output.texture.format.name}, ${output.texture.width}×${output.texture.height}, ")
                        append("${output.texture.levels.size} mip(s), ${formatBytes(output.encodedBytes)}\n")
                        append("Similarity: ${"%.6f".format(result.similarity.ratio)}\n")
                        append("Exact pixels: ${"%.6f".format(result.similarity.exactPixelRatio)}\n")
                        append("Mean / max channel error: ${"%.4f".format(result.similarity.meanAbsoluteError)} / ")
                        append("${result.similarity.maxChannelError}\n")
                        append("RGBA mean error: ${result.similarity.channelMeanAbsoluteError.joinToString(" / ") { "%.3f".format(it) }}\n")
                        append("RGBA max error: ${result.similarity.channelMaxError.joinToString(" / ")}\n")
                        append("Scene: ${result.frame.memory.instances} draws, one shared texture, ${selectedZoom()}× zoom\n")
                        append("Scene capture: ${result.frame.width}×${result.frame.height}; comparison: " +
                            "${result.frame.comparisonWidth}×${result.frame.comparisonHeight}\n")
                        append("GPU payload (one shared texture): ${formatBytes(result.frame.memory.gpuPayloadBytes)}\n")
                        append("If duplicated per instance: ${formatBytes(result.frame.memory.duplicatedPayloadBytes)}\n")
                        append("Framebuffer payloads: scene ${formatBytes(result.frame.memory.sceneFramebufferBytes)}, " +
                            "comparison ${formatBytes(result.frame.memory.comparisonFramebufferBytes)}\n")
                        append("Upload/draw: ${result.frame.memory.uploadMs}/${result.frame.memory.drawMs} ms\n")
                        append("PSS diagnostic (median of ${result.frame.memory.afterDraw.sampleCount} samples): " +
                            "before ${formatKib(result.frame.memory.beforeUpload.totalPssKb)}, " +
                            "after upload ${formatKib(result.frame.memory.afterUpload.totalPssKb)}, " +
                            "before scene ${formatKib(result.frame.memory.beforeSceneDraw.totalPssKb)}, " +
                            "after scene ${formatKib(result.frame.memory.afterDraw.totalPssKb)}\n")
                        append("Native heap after scene: ${formatBytes(result.frame.memory.afterDraw.nativeHeapAllocatedBytes)}\n")
                        append(result.frame.renderer.entries.joinToString("\n") { "${it.key}: ${it.value}" })
                    }
                }
            } catch (error: Exception) {
                val cause = if (error is ExecutionException) error.cause ?: error else error
                runOnUiThread { showFailure(cause) }
            }
        }, "texture-lab-result").start()
    }

    private fun serverButtonLabel(): String =
        if (labApplication.apiServerEnabled) "Stop server" else "Start server"

    private fun setBusy(message: String) {
        renderButton.isEnabled = false
        status.text = message
    }

    private fun showFailure(error: Throwable) {
        renderButton.isEnabled = sourceBytes != null && targets.isNotEmpty()
        status.text = "FAILED\n${error.message ?: error.javaClass.simpleName}\n\n${labApplication.statusText()}"
    }

    private fun renderOriginal(bytes: ByteArray) {
        status.text = "Original preview…\n${labApplication.statusText()}"
        val future = labApplication.engine.submitOriginal(bytes, textureSpinner.selectedItemPosition, selectedZoom())
        Thread({
            try {
                val result = future.get()
                runOnUiThread {
                    if (sourceBytes !== bytes) return@runOnUiThread
                    originalTexture = result.texture
                    status.text = "Original rendered (${formatBytes(result.image.pixels.size.toLong())} RGBA)\n" +
                        "Choose a target and convert when ready.\n${labApplication.statusText()}"
                }
            } catch (error: Exception) {
                val cause = if (error is ExecutionException) error.cause ?: error else error
                runOnUiThread { status.text = "Original preview failed\n${cause.message ?: cause.javaClass.simpleName}" }
            }
        }, "texture-lab-original").start()
    }

    private fun selectedInstances(): Int = intArrayOf(1, 1_000, 10_000, 100_000)[instancesSpinner.selectedItemPosition.coerceIn(0, 3)]

    private fun selectedZoom(): Float = floatArrayOf(1f, 2f, 4f, 10f)[zoomSpinner.selectedItemPosition.coerceIn(0, 3)]

    private fun optionColumn(title: String, spinner: Spinner) = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        addView(label(title), matchWidth())
        addView(spinner, matchWidth())
    }

    private fun formatBytes(bytes: Long): String = String.format(
        java.util.Locale.US,
        "%.2f MiB (%.2f MB)",
        bytes / (1024.0 * 1024.0),
        bytes / 1_000_000.0,
    )

    private fun formatKib(kib: Int): String = formatBytes(kib.toLong() * 1024L)

    private fun spinnerAdapter(labels: List<String>) = ArrayAdapter(
        this,
        android.R.layout.simple_spinner_item,
        labels,
    ).also { it.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }

    private fun label(value: String) = TextView(this).apply {
        text = value
        setPadding(8, 8, 8, 0)
    }

    private fun matchWidth() = LinearLayout.LayoutParams(-1, -2)

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    private class SimpleItemSelectedListener(private val selected: () -> Unit) :
        android.widget.AdapterView.OnItemSelectedListener {
        override fun onItemSelected(parent: android.widget.AdapterView<*>?, view: android.view.View?, position: Int, id: Long) {
            selected()
        }

        override fun onNothingSelected(parent: android.widget.AdapterView<*>?) = Unit
    }

    private companion object {
        const val PICK_DDS = 1001
        const val PICK_API_FOLDER = 1002
        const val MAX_DDS_BYTES = 64L * 1024L * 1024L
    }
}
