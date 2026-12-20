package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class NetworkReconnectGateTest {
    @Test fun networkUnavailablePausesWithoutFiringAndRecoveryDebouncesAt200ms() {
        val scheduled = mutableListOf<Long>()
        var waits = 0
        var reconnects = 0
        var cancelled = 0
        val gate = ReconnectGateState(
            postDelayed = { scheduled.add(it) },
            removeCallbacks = { cancelled++ },
            onWaiting = { waits++ },
            onReconnect = { reconnects++ }
        )

        gate.schedule(1500L, hasNetwork = false)
        assertEquals(1, waits)
        assertEquals(0, scheduled.size)
        assertEquals(0, reconnects)

        gate.onNetworkMayBeReady(hasNetwork = true)
        gate.onNetworkMayBeReady(hasNetwork = true)
        assertEquals(listOf(200L), scheduled)

        gate.fire(hasNetwork = true)
        assertEquals(1, reconnects)
        // Duplicate fire after completing must be a no-op
        gate.fire(hasNetwork = true)
        assertEquals(1, reconnects)
    }

    @Test fun fireWithoutNetworkReEntersWaitingState() {
        var waits = 0
        var reconnects = 0
        val gate = ReconnectGateState(
            postDelayed = {},
            removeCallbacks = {},
            onWaiting = { waits++ },
            onReconnect = { reconnects++ }
        )
        gate.schedule(1000L, hasNetwork = true)
        gate.fire(hasNetwork = false)
        assertEquals(0, reconnects)
        assertEquals(1, waits)
        gate.onNetworkMayBeReady(hasNetwork = true)
        gate.fire(hasNetwork = true)
        assertEquals(1, reconnects)
    }

    @Test fun stoppedGateCancelsAndNeverFires() {
        var cancelled = 0
        var reconnects = 0
        val scheduled = mutableListOf<Long>()
        val gate = ReconnectGateState(
            postDelayed = { scheduled.add(it) },
            removeCallbacks = { cancelled++ },
            onWaiting = {},
            onReconnect = { reconnects++ }
        )
        gate.schedule(1000L, hasNetwork = true)
        gate.stop()
        assertEquals(1, cancelled)
        gate.onNetworkMayBeReady(hasNetwork = true)
        gate.fire(hasNetwork = true)
        gate.schedule(500L, hasNetwork = true)
        assertEquals(1, scheduled.size)
        assertEquals(0, reconnects)
    }
}
