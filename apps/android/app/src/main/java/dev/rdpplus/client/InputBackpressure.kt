package dev.rdpplus.client

/** Where reliable input goes when the data channels back up (a crowded 4G cell, a hotspot). */
internal object InputBackpressure {
    /** Below this a channel is flowing normally; every such channel gets a copy. */
    const val PREFERRED = 32_768L
    /** Past this on every channel the link is effectively gone (about 8 000 key events queued). */
    const val LIMIT = 262_144L

    /** Indexes of the channels to send on; empty when every channel is past [LIMIT]. */
    fun choose(buffered: List<Long>): List<Int> {
        val flowing = buffered.indices.filter { buffered[it] <= PREFERRED }
        if (flowing.isNotEmpty()) return flowing
        val least = buffered.indices.minByOrNull { buffered[it] } ?: return emptyList()
        return if (buffered[least] <= LIMIT) listOf(least) else emptyList()
    }
}
