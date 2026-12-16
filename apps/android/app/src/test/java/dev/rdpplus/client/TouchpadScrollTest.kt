package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class TouchpadScrollTest {
    @Test fun convertsPixelsToDpBeforeApplyingGain() {
        val low=TouchpadScroll();val high=TouchpadScroll()
        low.dragPixels(15f,-15f,1f);high.dragPixels(45f,-45f,3f)
        assertEquals(TouchpadScroll.Mode.SMOOTH, low.mode)
        assertEquals(TouchpadScroll.Delta(150,-150),low.takeFrame(16))
        assertEquals(TouchpadScroll.Delta(150,-150),high.takeFrame(16))
    }
    @Test fun mergesMovementAndPreservesValuesSmallerThanOneNotch() {
        val scroll=TouchpadScroll(TouchpadScroll.Mode.SMOOTH)
        repeat(4){scroll.dragPixels(0f,0.25f,1f)}
        assertEquals(TouchpadScroll.Delta(0,10),scroll.takeFrame(16))
        assertEquals(TouchpadScroll.Delta(0,0),scroll.takeFrame(32))
        scroll.dragPixels(0f,0.05f,1f)
        assertEquals(0,scroll.takeFrame(48).y)
        scroll.dragPixels(0f,0.05f,1f)
        assertEquals(1,scroll.takeFrame(64).y)
    }
    @Test fun inertiaDecaysExponentiallyAndReachesStop() {
        val scroll=TouchpadScroll(TouchpadScroll.Mode.SMOOTH)
        assertTrue(scroll.fling(0f,1000f,1f,0))
        val first=scroll.takeFrame(8).y
        val second=scroll.takeFrame(16).y
        assertTrue(first>second && second>0)
        assertEquals(5.5,TouchpadScroll.FRICTION_PER_SECOND,0.0)
        assertEquals(kotlin.math.exp(-5.5),TouchpadScroll.decay(1000),1e-9)
        for(now in 24L..3000L step 8)scroll.takeFrame(now)
        assertFalse(scroll.hasWork)
    }
    @Test fun newTouchInterruptsInertiaAndDropsPendingOldMovement() {
        val scroll=TouchpadScroll()
        scroll.fling(1000f,1000f,1f,0);scroll.dragPixels(5f,5f,1f)
        scroll.newTouch()
        assertFalse(scroll.hasWork)
        assertEquals(TouchpadScroll.Delta(0,0),scroll.takeFrame(16))
    }
    @Test fun lowReleaseVelocityDoesNotStartInertia() {
        val scroll=TouchpadScroll()
        assertFalse(scroll.fling(0f,100f,2f,0))
        assertFalse(scroll.hasWork)
    }
    @Test fun sanitizeFlingRejectsReboundDwellShortDragAndSlowVelocity() {
        assertEquals(0f to 0f,TouchpadScroll.sanitizeFling(0f,-900f,0f,80f,1f,10))
        assertEquals(0f to 0f,TouchpadScroll.sanitizeFling(0f,900f,0f,80f,1f,60))
        assertEquals(0f to 0f,TouchpadScroll.sanitizeFling(0f,900f,0f,11f,1f,10))
        assertEquals(0f to 0f,TouchpadScroll.sanitizeFling(0f,200f,0f,80f,1f,10))
    }
    @Test fun fastFlingIsClampedAndGlidesToStop() {
        val clean=TouchpadScroll.sanitizeFling(0f,3000f,0f,80f,1f,10)
        assertEquals(0f,clean.first,0f);assertEquals(1800f,clean.second,0.1f)
        val scroll=TouchpadScroll();assertTrue(scroll.fling(clean.first,clean.second,1f,0))
        var total=0
        for(now in 8L..3000L step 8) total+=scroll.takeFrame(now).y
        assertTrue(total>0);assertFalse(scroll.hasWork)
        assertFalse(scroll.fling(0f,219f,1f,0))
    }
    @Test fun notchAccumulatesAndRetainsSignedRemainder() {
        val s=TouchpadScroll(TouchpadScroll.Mode.NOTCH)
        s.dragPixels(0f,10f,1f);assertEquals(0,s.takeDrag(0).y)
        s.dragPixels(0f,10f,1f);assertEquals(120,s.takeDrag(1).y)
        s.dragPixels(0f,10f,1f);assertEquals(120,s.takeDrag(5).y)
        s.dragPixels(0f,-16f,1f);assertEquals(-120,s.takeDrag(9).y)
        s.dragPixels(0f,-14f,1f);assertEquals(-120,s.takeDrag(13).y)
    }
    @Test fun notchInertiaNeverEmitsFractionalNotches() {
        val s=TouchpadScroll(TouchpadScroll.Mode.NOTCH);s.fling(0f,1000f,1f,0);var total=0
        for(now in 16L..3000L step 16) { val d=s.takeFrame(now);assertEquals(0,d.y%120);total+=d.y }
        assertTrue(total>=120);assertFalse(s.hasWork)
    }
    @Test fun switchingModeDropsRemainderAndInertia() {
        val s=TouchpadScroll(TouchpadScroll.Mode.NOTCH);s.dragPixels(0f,10f,1f);s.fling(0f,1000f,1f,0)
        s.setMode(TouchpadScroll.Mode.SMOOTH);assertEquals(0,s.takeFrame(16).y)
        s.dragPixels(0f,1f,1f);assertEquals(10,s.takeDrag(20).y)
        s.setMode(TouchpadScroll.Mode.NOTCH);assertFalse(s.hasWork)
    }
    @Test fun immediateFirstMoveAndSubFrameMergingFlushAtBoundary() {
        val s=TouchpadScroll(TouchpadScroll.Mode.NOTCH);s.dragPixels(0f,15f,1f);assertEquals(120,s.takeDrag(0).y)
        s.dragPixels(0f,15f,1f);assertEquals(0,s.takeDrag(1).y)
        s.dragPixels(0f,15f,1f);assertEquals(240,s.takeDrag(2).y)
        assertEquals(0,s.takeDrag(3).y)
    }
    @Test fun smoothDefaultsAndUsesUpdatedTuning() {
        val scroll=TouchpadScroll()
        assertEquals(TouchpadScroll.Mode.SMOOTH, scroll.mode)
        assertEquals("平滑跟手", TouchpadScroll.Mode.SMOOTH.label)
        assertEquals("整格", TouchpadScroll.Mode.NOTCH.label)
        assertEquals(10.0, TouchpadScroll.UNITS_PER_DP, 0.0)
        assertEquals(220.0, TouchpadScroll.MIN_FLING_DP_S, 0.0)
        assertEquals(12.0, TouchpadScroll.STOP_DP_S, 0.0)
        assertEquals(2L, TouchpadScroll.MERGE_MS)
        assertEquals(8L, TouchpadScroll.FRAME_MS)
    }
}
