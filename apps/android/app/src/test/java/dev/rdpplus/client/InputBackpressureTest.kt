package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class InputBackpressureTest {
    @Test fun flowingChannelsAllGetACopy() {
        assertEquals(listOf(0, 1), InputBackpressure.choose(listOf(0L, 1_000L)))
        assertEquals(listOf(1), InputBackpressure.choose(listOf(40_000L, 100L)))
    }
    @Test fun aBackedUpLinkQueuesOnTheLeastLoadedChannelInsteadOfEnding() {
        assertEquals(listOf(1), InputBackpressure.choose(listOf(200_000L, 50_000L)))
        assertEquals(listOf(0), InputBackpressure.choose(listOf(100_000L)))
    }
    @Test fun onlyAHopelessLinkReportsNoChannel() {
        assertTrue(InputBackpressure.choose(listOf(300_000L, 270_000L)).isEmpty())
        assertTrue(InputBackpressure.choose(emptyList()).isEmpty())
    }
}
