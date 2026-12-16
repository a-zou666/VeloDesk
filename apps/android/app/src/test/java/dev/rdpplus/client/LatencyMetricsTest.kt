package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class LatencyMetricsTest {
    @Test fun computesIntervalNotLifetimeAverageAndHandlesMissingAndResetCounters() {
        val old=mapOf<String,Any>("seconds" to 5.0,"samples" to 100L)
        val now=mapOf<String,Any>("seconds" to 5.2,"samples" to 200L)
        assertEquals(2.0,LatencyMetrics.averageMs(now,old,"seconds","samples")!!,0.001)
        assertNull(LatencyMetrics.averageMs(now,null,"seconds","samples"))
        assertNull(LatencyMetrics.averageMs(old,now,"seconds","samples"))
        assertNull(LatencyMetrics.averageMs(now,now,"seconds","samples"))
        assertNull(LatencyMetrics.averageMs(mapOf("seconds" to Double.NaN,"samples" to 300),now,"seconds","samples"))
    }
    @Test fun frameIntervalJitterIsIntervalStandardDeviation() {
        val before=mapOf("totalInterFrameDelay" to 1.0,"totalSquaredInterFrameDelay" to 0.01,"framesDecoded" to 100)
        // Four intervals of 5 ms and 15 ms alternate: mean 10 ms, deviation 5 ms.
        val after=mapOf("totalInterFrameDelay" to 1.04,"totalSquaredInterFrameDelay" to 0.01+2*0.000025+2*0.000225,"framesDecoded" to 104)
        assertEquals(5.0, LatencyMetrics.frameIntervalJitterMs(after,before)!!, 1e-6)
        assertNull(LatencyMetrics.frameIntervalJitterMs(after,null))
    }
}
