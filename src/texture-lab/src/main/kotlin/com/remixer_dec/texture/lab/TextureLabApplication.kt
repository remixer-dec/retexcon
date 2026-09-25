package com.remixer_dec.texture.lab

import android.app.Application
import android.net.Uri
import com.remixer_dec.texture.core.NativeRetexconPlugin
import java.io.File
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.concurrent.CopyOnWriteArrayList

data class LoadedReencoderPlugin(val id: String, val name: String, val size: Int)

data class PluginLogEntry(val timestampMillis: Long, val text: String)

class TextureLabApplication : Application() {
    lateinit var engine: TextureLabEngine
        private set
    val authToken: String by lazy { provisionedToken() }
    @Volatile
    var loadedPlugin: LoadedReencoderPlugin? = null
        private set
    private var loadedPluginFile: File? = null
    @Volatile
    private var pluginLogSnapshot: List<PluginLogEntry> = emptyList()
    private val pluginLogLock = Any()
    private val pluginLogListeners = CopyOnWriteArrayList<(List<PluginLogEntry>) -> Unit>()
    var apiFolderUri: Uri?
        get() = getSharedPreferences(PREFERENCES, MODE_PRIVATE).getString(API_FOLDER_URI, null)?.let(Uri::parse)
        private set(value) {
            getSharedPreferences(PREFERENCES, MODE_PRIVATE).edit()
                .putString(API_FOLDER_URI, value?.toString())
                .apply()
        }

    fun saveApiFolderUri(uri: Uri) {
        apiFolderUri = uri
    }

    val apiBindHost: String
        get() = getSharedPreferences(PREFERENCES, MODE_PRIVATE).getString(API_BIND_HOST, null)
            ?: TextureLabNetwork.interfaces().firstOrNull()?.address
            ?: "127.0.0.1"

    // The API server is opt-in: it stays off until the user starts it, and the
    // choice survives process restarts / hot reloads.
    var apiServerEnabled: Boolean
        get() = getSharedPreferences(PREFERENCES, MODE_PRIVATE).getBoolean(API_SERVER_ENABLED, false)
        set(value) {
            getSharedPreferences(PREFERENCES, MODE_PRIVATE).edit()
                .putBoolean(API_SERVER_ENABLED, value)
                .apply()
        }

    fun saveApiBindHost(host: String) {
        getSharedPreferences(PREFERENCES, MODE_PRIVATE).edit()
            .putString(API_BIND_HOST, host)
            .apply()
        if (apiServerEnabled) TextureLabApiService.rebind(this)
    }

    @Synchronized
    fun loadReencoderPlugin(bytes: ByteArray): LoadedReencoderPlugin {
        require(bytes.size in 52..MAX_PLUGIN_BYTES) { "plugin must be a non-empty ARM32 shared object under 32 MiB" }
        require(bytes[0] == 0x7f.toByte() && bytes.copyOfRange(1, 4).contentEquals("ELF".toByteArray()) &&
            bytes[4] == 1.toByte() && bytes[5] == 1.toByte() && bytes.u16(16) == 3 && bytes.u16(18) == 40) {
            "plugin must be a little-endian ARM32 ET_DYN .so; link the .o first"
        }
        val id = MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
        loadedPlugin?.takeIf { it.id == id }?.let { return it }
        val directory = File(codeCacheDir, "texture-lab-plugins").apply { mkdirs() }
        val temporary = File(directory, "$id.pending")
        val plugin = File(directory, "$id.so")
        temporary.writeBytes(bytes)
        plugin.delete()
        check(temporary.renameTo(plugin)) { "could not publish plugin" }
        check(plugin.setReadOnly()) { "could not make plugin read-only" }
        val name = try {
            NativeRetexconPlugin.load(plugin)
        } catch (error: Exception) {
            plugin.delete()
            throw error
        }
        loadedPluginFile?.takeIf { it != plugin }?.delete()
        loadedPluginFile = plugin
        val loaded = LoadedReencoderPlugin(id, name, bytes.size)
        loadedPlugin = loaded
        recordPluginEvent("hot-swap load: ${loaded.name} id=${id.take(12)} size=${loaded.size} bytes")
        return loaded
    }

    @Synchronized
    fun resetReencoderPlugin() {
        val hadPlugin = loadedPlugin != null
        NativeRetexconPlugin.reset()
        loadedPluginFile?.delete()
        loadedPluginFile = null
        loadedPlugin = null
        if (hadPlugin) recordPluginEvent("hot-swap reset: built-in encoder")
    }

    fun pluginLog(): List<PluginLogEntry> = pluginLogSnapshot

    fun addPluginLogListener(listener: (List<PluginLogEntry>) -> Unit) {
        pluginLogListeners.add(listener)
    }

    fun removePluginLogListener(listener: (List<PluginLogEntry>) -> Unit) {
        pluginLogListeners.remove(listener)
    }

    private fun recordPluginEvent(text: String) {
        val snapshot = synchronized(pluginLogLock) {
            (pluginLogSnapshot + PluginLogEntry(System.currentTimeMillis(), text))
                .takeLast(MAX_PLUGIN_LOG_ENTRIES)
                .also { pluginLogSnapshot = it }
        }
        pluginLogListeners.forEach { it(snapshot) }
    }

    override fun onCreate() {
        super.onCreate()
        engine = TextureLabEngine(this)
        // Auto-restore the server after a process restart (e.g. an APK hot
        // reload) only when the user had it running.
        if (apiServerEnabled) runCatching { TextureLabApiService.start(this) }
    }

    fun statusText(): String {
        return buildString {
            append("Adapter: ${engine.implementationName}\n")
            append("Plugin: ${loadedPlugin?.let { "${it.name} (${it.id.take(12)}…, ${it.size} bytes)" } ?: "built-in encoder"}\n")
            append("Renderer: ${if (engine.rendererAttached()) "ready" else "unavailable"}\n")
            if (!apiServerEnabled) {
                append("API: stopped\n")
            } else {
                val apiFailure = TextureLabApiService.failure
                if (apiFailure == null) append("API: http://$apiBindHost:${TextureLabServer.PORT} (LAN service)\n")
                else append("API: unavailable ($apiFailure)\n")
            }
            append("Granted API folder: ${if (apiFolderUri == null) "none" else "configured"}\n")
            append("Authentication: configured")
        }
    }

    override fun onTerminate() {
        resetReencoderPlugin()
        engine.close()
        super.onTerminate()
    }

    private fun provisionedToken(): String {
        val tokenFile = File(filesDir, "auth-token")
        if (tokenFile.isFile) {
            val token = tokenFile.readText(Charsets.US_ASCII).trim()
            require(token.length == 64 && token.all { it in "0123456789abcdef" }) {
                "authentication token is malformed"
            }
            return token
        }
        val random = ByteArray(32).also { SecureRandom().nextBytes(it) }
        val token = random.joinToString("") { "%02x".format(it.toInt() and 0xff) }
        val temporary = File(filesDir, "auth-token.pending")
        temporary.writeText(token, Charsets.US_ASCII)
        check(temporary.renameTo(tokenFile)) { "could not provision authentication token" }
        return token
    }

    private fun ByteArray.u16(offset: Int): Int =
        (this[offset].toInt() and 0xff) or ((this[offset + 1].toInt() and 0xff) shl 8)

    private companion object {
        const val PREFERENCES = "texture-lab"
        const val API_FOLDER_URI = "api-folder-uri"
        const val API_BIND_HOST = "api-bind-host"
        const val API_SERVER_ENABLED = "api-server-enabled"
        const val MAX_PLUGIN_BYTES = 32 * 1024 * 1024
        const val MAX_PLUGIN_LOG_ENTRIES = 80
    }
}
