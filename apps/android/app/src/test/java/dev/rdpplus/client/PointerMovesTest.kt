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
        assertFalse(PointerRouting.acceptPosition(100,100,false,localMouse=true))
        assertFalse(PointerRouting.acceptPosition(100,100,false,pendingMove=true))
        assertFalse(PointerRouting.acceptPosition(99,100,false))
        assertTrue(PointerRouting.acceptPosition(100,100,false))
        assertEquals(PointerRouting.Mode.IGNORE,PointerRouting.mode(android.view.InputDevice.SOURCE_TOUCHPAD,false,false))
    }
}
