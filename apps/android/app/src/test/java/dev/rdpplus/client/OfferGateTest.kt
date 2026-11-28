package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Test
import dev.rdpplus.client.OfferGate.Decision.*

class OfferGateTest {
    @Test fun earlyCompleteCannotSendEmptyOffer() {
        assertEquals(WAIT, OfferGate.decide(100, 1000, true, 0, 0, true, true))
        assertEquals(WAIT, OfferGate.decide(100, 1000, true, 0, 0, false, false))
    }
    @Test fun publicOfferWaitsForLateTurnCandidateAndItsBatch() {
        assertEquals(WAIT, OfferGate.decide(200, 1000, true, 4, 0, true, false))
        assertEquals(WAIT, OfferGate.decide(300, 20, true, 6, 2, true, false))
        assertEquals(SEND, OfferGate.decide(800, 400, true, 8, 4, true, false))
        assertEquals(SEND, OfferGate.decide(800, 400, true, 4, 4, true, true))
    }
    @Test fun ordinaryLanDoesNotWaitForTurn() {
        assertEquals(SEND, OfferGate.decide(600, 400, true, 2, 0, false, false))
        assertEquals(WAIT, OfferGate.decide(600, 400, false, 2, 0, false, false))
    }
    @Test fun deadlineFailsEmptyOrRelayOnlyWithoutRelay() {
        assertEquals(FAIL, OfferGate.decide(30000, 1000, true, 0, 0, true, false))
        assertEquals(FAIL, OfferGate.decide(30000, 1000, true, 2, 0, true, true))
        assertEquals(SEND, OfferGate.decide(30000, 1000, true, 2, 0, true, false))
    }
}
