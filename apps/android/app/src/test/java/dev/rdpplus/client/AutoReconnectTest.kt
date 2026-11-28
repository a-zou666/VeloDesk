package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class AutoReconnectTest {
    @Test fun neverConnectedFailuresAreShown() {
        val r = AutoReconnect()
        assertNull(r.failed(0, "网络通道未恢复，请重新连接"))
        assertFalse(r.exhausted())
    }

    @Test fun backsOffAndIsBounded() {
        val r = AutoReconnect()
        r.connected(0)
        val delays = (1..6).map { r.failed(1_000L * it, "网络通道失败，请重新连接（ICE FAILED）") }
        assertEquals(listOf(1_000L, 2_000L, 3_000L, 5_000L, 8_000L, 10_000L), delays)
        assertNull(r.failed(10_000, "连接无响应，控制已停止"))
        assertTrue(r.exhausted())
        r.reset()
        assertEquals(1_000L, r.failed(11_000, "输入通道已关闭"))
    }

    @Test fun aStableSessionStartsAFreshSeries() {
        val r = AutoReconnect()
        r.connected(0)
        repeat(4) { r.failed(0, "输入通道已关闭") }
        r.connected(1_000)
        assertEquals(1_000L, r.failed(31_000, "输入通道已关闭"))
    }

    @Test fun terminalFailuresAreNotRetried() {
        val r = AutoReconnect()
        r.connected(0)
        assertNull(r.failed(1, SessionTakeover.MESSAGE))
        assertNull(r.failed(2, "连接验证失败，请在电脑端查看最新验证码后重试"))
        assertNotNull(r.failed(3, "网络通道未恢复，请重新连接"))
    }
}
