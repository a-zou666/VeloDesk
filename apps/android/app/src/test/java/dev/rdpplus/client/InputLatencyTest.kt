package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class InputLatencyTest {
    @Test fun emptyWindowAndInvalidTimestampsHaveNoSamplesButZeroRttIsValid() {
        val latency = InputLatency()
        assertTrue(latency.snapshot(0).isEmpty())
        latency.pong(-1, 0, InputLatency.Path.PRIMARY)
        latency.pong(11, 10, InputLatency.Path.PRIMARY)
        assertTrue(latency.snapshot(10).isEmpty())
        latency.pong(10, 10, InputLatency.Path.PRIMARY)
        assertEquals(InputLatency.Summary(0.0, 0.0, 0.0, 1), latency.snapshot(10).getValue(InputLatency.Path.PRIMARY))
    }

    @Test fun computesNearestRankPercentilesMaximumAndCountFromUnsortedSamples() {
        val latency = InputLatency()
        for (rtt in 20L downTo 1L) latency.pong(1_000L - rtt, 1_000L, InputLatency.Path.PRIMARY)
        assertEquals(InputLatency.Summary(10.0, 19.0, 20.0, 20), latency.snapshot(1_000L).getValue(InputLatency.Path.PRIMARY))
    }

    @Test fun callbackArrivalTimeExcludesLaterMainThreadProcessing() {
        val latency = InputLatency()
        latency.pong(1_000L, 1_070L, InputLatency.Path.PRIMARY)
        assertEquals(InputLatency.Summary(70.0, 70.0, 70.0, 1), latency.snapshot(1_160L).getValue(InputLatency.Path.PRIMARY))
    }

    @Test fun controlAndPointerAcknowledgementsHaveSeparateStatistics() {
        val latency = InputLatency()
        latency.pong(1_000L, 1_070L, InputLatency.Path.PRIMARY)
        latency.pong(1_000L, 1_160L, InputLatency.Path.POINTER)
        val snapshot = latency.snapshot(1_160L)
        assertEquals(InputLatency.Summary(70.0, 70.0, 70.0, 1), snapshot.getValue(InputLatency.Path.PRIMARY))
        assertEquals(InputLatency.Summary(160.0, 160.0, 160.0, 1), snapshot.getValue(InputLatency.Path.POINTER))
    }

    @Test fun expiresAtFiveSecondsEvenWhenNoNewPongArrives() {
        val latency = InputLatency()
        latency.pong(990L, 1_000L, InputLatency.Path.PRIMARY)
        latency.pong(981L, 1_001L, InputLatency.Path.PRIMARY)
        latency.pong(5_969L, 5_999L, InputLatency.Path.PRIMARY)
        assertEquals(3, latency.snapshot(5_999L).getValue(InputLatency.Path.PRIMARY).count)
        assertEquals(InputLatency.Summary(20.0, 30.0, 30.0, 2), latency.snapshot(6_000L).getValue(InputLatency.Path.PRIMARY))
        assertEquals(1, latency.snapshot(6_001L).getValue(InputLatency.Path.PRIMARY).count)
        assertTrue(latency.snapshot(11_000L).isEmpty())
    }

    @Test fun handlesOutOfOrderArrivalsWithoutKeepingExpiredSamplesOrIncludingFutureOnes() {
        val latency = InputLatency()
        latency.pong(9_990L, 10_000L, InputLatency.Path.PRIMARY)
        latency.pong(5_980L, 6_000L, InputLatency.Path.PRIMARY)
        latency.pong(8_970L, 9_000L, InputLatency.Path.PRIMARY)
        assertEquals(InputLatency.Summary(20.0, 30.0, 30.0, 2), latency.snapshot(9_000L).getValue(InputLatency.Path.PRIMARY))
        assertEquals(InputLatency.Summary(10.0, 30.0, 30.0, 2), latency.snapshot(11_000L).getValue(InputLatency.Path.PRIMARY))
    }

    @Test fun keepsLongRoundTripsVisibleInsteadOfDiscardingThem() {
        val latency = InputLatency()
        latency.pong(0L, 6_000L, InputLatency.Path.POINTER)
        assertEquals(InputLatency.Summary(6_000.0, 6_000.0, 6_000.0, 1), latency.snapshot(6_000L).getValue(InputLatency.Path.POINTER))
    }
}
