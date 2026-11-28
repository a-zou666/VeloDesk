package dev.rdpplus.client

/** Monotonic connection deadlines. Only peer CONNECTED plus input OPEN ends the clock. */
class ConnectionWatchdog {
    enum class Stage(val code: String) { ICE_CONFIG("ice_config"), GATHERING("gathering"), OFFER("offer"), ANSWER("answer"), ICE("ice"), INPUT("input") }
    data class Timeout(val stage: Stage, val elapsedMs: Long, val totalElapsedMs: Long, val total: Boolean)
    companion object {
        // 10 s configuration + 6 s candidate collection + signaling/ICE must fit a usable
        // mobile connection attempt; 45 s bounds the whole attempt even if phases overlap.
        const val TOTAL_MS = 45_000L
        const val ICE_CONFIG_MS = 10_000L
        const val ANSWER_MS = 20_000L
        const val ICE_CHECKING_MS = 20_000L
    }
    private var started: Long? = null
    private var phaseStarted = 0L
    private var checkingStarted: Long? = null
    private var peerConnected = false
    private var inputOpen = false
    var stage = Stage.ICE_CONFIG
        private set
    @Synchronized fun begin(now: Long) {
        check(started == null)
        started = now; phaseStarted = now; checkingStarted = null
        peerConnected = false; inputOpen = false; stage = Stage.ICE_CONFIG
    }
    @Synchronized fun enter(next: Stage, now: Long) {
        if (started == null || stage == next) return
        stage = next; phaseStarted = now
    }
    @Synchronized fun iceChecking(now: Long) {
        if (started == null || checkingStarted != null) return
        checkingStarted = now; enter(Stage.ICE, now)
    }
    @Synchronized fun iceConnected() { checkingStarted = null }
    @Synchronized fun peerConnected(now: Long): Boolean {
        peerConnected = true
        if (!inputOpen) enter(Stage.INPUT, now)
        return finishIfReady()
    }
    @Synchronized fun inputOpen(): Boolean { inputOpen = true; return finishIfReady() }
    private fun finishIfReady(): Boolean {
        if (started == null || !peerConnected || !inputOpen) return false
        stop(); return true
    }
    @Synchronized fun active() = started != null
    @Synchronized fun elapsed(now: Long): Long = now - phaseStarted
    @Synchronized fun stop() { started = null; checkingStarted = null }
    @Synchronized fun timeout(now: Long): Timeout? {
        val begin = started ?: return null
        val total = now - begin
        val elapsed = if (stage == Stage.ICE && checkingStarted != null) now - checkingStarted!! else now - phaseStarted
        if (total >= TOTAL_MS) return Timeout(stage, elapsed, total, true)
        val limit = when (stage) {
            Stage.ICE_CONFIG -> ICE_CONFIG_MS
            Stage.ANSWER -> ANSWER_MS
            Stage.ICE -> if (checkingStarted != null) ICE_CHECKING_MS else null
            else -> null
        }
        return if (limit != null && elapsed >= limit) Timeout(stage, elapsed, total, false) else null
    }
    @Synchronized fun remaining(now: Long): Long {
        val begin = started ?: return Long.MAX_VALUE
        val total = TOTAL_MS - (now - begin)
        val phase = when (stage) {
            Stage.ICE_CONFIG -> ICE_CONFIG_MS - (now - phaseStarted)
            Stage.ANSWER -> ANSWER_MS - (now - phaseStarted)
            Stage.ICE -> checkingStarted?.let { ICE_CHECKING_MS - (now - it) } ?: total
            else -> total
        }
        return minOf(total, phase).coerceAtLeast(0)
    }
}
