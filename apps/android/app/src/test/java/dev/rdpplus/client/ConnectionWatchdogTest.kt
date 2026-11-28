package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class ConnectionWatchdogTest {
    @Test fun iceConfigurationDeadline() {
        val clock = ConnectionWatchdog(); clock.begin(100)
        assertNull(clock.timeout(10099)); assertEquals(ConnectionWatchdog.Stage.ICE_CONFIG, clock.timeout(10100)!!.stage)
    }
    @Test fun answerHasElapsedDeadline() {
        val clock = ConnectionWatchdog(); clock.begin(0); clock.enter(ConnectionWatchdog.Stage.ANSWER, 5000)
        clock.enter(ConnectionWatchdog.Stage.ANSWER, 20000)
        assertNull(clock.timeout(24999)); assertEquals(20000L, clock.timeout(25000)!!.elapsedMs)
    }
    @Test fun repeatedCheckingCannotExtendIceDeadline() {
        val clock = ConnectionWatchdog(); clock.begin(0); clock.iceChecking(5000); clock.iceChecking(15000)
        assertNull(clock.timeout(24999)); assertEquals(ConnectionWatchdog.Stage.ICE, clock.timeout(25000)!!.stage)
        clock.iceConnected(); assertNull(clock.timeout(30000))
    }
    @Test fun totalDeadlineBoundsPhasesAndNamesStuckStage() {
        val clock = ConnectionWatchdog(); clock.begin(100); clock.enter(ConnectionWatchdog.Stage.ANSWER, 30100)
        assertNull(clock.timeout(45099)); val failure = clock.timeout(45100)!!
        assertTrue(failure.total); assertEquals(ConnectionWatchdog.Stage.ANSWER, failure.stage); assertEquals(45000L, failure.totalElapsedMs)
    }
    @Test fun successRequiresBothPeerAndInputThenStopsClock() {
        val clock = ConnectionWatchdog(); clock.begin(0)
        assertFalse(clock.peerConnected(100)); assertTrue(clock.active()); assertTrue(clock.inputOpen())
        assertFalse(clock.active()); assertNull(clock.timeout(1000000))
        val reverse = ConnectionWatchdog(); reverse.begin(0); assertFalse(reverse.inputOpen())
        assertTrue(reverse.peerConnected(100)); assertNull(reverse.timeout(1000000))
    }
    @Test fun inputOpenAloneDoesNotCancelTotalDeadline() {
        val clock = ConnectionWatchdog(); clock.begin(0); clock.enter(ConnectionWatchdog.Stage.ICE, 30000); clock.inputOpen()
        assertNotNull(clock.timeout(45000))
    }
    @Test fun cancellationStopsClock() {
        val clock = ConnectionWatchdog(); clock.begin(0); clock.stop(); assertNull(clock.timeout(1000000))
    }
}
