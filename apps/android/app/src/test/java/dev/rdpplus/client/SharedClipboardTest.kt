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

    @Test fun classifyClipItemBlocksFileUrisAndAllowsPlainUrls() {
        // File/content URI without text or with URI text must be rejected.
        assertNull(SharedClipboard.classifyClipItem(false, null, "content", true, false))
        assertNull(SharedClipboard.classifyClipItem(false, "file:///sdcard/a.apk", "file", false, false))
        assertEquals("", SharedClipboard.classifyClipItem(false, null, "content", false, true))
        assertEquals("", SharedClipboard.classifyClipItem(true, "content://media/external/file/123", "content", false, true))
        assertEquals("", SharedClipboard.classifyClipItem(true, "file:///sdcard/a.apk", "file", false, true))

        // Plain web URLs and normal text must pass through cleanly.
        assertEquals(
            "https://example.com/a?b=1",
            SharedClipboard.classifyClipItem(true, "https://example.com/a?b=1", null, false, false)
        )
        assertEquals(
            "中文多行\n测试🧪",
            SharedClipboard.classifyClipItem(true, "中文多行\n测试🧪", null, false, false)
        )
    }

    @Test fun sanitizeUserTextTruncatesWithoutSplittingSurrogatePairsOrAddingMarkers() {
        val huge = "a".repeat(SharedClipboard.MAX_UNITS - 1) + "\uD83E\uDDEA"
        val safe = SharedClipboard.sanitizeUserText(huge)
        assertEquals(SharedClipboard.MAX_UNITS - 1, safe.length)
        assertTrue(SharedClipboard.valid(safe))
        assertFalse(safe.contains("...[已截断]..."))
    }
}
