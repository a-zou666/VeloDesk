package dev.rdpplus.client.rdpt

import dev.rdpplus.client.AutoReconnect
import dev.rdpplus.client.ExperienceMessages
import org.junit.Assert.*
import org.junit.Test

/** RDPT-only video: retry schedule, definitive reasons and the user-facing text for every stop reason. */
class RdptPolicyTest {
    @Test fun startupAllowsThreeAttemptsWithShortDelays() {
        assertEquals(500L, RdptPolicy.nextDelayMs(false, 1, "no_path"))
        assertEquals(1500L, RdptPolicy.nextDelayMs(false, 2, "no_video"))
        assertNull(RdptPolicy.nextDelayMs(false, 3, "silent"))
    }

    @Test fun startupGivesUpAtOnceOnDefinitiveHostAnswers() {
        for (r in listOf("host_relay_required", "host_encoder", "host_socket", "host_invalid_offer", "host_no_candidates"))
            assertNull(r, RdptPolicy.nextDelayMs(false, 1, r))
        // A host-side timeout or a quiet path is not a rejection.
        assertEquals(500L, RdptPolicy.nextDelayMs(false, 1, "host_no_path"))
        assertEquals(500L, RdptPolicy.nextDelayMs(false, 1, "host_silent"))
    }

    @Test fun afterActiveItRetriesForeverWithCappedBackoff() {
        val expected = listOf(500L, 1500L, 3000L, 5000L, 5000L, 5000L)
        expected.forEachIndexed { i, ms -> assertEquals(ms, RdptPolicy.nextDelayMs(true, i + 1, "silent")) }
        assertEquals(5000L, RdptPolicy.nextDelayMs(true, 10_000, "client_stall"))
        // Even a host rejection is retried once RDPT has worked: encoders can fail briefly on a desktop switch.
        assertEquals(500L, RdptPolicy.nextDelayMs(true, 1, "host_encoder"))
    }

    @Test fun thresholdsAreOrdered() {
        assertTrue(RdptPolicy.SUSPECT_MS < RdptPolicy.HARD_MS)
        assertEquals(15_000L, RdptPolicy.HARD_MS)
        assertEquals(30_000L, RdptPolicy.STABLE_MS)
    }

    @Test fun reasonMessages() {
        assertEquals("本机网络无法创建 UDP 通道，无法使用抗丢包线路。", RdptPolicy.message("no_candidates"))
        assertEquals(RdptPolicy.message("no_candidates"), RdptPolicy.message("socket"))
        assertEquals("无法建立 UDP 通道：直连和服务器中转都不通，当前网络可能屏蔽了 UDP。", RdptPolicy.message("no_path"))
        assertEquals("主机端没有响应抗丢包线路请求，主机端可能版本过旧。", RdptPolicy.message("no_answer"))
        assertEquals(RdptPolicy.message("no_answer"), RdptPolicy.message("channel"))
        assertEquals("主机要求经服务器中转，但中转不可用。", RdptPolicy.message("host_relay_required"))
        assertEquals("主机端视频编码器启动失败。", RdptPolicy.message("host_encoder"))
        assertEquals("抗丢包线路已连通，但画面解码失败。", RdptPolicy.message("decoder"))
        assertEquals(RdptPolicy.message("decoder"), RdptPolicy.message("no_video"))
        assertEquals("主机端拒绝了抗丢包线路（原因：socket）。", RdptPolicy.message("host_socket"))
        assertEquals("主机端拒绝了抗丢包线路（原因：invalid_offer）。", RdptPolicy.message("host_invalid_offer"))
        assertEquals("主机端拒绝了抗丢包线路（原因：whatever）。", RdptPolicy.message("host_whatever"))
        for (r in listOf("silent", "host_silent", "client_stall"))
            assertEquals("抗丢包线路持续中断，请检查网络后重新连接。", RdptPolicy.message(r))
        assertEquals("抗丢包线路建立失败（bad_answer）。", RdptPolicy.message("bad_answer"))
    }

    @Test fun messagesReachTheUserUnchanged() {
        // ExperienceMessages.session rewrites texts that mention UDP/TCP; these must pass through.
        val reasons = listOf("no_candidates", "no_relay", "socket", "no_path", "host_no_path", "no_answer", "channel", "host_relay_required", "host_encoder",
            "decoder", "no_video", "host_socket", "host_x", "silent", "client_stall", "channel_closed", "channel_create", "bad_answer")
        for (r in reasons) assertEquals(r, RdptPolicy.message(r), ExperienceMessages.session(RdptPolicy.message(r)))
        assertEquals(RdptPolicy.UNSUPPORTED_HOST, ExperienceMessages.session(RdptPolicy.UNSUPPORTED_HOST))
    }

    @Test fun unsupportedHostAndUdpBlockedAreNotAutoReconnected() {
        assertFalse(AutoReconnect.allowed(RdptPolicy.UNSUPPORTED_HOST))
        assertFalse(AutoReconnect.allowed(RdptPolicy.message("no_path")))
        assertFalse(AutoReconnect.allowed(RdptPolicy.message("socket")))
        assertTrue(AutoReconnect.allowed(RdptPolicy.message("silent")))
    }
}
