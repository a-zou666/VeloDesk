package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test

class RdptV2Tests {
    private fun shard(seq: Long, bytes: ByteArray): ByteArray = RdptWire.encodeShard(
        RdptWire.ShardHeader(7, seq, seq, bytes.size.toLong(), 1000, 0, 1, 1, 0, 1, bytes.size), bytes)
    private fun parity(base: Long, seq: Long, shards: List<ByteArray>, seed: Long): ByteArray {
        val out = ByteArray(shards.first().size - 12)
        shards.forEachIndexed { i, p -> Gf256.mulAdd(out, p.copyOfRange(12, p.size), out.size, RdptSlidingFec.coefficient(seed, i)) }
        return RdptWire.encodeWindowParity(RdptWire.WindowParityHeader(7, seq, base, shards.size, out.size, seed, out))
    }

    @Test fun cryptoAuthenticatesTwoBitPriority() {
        val key = ByteArray(32) { it.toByte() }; val crypto = RdptCrypto(key)
        val wire = crypto.seal(RdptCrypto.TO_CLIENT, 8, byteArrayOf(1, 2), priority = 3)
        assertEquals(3, (wire[1].toInt() ushr 6) and 3)
        assertEquals(3, crypto.open(wire, wire.size)!!.priority)
        wire[1] = (wire[1].toInt() xor 0x40).toByte()
        assertNull(crypto.open(wire, wire.size))
    }

    @Test fun feedbackDeliveryAndWindowParityRoundTrip() {
        val fb = RdptWire.Feedback(7, 2, 5, 1, 1, false, emptyList(), hasDelivery = true, deliveredBytes = 1234, deliveryWindowMs = 40)
        val b = RdptWire.encodeFeedback(fb); assertEquals(fb, RdptWire.decodeFeedback(b, b.size))
        val p = RdptWire.WindowParityHeader(7, 10, 3, 4, 2, 9, byteArrayOf(4, 5))
        val wire = RdptWire.encodeWindowParity(p); val decoded = RdptWire.decodeWindowParity(wire, wire.size)!!
        assertEquals(p.session, decoded.session); assertEquals(p.seq, decoded.seq); assertEquals(p.baseSeq, decoded.baseSeq)
        assertEquals(p.windowLen, decoded.windowLen); assertEquals(p.payloadLen, decoded.payloadLen); assertEquals(p.seed, decoded.seed)
        assertArrayEquals(p.parity, decoded.parity)
    }

    @Test fun slidingFecRecoversSingleAndMultipleErasureWithoutWaitingForRtx() {
        val originals = (0L..3L).map { shard(it, ByteArray(20) { j -> (it * 17 + j).toByte() }) }
        val one = SlidingFecDecoder(7)
        one.onShard(originals[0]); one.onShard(originals[2]); one.onShard(originals[3])
        val rec1 = one.onParity(parity(0, 20, originals, 55))
        assertEquals(listOf(originals[1].toList()), rec1.map { it.toList() })

        val two = SlidingFecDecoder(7)
        two.onShard(originals[0]); two.onShard(originals[3])
        val p1 = parity(0, 21, originals, 55)
        val p2 = parity(0, 22, originals, 56)
        two.onParity(p1)
        val rec2 = two.onParity(p2)
        assertEquals(2, rec2.size)
        assertEquals(originals[1].toList(), rec2.first { RdptWire.decodeShard(it, it.size)!!.seq == 1L }.toList())
        assertEquals(originals[2].toList(), rec2.first { RdptWire.decodeShard(it, it.size)!!.seq == 2L }.toList())
    }

    @Test fun t1SkipsBlockedDroppableFrameWithoutStall() {
        val r = RdptReceiver(7)
        val key = RdptWire.encodeShard(RdptWire.ShardHeader(7, 0, 0, 20, 1, 0, 1, 1, 0, 1, 20), ByteArray(20))
        val blocked = RdptWire.encodeShard(RdptWire.ShardHeader(7, 1, 1, 2000, 2, 0, 1, 2, 0, 4, 1000), ByteArray(1000))
        val later = RdptWire.encodeShard(RdptWire.ShardHeader(7, 2, 2, 20, 3, 0, 1, 1, 0, 0, 20), ByteArray(20))
        assertEquals(listOf(0L), r.onPacket(0, key).map { it.id })
        r.onPacket(1_000, blocked)
        assertEquals(listOf(2L), r.onPacket(30_000, later).map { it.id })
        assertEquals(1, r.t1Dropped)
        assertFalse(r.keyNeeded)
        assertFalse(r.recoveryNeeded)
    }
}
