package dev.rdpplus.audioout

enum class AudioMode(val label: String) { QUALITY("音质优先"), LOW_LATENCY("低延迟") }

object AudioBuffers {
    const val DEFAULT_SAMPLE_RATE = 48_000
    const val CHANNELS = 2
    const val BYTES_PER_FRAME = 4 // Stereo PCM16.
    const val CHUNK_MS = 10 // Decoupled reads tolerate batched submix delivery.
    const val FADE_MS = 3 // Smooth a discontinuity without a long audible fade.
    const val QUALITY_PREFILL_MS = 80
    const val QUALITY_TRACK_MS = 100
    const val QUALITY_HIGH_EXTRA_MS = 40 // Allow several capture batches before correcting drift.
    const val QUALITY_LOW_MS = 20
    const val LOW_PREFILL_MS = 30
    const val LOW_TRACK_MS = 30 // Leaves playback data queued while the ring refills.
    const val LOW_HIGH_EXTRA_MS = 20
    const val LOW_WATER_MS = 10

    data class Parameters(val prefillMs: Int, val trackMultiplier: Int, val trackMs: Int,
                          val highExtraMs: Int, val lowMs: Int, val lowLatency: Boolean)
    data class Plan(val sampleRate: Int, val recordBytes: Int, val playbackBytes: Int,
                    val chunkFrames: Int, val prefillFrames: Int, val highExtraFrames: Int, val lowFrames: Int)

    fun parameters(mode: AudioMode) = when (mode) {
        AudioMode.QUALITY -> Parameters(QUALITY_PREFILL_MS, 4, QUALITY_TRACK_MS, QUALITY_HIGH_EXTRA_MS, QUALITY_LOW_MS, false)
        AudioMode.LOW_LATENCY -> Parameters(LOW_PREFILL_MS, 2, LOW_TRACK_MS, LOW_HIGH_EXTRA_MS, LOW_WATER_MS, true)
    }
    fun sampleRate(reported: String?): Int {
        if (reported.isNullOrBlank()) return DEFAULT_SAMPLE_RATE
        return reported.toInt().also { require(it in 8_000..192_000) { "系统报告的输出采样率无效：$reported" } }
    }
    fun frames(ms: Int, sampleRate: Int) = (sampleRate * ms + 999) / 1000
    fun plan(minRecordBytes: Int, minPlaybackBytes: Int, sampleRate: Int = DEFAULT_SAMPLE_RATE,
             mode: AudioMode = AudioMode.QUALITY): Plan {
        require(minRecordBytes > 0 && minPlaybackBytes > 0) { "设备不支持 ${sampleRate}Hz 双声道播放捕获" }
        val settings = parameters(mode)
        fun aligned(bytes: Int) = (bytes + BYTES_PER_FRAME - 1) / BYTES_PER_FRAME * BYTES_PER_FRAME
        return Plan(sampleRate,
            aligned(maxOf(minRecordBytes * 2, frames(CHUNK_MS * 2, sampleRate) * BYTES_PER_FRAME)),
            aligned(maxOf(minPlaybackBytes * settings.trackMultiplier, frames(settings.trackMs, sampleRate) * BYTES_PER_FRAME)),
            frames(CHUNK_MS, sampleRate), frames(settings.prefillMs, sampleRate),
            frames(settings.highExtraMs, sampleRate), frames(settings.lowMs, sampleRate))
    }
    fun milliseconds(frames: Int, sampleRate: Int) = frames.toDouble() * 1000 / sampleRate
    fun estimatedMs(recordFrames: Int, playbackFrames: Int, queuedFrames: Int, sampleRate: Int) =
        milliseconds(recordFrames + playbackFrames + queuedFrames + frames(CHUNK_MS, sampleRate), sampleRate)
}
