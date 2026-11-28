package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class DisplayRefreshTest {
    private fun mode(id: Int, w: Int, h: Int, rate: Float) = DisplayRefresh.Mode(id, w, h, rate)

    @Test fun picksFastestModeAtCurrentResolution() {
        val current = mode(1, 2560, 1600, 60f)
        val modes = listOf(current, mode(2, 2560, 1600, 120f), mode(3, 2560, 1600, 90f), mode(4, 1280, 800, 144f))
        assertEquals(2, DisplayRefresh.pick(current, modes)?.id)
    }
    @Test fun keepsCurrentModeWhenAlreadyFastest() {
        val current = mode(2, 2560, 1600, 120f)
        assertNull(DisplayRefresh.pick(current, listOf(mode(1, 2560, 1600, 60f), current, mode(3, 2560, 1600, 120.2f))))
    }
    @Test fun neverChangesResolutionOrAcceptsInvalidRates() {
        val current = mode(1, 2560, 1600, 60f)
        assertNull(DisplayRefresh.pick(current, listOf(current, mode(2, 1600, 2560, 120f), mode(3, 2560, 1600, Float.NaN), mode(4, 2560, 1600, Float.POSITIVE_INFINITY))))
    }
}
