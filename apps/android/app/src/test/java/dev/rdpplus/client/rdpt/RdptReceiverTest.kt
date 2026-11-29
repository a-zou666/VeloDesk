package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test

class RdptReceiverTest {
    private var seq = 0L
    /** Builds one frame's datagrams the way the host sender does, with `parity` extra shards per block. */
    private fun frame(frame: Long, data: ByteArray, key: Boolean, parity: Int, recovery: Boolean = false): List<Pair<Int, ByteArray>> {
        val lay = RdptWire.layout(data.size.toLong())!!
        val padded = data.copyOf(lay.shards * lay.shardLen)
        val out = ArrayList<Pair<Int, ByteArray>>()
        val flags = (if (key) 1 else 0) or (if (recovery) 2 else 0)
        for (b in lay.ks.indices) {
            val k = lay.ks[b]; val first = lay.firstShard(b)
            val shards = List(k) { padded.copyOfRange((first + it) * lay.shardLen, (first + it + 1) * lay.shardLen) }
            for (i in 0 until k + parity) {
                val body = if (i < k) shards[i] else ReedSolomon.encodeParity(shards, lay.shardLen, i)
                val h = RdptWire.ShardHeader(7, seq++, frame, data.size.toLong(), 1000 + frame, b, lay.ks.size, k, i, flags, lay.shardLen)
                out.add(i to RdptWire.encodeShard(h, body))
            }
        }
        return out
    }
    private fun bytes(n: Int, seed: Long) = ByteArray(n).also { java.util.Random(seed).nextBytes(it) }

    @Test fun deliversExactBytesAndRecoversLostShards() {
        val r = RdptReceiver(7)
        val data = bytes(150_000, 1)  // three blocks
        val got = ArrayList<RdptReceiver.Frame>()
        // Lose two data shards of every block; two parity shards per block cover them.
        for ((index, p) in frame(0, data, true, 2)) if (index != 3 && index != 10) got += r.onPacket(1000, p)
        assertEquals(1, got.size)
        assertArrayEquals(data, got[0].data)
        assertEquals(6L, r.recoveredShards)
        assertFalse(r.keyNeeded)
    }

    @Test fun keepsOrderAndIgnoresOtherSessions() {
        val r = RdptReceiver(7)
        val f0 = frame(0, bytes(5000, 2), true, 0); val f1 = frame(1, bytes(3000, 3), false, 0)
        val got = ArrayList<RdptReceiver.Frame>()
        got += r.onPacket(1000, f0[0].second)
        for ((_, p) in f1) got += r.onPacket(1000, p)
        assertTrue("frame 1 waits for frame 0", got.isEmpty())
        for ((_, p) in f0.drop(1)) got += r.onPacket(1100, p)
        assertEquals(listOf(0L, 1L), got.map { it.id })
        val stranger = RdptReceiver(8)
        assertTrue(stranger.onPacket(0, f0[0].second).isEmpty())
    }

    @Test fun nacksThenGivesUpAndWaitsForAKeyFrame() {
        val r = RdptReceiver(7)
        val f0 = frame(0, bytes(5000, 4), true, 0)
        for ((index, p) in f0) if (index != 2) r.onPacket(0, p)
        assertTrue("not settled yet", r.feedback(1000).nacks.isEmpty())
        val fb = r.feedback(6000)
        assertEquals(listOf(RdptWire.Nack(0, 0, 4)), fb.nacks)
        assertTrue(fb.keyRequest)  // no key frame delivered yet
        assertTrue(r.poll(260_000).isEmpty())
        assertTrue(r.keyNeeded)
        val p1 = frame(1, bytes(3000, 5), false, 0)
        val got = ArrayList<RdptReceiver.Frame>()
        for ((_, p) in p1) got += r.onPacket(270_000, p)
        assertTrue("a P frame cannot be decoded without its reference", got.isEmpty())
        val k2 = bytes(9000, 6)
        for ((_, p) in frame(2, k2, true, 0)) got += r.onPacket(280_000, p)
        assertEquals(listOf(2L), got.map { it.id }); assertArrayEquals(k2, got[0].data)
        assertFalse(r.keyNeeded)
        assertEquals(2L, r.droppedFrames)
    }

    @Test fun reportsAWholeMissingFrame() {
        val r = RdptReceiver(7)
        for ((_, p) in frame(0, bytes(2000, 7), true, 0)) r.onPacket(0, p)
        frame(1, bytes(2000, 8), false, 0)  // lost entirely
        for ((_, p) in frame(2, bytes(2000, 9), false, 0)) r.onPacket(20_000, p)
        val fb = r.feedback(30_000)
        assertTrue(fb.nacks.contains(RdptWire.Nack(1, RdptWire.WHOLE_FRAME, 0)))
        val wire = RdptWire.encodeFeedback(fb)
        assertEquals(fb, RdptWire.decodeFeedback(wire, wire.size))
    }

    @Test fun rfiRecoveryResumesWithoutIdrAndEscalatesOnTimeout() {
        val r = RdptReceiver(7).apply { rfiEnabled = true }
        val k0 = bytes(2200, 10)
        for ((_, p) in frame(0, k0, true, 0)) r.onPacket(1000, p)
        // Lose frame 1; deliver shards of frame 2 (P) -> frame 1 times out -> RFI relative to frame 0.
        for ((_, p) in frame(2, bytes(1800, 11), false, 0)) r.onPacket(20_000, p)
        assertTrue(r.poll(300_000).isEmpty())
        val fb = r.feedback(300_000)
        assertTrue(fb.refInvalid)
        assertTrue(fb.hasAck)
        assertEquals(0L, fb.ackFrame)
        assertFalse(fb.keyRequest)
        val wire = RdptWire.encodeFeedback(fb)
        assertEquals(fb, RdptWire.decodeFeedback(wire, wire.size))

        // Normal P-frame dropped; recovery P-frame resumes stream cleanly.
        for ((_, p) in frame(3, bytes(1600, 12), false, 0)) assertTrue(r.onPacket(320_000, p).isEmpty())
        val recData = bytes(2400, 13)
        val got = ArrayList<RdptReceiver.Frame>()
        for ((_, p) in frame(4, recData, false, 0, recovery = true)) got += r.onPacket(330_000, p)
        assertEquals(listOf(4L), got.map { it.id })
        assertArrayEquals(recData, got[0].data)
        assertFalse(r.recoveryNeeded)
        assertFalse(r.keyNeeded)

        // If another drop gets no recovery within 1.2s, escalate to IDR.
        for ((_, p) in frame(6, bytes(1600, 14), false, 0)) r.onPacket(400_000, p)
        assertTrue(r.poll(700_000).isEmpty())
        assertTrue(r.recoveryNeeded)
        assertFalse(r.keyNeeded)
        assertTrue(r.poll(2_000_000).isEmpty())
        assertTrue(r.keyNeeded)
    }

    @Test fun secondaryPathShardsDoNotDilutePrimaryLossWindow() {
        val r = RdptReceiver(7)
        for (i in 0L until 30L) {
            for ((_, p) in frame(i, bytes(500, 20 + i), i == 0L, 0)) {
                r.onPacket(1000 + i * 1000, p, p.size, countLoss = false)
            }
        }
        val fb = r.feedback(40_000)
        assertEquals(0L, fb.received)
        assertEquals(0L, fb.lost)
    }

    @Test fun legacyReceiverOmitsAckTrailerWhenRfiNotNegotiated() {
        val r = RdptReceiver(7)  // rfiEnabled defaults to false for old-host wire compatibility
        for ((_, p) in frame(0, bytes(1200, 31), true, 0)) r.onPacket(1000, p)
        val fb = r.feedback(10_000)
        assertFalse(fb.hasAck)
        assertFalse(fb.refInvalid)
        assertEquals(RdptWire.FEEDBACK_HEADER_SIZE, RdptWire.encodeFeedback(fb).size)
    }

    @Test fun suppressesUselessPFrameNacksAndFastDropsDuringRecovery() {
        val r = RdptReceiver(7).apply { rfiEnabled = true }
        for ((_, p) in frame(0, bytes(2200, 41), true, 0)) r.onPacket(1000, p)
        // Frame 1 lost; frame 2 arrives -> frame 1 times out -> recoveryNeeded = true.
        for ((_, p) in frame(2, bytes(1800, 42), false, 0)) r.onPacket(20_000, p)
        assertTrue(r.poll(300_000).isEmpty())
        assertTrue(r.recoveryNeeded)
        // Incomplete normal P-frame 3 arrives: must not emit NACKs and must drop immediately when recovery frame 4 arrives.
        val p3 = frame(3, bytes(5000, 43), false, 0)
        for ((index, p) in p3) if (index != 0) r.onPacket(310_000, p)
        val fb = r.feedback(320_000)
        assertTrue(fb.refInvalid)
        assertTrue("must not NACK useless P-frames during recovery", fb.nacks.isEmpty())
        val got = ArrayList<RdptReceiver.Frame>()
        for ((_, p) in frame(4, bytes(2200, 44), false, 0, recovery = true)) got += r.onPacket(330_000, p)
        assertEquals(listOf(4L), got.map { it.id })
        assertFalse(r.recoveryNeeded)
    }
}
