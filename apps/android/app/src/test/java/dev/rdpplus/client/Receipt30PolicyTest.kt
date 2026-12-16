package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
class Receipt30PolicyTest {
    @Test fun smoothSubFrameMovesAreSentByScheduledFrame() {
        val s=TouchpadScroll(TouchpadScroll.Mode.SMOOTH)
        s.dragPixels(0f,.2f,1f);assertEquals(2,s.takeDrag(0).y)
        s.dragPixels(0f,.2f,1f);assertEquals(0,s.takeDrag(1).y)
        assertTrue(s.hasWork);assertEquals(2,s.takeFrame(9).y);assertFalse(s.hasWork)
    }
    @Test fun backedUpPointerCannotHoldReliableKeyBoundary() {
        var emitted=0
        val p=PointerMoves({0L},{1024L},{true}){_,_->emitted++;true}
        assertTrue(p.offer(10,20));assertTrue(p.hasPending)
        assertTrue(p.flush(force=true));assertFalse(p.hasPending);assertEquals(0,emitted)
        assertTrue(p.snapshot().contains("boundaryDropped=1"))
    }
}
