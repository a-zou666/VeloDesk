package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class ConnectionGraceTest {
    @Test fun transientRecoveryCancelsTimeout() {
        val grace = ConnectionGrace()
        assertTrue(grace.begin(100))
        assertFalse(grace.expired(3099))
        assertTrue(grace.clear())
        assertFalse(grace.expired(10000))
        assertTrue(grace.begin(10000))
        assertFalse(grace.expired(12999))
        assertTrue(grace.expired(13000))
    }
    @Test fun repeatedDisconnectDoesNotExtendDeadline() {
        val grace = ConnectionGrace()
        assertTrue(grace.begin(0))
        assertFalse(grace.begin(2500))
        assertTrue(grace.expired(3000))
        grace.clear()
        assertFalse(grace.clear())
    }
}
