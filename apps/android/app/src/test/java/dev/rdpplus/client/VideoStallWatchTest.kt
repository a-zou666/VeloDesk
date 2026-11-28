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
    @Test fun missingInitialFrameDoesNotTriggerAndNewDecoderStartsItsOwnWindow() {
        val watch=VideoStallWatch();assertNull(watch.stalledFor(10000))
        watch.frame(1000);assertNull(watch.stalledFor(1499));assertEquals(500L,watch.stalledFor(1500))
        watch.frame(1500);assertNull(watch.stalledFor(1700));assertEquals(500L,watch.stalledFor(2000))
    }
    @Test fun continuingFramesAndClockOrderDoNotReportStall() {
        val watch=VideoStallWatch()
        for(t in 1000L..3000L step 20){watch.frame(t);assertNull(watch.stalledFor(t+19))}
        assertNull(watch.stalledFor(2999))
    }
    @Test fun receiverStartupResetsRecoveryButNeverClearsTheReconnectMarker() {
        val watch=VideoStallWatch();watch.frame(1000)
        assertTrue(watch.reconnecting(2000));assertEquals(1000L,watch.stalledFor(2000))
        watch.receiverStarted(2000)
        assertTrue(watch.reconnecting(2000));assertNull(watch.stalledFor(2499))
        assertEquals(500L,watch.stalledFor(2500));assertTrue(watch.reconnecting(2500))
        watch.frame(2510)
        assertFalse(watch.reconnecting(2510));assertNull(watch.stalledFor(3009))
        assertEquals(500L,watch.stalledFor(3010))
    }
}
