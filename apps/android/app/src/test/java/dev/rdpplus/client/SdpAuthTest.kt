package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class SdpAuthTest {
    @Test fun matchesGoGoldenAndRejectsTampering() {
        val context="A".repeat(43);val sdp="v=0\r\ns=test\r\n"
        val signed=SdpAuth.seal("test-key","offer",context,sdp)
        assertEquals("rp1:$context:K7T6PbLMz-T_5pptmZ2ERJ_IbiBtV0di-tTmSnZmdds\n$sdp",signed)
        assertEquals(sdp,SdpAuth.open("test-key","offer",context,signed))
        for ((key,purpose,body) in listOf(Triple("wrong","offer",signed),Triple("test-key","answer",signed),Triple("test-key","offer",signed+"a"))) {
            try { SdpAuth.open(key,purpose,context,body);fail("Tampered SDP accepted") } catch (_: IllegalArgumentException) {}
        }
        try { SdpAuth.open("test-key","offer","B".repeat(43),signed);fail("Stale session accepted") } catch (_: IllegalArgumentException) {}
        assertEquals(43,SdpAuth.nonce().length)
    }
}
