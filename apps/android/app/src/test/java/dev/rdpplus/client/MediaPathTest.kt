package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Test

class MediaPathTest {
    private val minute = 60_000L

    @Test fun heavyLossForFiveObservedSecondsMovesToTcp() {
        val path=MediaPath()
        assertEquals(MediaPath.Action.NONE,path.sample(0,80.0))
        assertEquals(MediaPath.Action.NONE,path.sample(1000,0.0))
        repeat(5){assertEquals(MediaPath.Action.NONE,path.sample(2000+it*1000L,20.0))}
        assertEquals(MediaPath.Action.TO_TCP,path.sample(7000,20.0))
        assertEquals(MediaPath.Action.NONE,MediaPath().sample(1000,null))
    }

    @Test fun waitGrowsWhenUdpFailsSoonAndResetsAfterStableUse() {
        val path = MediaPath()
        path.switched(0, "tcp")
        assertEquals(MediaPath.Action.NONE, path.sample(2 * minute - 1, 0.0))
        assertEquals(MediaPath.Action.TO_UDP, path.sample(2 * minute, 0.0))
        path.switched(2 * minute, "udp")
        // Throttled again after one minute: wait 5 minutes, then 15, then 30, capped.
        var now = 3 * minute
        for (wait in longArrayOf(5, 15, 30, 30)) {
            path.switched(now, "tcp")
            assertEquals(MediaPath.Action.NONE, path.sample(now + wait * minute - 1, 0.0))
            assertEquals(MediaPath.Action.TO_UDP, path.sample(now + wait * minute, 0.0))
            now += wait * minute
            path.switched(now, "udp")
            now += minute
        }
        // Eleven stable minutes on UDP: back to the two-minute wait.
        now += 10 * minute
        path.switched(now, "tcp")
        assertEquals(MediaPath.Action.TO_UDP, path.sample(now + 2 * minute, 0.0))
    }

    @Test fun failedAttemptsWaitBeforeRetrying() {
        val path = MediaPath()
        repeat(6) { path.sample(it * 1000L, 90.0) }
        path.failed(6000, "tcp")
        repeat(5) { assertEquals(MediaPath.Action.NONE, path.sample(7000 + it * 1000L, 90.0)) }
        assertEquals(MediaPath.Action.NONE, path.sample(16_000, 90.0))
        repeat(4) { assertEquals(MediaPath.Action.NONE,path.sample(17_000+it*1000L,90.0)) }
        assertEquals(MediaPath.Action.TO_TCP,path.sample(21_000,90.0))
        path.switched(21_000, "tcp")
        path.failed(21_000 + 2 * minute, "udp")
        assertEquals("tcp", path.mode)
        assertEquals(MediaPath.Action.TO_UDP, path.sample(21_000 + 4 * minute, 0.0))
    }
}
