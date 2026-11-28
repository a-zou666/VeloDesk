package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class SharedClipboardTest {
    @Test fun sanitizeKeepsNormalTextAndCleansInvalidUnits() {
        val clean = "RDPPlus 0.4.0\nRT 12ms · 中文🧪"
        assertEquals(clean, SharedClipboard.sanitizeForSync(clean))
        assertTrue(SharedClipboard.valid(SharedClipboard.sanitizeForSync(clean)))

        val bad = "abc\u0000\uD83Ddef\uDC00ghi\uD83E\uDDEA"
        val sanitized = SharedClipboard.sanitizeForSync(bad)
        assertFalse(sanitized.contains('\u0000'))
        assertTrue(SharedClipboard.valid(sanitized))
        assertTrue(sanitized.endsWith("\uD83E\uDDEA"))
    }

    @Test fun sanitizeTruncatesHugeDiagnosticsPreservingHeadAndTail() {
        val head = "HEADER_START_"
        val tail = "_LATEST_EVENT_TAIL_END\uD83E\uDDEA"
        val middle = "M".repeat(40_000)
        val huge = head + middle + tail
        val truncated = SharedClipboard.sanitizeForSync(huge)
        assertTrue(truncated.length <= 32768)
        assertTrue(SharedClipboard.valid(truncated))
        assertTrue(truncated.startsWith(head))
        assertTrue(truncated.contains("...[已截断]..."))
        assertTrue(truncated.endsWith(tail))
    }
}
