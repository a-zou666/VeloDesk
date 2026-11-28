package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class ExitRecordsTest {
    @Test fun extractsMainThreadFromAnrTrace() {
        val trace = """
            ----- pid 123 at 2026-10-31 -----
            "Signal Catcher" daemon prio=10 tid=2 Runnable
              at dalvik.Other

            "main" prio=5 tid=1 Blocked
              | group="main" sCount=1
              at org.webrtc.DataChannel.nativeBufferedAmount(Native method)
              at dev.rdpplus.client.RemoteSession.inputBufferedBytes(RemoteSession.kt:338)

            "network_thread" prio=5 tid=20 Native
              at org.webrtc.Other
        """.trimIndent()
        val main = ExitRecords.mainThread(trace.lineSequence())!!
        assertTrue(main.startsWith("\"main\" prio=5"))
        assertTrue(main.contains("RemoteSession.inputBufferedBytes"))
        assertFalse(main.contains("network_thread")); assertFalse(main.contains("Signal Catcher"))
    }
    @Test fun noMainThreadGivesNull() {
        assertNull(ExitRecords.mainThread(sequenceOf("\"other\" prio=5", "  at x")))
    }
    @Test fun stallStackSurvivesLaterEvents() {
        val report = ConnectionDiagnostics("device", "Wi-Fi")
        report.stall(2500, "  at dev.rdpplus.client.Blocked.call")
        repeat(100) { report.event("EVENT_$it") }
        val text = report.snapshot()
        assertTrue(text.contains("主线程卡住 2500ms")); assertTrue(text.contains("Blocked.call"))
    }
}
