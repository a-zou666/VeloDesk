package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class IceRecoveryPolicyTest {
    @Test fun healthyRdptPreventsIceTimeoutDisconnect() {
        assertFalse(shouldExpireIceTimeout(true, true))
        assertFalse(shouldExpireIceTimeout(false, false))
        assertTrue(shouldExpireIceTimeout(true, false))
    }
}
