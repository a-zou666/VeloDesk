package dev.rdpplus.client.rdpt

import java.io.File
import org.junit.Assert.*
import org.junit.Test

class RdptV3Tests {
    private val session = 0x01020304L
    private val vectors by lazy {
        val fixture = generateSequence(File(".").canonicalFile) { it.parentFile }
            .map { File(it, "tests/rdpt_v3_vectors.json") }.first { it.isFile }
        val row = Regex("""\s*"(\w+)": "([0-9a-f]+)",?""")
        val entries = fixture.readLines().filter { it != "{" && it != "}" }.map {
            val (name, hex) = requireNotNull(row.matchEntire(it)).destructured
            require(hex.length % 2 == 0)
            name to hex.chunked(2).map { b -> b.toInt(16).toByte() }.toByteArray()
        }
        entries.toMap().also {
            assertEquals(43, it.size)
            assertEquals(entries.size, it.size)
        }
    }

    private fun decode(p: ByteArray, n: Int): Any? = when (p[3].toInt()) {
        1 -> RdptWire.decodeShard(p, n, idle = true)
        2 -> RdptWire.decodeFeedback(p, n, session)
        5 -> RdptWire.decodeWindowParity(p, n, swrs = true)
        6 -> RdptWire.decodeBundle(p, n, idle = true)
        else -> error("Unexpected fixture type")
    }

    @Test fun rejectMalformedAndEveryTruncatedPrefix() {
        for ((name, p) in vectors) {
            if (name.startsWith("reject_")) assertNull(name, decode(p, p.size))
            else for (n in p.indices) assertNull("$name prefix $n", decode(p, n))
        }
        assertNull(RdptWire.decodeShard(vectors.getValue("shard_final")))
        val all = vectors.getValue("feedback_3a")
        assertNull(RdptWire.decodeFeedback(all, all.size, session + 1))
    }

    @Test fun frozenC3RoundTrips() {
        for ((name, p) in vectors) {
            if (name.startsWith("reject_")) continue
            val encoded = when (val d = decode(p, p.size)) {
                is RdptWire.ShardHeader -> RdptWire.encodeShard(d, p.copyOfRange(32, p.size), true)
                is RdptWire.Feedback -> RdptWire.encodeFeedback(d)
                is RdptWire.BundleView -> RdptWire.encodeBundle(d.session, d.seq, d.shards, true)
                is RdptWire.WindowParityHeader -> RdptWire.encodeWindowParity(d, true)
                else -> error("Rejected valid vector $name")
            }
            assertArrayEquals(name, p, encoded)
        }
        assertEquals(1232, vectors.getValue("bundle_max").size + 26)
        val f = RdptWire.decodeFeedback(vectors.getValue("feedback_3a"))!!
        assertTrue(f.hasAck && f.hasDelivery && f.hasDecoded && f.hasIdle)
        assertEquals(42L, f.nacks.single().frame)
        assertEquals(41L, f.ackFrame)
        assertEquals(987654L, f.deliveredBytes)
        assertEquals(125, f.deliveryWindowMs)
        assertEquals(40L, f.decodedFrame)
        assertEquals(0xabcdef01L, f.idleEpoch)
    }

    @Test fun cauchyRowsCoverBothWindowAndSeedLimits() {
        for (name in listOf("swrs_4_190", "swrs_4_0", "swrs_64_190")) {
            val d = RdptWire.decodeWindowParity(vectors.getValue(name), swrs = true)!!
            val expected = ByteArray(28)
            repeat(d.windowLen) { i ->
                val h = RdptWire.ShardHeader(session, (d.baseSeq + i) and 0xffffffffL,
                    42L + i, 8, 123456L + i, 0, 1, 1, 0, 0, 8)
                val data = RdptWire.encodeShard(h, ByteArray(8) { (31 * i + 7 * it + 3).toByte() })
                val c = ReedSolomon.cauchy(64, d.seed.toInt(), i)
                for (j in expected.indices) {
                    val term = Gf256.mul(c, data[j + 12].toInt() and 255)
                    expected[j] = (expected[j].toInt() xor term).toByte()
                }
            }
            assertArrayEquals(name, expected, d.parity)
        }
    }

    @Test fun reorderedParityRepairsTwoErasuresAcrossWrapExactlyOnce() {
        val decoder = SlidingFecDecoder(session, swrs = true)
        for (name in listOf("swrs_4_190", "swrs_4_0", "swrs_4_190")) {
            assertTrue(decoder.onParity(vectors.getValue(name)).isEmpty())
        }
        assertTrue(decoder.onShard(vectors.getValue("shard_wrap_3")).isEmpty())
        val repaired = decoder.onShard(vectors.getValue("shard_wrap_0"))
        assertEquals(2, repaired.size)
        for (i in 1..2) {
            val packet = vectors.getValue("shard_wrap_$i")
            assertEquals(1, repaired.count { it.contentEquals(packet) })
            assertTrue(decoder.onShard(packet).isEmpty())
        }
    }

    @Test fun wrappedAndRecoveredPayloadCountedOnlyOnce() {
        val rx = RdptReceiver(session).apply { deliveryEnabled = true }
        repeat(32) { i ->
            val h = RdptWire.ShardHeader(session, (0xfffffff0L + i) and 0xffffffffL,
                i.toLong(), 100, 0, 0, 1, 1, 0, if (i == 0) 1 else 0, 100)
            val p = RdptWire.encodeShard(h, ByteArray(100))
            val synthetic = i == 15 || i == 16
            val t = 1000L * (i + 1)
            assertEquals(1, rx.onPacket(t, p, countLoss = !synthetic).size)
            if (!synthetic) assertTrue(rx.onPacket(t + 100, p).isEmpty())
        }
        val f = rx.feedback(60000)
        assertEquals(3000L, f.deliveredBytes)
        assertEquals(2L, f.lost)
        assertEquals(1L, f.runs)
        assertEquals(0L, rx.feedback(100000).deliveredBytes)
    }

    @Test fun idleRequiresPresentationAndLivenessAndSurvivesTenMinutesOfRenewals() {
        val idle = RdptIdleState()
        assertTrue(idle.control("rdpt-idle 7 42", 0L))
        assertFalse(idle.presented(41, 1L))
        assertFalse(idle.presented(42, 2L))
        assertFalse(idle.suppressWatchdogs())
        assertTrue(idle.authenticatedLiveness(7, 3L))
        assertTrue(idle.suppressWatchdogs())
        repeat(600) {
            val t = (it + 1) * 1000L
            assertTrue(idle.authenticatedLiveness(7, t))
            assertTrue(idle.control("rdpt-idle 7 42", t + 1))
            assertTrue("renewal $it lost the presented reference", idle.suppressWatchdogs())
        }
        assertFalse(idle.control("rdpt-live 6", 600002L))
        assertTrue(idle.control("rdpt-live 7", 600003L))
        assertFalse(idle.suppressWatchdogs())
    }

    @Test fun idleRejectsEpochAndFrameOverflow() {
        val idle = RdptIdleState()
        for (line in listOf("rdpt-idle 4294967296 1", "rdpt-idle 1 4294967296", "rdpt-live 4294967296")) {
            assertFalse(line, idle.control(line, 0L))
        }
    }

    @Test fun repeatedDecoderOverloadPreservesReferenceOrder() {
        val gate = RdptDecodeGate(capacity = 24, softLagMs = 70, hardLagMs = 180, clockMs = { 1000L })
        repeat(2000) { batch ->
            val base = batch * 6L
            for (i in 0..5) {
                val f = RdptReceiver.Frame(base + i, base + i == 0L, byteArrayOf(),
                    100 + base * 16 + 15 * i, false, i == 1 || i == 3)
                assertTrue(gate.offer(f))
            }
            assertEquals(listOf(base, base + 2, base + 4, base + 5), List(4) { gate.poll()!!.id })
            assertNull(gate.poll())
        }
        assertEquals(4000L, gate.t1Dropped)
    }
}
