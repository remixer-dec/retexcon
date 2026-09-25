package com.remixer_dec.texture.lab

import com.remixer_dec.texture.core.ReencodeOptions
import java.util.concurrent.ExecutionException
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong

class TextureLabJobManager(private val engine: TextureLabEngine) : AutoCloseable {
    data class Request(
        val source: ByteArray,
        val selectionIndex: Int,
        val targetId: String,
        val instances: Int,
        val zoom: Float,
        val accuracy: AccuracyMode,
        val options: ReencodeOptions = ReencodeOptions(),
    )

    data class Snapshot(
        val id: String,
        val status: String,
        val attempts: Int,
        val result: LabResult? = null,
        val error: String? = null,
    )

    private data class Job(
        val id: String,
        val request: Request,
        var status: String = "queued",
        var attempts: Int = 0,
        var result: LabResult? = null,
        var error: String? = null,
    )

    private val open = AtomicLong()
    private val executor = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "texture-lab-job-worker").apply { isDaemon = true }
    }
    private val jobs = LinkedHashMap<String, Job>()

    fun submit(request: Request): String {
        val id = open.incrementAndGet().toString()
        synchronized(jobs) {
            jobs[id] = Job(id, request.copy(source = request.source.copyOf()))
            trimFinishedJobs()
        }
        executor.execute { run(id) }
        return id
    }

    fun retry(id: String): String {
        val request = synchronized(jobs) { jobs[id]?.request?.let { it.copy(source = it.source.copyOf()) } }
            ?: throw IllegalArgumentException("job is unavailable")
        return submit(request)
    }

    fun snapshot(id: String): Snapshot? = synchronized(jobs) {
        jobs[id]?.let { Snapshot(it.id, it.status, it.attempts, it.result, it.error) }
    }

    override fun close() {
        executor.shutdownNow()
    }

    private fun run(id: String) {
        val job = synchronized(jobs) {
            jobs[id]?.also {
                it.status = "running"
                it.attempts++
            }
        } ?: return
        try {
            val future = engine.submit(
                job.request.source,
                job.request.selectionIndex,
                job.request.targetId,
                job.request.instances,
                job.request.zoom,
                job.request.accuracy,
                job.request.options,
            )
            val result = future.get(RENDER_TIMEOUT_SECONDS, TimeUnit.SECONDS)
            synchronized(jobs) {
                job.status = "succeeded"
                job.result = result
            }
        } catch (error: Exception) {
            val cause = if (error is ExecutionException) error.cause ?: error else error
            synchronized(jobs) {
                job.status = if (cause is java.util.concurrent.TimeoutException) "timeout" else "failed"
                job.error = cause.message?.take(256) ?: cause.javaClass.simpleName
            }
        }
    }

    private fun trimFinishedJobs() {
        while (jobs.size > MAX_JOBS) {
            val removable = jobs.values.firstOrNull { it.status != "queued" && it.status != "running" } ?: return
            jobs.remove(removable.id)
        }
    }

    companion object {
        private const val MAX_JOBS = 8
        private const val RENDER_TIMEOUT_SECONDS = 65L
    }
}
