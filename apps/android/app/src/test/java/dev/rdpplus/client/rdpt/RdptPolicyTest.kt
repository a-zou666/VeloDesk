package dev.rdpplus.client.rdpt

import dev.rdpplus.client.AutoReconnect
import dev.rdpplus.client.ExperienceMessages
import org.junit.Assert.*
import org.junit.Test

/** Startup compatibility selection and playback deadlines for the fixed carrier. */
class RdptPolicyTest {
    @Test fun startupFailureMayChooseCompatibilityOnce() {
        for (reason in listOf("no_path", "no_video", "severe_loss", "host_no_path", "host_silent", "host_encoder")) {
            assertTrue(reason, RdptPolicy.shouldFallbackToWebrtc(false, reason))
        }
        for (reason in listOf("channel_closed", "channel_create", "channel", "bad_answer")) {
            assertFalse(reason, RdptPolicy.shouldFallbackToWebrtc(false, reason))
        }
    }

    @Test fun failureAfterFirstRdptFrameCannotChangeCarrier() {
        for (reason in listOf("silent", "client_stall", "severe_loss", "no_video")) {
            assertFalse(reason, RdptPolicy.shouldFallbackToWebrtc(true, reason))
        }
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

    @Test fun deadlinesAreOrdered() {
        assertTrue(RdptPolicy.SUSPECT_MS < RdptPolicy.HARD_MS)
        assertEquals(15_000L, RdptPolicy.HARD_MS)
        assertEquals(4_500L, RdptPolicy.FIRST_FRAME_MS)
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
        for (i in 1L..120L) assertNull(guard.sample(i * 500, i, i * 500, 20, false, false))
        assertNull(guard.sample(63_250, 120, 60_000, 10, false, false))
        assertEquals("client_stall", guard.sample(63_500, 120, 60_000, 10, false, false))
    }

    @Test fun suspectPacketsCannotResetTheActivePlaybackDeadline() {
        val guard = RdptPlaybackGuard().apply { start(0) }
        for (i in 1L..20L) assertNull(guard.sample(i * 250, i * 10, i * 250, 5, true, true))
        assertNull(guard.sample(5_250, 200, 5_000, 10, true, true))
        assertNull(guard.sample(6_500, 200, 5_000, 25, true, true))
        assertEquals("client_stall", guard.sample(6_750, 200, 5_000, 25, true, true))
    }

    @Test fun severeQueueDoesNotChangeCarrierWhileFramesStillArrive() {
        val guard = RdptPlaybackGuard().apply { start(0) }
        var count = 1L
        var lastFrame = 250L
        assertNull(guard.sample(250, count, lastFrame, 5, true, true))
        for (now in 500L..12_000L step 250L) {
            if (now % 2_000L == 0L) {
                count++
                lastFrame = now
            }
            assertNull("a progressing stream stays on its selected carrier at $now ms",
                guard.sample(now, count, lastFrame, 5, true, true))
        }
        for (now in 12_250L..15_500L step 250L) {
            val reason = guard.sample(now, count, lastFrame, 5, true, true)
            if (now < lastFrame + RdptPolicy.IDLE_STALL_MS) assertNull(reason)
            else {
                assertEquals("severe_loss", reason)
                return
            }
        }
        fail("a fully frozen stream with persistent severe congestion was not detected")
    }

    @Test fun networkSilenceDoesNotChangeTheSelectedCarrier() {
        val guard = RdptPlaybackGuard().apply { start(0) }
        assertNull(guard.sample(500, 12, 500, 1, true, false))
        assertNull(guard.sample(2_250, 12, 500, 1_750, false, false))
        assertEquals("silent", guard.sample(3_000, 12, 500, 2_500, false, false))
    }

    @Test fun reasonMessagesDescribeTheRelayAndSessionOutcome() {
        assertEquals("本机无法建立视频通道，请重新连接。", RdptPolicy.message("socket"))
        assertEquals("服务器未提供视频中转通道，请检查服务器配置。", RdptPolicy.message("no_relay"))
        assertEquals("无法建立服务器视频通道，请检查网络后重新连接。", RdptPolicy.message("no_path"))
        assertEquals("主机端没有响应抗丢包线路请求，主机端可能版本过旧。", RdptPolicy.message("no_answer"))
        assertEquals("主机端没有响应抗丢包线路请求，主机端可能版本过旧。", RdptPolicy.message("channel"))
        assertEquals("主机要求经服务器中转，但中转不可用。", RdptPolicy.message("host_relay_required"))
        assertEquals("主机端视频编码器启动失败。", RdptPolicy.message("host_encoder"))
        assertEquals("抗丢包线路已连通，但画面解码失败。", RdptPolicy.message("decoder"))
        assertEquals("抗丢包线路已建立，但画面未能显示，请检查网络后重试。", RdptPolicy.message("no_video"))
        assertEquals("兼容视频连接未能建立，请检查网络后重试。", RdptPolicy.message("fallback_timeout"))
        assertEquals("主机端拒绝了抗丢包线路（原因：socket）。", RdptPolicy.message("host_socket"))
        assertEquals("主机端拒绝了抗丢包线路（原因：invalid_offer）。", RdptPolicy.message("host_invalid_offer"))
        assertEquals("主机端拒绝了抗丢包线路（原因：whatever）。", RdptPolicy.message("host_whatever"))
        for (reason in listOf("silent", "host_silent", "client_stall"))
            assertEquals("抗丢包线路持续中断，请检查网络后重新连接。", RdptPolicy.message(reason))
    }

    @Test fun policyErrorsReachTheUserAndSessionDropsCanReconnect() {
        val reasons = listOf("socket", "no_relay", "no_path", "host_no_path", "no_answer", "channel", "host_relay_required",
            "host_encoder", "decoder", "no_video", "host_socket", "host_x", "silent", "client_stall", "channel_closed", "channel_create")
        for (reason in reasons) assertEquals(reason, RdptPolicy.message(reason), ExperienceMessages.session(RdptPolicy.message(reason)))
        assertTrue(AutoReconnect.allowed(RdptPolicy.message("silent")))
        assertFalse(AutoReconnect.allowed(RdptPolicy.message("no_relay")))
    }
}
