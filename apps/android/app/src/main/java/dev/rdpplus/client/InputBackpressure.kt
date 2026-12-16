package dev.rdpplus.client

/** Bound queued reliable input on the single control channel. */
internal object InputBackpressure {
    /** Above this, report that input is waiting in the relay path. */
    const val PREFERRED = 32_768L
    /** Beyond this, the control channel is unusably backed up. */
    const val LIMIT = 262_144L
    fun usable(buffered: Long): Boolean = buffered <= LIMIT
}
