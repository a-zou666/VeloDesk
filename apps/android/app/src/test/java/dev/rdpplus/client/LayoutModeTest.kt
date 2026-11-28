package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class LayoutModeTest {
    @Test fun boundaryUsesSmallestWidth() {
        assertEquals(LayoutMode.PHONE, layoutMode(599))
        assertEquals(LayoutMode.TABLET, layoutMode(600))
        assertEquals(LayoutMode.TABLET, layoutMode(800))
        // A phone stays a phone in landscape because current width is not an input.
        assertEquals(LayoutMode.PHONE, layoutMode(411))
    }
    @Test fun badgesAndActionsReflectActualPresence() {
        val online = DevicePresentation(true, false, false)
        val local = DevicePresentation(true, true, false)
        val offline = DevicePresentation(false, false, false)
        assertEquals(1, onlineDeviceCount(listOf(online, local, offline)))
        assertTrue(online.connectEnabled)
        assertFalse(local.connectEnabled)
        assertEquals("设备离线，无法连接", offline.disabledReason)
        assertFalse(DevicePresentation(true, false, true).connectEnabled)
    }
}
