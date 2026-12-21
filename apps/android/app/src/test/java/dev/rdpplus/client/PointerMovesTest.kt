package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class PointerMovesTest {
    @Test fun highRateMouseKeepsFinalPositionWithoutSendingEverySample() {
        var now=0L
        val output=mutableListOf<Pair<Int,Int>>()
        val moves=PointerMoves({now},{0}) { x,y -> output.add(x to y);true }
        repeat(1000) { i -> now=i.toLong();assertTrue(moves.offer(i,-i)) }
        now=1000;assertTrue(moves.flush())
        assertEquals(251,output.size)
        assertEquals(999 to -999,output.last())
        assertFalse(moves.hasPending)
    }
    @Test fun reliableBoundariesKeepBothEndsOfADragInOrder() {
        var now=0L
        val output=mutableListOf<String>()
        val moves=PointerMoves({now},{0}) { x,_ -> output.add("move $x");true }
        moves.offer(1,0);now=1;moves.offer(2,0);moves.flush(force=true);output.add("down")
        now=2;moves.offer(3,0);now=3;moves.offer(4,0)
        moves.flush(force=true);output.add("up")
        assertEquals(listOf("move 1","move 2","down","move 4","up"),output)
    }
    @Test fun congestedTransportRetainsOnlyTheLatestPositionAndCanFlushBeforeRelease() {
        var now=0L;var buffered=2048L
        val output=mutableListOf<Pair<Int,Int>>()
        val moves=PointerMoves({now},{buffered}) { x,y -> output.add(x to y);true }
        repeat(1000) { now=it.toLong();moves.offer(it,it) }
        assertTrue(output.isEmpty());assertTrue(moves.hasPending)
        moves.flush(force=true)
        assertEquals(listOf(999 to 999),output)
        buffered=0;now=1004;moves.offer(1000,1000)
        assertEquals(1000 to 1000,output.last())
    }
    @Test fun disconnectDiscardsPendingMovesAndFailedSendsAreNotReplayed() {
        var now=0L;var attempts=0
        val moves=PointerMoves({now},{0}) { _,_ -> attempts++;attempts==1 }
        assertTrue(moves.offer(1,1));now=1;moves.offer(2,2)
        moves.reset();now=10;assertTrue(moves.flush());assertEquals(1,attempts)
        assertFalse(moves.offer(3,3));assertFalse(moves.hasPending)
        moves.flush(force=true);assertEquals(2,attempts)
    }
    @Test fun hostFeedbackCannotMoveAnOwnedOrUnsentLocalPointer() {
        assertFalse(PointerRouting.acceptPosition(100,100,captured=true))
        assertFalse(PointerRouting.acceptPosition(100,100,localMouse=true))
        assertFalse(PointerRouting.acceptPosition(100,100,pendingMove=true))
        assertFalse(PointerRouting.acceptPosition(99,100))
        assertTrue(PointerRouting.acceptPosition(100,100))
        assertEquals(PointerRouting.Mode.IGNORE,PointerRouting.mode(android.view.InputDevice.SOURCE_TOUCHPAD,false,false))
    }
    @Test fun relativeMouseSumsDeltasAndKeepsCountsAcrossTicks() {
        var now=0L
        val output=mutableListOf<Pair<Int,Int>>()
        val moves=RelativeMoves({now},{0}) { x,y -> output.add(x to y);true }
        // 125 Hz device: several samples inside one tick merge into one report.
        moves.offer(1f,0f);now=1;moves.offer(2f,-1f);now=2;moves.offer(0f,0f)
        now=10;assertTrue(moves.flush())
        assertEquals(listOf(3 to -1),output)
        // Fractions survive the integer report instead of being truncated.
        now=20;moves.offer(0.4f,0.6f)
        assertEquals(0 to 1,output.last())
        now=30;moves.offer(0.6f,0.4f)
        assertEquals(listOf(3 to -1,0 to 1,1 to 0),output)
        assertFalse(moves.hasPending)
        // Rounding residue alone must never schedule another tick.
        repeat(5) { now+=10;moves.flush() }
        assertEquals(3,output.size)
    }
    @Test fun relativeMouseDropsALateBacklogInsteadOfReplayingTheCamera() {
        var now=0L;var buffered=0L
        val output=mutableListOf<Pair<Int,Int>>()
        val moves=RelativeMoves({now},{buffered}) { x,y -> output.add(x to y);true }
        now=1;moves.offer(5f,-4f)
        buffered=1024;now=8;moves.offer(30f,30f)
        assertTrue(output.isEmpty())
        moves.flush(force=true)
        assertTrue(output.isEmpty());assertFalse(moves.hasPending)
        buffered=0;now=10;moves.offer(2f,2f)
        assertEquals(listOf(2 to 2),output)
    }
    @Test fun zeroRelativeDeltaNeverCostsAFrame() {
        var now=0L;var sent=0
        val moves=RelativeMoves({now},{0}) { _,_ -> sent++;true }
        repeat(50) { now=it.toLong();assertTrue(moves.offer(0f,0f)) }
        assertEquals(0,sent)
    }
    @Test fun aCorruptAxisSampleCannotSpinTheGame() {
        var now=100L
        val output=mutableListOf<Pair<Int,Int>>()
        val moves=RelativeMoves({now},{0}) { x,y -> output.add(x to y);true }
        moves.offer(90000f,-120000f)
        assertEquals(listOf(4096 to -4096),output)
        assertFalse(moves.hasPending)
        assertTrue(moves.snapshot().contains("clamped=1"))
    }
}
