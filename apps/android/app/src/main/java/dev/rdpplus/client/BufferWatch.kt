package dev.rdpplus.client

/**
 * Unknown measurements do not count as recovery.
 * After a reset attempt fails, further requests wait 5 s, doubling up to 60 s, until one
 * succeeds ([reset]); otherwise a persistent failure retries on every stats tick.
 */
class BufferWatch(private val limitMs: Double = 250.0, private val sustainedMs: Long = 500) {
    private var since: Long? = null
    private var failures = 0
    private var quietUntil = Long.MIN_VALUE
    fun sample(now: Long, delayMs: Double?): Boolean {
        if (delayMs == null || !delayMs.isFinite()) return false
        if (delayMs <= limitMs) { since = null; return false }
        if (since == null) since = now
        return now >= quietUntil && now - since!! >= sustainedMs
    }
    fun failed(now: Long) {
        failures++
        quietUntil = now + minOf(60_000L, 5_000L shl minOf(failures - 1, 4))
    }
    fun reset() { since = null; failures = 0; quietUntil = Long.MIN_VALUE }
}
