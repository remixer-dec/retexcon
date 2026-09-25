package com.remixer_dec.texture.lab

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.Build
import android.os.IBinder
import java.util.concurrent.atomic.AtomicReference

class TextureLabApiService : Service() {
    private var server: TextureLabServer? = null

    override fun onCreate() {
        super.onCreate()
        activeService.set(this)
        createNotificationChannel()
        startForeground(NOTIFICATION_ID, notification())
        rebindServer()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int = START_STICKY

    override fun onDestroy() {
        server?.close()
        server = null
        activeService.compareAndSet(this, null)
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    fun stopServer() {
        server?.close()
        server = null
        stopForeground(true)
        stopSelf()
    }

    private fun rebindServer() {
        server?.close()
        server = null
        val application = application as TextureLabApplication
        runCatching {
            server = TextureLabServer(application.engine, application.authToken, application, application.apiBindHost)
                .also { it.start() }
            startupFailure.set(null)
            getSystemService(NotificationManager::class.java)?.notify(NOTIFICATION_ID, notification())
        }.onFailure { error ->
            startupFailure.set(error.message ?: "server startup failed")
        }
    }

    private fun createNotificationChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val channel = NotificationChannel(CHANNEL_ID, "Texture Lab API", NotificationManager.IMPORTANCE_LOW)
        getSystemService(NotificationManager::class.java).createNotificationChannel(channel)
    }

    private fun notification(): Notification = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
        Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("Texture Lab API")
            .setContentText("Listening on ${(application as TextureLabApplication).apiBindHost}:${TextureLabServer.PORT}")
            .setSmallIcon(android.R.drawable.stat_sys_upload)
            .setOngoing(true)
            .build()
    } else {
        Notification.Builder(this)
            .setContentTitle("Texture Lab API")
            .setContentText("Listening on ${(application as TextureLabApplication).apiBindHost}:${TextureLabServer.PORT}")
            .setSmallIcon(android.R.drawable.stat_sys_upload)
            .setOngoing(true)
            .build()
    }

    companion object {
        private const val CHANNEL_ID = "texture-lab-api"
        private const val NOTIFICATION_ID = 49322
        private val startupFailure = AtomicReference<String?>()
        private val activeService = AtomicReference<TextureLabApiService?>()

        val failure: String? get() = startupFailure.get()

        fun start(context: Context) {
            val intent = Intent(context, TextureLabApiService::class.java)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) context.startForegroundService(intent)
            else context.startService(intent)
        }

        fun rebind(context: Context) {
            activeService.get()?.rebindServer() ?: start(context)
        }

        fun stop(context: Context) {
            val service = activeService.get()
            if (service != null) service.stopServer()
            else context.stopService(Intent(context, TextureLabApiService::class.java))
        }
    }
}
