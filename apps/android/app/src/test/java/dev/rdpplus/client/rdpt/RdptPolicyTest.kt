package dev.rdpplus.client.rdpt

import dev.rdpplus.client.AutoReconnect
import dev.rdpplus.client.ExperienceMessages
import org.junit.Assert.*
import org.junit.Test

/** RDPT video: retry schedule, definitive reasons and the user-facing text for every stop reason. */
class RdptPolicyTest {
    @Test fun startupAllowsThreeAttemptsWithShortDelays() {
        assertEquals(500L, RdptPolicy.nextDelayMs(false, 1, "no_path"))
        assertEquals(1500L, RdptPolicy.nextDelayMs(false, 2, "no_path"))
        assertNull(RdptPolicy.nextDelayMs(false, 1, "no_video"))
        assertTrue(RdptPolicy.shouldFallbackToWebrtc(false, 1, "no_video"))
        assertNull(RdptPolicy.nextDelayMs(false, 3, "silent"))
    }

    @Test fun startupGivesUpAtOnceOnDefinitiveHostAnswers() {
        for (r in listOf("host_relay_required", "host_encoder", "host_socket", "host_invalid_offer", "host_no_candidates"))
            assertNull(r, RdptPolicy.nextDelayMs(false, 1, r))
        // A host-side timeout or a quiet path is not a rejection.
        assertEquals(500L, RdptPolicy.nextDelayMs(false, 1, "host_no_path"))
        assertEquals(500L, RdptPolicy.nextDelayMs(false, 1, "host_silent"))
    }

    @Test fun failureAfterActiveHandsOffToFallbackWithoutAnotherRetry() {
        assertNull(RdptPolicy.nextDelayMs(true, 1, "silent"))
        assertNull(RdptPolicy.nextDelayMs(true, 10_000, "client_stall"))
        assertTrue(RdptPolicy.shouldFallbackToWebrtc(true, 1, "silent"))
    }

    @Test fun failedRecoveryFallsBackInsteadOfRetryingTheSamePathForever() {
        assertTrue(RdptPolicy.shouldFallbackToWebrtc(true, 1, "no_video"))
        assertTrue(RdptPolicy.shouldFallbackToWebrtc(false, 1, "severe_loss"))
        assertNull(RdptPolicy.nextDelayMs(false, 1, "severe_loss"))
        assertTrue(RdptPolicy.shouldFallbackToWebrtc(true, 1, "client_stall"))
        assertTrue(RdptPolicy.shouldFallbackToWebrtc(false, 3, "no_path"))
        assertTrue(RdptPolicy.shouldFallbackToWebrtc(false, 1, "host_encoder"))
        assertFalse(RdptPolicy.shouldFallbackToWebrtc(false, 1, "no_path"))
        assertFalse(RdptPolicy.shouldFallbackToWebrtc(true, 1, "channel_closed"))
        assertFalse(RdptPolicy.shouldFallbackToWebrtc(false, 1, "channel_create"))
    }

    @Test fun severeLossNeedsEnoughSamplesAndQueueEvidence() {
        assertTrue(RdptPolicy.severeNetwork(0.80, 500, 20))
        assertTrue(RdptPolicy.severeNetwork(0.10, 800, 20))
        assertFalse(RdptPolicy.severeNetwork(0.80, 20, 20))
        assertFalse(RdptPolicy.severeNetwork(0.80, 500, 4))
        assertFalse(RdptPolicy.severeNetwork(0.10, 500, 20))
        assertTrue(RdptPolicy.severeNetwork(0.50, 150, 8))
        assertFalse(RdptPolicy.severeNetwork(0.499, 150, 8))
        assertFalse(RdptPolicy.severeNetwork(0.50, 149, 8))
        assertTrue(RdptPolicy.severeNetwork(0.0, 750, 8))
        assertFalse(RdptPolicy.severeNetwork(0.0, 749, 8))
        assertEquals(1_500L, RdptPolicy.SEVERE_NETWORK_SUSTAIN_MS)
        assertEquals(10_000L, RdptPolicy.FALLBACK_TIMEOUT_MS)
    }

    @Test fun thresholdsAreOrdered() {
        assertTrue(RdptPolicy.SUSPECT_MS < RdptPolicy.HARD_MS)
        assertEquals(15_000L, RdptPolicy.HARD_MS)
        assertEquals(30_000L, RdptPolicy.STABLE_MS)
    }

    @Test fun firstFrameRequiresProgressAndHasAnAbsoluteDeadline() {
        val guard = RdptPlaybackGuard().apply { start(100) }
        assertNull(guard.sample(4_599, 0, 0, 5, false, false))
        assertEquals("no_video", guard.sample(4_600, 0, 0, 5, false, false))
        val active = RdptPlaybackGuard().apply { start(100) }
        assertNull(active.sample(4_600, 0, 0, 5, true, false))
        assertEquals("no_video", active.sample(6_100, 0, 0, 5, true, false))
    }

    @Test fun videoFreezeWithPacketsRecoversEarlyButShortJitterIsTolerated() {
        val guard = RdptPlaybackGuard().apply { start(0) }
        assertNull(guard.sample(500, 20, 500, 1, true, false))
        assertNull(guard.sample(2_000, 20, 500, 3, true, false))
        assertEquals("client_stall", guard.sample(2_250, 20, 500, 10, true, false))
        assertNull(guard.sample(2_500, 30, 2_480, 20, true, false))
    }

    @Test fun staticDesktopHasSeparateThresholdAndPingsCannotHideADeadDecoder() {
        val guard = RdptPlaybackGuard().apply { start(0) }
        for (i in 1L..120L) assertNull(guard.sample(i*500, i, i*500, 20, false, false))
        assertNull(guard.sample(63_250, 120, 60_000, 10, false, false))
        assertEquals("client_stall", guard.sample(63_500, 120, 60_000, 10, false, false))
    }

    @Test fun severeSamplesNeedPoorPlaybackAndResetOnHandover() {
        val guard = RdptPlaybackGuard().apply { start(0) }
        for (i in 1L..20L) assertNull(guard.sample(i*250, i*10, i*250, 5, true, true))
        assertNull(guard.sample(5_250, 200, 5_000, 10, true, true))
        guard.routeChanged(6_500)
        assertNull(guard.sample(6_750, 200, 5_000, 25, true, true))
        assertNull(guard.sample(7_750, 208, 7_750, 5, true, false))
        assertNull(guard.sample(8_000, 208, 7_750, 10, true, true))
        assertEquals("severe_loss", guard.sample(9_500, 209, 9_000, 10, true, true))
    }

    @Test fun networkSilenceLeavesTimeForRelayPromotion() {
        val guard = RdptPlaybackGuard().apply { start(0) }
        assertNull(guard.sample(500, 12, 500, 1, true, false))
        assertNull(guard.sample(2_250, 12, 500, 1_750, false, false))
        assertEquals("silent", guard.sample(3_000, 12, 500, 2_500, false, false))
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
        assertEquals("抗丢包线路已建立，但画面未能显示，请检查网络后重试。", RdptPolicy.message("no_video"))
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
