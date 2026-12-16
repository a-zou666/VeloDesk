package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Test
import dev.rdpplus.client.OfferGate.Decision.*

class OfferGateTest {
    @Test fun waitsForAnActualRelayCandidateAndItsQuietBatch() {
        assertEquals(WAIT, OfferGate.decide(100, 1000, true, 0))
        assertEquals(WAIT, OfferGate.decide(100, 1000, false, 2))
        assertEquals(WAIT, OfferGate.decide(100, 20, true, 2))
        assertEquals(SEND, OfferGate.decide(800, 400, true, 2))
    }
    @Test fun deadlineSendsOnlyWhenRelayCandidateExists() {
        assertEquals(FAIL, OfferGate.decide(30000, 1000, true, 0))
        assertEquals(SEND, OfferGate.decide(30000, 1000, false, 1))
    }
}
