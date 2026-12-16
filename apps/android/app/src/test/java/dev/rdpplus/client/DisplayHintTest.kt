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

    @Test fun measurementsExposeTheNormalizedOfferOrTheReasonItWasOmitted() {
        val valid = DisplayHint.measurement(1601, 2561)
        assertTrue(valid.available)
        assertEquals(2560, valid.width)
        assertEquals(1600, valid.height)
        assertEquals("a=x-rdpplus-display:2560x1600\r\n", valid.line)
        assertNull(valid.reason)

        val invalid = DisplayHint.measurement(320, 240)
        assertFalse(invalid.available)
        assertEquals("unsupported_dimensions", invalid.reason)
        assertEquals("", invalid.line)
    }
}
