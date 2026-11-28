package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionChromeTest {
    @Test
    fun snapRightFollowsContainerMidpoint() {
        assertFalse(EdgeDockMath.snapRight(200f, 1280))
        assertFalse(EdgeDockMath.snapRight(639f, 1280))
        assertTrue(EdgeDockMath.snapRight(640f, 1280))
        assertTrue(EdgeDockMath.snapRight(1200f, 1280))
    }

    @Test
    fun clampYRespectsTopAndBottomBounds() {
        assertEquals(60f, EdgeDockMath.clampY(-20f, 60, 900, 88), 0.01f)
        assertEquals(812f, EdgeDockMath.clampY(950f, 60, 900, 88), 0.01f)
        assertEquals(320f, EdgeDockMath.clampY(320f, 60, 900, 88), 0.01f)
        // Degenerate short viewport pins safely to topBound.
        assertEquals(60f, EdgeDockMath.clampY(20f, 60, 100, 88), 0.01f)
    }

    @Test
    fun drawerWidthAdaptsByFormFactor() {
        assertEquals(324, EdgeDockMath.drawerWidthDp(1280, isTablet = true, isLandscape = true))
        assertEquals(324, EdgeDockMath.drawerWidthDp(800, isTablet = true, isLandscape = false))
        assertEquals(300, EdgeDockMath.drawerWidthDp(840, isTablet = false, isLandscape = true))
        assertEquals(248, EdgeDockMath.drawerWidthDp(400, isTablet = false, isLandscape = true))
        assertEquals(374, EdgeDockMath.drawerWidthDp(390, isTablet = false, isLandscape = false))
    }
}
