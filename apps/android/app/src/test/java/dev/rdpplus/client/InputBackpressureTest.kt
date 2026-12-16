package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class InputBackpressureTest {
    @Test fun singleControlChannelReportsCongestionBeforeItsHardLimit() {
        assertTrue(InputBackpressure.usable(0))
        assertTrue(InputBackpressure.usable(InputBackpressure.PREFERRED))
        assertTrue(InputBackpressure.usable(InputBackpressure.LIMIT))
        assertFalse(InputBackpressure.usable(InputBackpressure.LIMIT + 1))
    }
}
