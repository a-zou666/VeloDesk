package dev.rdpplus.client

import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.file.Files
import org.junit.Assert.*
import org.junit.Test

class TombstoneTest {
    private fun fixture(name: String) = javaClass.getResourceAsStream("/tombstone/$name")!!.use { it.readBytes() }

    @Test fun parsesAospCompatibleSegvAndSelectsCrashThread() {
        val record = Tombstone.parse(fixture("sample-segv.pb"))
        assertEquals(4321, record.pid)
        assertEquals(4322, record.tid)
        assertEquals(11, record.signal!!.number)
        assertEquals("SIGSEGV", record.signal.name)
        assertEquals(1, record.signal.code)
        assertEquals("SEGV_MAPERR", record.signal.codeName)
        assertTrue(record.signal.hasFaultAddress)
        assertEquals(java.lang.Long.parseUnsignedLong("ffffabcd12345678", 16), record.signal.faultAddress)
        assertEquals("signaling_thread", record.thread!!.name)
        assertEquals(30, record.thread.frames.size)
        assertEquals(0x12000L, record.thread.frames[0].relPc)
        assertEquals("webrtc::PeerConnection::Close", record.thread.frames[0].functionName)
        val summary = record.summary()
        assertTrue(summary.contains("fault addr=0xffffabcd12345678"))
        assertTrue(summary.contains("#00 libjingle_peerconnection_so.so rel_pc=0x12000 webrtc::PeerConnection::Close+0x0"))
        assertTrue(summary.contains("#29 libjingle_peerconnection_so.so"))
        assertFalse(summary.contains("#30"))
        assertFalse(summary.contains("wrongThread"))
        val example = File("build/reports/tests/native-tombstone-example.txt")
        example.parentFile!!.mkdirs()
        example.writeText("构造的 AOSP-compatible protobuf，经 Tombstone.parse() 实际解析；并非真机崩溃证据。\n\n$summary\n")
    }

    @Test fun parsesSignedSignalCodeAndAbortMessage() {
        val record = Tombstone.parse(fixture("sample-abort.pb"))
        assertEquals(-6, record.signal!!.code)
        assertEquals("SI_TKILL", record.signal.codeName)
        assertEquals("CHECK failed: receiver != nullptr", record.abortMessage)
        assertFalse(record.signal.hasFaultAddress)
        assertTrue(record.summary().contains("fault addr=未提供"))
        assertTrue(record.summary().contains("signal=6 (SIGABRT) code=-6 (SI_TKILL)"))
    }

    @Test fun unknownFieldsAreSkippedUsingEveryLegalWireType() {
        val unknown = ByteArrayOutputStream().apply {
            write(tag(1000, 0)); write(varint(1234))
            write(tag(1001, 1)); write(ByteArray(8) { 0xFF.toByte() })
            write(tag(1002, 2)); write(varint(7)); write("ignored".toByteArray())
            write(tag(1003, 3)); write(tag(1004, 2)); write(varint(3)); write("abc".toByteArray()); write(tag(1003, 4))
            write(tag(1005, 5)); write(ByteArray(4))
        }.toByteArray()
        assertEquals(Tombstone.parse(fixture("sample-abort.pb")), Tombstone.parse(unknown + fixture("sample-abort.pb") + unknown))
    }

    @Test fun proto3ZeroFaultAddressIsNotMistakenForMissing() {
        val signal = tag(1, 0) + varint(11) + tag(8, 0) + varint(1)
        val record = Tombstone.parse(tag(10, 2) + varint(signal.size.toLong()) + signal)
        assertTrue(record.signal!!.hasFaultAddress)
        assertTrue(record.summary().contains("fault addr=0x0"))
    }

    @Test fun missingCrashThreadIsReportedWithoutPickingAnotherThread() {
        val record = Tombstone.parse(fixture("sample-segv.pb") + tag(6, 0) + varint(9999))
        assertNull(record.thread)
        assertTrue(record.summary().contains("tid=9999 在 threads map 中缺失"))
        assertFalse(record.summary().contains("wrongThread"))
    }

    @Test fun malformedWireDataIsRejected() {
        val bad = listOf(
            byteArrayOf(0),                               // invalid field zero
            tag(5, 2) + varint(0),                       // pid encoded as wrong wire type
            tag(10, 2) + varint(100) + byteArrayOf(0),    // message exceeds input
            tag(1000, 1) + ByteArray(7),                 // truncated fixed64
            tag(1000, 5) + ByteArray(3),                 // truncated fixed32
            tag(1000, 0) + ByteArray(10) { 0xFF.toByte() }, // overflowing varint
            tag(1000, 2) + varint(-1),                  // uint64 length exceeds remaining input
            tag(1000, 3),                               // unterminated group
            tag(1000, 3) + tag(1001, 4),               // mismatched group
            tag(1000, 4),                               // unpaired end group
            tag(1000, 6),                               // invalid wire type
            byteArrayOf(0x80.toByte())                   // truncated tag
        )
        bad.forEach { bytes -> assertThrows(IllegalArgumentException::class.java) { Tombstone.parse(bytes) } }
    }

    @Test fun archivePreservesRawBytesAndRetainsNewestThreeTimestamps() {
        val dir = Files.createTempDirectory("tombstone-test").toFile()
        try {
            val bytes = fixture("sample-segv.pb")
            listOf(1000L, 4000L, 2000L, 3000L).forEach { TombstoneArchive.store(dir, it, bytes) }
            assertEquals(setOf("2000.pb", "3000.pb", "4000.pb"), dir.listFiles()!!.filter { it.extension == "pb" }.map { it.name }.toSet())
            assertArrayEquals(bytes, File(dir, "4000.pb").readBytes())
            assertFalse(File(dir, "1000.txt").exists())
            val report = TombstoneArchive.report(dir)
            assertTrue(report.contains("signaling_thread"))
            assertTrue(report.indexOf("4000.pb") < report.indexOf("3000.pb"))
            assertFalse(report.contains("1000.pb"))
        } finally { dir.deleteRecursively() }
    }

    @Test fun malformedTombstoneIsArchivedWithExplicitFailureSummary() {
        val dir = Files.createTempDirectory("tombstone-malformed-test").toFile()
        try {
            val bytes = byteArrayOf(0x80.toByte())
            val summary = TombstoneArchive.store(dir, 1, bytes)
            assertTrue(summary.contains("tombstone 解析失败"))
            assertTrue(summary.contains("Truncated protobuf"))
            assertArrayEquals(bytes, File(dir, "1.pb").readBytes())
            assertTrue(TombstoneArchive.report(dir).contains(summary))
        } finally { dir.deleteRecursively() }
    }

    private fun tag(field: Int, wire: Int) = varint((field.toLong() shl 3) or wire.toLong())
    private fun varint(number: Long): ByteArray = ByteArrayOutputStream().apply {
        var value = number
        do {
            val part = (value and 127).toInt()
            value = value ushr 7
            write(part or if (value != 0L) 128 else 0)
        } while (value != 0L)
    }.toByteArray()
}
