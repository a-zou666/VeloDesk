package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class FloatingMouseControlsTest {
    @Test
    fun wheelAccumulatorConvertsDragPixelsToWindowsWheelDelta() {
        val acc = WheelAccumulator(pxPerNotch = 20f)
        assertEquals(0, acc.drag(0f))
        // Dragging finger down (+20px) emits one negative Windows notch (-120)
        assertEquals(-120, acc.drag(20f))
        // Dragging finger up (-30px) accumulates 1.5 notches (+180)
        assertEquals(180, acc.drag(-30f))
        // Fractional steps accumulate cleanly across consecutive moves
        acc.reset()
        val a = acc.drag(10f)
        val b = acc.drag(10f)
        assertEquals(-120, a + b)
    }

    @Test
    fun safeBoundsRespectKeyboardOcclusionAndContainerMargins() {
        val bounds = FloatingMouseMath.safeBounds(
            availW = 1000,
            availH = 800,
            widthPx = 300,
            heightPx = 200,
            marginPx = 16,
            keyboardOcclusionPx = 320
        )
        assertEquals(16, bounds.minX)
        assertEquals(684, bounds.maxX)
        assertEquals(16, bounds.minY)
        assertEquals(264, bounds.maxY)

        val (x, y) = FloatingMouseMath.positionFromRatio(1f, 1f, bounds)
        assertEquals(684, x)
        assertEquals(264, y)

        val (rx, ry) = FloatingMouseMath.ratioFromPosition(x, y, bounds)
        assertTrue(rx > 0.99f)
        assertTrue(ry > 0.99f)
    }
}
