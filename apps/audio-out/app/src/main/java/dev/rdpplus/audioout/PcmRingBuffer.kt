package dev.rdpplus.audioout

/** Frame-aligned PCM FIFO. Empty readers wait for real audio; overflow keeps the newest target window. */
class PcmRingBuffer(val targetFrames: Int, val highExtraFrames: Int, val lowFrames: Int,
                    chunkFrames: Int, private val channels: Int = AudioBuffers.CHANNELS) {
    data class Read(val frames: Int, val discontinuity: Boolean)
    data class Snapshot(val frames: Int, val discards: Long, val discardedFrames: Long, val refilling: Boolean)
    private val lock = Object()
    private val capacity = targetFrames + highExtraFrames + chunkFrames * 2
    private val samples = ShortArray(capacity * channels)
    private var head = 0
    private var size = 0
    private var ready = false
    private var closed = false
    private var discontinuity = true
    private var discards = 0L
    private var discardedFrames = 0L

    init { require(targetFrames >= lowFrames && lowFrames > 0 && highExtraFrames > 0 && chunkFrames > 0 && channels > 0) }

    fun offer(pcm: ShortArray, count: Int = pcm.size): Boolean = synchronized(lock) {
        require(count in 0..pcm.size && count % channels == 0)
        if (closed) return false
        val incoming = count / channels
        val drop = if (size + incoming > targetFrames + highExtraFrames) size + incoming - targetFrames else 0
        val oldDrop = minOf(drop, size)
        head = (head + oldDrop) % capacity; size -= oldDrop
        if (drop > 0) { discards++; discardedFrames += drop; discontinuity = true }
        val skip = drop - oldDrop
        val tail = (head + size) % capacity
        val retained = incoming - skip
        val first = minOf(retained, capacity - tail)
        pcm.copyInto(samples, tail * channels, skip * channels, (skip + first) * channels)
        pcm.copyInto(samples, 0, (skip + first) * channels, incoming * channels)
        size += retained
        lock.notifyAll()
        true
    }

    private fun take(pcm: ShortArray, frames: Int): Read? {
        require(frames > 0 && frames <= targetFrames && pcm.size >= frames * channels)
        if (closed) return null
        if (ready && size < maxOf(lowFrames, frames)) { ready = false; discontinuity = true }
        if (!ready && size < targetFrames) return null
        ready = true
        val first = minOf(frames, capacity - head)
        samples.copyInto(pcm, 0, head * channels, (head + first) * channels)
        samples.copyInto(pcm, first * channels, 0, (frames - first) * channels)
        head = (head + frames) % capacity; size -= frames
        return Read(frames, discontinuity).also { discontinuity = false }
    }
    fun poll(pcm: ShortArray, frames: Int): Read? = synchronized(lock) { take(pcm, frames) }
    fun readBlocking(pcm: ShortArray, frames: Int): Read? = synchronized(lock) {
        while (!closed) {
            take(pcm, frames)?.let { return it }
            lock.wait()
        }
        null
    }
    fun awaitPrefill(): Boolean = synchronized(lock) {
        while (!closed && size < targetFrames) lock.wait()
        !closed
    }
    fun snapshot() = synchronized(lock) { Snapshot(size, discards, discardedFrames, !ready) }
    fun close() = synchronized(lock) { closed = true; lock.notifyAll() }
}

/** Crossfade the previous boundary sample out and the new block in over three milliseconds. */
class PcmBoundaryFade(sampleRate: Int, private val channels: Int = AudioBuffers.CHANNELS) {
    private val fadeFrames = AudioBuffers.frames(AudioBuffers.FADE_MS, sampleRate)
    private val last = ShortArray(channels)
    fun apply(pcm: ShortArray, frames: Int, discontinuity: Boolean) {
        if (discontinuity) for (frame in 0 until minOf(frames, fadeFrames)) {
            val gain = (frame + 1).toDouble() / fadeFrames
            for (channel in 0 until channels) {
                val index = frame * channels + channel
                pcm[index] = (last[channel] * (1 - gain) + pcm[index] * gain).toInt().toShort()
            }
        }
        if (frames > 0) for (channel in 0 until channels) last[channel] = pcm[(frames - 1) * channels + channel]
    }
}
