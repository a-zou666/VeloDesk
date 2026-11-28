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
    @Test fun derivesStunWithoutAnotherServerOrLeakingCredentials() {
        assertEquals(listOf("stun:192.0.2.1:3478","stun:[2001:db8::1]:3478"),IceServers.stunUrls(listOf("turn:192.0.2.1:3478?transport=udp","turn:192.0.2.1:3478?transport=tcp","turn:[2001:db8::1]:3478?transport=udp","turn:192.0.2.1:3478","turn:user@host:3478","turns:example.test:5349")))
        assertEquals(listOf("turn:192.0.2.1:3478?transport=tcp"),IceServers.tcpUrls(listOf("turn:192.0.2.1:3478?transport=udp","turn:192.0.2.1:3478?transport=tcp","stun:192.0.2.1:3478?transport=tcp")))
    }
    @Test fun frameIntervalJitterIsIntervalStandardDeviation() {
        val before=mapOf("totalInterFrameDelay" to 1.0,"totalSquaredInterFrameDelay" to 0.01,"framesDecoded" to 100)
        // Four intervals of 5 ms and 15 ms alternate: mean 10 ms, deviation 5 ms.
        val after=mapOf("totalInterFrameDelay" to 1.04,"totalSquaredInterFrameDelay" to 0.01+2*0.000025+2*0.000225,"framesDecoded" to 104)
        assertEquals(5.0, LatencyMetrics.frameIntervalJitterMs(after,before)!!, 1e-6)
        assertNull(LatencyMetrics.frameIntervalJitterMs(after,null))
    }
}
