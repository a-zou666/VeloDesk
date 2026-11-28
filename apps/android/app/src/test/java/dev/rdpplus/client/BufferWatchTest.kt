package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
class BufferWatchTest {
    @Test fun sustainedBacklogRequestsResetAfterOneSecond() {
        val watch = BufferWatch(300.0, 1000)
        assertFalse(watch.sample(0, 301.0))
        assertFalse(watch.sample(1000, null))
        assertFalse(watch.sample(999, 900.0))
        assertTrue(watch.sample(1000, 900.0))
        watch.reset()
        assertFalse(watch.sample(2001, 900.0))
    }
    @Test fun recoveryBreaksTheBacklogInterval() {
        val watch = BufferWatch(300.0, 1000)
        watch.sample(0, 350.0)
        assertFalse(watch.sample(1000, 300.0))
        assertFalse(watch.sample(2000, 350.0))
        assertFalse(watch.sample(2999, 350.0))
        assertTrue(watch.sample(3000, 350.0))
    }
    @Test fun failedResetBacksOffUntilOneSucceeds() {
        val watch = BufferWatch()
        watch.sample(0, 900.0)
        assertTrue(watch.sample(500, 900.0))
        watch.failed(500)
        // The 2026-11-24 log retried every 500 ms tick; now the next try waits 5 s.
        assertFalse(watch.sample(1000, 900.0))
        assertFalse(watch.sample(5499, 900.0))
        assertTrue(watch.sample(5500, 900.0))
        watch.failed(5500)
        assertFalse(watch.sample(15499, 900.0))
        assertTrue(watch.sample(15500, 900.0))
        repeat(10) { watch.failed(15500) }
        assertFalse(watch.sample(75499, 900.0))
        assertTrue(watch.sample(75500, 900.0))
        watch.reset()
        watch.sample(80000, 900.0)
        assertTrue(watch.sample(80500, 900.0))
    }
    @Test fun selectedThresholdNeedsHalfSecondOfBacklog() {
        val watch = BufferWatch()
        assertFalse(watch.sample(0, 250.0))
        assertFalse(watch.sample(100, 251.0))
        assertFalse(watch.sample(599, 900.0))
        assertTrue(watch.sample(600, 900.0))
        watch.reset()
        assertFalse(watch.sample(800, 900.0))
        assertFalse(watch.sample(900, 250.0))
        assertFalse(watch.sample(1300, 900.0))
    }
}
