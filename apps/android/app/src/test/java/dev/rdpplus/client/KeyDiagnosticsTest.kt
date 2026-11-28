package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class KeyDiagnosticsTest {
    @Test fun storesNumericMetadataAndEntryWithBoundedHistory() {
        val diagnostics=KeyDiagnostics()
        repeat(100){diagnostics.key(29,30,0x101,4,0,0,"dispatch",true,true)}
        val report=diagnostics.snapshot()
        assertTrue(report.contains("KEY events=100 forwarded=100 consumed=100"))
        assertEquals(65,report.lines().size)
        assertTrue(report.contains("keyCode=29 scanCode=30 source=101 deviceId=4 flags=0 action=0 forwarded=true consumed=true entry=dispatch"))
    }
    @Test fun unforwardedEventsSurviveNormalTraffic() {
        val d=KeyDiagnostics()
        repeat(40){d.key(4,1,0x101,253,8,0,"surface-pre",false,false,"KEYCODE_BACK",false,"Esc")}
        repeat(100){d.key(29,30,0x101,253,0,0,"dispatch",true,true)}
        val section=d.snapshot().substringAfter("KEY_UNFORWARDED\n")
        assertEquals(32,section.lines().size)
        assertTrue(section.contains("keyName=KEYCODE_BACK fallback=false restored=Esc"))
    }
    @Test fun buttonChangesAreNotCountedTwiceAcrossDispatchEntries() {
        val diagnostics=KeyDiagnostics()
        diagnostics.buttons(0x20004,4,8,0,11,"captured-pointer",true)
        diagnostics.buttons(0x20004,4,8,0,11,"activity-generic",false)
        diagnostics.buttons(0x20004,4,0,0,12,"captured-pointer",true)
        assertTrue(diagnostics.snapshot().contains("buttonChanges=2"))
        assertEquals(3,diagnostics.snapshot().lines().size)
    }
}
