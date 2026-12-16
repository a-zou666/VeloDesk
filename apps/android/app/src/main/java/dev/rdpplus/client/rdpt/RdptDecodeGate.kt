package dev.rdpplus.client.rdpt

import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit

/** The link thread controls admission. The codec thread independently tracks successful input. */
internal class RdptDecodeGate(capacity: Int = 6) {
    private val queue = ArrayBlockingQueue<RdptReceiver.Frame>(capacity)
    private var awaitingReplacement = false
    private var waitingForKey = true
    private var requireKey = false
    private var lastApprovedRecovery = false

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
}
