package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class ConnectionDiagnosticsTest {
    @Test fun requestLogsDiscardIdentifiersAndCannotEvictConnectionEvents() {
        val d=ConnectionDiagnostics("device","cell")
        d.event("CONNECT_TIMEOUT stage=answer elapsed_ms=20000")
        repeat(100) { d.http("GET","/v1/answer?id=secret-token&room=secret-room","status=204",25) }
        d.http("POST","/v1/offer","exception=SocketTimeoutException",3000)
        d.connecting("CHECKING")
        val report=d.snapshot()
        assertTrue(report.contains("CONNECT_TIMEOUT stage=answer"))
        assertTrue(report.contains("HTTP method=GET path=answer status=204 elapsed_ms=25"))
        assertTrue(report.contains("exception=SocketTimeoutException"))
        assertTrue(report.contains("CONNECT_SAMPLE ice=CHECKING host=0 srflx=0 relay=0 other=0"))
        assertFalse(report.contains("secret-token"));assertFalse(report.contains("secret-room"))
        assertEquals(48,report.lines().count { it.startsWith("HTTP ") })
    }
    @Test fun candidateDetailsNeverEnterReport() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        report.candidate("candidate:secret-id 1 udp 123 192.0.2.55 1234 typ host ufrag secret-key")
        report.candidate("candidate:another-secret 1 udp 456 203.0.113.42 9999 typ relay")
        report.event("ICE FAILED")
        val text = report.snapshot()
        assertTrue(text.contains("host=1")); assertTrue(text.contains("relay=1")); assertTrue(text.contains("ICE FAILED"))
        for (secret in listOf("192.0.2.55", "203.0.113.42", "secret-id", "secret-key", "another-secret")) assertFalse(text.contains(secret))
    }
    @Test fun keepsOnlyRecentEvents() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        repeat(100) { report.event("EVENT_$it") }
        val text = report.snapshot()
        assertFalse(text.contains("EVENT_0\n")); assertTrue(text.contains("EVENT_99\n"))
        assertEquals(48, text.lines().count { it.contains("ms EVENT_") })
    }
    @Test fun countsIpv6CandidatesWithoutAddresses() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        report.candidate("candidate:1 1 udp 123 2001:db8::1234 5000 typ host")
        report.candidate("candidate:2 1 udp 123 192.0.2.7 5000 typ host")
        report.description("REMOTE_ANSWER", "v=0\r\na=candidate:3 1 udp 1 2001:db8::99 9 typ host\r\na=candidate:4 1 udp 1 198.51.100.2 9 typ srflx raddr 10.0.0.2 rport 9\r\n")
        val text = report.snapshot()
        assertTrue(text.contains("ipv6=1")); assertTrue(text.contains("REMOTE_ANSWER candidates=2 relay=0 srflx=1 ipv6=1"))
        for (secret in listOf("2001:db8", "192.0.2.7", "198.51.100.2", "10.0.0.2")) assertFalse(text.contains(secret))
    }
    @Test fun labelsSelectedPath() {
        assertEquals("直连", ConnectionDiagnostics.path("srflx", "host", null))
        assertEquals("中继·UDP", ConnectionDiagnostics.path("relay", "srflx", "udp"))
        assertEquals("中继·TCP", ConnectionDiagnostics.path("relay", "relay", "tcp"))
        assertEquals("中继", ConnectionDiagnostics.path("srflx", "relay", null))
    }
    @Test fun summarizesPairStatesWithoutAddresses() {
        val candidates = mapOf("v6" to mapOf<String, Any>("address" to "2001:db8::1"), "v4" to mapOf<String, Any>("address" to "192.0.2.7"))
        val pairs = listOf(
            mapOf<String, Any>("localCandidateId" to "v6", "state" to "failed", "responsesReceived" to 0L),
            mapOf<String, Any>("localCandidateId" to "v6", "state" to "succeeded", "responsesReceived" to 3L),
            mapOf<String, Any>("localCandidateId" to "v4", "state" to "succeeded", "responsesReceived" to 5L))
        val text = ConnectionDiagnostics.pairSummary(pairs, candidates)
        assertEquals("pairs failed=1 succeeded=2; ipv6 failed=1 succeeded=1 answered=1", text)
        assertEquals("pairs none; ipv6 none answered=0", ConnectionDiagnostics.pairSummary(emptyList(), candidates))
        for (secret in listOf("2001:db8", "192.0.2.7")) assertFalse(text.contains(secret))
    }
    @Test fun reportsSuppliedPackageVersion() {
        assertTrue(ConnectionDiagnostics("device", "Wi-Fi", "9.8.7-test").snapshot().startsWith("VeloDesk 9.8.7-test 连接诊断"))
    }
    @Test fun keepsSixHoursOfTrends() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        repeat(80) { report.trend("TREND_$it") }
        repeat(100) { report.glitch("GLITCH_$it") }
        val text = report.snapshot()
        assertEquals(72, text.lines().count { it.contains("ms TREND_") })
        assertTrue(text.contains("TREND_79\n")); assertFalse(text.contains("TREND_7\n"))
    }
}
