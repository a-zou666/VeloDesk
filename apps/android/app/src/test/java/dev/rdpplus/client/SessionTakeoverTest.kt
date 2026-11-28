package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
class SessionTakeoverTest {
    @Test fun onlyExactNoticeIsAccepted() {
        assertTrue(SessionTakeover.notice("session-takeover".toByteArray()))
        assertFalse(SessionTakeover.notice("session-takeover-ack".toByteArray()))
        assertFalse(SessionTakeover.notice("session-takeover\n".toByteArray()))
        assertFalse(SessionTakeover.notice(byteArrayOf()))
        assertEquals("已被其他设备接管",SessionTakeover.MESSAGE)
    }
}
