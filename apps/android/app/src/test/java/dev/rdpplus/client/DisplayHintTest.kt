package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class DisplayHintTest {
    @Test fun reportsLandscapePhysicalSize() {
        assertEquals("a=x-rdpplus-display:2560x1600\r\n", DisplayHint.line(1600, 2560))
        assertEquals("a=x-rdpplus-display:2670x1200\r\n", DisplayHint.line(2670, 1200))
        assertEquals("a=x-rdpplus-display:2400x1080\r\n", DisplayHint.line(2401, 1081))
    }
    @Test fun dropsUnusableSizes() {
        assertEquals("", DisplayHint.line(0, 0))
        assertEquals("", DisplayHint.line(320, 240))
        assertEquals("", DisplayHint.line(9000, 5000))
    }
}
