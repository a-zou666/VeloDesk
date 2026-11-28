package dev.rdpplus.audioout

import android.media.*
import android.media.projection.MediaProjection
import android.os.Handler
import android.os.Process
import android.util.Log
import java.util.concurrent.atomic.AtomicBoolean

/** Capture and playback have independent clocks; a bounded PCM ring absorbs batches and corrects drift. */
class AudioRelay(private val projection: MediaProjection, private val manager: AudioManager,
                 initialDeviceId: Int, initialVolume: Float, val mode: AudioMode, private val main: Handler,
                 private val report: (Metrics) -> Unit, private val finished: (String?) -> Unit) {
    data class Metrics(val latencyMs: Double, val underruns: Int, val discards: Long, val bufferMs: Double,
                       val trackRate: Int, val captureRate: Int, val systemRate: String?, val performanceMode: Int,
                       val refilling: Boolean)
    private val stopping = AtomicBoolean(false)
    private val control = Any()
    @Volatile var deviceId = initialDeviceId; private set
    @Volatile private var volume = initialVolume
    @Volatile private var failure: String? = null
    @Volatile private var ring: PcmRingBuffer? = null
    @Volatile private var captureWorker: Thread? = null
    private var playbackWorker: Thread? = null
    private var input: AudioRecord? = null
    private var output: AudioTrack? = null
    private var systemRate: String? = null
    private val projectionCallback = object : MediaProjection.Callback() {
        override fun onStop() { if (!stopping.get()) stop("系统已停止播放声音捕获") }
    }
    private val routeListener = AudioRouting.OnRoutingChangedListener { routing ->
        if (!stopping.get()) {
            val actual = routing.routedDevice
            if (actual != null && actual.id != deviceId) stop("系统未采用所选输出设备，请重新选择输出")
        }
    }
    private val diagnosticsTick = object : Runnable {
        override fun run() {
            if (stopping.get()) return
            val metrics = synchronized(control) {
                val track = output; val record = input; val fifo = ring
                if (track == null || record == null || fifo == null) null else {
                    val level = fifo.snapshot()
                    Metrics(AudioBuffers.estimatedMs(record.bufferSizeInFrames, track.bufferSizeInFrames, level.frames, track.sampleRate),
                        track.underrunCount, level.discards, AudioBuffers.milliseconds(level.frames, track.sampleRate),
                        track.sampleRate, record.sampleRate, systemRate, track.performanceMode, level.refilling)
                }
            }
            if (metrics != null && !stopping.get()) { report(metrics); main.postDelayed(this, 1000) }
        }
    }

    fun start() {
        try {
            projection.registerCallback(projectionCallback, main)
            playbackWorker = Thread({ run() }, "audio-out-play").also { it.start() }
        } catch (e: Exception) {
            projection.unregisterCallback(projectionCallback); projection.stop()
            throw e
        }
    }
    private fun rememberFailure(e: Exception) {
        Log.e("AudioOut", "Audio relay failed", e)
        if (failure == null) failure = e.message ?: e.javaClass.simpleName
    }
    fun stop(reason: String? = null) {
        if (reason != null && failure == null) failure = reason
        if (stopping.getAndSet(true)) return
        ring?.close(); captureWorker?.interrupt(); playbackWorker?.interrupt()
        try {
            synchronized(control) {
                input?.let { if (it.recordingState == AudioRecord.RECORDSTATE_RECORDING) it.stop() }
                output?.let { if (it.playState == AudioTrack.PLAYSTATE_PLAYING) it.pause(); it.flush() }
            }
        } catch (e: Exception) { rememberFailure(e) }
    }
    fun setVolume(value: Float) = synchronized(control) {
        volume = value
        output?.let { check(it.setVolume(value) == AudioTrack.SUCCESS) { "无法设置播放音量" } }
    }
    fun setDevice(id: Int) = synchronized(control) {
        val device = AndroidOutputs.native(manager, id)
        output?.let { check(it.setPreferredDevice(device)) { "系统拒绝所选输出设备" } }
        deviceId = id
    }

    private fun captureLoop(record: AudioRecord, fifo: PcmRingBuffer, chunkFrames: Int) {
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO)
            if (stopping.get()) return
            record.startRecording()
            val pcm = ShortArray(chunkFrames * AudioBuffers.CHANNELS)
            while (!stopping.get()) {
                val count = record.read(pcm, 0, pcm.size, AudioRecord.READ_BLOCKING)
                if (stopping.get()) break
                check(count > 0 && count % AudioBuffers.CHANNELS == 0) { "播放声音捕获失败 ($count)" }
                if (!fifo.offer(pcm, count)) break
            }
        } catch (e: Exception) { if (!stopping.get()) { rememberFailure(e); stop() } }
    }

    private fun run() {
        var record: AudioRecord? = null
        var track: AudioTrack? = null
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO)
            systemRate = manager.getProperty(AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE)?.takeIf { it.isNotBlank() }
            val rate = AudioBuffers.sampleRate(systemRate)
            val plan = AudioBuffers.plan(
                AudioRecord.getMinBufferSize(rate, AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT),
                AudioTrack.getMinBufferSize(rate, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT), rate, mode)
            val config = AudioPlaybackCaptureConfiguration.Builder(projection)
                .addMatchingUsage(AudioAttributes.USAGE_MEDIA).addMatchingUsage(AudioAttributes.USAGE_GAME)
                .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN).excludeUid(Process.myUid()).build()
            val capture = AudioRecord.Builder().setAudioPlaybackCaptureConfig(config)
                .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setEncoding(AudioFormat.ENCODING_PCM_16BIT).setChannelMask(AudioFormat.CHANNEL_IN_STEREO).build())
                .setBufferSizeInBytes(plan.recordBytes).build()
            record = capture
            check(capture.state == AudioRecord.STATE_INITIALIZED) { "播放声音捕获初始化失败" }
            val playback = AudioTrack.Builder().setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                .setAudioFormat(AudioFormat.Builder().setSampleRate(rate).setEncoding(AudioFormat.ENCODING_PCM_16BIT).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
                .setTransferMode(AudioTrack.MODE_STREAM).setBufferSizeInBytes(plan.playbackBytes)
                .setPerformanceMode(if (AudioBuffers.parameters(mode).lowLatency) AudioTrack.PERFORMANCE_MODE_LOW_LATENCY else AudioTrack.PERFORMANCE_MODE_NONE).build()
            track = playback
            check(playback.state == AudioTrack.STATE_INITIALIZED) { "播放初始化失败" }
            val fifo = PcmRingBuffer(plan.prefillFrames, plan.highExtraFrames, plan.lowFrames, plan.chunkFrames)
            ring = fifo
            synchronized(control) {
                check(playback.setPreferredDevice(AndroidOutputs.native(manager, deviceId))) { "系统拒绝所选输出设备" }
                check(playback.setVolume(volume) == AudioTrack.SUCCESS) { "无法设置播放音量" }
                input = capture; output = playback
            }
            if (stopping.get()) return
            playback.addOnRoutingChangedListener(routeListener, main)
            captureWorker = Thread({ captureLoop(capture, fifo, plan.chunkFrames) }, "audio-out-record").also { it.start() }
            val pcm = ShortArray(plan.chunkFrames * AudioBuffers.CHANNELS)
            val fade = PcmBoundaryFade(rate)
            fun write(frames: Int): Boolean {
                val block = fifo.readBlocking(pcm, frames) ?: return false
                fade.apply(pcm, block.frames, block.discontinuity)
                var offset = 0; val count = block.frames * AudioBuffers.CHANNELS
                while (offset < count && !stopping.get()) {
                    val written = playback.write(pcm, offset, count - offset, AudioTrack.WRITE_BLOCKING)
                    if (stopping.get()) return false
                    check(written > 0) { "音频输出失败 ($written)" }
                    offset += written
                }
                return !stopping.get()
            }
            // Fill the native track before starting, then restore the ring's target reserve.
            // Otherwise a stopped track's free capacity immediately consumes the whole prefill.
            var preload = playback.bufferSizeInFrames
            while (preload > 0) {
                val frames = minOf(plan.chunkFrames, preload)
                if (!write(frames)) return
                preload -= frames
            }
            if (!fifo.awaitPrefill() || stopping.get()) return
            playback.play()
            main.post(diagnosticsTick)
            while (!stopping.get() && write(plan.chunkFrames)) { }
        } catch (e: Exception) { if (!stopping.get()) rememberFailure(e) }
        finally {
            stop()
            Thread.interrupted()
            captureWorker?.join()
            main.removeCallbacks(diagnosticsTick)
            try {
                synchronized(control) {
                    input = null; output = null
                    try { record?.let { if (it.recordingState == AudioRecord.RECORDSTATE_RECORDING) it.stop(); it.release() } }
                    finally { track?.let { it.removeOnRoutingChangedListener(routeListener); if (it.playState == AudioTrack.PLAYSTATE_PLAYING) it.stop(); it.release() } }
                }
            } catch (e: Exception) { rememberFailure(e) }
            try { projection.unregisterCallback(projectionCallback); projection.stop() }
            catch (e: Exception) { rememberFailure(e) }
            main.post { finished(failure) }
        }
    }
}
