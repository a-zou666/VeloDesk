package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class TouchpadScrollTest {
    @Test fun convertsPixelsToDpBeforeApplyingGain() {
        val low=TouchpadScroll();val high=TouchpadScroll()
        low.dragPixels(15f,-15f,1f);high.dragPixels(45f,-45f,3f)
        assertEquals(TouchpadScroll.Delta(120,-120),low.takeFrame(16))
        assertEquals(TouchpadScroll.Delta(120,-120),high.takeFrame(16))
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
        assertEquals(kotlin.math.exp(-3.0),TouchpadScroll.decay(1000),1e-9)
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
    @Test fun notchAccumulatesAndRetainsSignedRemainder() {
        val s=TouchpadScroll()
        s.dragPixels(0f,10f,1f);assertEquals(0,s.takeDrag(0).y)
        s.dragPixels(0f,10f,1f);assertEquals(120,s.takeDrag(1).y)
        s.dragPixels(0f,10f,1f);assertEquals(120,s.takeDrag(5).y)
        s.dragPixels(0f,-16f,1f);assertEquals(-120,s.takeDrag(9).y)
        s.dragPixels(0f,-14f,1f);assertEquals(-120,s.takeDrag(13).y)
    }
    @Test fun notchInertiaNeverEmitsFractionalNotches() {
        val s=TouchpadScroll();s.fling(0f,1000f,1f,0);var total=0
        for(now in 16L..2000L step 16) { val d=s.takeFrame(now);assertEquals(0,d.y%120);total+=d.y }
        assertTrue(total>=120);assertFalse(s.hasWork)
    }
    @Test fun switchingModeDropsRemainderAndInertia() {
        val s=TouchpadScroll();s.dragPixels(0f,10f,1f);s.fling(0f,1000f,1f,0)
        s.setMode(TouchpadScroll.Mode.SMOOTH);assertEquals(0,s.takeFrame(16).y)
        s.dragPixels(0f,1f,1f);assertEquals(10,s.takeDrag(20).y)
        s.setMode(TouchpadScroll.Mode.NOTCH);assertFalse(s.hasWork)
    }
    @Test fun immediateFirstMoveAndSubFrameMergingFlushAtBoundary() {
        val s=TouchpadScroll();s.dragPixels(0f,15f,1f);assertEquals(120,s.takeDrag(0).y)
        repeat(2) { s.dragPixels(0f,15f,1f);assertEquals(0,s.takeDrag(it+1L).y) }
        assertEquals(240,s.takeDrag(3,true).y);assertEquals(0,s.takeDrag(4).y)
    }
}
