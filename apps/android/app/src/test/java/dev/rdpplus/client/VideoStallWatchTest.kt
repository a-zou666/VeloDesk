package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
class VideoStallWatchTest {
    @Test fun reconnectMarkerRequiresMoreThan750msWithoutOutput() {
        val watch=VideoStallWatch()
        assertFalse(watch.reconnecting(10000))
        watch.frame(1000)
        assertFalse(watch.reconnecting(999))
        assertFalse(watch.reconnecting(1749))
        assertFalse(watch.reconnecting(1750))
        assertTrue(watch.reconnecting(1751))
        watch.frame(1751)
        assertFalse(watch.reconnecting(1751))
        assertFalse(watch.reconnecting(2501))
        assertTrue(watch.reconnecting(2502))
    }
}
