package dev.rdpplus.client

/**
 * Chooses the media path. Carriers throttle long high-rate UDP flows: when loss
 * stays heavy, media moves to the TCP relay, then tries UDP again later. The
 * wait grows each time UDP fails again soon, so the two paths don't alternate.
 */
class MediaPath {
    enum class Action { NONE, TO_TCP, TO_UDP }
    var mode = "udp"; private set
    private var badMs = 0L
    private var lastBad: Long? = null
    private var since = 0L
    private var retryAt = Long.MAX_VALUE
    private var backoff = 0
    private var blockedUntil = 0L
    fun canRecover(now:Long)=now>=blockedUntil

    /** One sample per second of the video loss percentage on the current path. */
    fun sample(now: Long, lossPercent: Double?): Action {
        if (now < blockedUntil) return Action.NONE
        if (mode == "tcp") return if (now >= retryAt) Action.TO_UDP else Action.NONE
        if (lossPercent == null || !lossPercent.isFinite() || lossPercent < 0) {
            lastBad = null
            return Action.NONE
        }
        if (lossPercent < LOSS_PERCENT) { badMs = 0; lastBad = null; return Action.NONE }
        lastBad?.let { previous -> if (now > previous && now - previous <= 1500) badMs += now - previous }
        lastBad = now
        return if (badMs >= BAD_MS) Action.TO_TCP else Action.NONE
    }
    fun switched(now: Long, newMode: String) {
        if (newMode == mode) return // A receiver reset is not a healthy loss sample.
        if (newMode == "tcp" && mode == "udp") {
            // UDP that held for a while earns the shortest wait again.
            backoff = if (since != 0L && now - since < STABLE_MS) (backoff + 1).coerceAtMost(WAITS_MS.lastIndex) else 0
            retryAt = now + WAITS_MS[backoff]
        }
        if (newMode == "udp") retryAt = Long.MAX_VALUE
        mode = newMode; since = now; badMs = 0; lastBad = null
    }
    fun failed(now: Long, attempted: String) {
        badMs = 0; lastBad = null
        if (attempted == "udp") retryAt = now + WAITS_MS[backoff] else blockedUntil = now + 10_000
    }
    companion object {
        const val LOSS_PERCENT = 20.0
        const val BAD_MS = 5000L
        const val STABLE_MS = 10 * 60_000L
        val WAITS_MS = longArrayOf(2 * 60_000L, 5 * 60_000L, 15 * 60_000L, 30 * 60_000L)
    }
}
