package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
class Receipt30PolicyTest {
    @Test fun fiveObservedSecondsAndSamePathResets() {
        val p=MediaPath()
        repeat(5){assertEquals(MediaPath.Action.NONE,p.sample(it*1000L,20.0));p.switched(it*1000L,"udp")}
        assertEquals(MediaPath.Action.TO_TCP,p.sample(5000,20.0))
    }
    @Test fun unknownAndLongGapsDoNotBecomeHealthyOrEarnBadTime() {
        val p=MediaPath();p.sample(0,30.0);p.sample(1000,30.0);p.sample(2000,null);p.sample(3000,30.0)
        assertEquals(MediaPath.Action.NONE,p.sample(9000,30.0))
        repeat(3){assertEquals(MediaPath.Action.NONE,p.sample(10000+it*1000L,30.0))}
        assertEquals(MediaPath.Action.TO_TCP,p.sample(13000,30.0))
    }
    @Test fun exactUserGlitchesNeverReachFiveBadSeconds() {
        val rows = listOf(
            2937808L to 19.1, 2938820L to 8.8, 2939828L to 16.1, 2940836L to 31.0,
            2941840L to 15.4, 2942854L to 30.0, 2943863L to 0.0, 2944870L to 46.2,
            2945880L to 0.0, 2946886L to 59.4, 2947894L to 0.0, 2948925L to 69.2,
            2949941L to 5.0, 2950947L to 8.9, 2951959L to 35.7, 2952964L to 36.4,
            2953979L to 22.7, 2954985L to 14.3, 2955993L to 9.3, 2957001L to 21.3,
            2958010L to 8.7, 2959016L to 56.5, 2961035L to 18.4, 2966137L to 0.0
        )
        val p = MediaPath()
        rows.forEach { (elapsedMs, lossPercent) -> assertEquals(MediaPath.Action.NONE, p.sample(elapsedMs, lossPercent)) }
    }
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
