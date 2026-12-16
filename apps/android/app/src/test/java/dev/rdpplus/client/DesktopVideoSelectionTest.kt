package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicBoolean

class DesktopVideoSelectionTest {
    @Test fun firstRdptFrameLocksTheSessionCarrier() {
        val selection = DesktopVideoSelection()
        assertTrue(selection.acceptRdptFrame())
        assertTrue(selection.rdptSelected)
        assertFalse(selection.webrtcSelected)
        assertFalse(selection.selectWebrtc())
        assertTrue(selection.acceptRdptFrame())
    }

    @Test fun startupCompatibilitySelectionCannotBeOverriddenByLateRdptFrames() {
        val selection = DesktopVideoSelection()
        assertTrue(selection.selectWebrtc())
        assertTrue(selection.webrtcSelected)
        assertFalse(selection.rdptSelected)
        assertFalse(selection.acceptRdptFrame())
        assertFalse(selection.acceptRdptFrame())
    }

    @Test fun concurrentFirstFramesAndCompatibilityPickExactlyOneCarrier() {
        repeat(100) {
            val selection = DesktopVideoSelection()
            val start = CountDownLatch(1)
            val rdptWon = AtomicBoolean()
            val webrtcWon = AtomicBoolean()
            val rdpt = Thread { start.await(); rdptWon.set(selection.acceptRdptFrame()) }
            val webrtc = Thread { start.await(); webrtcWon.set(selection.selectWebrtc()) }
            rdpt.start()
            webrtc.start()
            start.countDown()
            rdpt.join()
            webrtc.join()
            assertNotEquals(rdptWon.get(), webrtcWon.get())
            assertEquals(rdptWon.get(), selection.rdptSelected)
            assertEquals(webrtcWon.get(), selection.webrtcSelected)
        }
    }
}
