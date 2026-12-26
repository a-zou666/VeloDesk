package dev.rdpplus.client

/** This signaling protocol sends one complete SDP, not trickled candidates. */
object OfferGate {
    /** Legacy callers may still use the quiet-batch decision below. */
    const val QUIET_MS = 350L
    const val DEADLINE_MS = 30000L
    enum class Decision { WAIT, SEND, FAIL }

    fun decide(elapsedMs: Long, quietMs: Long, gatheringComplete: Boolean, relays: Int): Decision {
        // Gather one complete relayed SDP and never publish an empty relay set.
        if (elapsedMs >= DEADLINE_MS) return if (relays > 0) Decision.SEND else Decision.FAIL
        if (!gatheringComplete || relays == 0 || quietMs < QUIET_MS) return Decision.WAIT
        return Decision.SEND
    }

    /** A complete required relay candidate is sufficient to publish the SDP. */
    fun decideRelayComplete(elapsedMs: Long, gatheringComplete: Boolean, relays: Int): Decision {
        if (elapsedMs >= DEADLINE_MS) return if (relays > 0) Decision.SEND else Decision.FAIL
        if (!gatheringComplete || relays == 0) return Decision.WAIT
        return Decision.SEND
    }
}
