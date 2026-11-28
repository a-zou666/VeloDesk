package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class SessionHistoryTest {
    @Test fun countsAbnormalEndsAgainstConnectedTime() {
        val lines = listOf(
            SessionHistory.record(1_000, 3_600_000, "Wi-Fi", "USER_REQUEST", true, "RTT 40 ms · 120 FPS"),
            SessionHistory.record(2_000, 1_800_000, "移动网络", "HEARTBEAT_TIMEOUT", true, "RTT 426 ms · 22 FPS · 0.9 Mbps"),
            SessionHistory.record(3_000, 1_800_000, "移动网络", "KILLED", true, ""),
            SessionHistory.record(4_000, 20_000, "移动网络", "SESSION_CLOSED 协商失败", false, ""),
        )
        val text = SessionHistory.summary(lines)
        assertTrue(text, text.startsWith("最近 4 次会话（已连接共 2.0 小时）：异常结束 2 次，约 1.0 次/小时；未连上 1 次"))
        // Newest first, metrics kept, failures to connect labelled.
        val rows = text.lines().drop(1)
        assertTrue(rows[0], rows[0].endsWith("移动网络 20秒 未连上 SESSION_CLOSED 协商失败"))
        assertTrue(rows[2], rows[2].endsWith("移动网络 30分0秒 HEARTBEAT_TIMEOUT · RTT 426 ms · 22 FPS · 0.9 Mbps"))
    }
    @Test fun separatorsInFieldsCannotBreakRecords() {
        val line = SessionHistory.record(1_000, 90_000, "a|b", "SESSION_CLOSED x\ny", true, "m|n")
        assertEquals(6, line.split('|').size)
        assertTrue(SessionHistory.summary(listOf(line)).contains("1分30秒"))
    }
    @Test fun emptyOrCorruptHistory() {
        assertEquals("最近会话：暂无记录", SessionHistory.summary(emptyList()))
        assertEquals("最近会话：暂无记录", SessionHistory.summary(listOf("garbage", "1|x|y|z|1|")))
    }
}
