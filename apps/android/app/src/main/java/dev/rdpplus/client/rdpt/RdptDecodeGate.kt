package dev.rdpplus.client.rdpt

import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit

/** The link thread controls admission. The codec thread independently tracks successful input. */
internal class RdptDecodeGate(capacity: Int = 6) {
    private val queue = ArrayBlockingQueue<RdptReceiver.Frame>(capacity)
    val pendingFrames: Int get() = queue.size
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
        if (frameKey && payloadKey) { if (codec < 0) codec=nextCodec; width=nextWidth; height=nextHeight; return true }
        return codec == nextCodec && width == nextWidth && height == nextHeight
    }

    /** Single producer. Return false once per overflow that actually needs another key. */
    fun offer(frame: RdptReceiver.Frame): Boolean {
        if (awaitingReplacement && !frame.key) return true
        if (!queue.offer(frame)) {
            queue.clear()
            if (!frame.key) {
                awaitingReplacement = true
                return false
            }
            // Keep the IDR that arrived at capacity. The consumer can only remove items.
            queue.add(frame)
        }
        awaitingReplacement = false
        return true
    }

    fun poll(): RdptReceiver.Frame? = queue.poll(1, TimeUnit.MILLISECONDS)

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
        fun shouldRenderOutput(hasMoreReadyOutput: Boolean, nowMs: Long, lastRenderedMs: Long,
                               maxStallRenderMs: Long = 100L): Boolean =
            !hasMoreReadyOutput || nowMs - lastRenderedMs >= maxStallRenderMs
    }
}
