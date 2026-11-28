package dev.rdpplus.client

/** This signaling protocol sends one complete SDP, not trickled candidates. */
object OfferGate {
    const val QUIET_MS = 350L
    const val DEADLINE_MS = 30000L
    enum class Decision { WAIT, SEND, FAIL }

    fun decide(elapsedMs: Long, quietMs: Long, gatheringComplete: Boolean,
               candidates: Int, relays: Int, hasTurn: Boolean, relayOnly: Boolean): Decision {
        // A network adapter can report COMPLETE before asynchronous TURN
        // allocations publish candidates. Never send an empty offer.
        if (elapsedMs >= DEADLINE_MS) {
            return if (candidates > 0 && (!relayOnly || relays > 0)) Decision.SEND else Decision.FAIL
        }
        if (!gatheringComplete || candidates == 0 || quietMs < QUIET_MS) return Decision.WAIT
        // Public mode needs its fallback addresses in this single exchange too.
        if (hasTurn && relays == 0) return Decision.WAIT
        return Decision.SEND
    }
}
