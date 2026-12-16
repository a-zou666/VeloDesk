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
        assertEquals("中继状态待确认", ConnectionDiagnostics.path("srflx", "host", null))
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
    @Test fun snapshotPresentsMediaAndNetworkEventsInOneChronologicalTimeline() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        report.media("RTT 82 ms · 30 FPS · 2.4 Mbps · 1280×720 · 中继·UDP\n缓冲 4 ms")
        report.sample("RDPT_SAMPLE path=relay4 changes=0 rtt_ms=82 queue_ms=15 frames=31")
        report.event("VIDEO_SELECTED carrier=rdpt topology=relay")
        report.media("RTT 210 ms · 8 FPS · 0.7 Mbps · relay4\n原始丢包 12.0% · 排队 240 ms")
        report.glitch("ANOMALY_WEAK_NET path=relay4 queue_ms=240 loss_pct=12.0 mbps=0.70")

        val text = report.snapshot()
        val timelineStart = text.indexOf("最近媒体与网络时间线（按发生顺序）：")
        assertTrue(timelineStart >= 0)
        val timeline = text.substring(timelineStart)
        val firstMedia = timeline.indexOf("MEDIA RTT 82 ms")
        val sample = timeline.indexOf("RDPT_SAMPLE path=relay4")
        val selection = timeline.indexOf("VIDEO_SELECTED carrier=rdpt")
        val secondMedia = timeline.indexOf("MEDIA RTT 210 ms")
        val glitch = timeline.indexOf("ANOMALY_WEAK_NET path=relay4")
        assertTrue(firstMedia >= 0 && firstMedia < sample)
        assertTrue(sample < selection && selection < secondMedia && secondMedia < glitch)
        assertTrue(timeline.contains("240 ms"))
        assertTrue(timeline.contains("0.7 Mbps"))
        assertTrue(timeline.contains("12.0%"))
    }

    @Test fun timelineIsBoundedAndScrubsAddressesFromMediaSamples() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        repeat(150) { report.media("RTT 50 ms · 60 FPS · 3.0 Mbps · 192.0.2.$it×720 · 中继·UDP") }
        val text = report.snapshot()
        val timeline = text.substringAfter("最近媒体与网络时间线（按发生顺序）：")
        assertEquals(120, timeline.lines().count { it.contains("ms MEDIA ") })
        assertFalse(timeline.contains("192.0.2."))
        assertTrue(timeline.contains("MEDIA RTT 50 ms"))
    }

    @Test fun summarizesTheSelectedCarrierAndSessionFailure() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        report.event("VIDEO_SELECTED carrier=rdpt topology=relay")
        report.event("RDPT_SESSION_FAILED reason=client_stall")

        val text = report.snapshot()
        assertTrue(text.contains("视频载体：抗丢包视频"))
        assertTrue(text.contains("画面停滞：画面或数据持续停滞"))
        assertFalse(text.contains("候选线路："))
        assertFalse(text.contains("备用画面："))
    }

    @Test fun summarizesHostEncoderFloorWhenStatsIncludeValidatedDimensions() {
        val report = ConnectionDiagnostics("test device", "Wi-Fi")
        report.sample("RDPT_HOST_SAMPLE path=relay4 size=1280x720 min_res=1280x800 floor_res=1280x720 floor_pressure=yes floor_hit=yes")
        val text = report.snapshot()
        assertTrue(text.contains("最近观测编码 1280×720，配置下限 1280×800，预算适配下限 1280×720，已触达下限=是，预算低于下限=是"))

        val malformed = ConnectionDiagnostics("test device", "Wi-Fi")
        malformed.sample("RDPT_HOST_SAMPLE size=999999x2 min_res=1280x800 floor_pressure=yes floor_hit=yes")
        assertFalse(malformed.snapshot().contains("画质下限："))

        val unavailable = ConnectionDiagnostics("test device", "Wi-Fi")
        unavailable.sample("RDPT_SAMPLE path=relay4 queue_ms=42 frames=30")
        assertTrue(unavailable.snapshot().contains("画质下限：主机样本未上报编码尺寸下限字段，无法判定是否触底"))
    }

    @Test fun snapshotRedactsAddressesCredentialsAndIdentifiersAcrossEventSources() {
        val report = ConnectionDiagnostics("device peer=private-device-id 192.0.2.8", "Wi-Fi token=private-ssid", "token=private-version")
        report.media("RTT 40ms 192.0.2.10")
        report.wifi("WIFI connected=true bssid=private-bssid token=private-wifi-token")
        report.sample("RDPT_SAMPLE path=ipv6 session_id=private-session-id key=private-key 2001:db8::8")
        report.event("RDPT_PATH_CHANGE now=relay4 changes=1 candidate_id=private-candidate")
        report.glitch("ANOMALY_WEAK_NET password=private-password")
        report.stall(900, "at dev.example.Screen.run(Screen.kt:10) token=private-stack-token")

        val text = report.snapshot()
        for (secret in listOf("private-device-id", "192.0.2.8", "private-ssid", "private-version", "192.0.2.10",
            "private-bssid", "private-wifi-token", "private-session-id", "private-key", "2001:db8::8",
            "private-candidate", "private-password", "private-stack-token")) assertFalse("diagnostic leaked $secret", text.contains(secret))
        assertTrue(text.contains("[redacted]"))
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
