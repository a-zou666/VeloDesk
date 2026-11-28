package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test

/** The same vectors as tests/rdpt_tests.cpp: Android and the C++ host must agree byte for byte. */
class RdptVectorsTest {
    private fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it.toInt() and 0xFF) }

    @Test fun fieldAndParityMatchTheHost() {
        assertEquals(0x8F, Gf256.mul(0x53, 0xCA))
        assertEquals(0x8C, Gf256.inv(0x53))
        assertEquals(1, Gf256.mul(0x53, Gf256.inv(0x53)))
        assertEquals(167, ReedSolomon.cauchy(5, 0, 0))
        assertEquals(244, ReedSolomon.cauchy(5, 2, 4))
        val data = (0 until 5).map { i -> ByteArray(8) { t -> ((i * 31 + t * 7 + 3) and 0xFF).toByte() } }
        val expected = listOf("06ba7bba45b06e0b", "3436652de1f63b56", "0f1c829df4306317")
        for (j in 0 until 3) assertEquals(expected[j], hex(ReedSolomon.encodeParity(data, 8, 5 + j)))
    }

    @Test fun wireMatchesTheHost() {
        val parity = ByteArray(8) { "3436652de1f63b56".substring(it * 2, it * 2 + 2).toInt(16).toByte() }
        val h = RdptWire.ShardHeader(0x01020304, 7, 42, 5000, 123456, 0, 1, 5, 6, 1, 8)
        val wire = RdptWire.encodeShard(h, parity)
        assertEquals("5254010104030201070000002a0000008813000040e2010000010506010008003436652de1f63b56", hex(wire))
        assertEquals(h, RdptWire.decodeShard(wire, wire.size))
        assertNull(RdptWire.decodeShard(wire, wire.size - 1))
        val fb = RdptWire.Feedback(0x01020304, 9, 100, 3, 2, true, listOf(RdptWire.Nack(42, 0, 3), RdptWire.Nack(43, RdptWire.WHOLE_FRAME, 0)))
        val fw = RdptWire.encodeFeedback(fb)
        assertEquals("525401020403020109000000640000000300000002000000010200002a000000000300002b000000ff000000", hex(fw))
        assertEquals(fb, RdptWire.decodeFeedback(fw, fw.size))
        val cases = listOf(1L to (1 to listOf(1)), 200L to (200 to listOf(1)), 1100L to (1100 to listOf(1)), 1101L to (551 to listOf(2)),
            5000L to (1000 to listOf(5)), 70400L to (1100 to listOf(64)), 70401L to (1084 to listOf(33, 32)), 150000L to (1095 to listOf(46, 46, 45)))
        for ((size, expect) in cases) {
            val l = RdptWire.layout(size)!!
            assertEquals(expect.first, l.shardLen); assertEquals(expect.second, l.ks.toList())
        }
        assertNull(RdptWire.layout(0))
    }

    @Test fun anyKShardsRecoverTheBlock() {
        val rng = java.util.Random(1)
        repeat(200) {
            val k = 1 + rng.nextInt(64); val m = rng.nextInt(41); val len = 1 + rng.nextInt(64)
            val data = List(k) { ByteArray(len).also { rng.nextBytes(it) } }
            val all = data + List(m) { j -> ReedSolomon.encodeParity(data, len, k + j) }
            val keep = (0 until k + m).shuffled(rng).take(k)
            val shards = arrayOfNulls<ByteArray>(ReedSolomon.MAX_SHARDS)
            for (i in keep) shards[i] = all[i]
            val out = ReedSolomon.recover(k, len, shards)!!
            for (i in 0 until k) assertArrayEquals(data[i], out[i])
            if (k > 1) { shards[keep[0]] = null; assertNull(ReedSolomon.recover(k, len, shards)) }
        }
    }

    @Test fun reorderingIsNotLoss() {
        val w = LossWindow()
        for (s in 100L until 400L) if (s != 150L && s != 151L && s != 300L) w.add(if (s == 200L) 201 else if (s == 201L) 200 else s)
        val c = w.take()
        assertEquals(3L, c.lost); assertEquals(2L, c.runs); assertEquals(400 - 100 - LossWindow.REORDER, c.received + c.lost)
    }
}
