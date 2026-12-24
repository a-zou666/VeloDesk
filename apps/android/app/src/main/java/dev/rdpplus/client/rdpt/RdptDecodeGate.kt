package dev.rdpplus.client.rdpt

import java.util.ArrayDeque
import java.util.concurrent.TimeUnit
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/** The link thread controls admission. The codec thread independently tracks successful input. */
internal class RdptDecodeGate(
    capacity: Int = DEFAULT_MAX_FRAMES,
    private val softLagMs: Long = DEFAULT_SOFT_LAG_MS,
    private val hardLagMs: Long = DEFAULT_HARD_LAG_MS,
    private val clockMs: () -> Long = { System.nanoTime() / 1_000_000L }
) {
    private data class Entry(val frame: RdptReceiver.Frame, val enqueuedMs: Long)

    private val maxFrames = capacity.coerceAtLeast(1)
    private val lock = ReentrantLock()
    private val notEmpty = lock.newCondition()
    private val queue = ArrayDeque<Entry>(maxFrames)
    @Volatile private var pending = 0
    val pendingFrames: Int get() = pending
    @Volatile var t1Dropped: Long = 0L
        private set
    private var awaitingReplacement = false
    private var waitingForKey = true
    private var requireKey = false
    private var lastApprovedRecovery = false
    @Volatile var lockedCodec: Int = -1
        private set
    private var codec = -1
    private var width = 0
    private var height = 0

    @Synchronized fun lockCodec(codecType: Int) {
        require(codecType in 0..1) { "Unsupported RDPT codec: $codecType" }
        check(codec < 0 || codec == codecType) { "RDPT codec already configured" }
        check(lockedCodec < 0 || lockedCodec == codecType) { "RDPT codec already locked" }
        lockedCodec = codecType
    }

    @Synchronized fun configureForKey(frameKey: Boolean, payloadKey: Boolean, nextCodec: Int, nextWidth: Int, nextHeight: Int): Boolean {
        if (nextCodec !in 0..1) return false
        val expectedCodec = if (lockedCodec >= 0) lockedCodec else codec
        if (expectedCodec >= 0 && nextCodec != expectedCodec) return false
        if (frameKey && payloadKey) { if (codec < 0) codec = nextCodec; width = nextWidth; height = nextHeight; return true }
        return codec == nextCodec && width == nextWidth && height == nextHeight
    }

    /**
     * Single producer. Matches Windows decode backpressure:
     * - New IDR/keyframe supersedes all older queued frames.
     * - Under soft backlog (60-80 ms), drop confirmed droppable (T1) frames first.
     * - Only hard-reset and return false (request IDR once) at unrecoverable lag (150-200 ms) or safety frame cap.
     */
    fun offer(frame: RdptReceiver.Frame): Boolean {
        val now = clockMs()
        lock.withLock {
            if (awaitingReplacement && !frame.key) return true
            // A new IDR supersedes every undecoded frame, even when below capacity.
            if (frame.key) {
                queue.clear()
                queue.addLast(Entry(frame, now))
                pending = queue.size
                awaitingReplacement = false
                notEmpty.signal()
                return true
            }

            if (softLagMetricMs(now, frame.captureMs) >= softLagMs) {
                dropDroppableFrames()
                if (frame.droppable && softLagMetricMs(now, frame.captureMs) >= softLagMs && wallLagMs(now) < hardLagMs) {
                    t1Dropped++
                    return true
                }
            }

            val hardLag = wallLagMs(now)
            if (hardLag >= hardLagMs || queue.size >= maxFrames) {
                if (hardLag < hardLagMs) {
                    dropDroppableFrames()
                }
                val afterPruneHardLag = wallLagMs(now)
                if (afterPruneHardLag >= hardLagMs || queue.size >= maxFrames) {
                    if (frame.droppable && afterPruneHardLag < hardLagMs) {
                        t1Dropped++
                        return true
                    }
                    queue.clear()
                    pending = 0
                    awaitingReplacement = true
                    return false
                }
            }

            queue.addLast(Entry(frame, now))
            pending = queue.size
            notEmpty.signal()
            return true
        }
    }

    fun poll(): RdptReceiver.Frame? {
        var nanos = TimeUnit.MILLISECONDS.toNanos(1L)
        lock.withLock {
            while (queue.isEmpty()) {
                if (nanos <= 0L) return null
                nanos = notEmpty.awaitNanos(nanos)
            }
            val entry = queue.removeFirst()
            pending = queue.size
            return entry.frame
        }
    }

    private fun wallLagMs(nowMs: Long): Long {
        val oldest = queue.peekFirst() ?: return 0L
        return (nowMs - oldest.enqueuedMs).coerceAtLeast(0L)
    }

    private fun mediaSpanMs(incomingCaptureMs: Long): Long {
        val oldest = queue.peekFirst() ?: return 0L
        return if (oldest.frame.captureMs > 0L && incomingCaptureMs >= oldest.frame.captureMs) {
            incomingCaptureMs - oldest.frame.captureMs
        } else {
            0L
        }
    }

    private fun softLagMetricMs(nowMs: Long, incomingCaptureMs: Long): Long =
        maxOf(wallLagMs(nowMs), mediaSpanMs(incomingCaptureMs))

    private fun dropDroppableFrames() {
        val it = queue.iterator()
        while (it.hasNext()) {
            val frame = it.next().frame
            if (!frame.key && !frame.recovery && frame.droppable) {
                it.remove()
                t1Dropped++
            }
        }
        pending = queue.size
    }

    // Codec thread only. A previously dequeued IDR cannot reopen the producer after overflow.
    fun canSubmit(frameKey: Boolean, payloadKey: Boolean, recovery: Boolean = false): Boolean {
        if (frameKey != payloadKey) {
            waitingForKey = true
            lastApprovedRecovery = false
            return false
        }
        val approved = !waitingForKey || frameKey || (!requireKey && recovery)
        lastApprovedRecovery = if (approved) recovery else false
        return approved
    }

    fun submitted(frameKey: Boolean, recovery: Boolean = lastApprovedRecovery) {
        if (frameKey || recovery) {
            waitingForKey = false
            lastApprovedRecovery = false
        }
    }

    fun discontinuity(requireIdr: Boolean = false) {
        waitingForKey = true
        requireKey = requireIdr
    }

    companion object {
        const val DEFAULT_MAX_FRAMES = 24
        const val DEFAULT_SOFT_LAG_MS = 70L
        const val DEFAULT_HARD_LAG_MS = 180L

        fun shouldRenderOutput(hasMoreReadyOutput: Boolean, nowMs: Long, lastRenderedMs: Long,
                               maxStallRenderMs: Long = 100L): Boolean =
            !hasMoreReadyOutput || nowMs - lastRenderedMs >= maxStallRenderMs
    }
}
