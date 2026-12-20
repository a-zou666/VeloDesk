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

    @Test fun onlyProgressCanExtendTheFirstKeyDeadline() {
        val r = RdptReceiver(7)
        val data = bytes(5000, 99)
        val parts = frame(0, data, true, 0)
        val frames = parts.flatMapIndexed { i, part -> r.onPacket(i * 100_000L, part.second) }
        assertArrayEquals(data, frames.single().data)
        val stalled = RdptReceiver(7)
        stalled.onPacket(0, parts.first().second)
        stalled.onPacket(200_000, parts.first().second)
        stalled.poll(300_000)
        assertEquals(1L, stalled.droppedFrames)
    }

    @Test fun reportsUniqueReceivedShardBytesBeforeFrameAssembly() {
        val r = RdptReceiver(7).apply { deliveryEnabled = true }
        val parts = frame(0, bytes(5000, 98), true, 0)
        val shardLen = RdptWire.decodeShard(parts.first().second, parts.first().second.size)!!.len
        r.onPacket(1_000, parts.first().second)
        r.onPacket(2_000, parts.first().second) // duplicate does not count twice
        val fb = r.feedback(11_000)
        assertEquals(shardLen.toLong(), fb.deliveredBytes)
        assertEquals(10, fb.deliveryWindowMs)
    }

    @Test fun laterPFramesDoNotCancelProgressOnAStillArrivingFirstKey() {
        val r = RdptReceiver(7)
        val key = bytes(5000, 100)
        val dependent = bytes(3000, 101)
        val keyParts = frame(0, key, true, 0)
        val pParts = frame(1, dependent, false, 0)
        val arrivals = ArrayList<Pair<Long, ByteArray>>()
        keyParts.forEachIndexed { i, part -> arrivals += i * 90_000L to part.second }
        pParts.forEach { (_, packet) -> arrivals += 160_000L to packet }
        val got = arrivals.sortedBy { it.first }.flatMap { (at, packet) -> r.onPacket(at, packet) }

        assertEquals(listOf(0L, 1L), got.map { it.id })
        assertArrayEquals(key, got[0].data)
        assertArrayEquals(dependent, got[1].data)
        assertEquals(0L, r.droppedFrames)
    }

    @Test fun lateStartupKeyCanRecoverAfterAnEarlierDeltaWasDropped() {
        val r = RdptReceiver(7)
        val p = frame(1, bytes(1200, 110), false, 0)
        for ((_, packet) in p) assertTrue(r.onPacket(1000, packet).isEmpty())
        assertEquals(1L, r.droppedFrames)
        val key = frame(0, bytes(1200, 111), true, 0)
        val got = key.flatMap { (_, packet) -> r.onPacket(2000, packet) }
        assertEquals(listOf(0L), got.map { it.id })
        assertTrue(got.single().key)
        assertFalse(r.keyNeeded)
    }

    @Test fun completeNewKeyBypassesAStalledIncompleteStartupKey() {
        val r = RdptReceiver(7)
        val old = frame(0, bytes(5000, 112), true, 0)
        r.onPacket(1000, old.first().second)
        val replacement = frame(2, bytes(1200, 113), true, 0)
        val got = replacement.flatMap { (_, packet) -> r.onPacket(20_000, packet) }
        assertEquals(listOf(2L), got.map { it.id })
        assertTrue(got.single().key)
        assertEquals(2L, r.droppedFrames)
        assertFalse(r.keyNeeded)
    }

    @Test fun onlyACompleteReplacementCanPreemptAProgressingKey() {
        val r = RdptReceiver(7)
        val initial = frame(0, bytes(3300, 114), true, 0)
        val replacement = frame(1, bytes(3300, 115), true, 0)
        r.onPacket(1000, initial[0].second)
        r.onPacket(180_000, initial[1].second)
        r.onPacket(210_000, replacement[0].second)
        assertTrue(r.poll(270_000).isEmpty())
        assertEquals(0L, r.droppedFrames)
        assertEquals(0L, r.onPacket(300_000, initial[2].second).single().id)
    }

    @Test fun replacementRecoveryBypassesGapsOnlyWhileTheReferenceIsValid() {
        val r = RdptReceiver(7).apply { rfiEnabled = true }
        r.onPacket(1000, frame(0, bytes(500, 116), true, 0).single().second)
        r.onPacket(10_000, frame(2, bytes(500, 117), false, 0).single().second)
        r.poll(200_000)
        assertTrue(r.recoveryNeeded)
        r.onPacket(205_000, frame(3, bytes(3300, 118), false, 0, true).first().second)
        val repaired = r.onPacket(210_000, frame(5, bytes(500, 119), false, 0, true).single().second)
        assertEquals(5L, repaired.single().id)
        assertEquals(4L, r.droppedFrames)
        assertFalse(r.recoveryNeeded)
        r.requireKey()
        val invalid = r.onPacket(215_000, frame(7, bytes(500, 120), false, 0, true).single().second)
        assertTrue(invalid.isEmpty())
        assertTrue(r.poll(450_000).isEmpty())
        assertTrue(r.keyNeeded)
        assertFalse(r.recoveryNeeded)
    }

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

    @Test fun dropsCompletedFramesWhenQueueMakesThemStaleAndRecoversAfterPathReset() {
        val r = RdptReceiver(7)
        val first = frame(0, bytes(500, 61), true, 0).single().second
        assertEquals(listOf(0L), r.onPacket(1_000, first).map { it.id })

        r.setQueueDelay(RdptReceiver.STALE_QUEUE_MS + 1)
        val staleP = frame(1, bytes(500, 62), false, 0).single().second
        assertTrue(r.onPacket(20_000, staleP).isEmpty())
        assertEquals(1L, r.droppedFrames)
        assertTrue(r.keyNeeded)

        // A path handover clears the old route's queue estimate before new media is judged.
        r.resetPathDelay()
        val recoveredKey = frame(2, bytes(500, 63), true, 0).single().second
        assertEquals(listOf(2L), r.onPacket(30_000, recoveredKey).map { it.id })
        assertFalse(r.keyNeeded)
    }

    @Test fun shortJitterSpikeDoesNotDropCompleteSmallPFramesOrRequestRepair() {
        val r = RdptReceiver(7)
        r.deliveryEnabled = true
        r.jitterMs = 40
        r.onPacket(1_000, frame(0, bytes(500, 60), true, 0).single().second)
        r.setQueueDelay(220)
        val got = r.onPacket(20_000, frame(1, bytes(500, 61), false, 0).single().second)
        assertEquals(listOf(1L), got.map { it.id })
        assertEquals(0L, r.droppedFrames)
        assertFalse(r.keyNeeded)
        assertFalse(r.recoveryNeeded)
    }

    @Test fun sustainedSevereQueueWithBacklogDropsStaleFramesAndRequestsRepair() {
        val r = RdptReceiver(7)
        r.deliveryEnabled = true
        r.rfiEnabled = true
        r.onPacket(1_000, frame(0, bytes(500, 60), true, 0).single().second)
        r.setQueueDelay(401)
        // Start sustained-queue timer with an incomplete head frame, then complete it after 350 ms.
        val parts = frame(1, bytes(3300, 61), false, 0)
        r.onPacket(10_000, parts.first().second)
        for (id in 2L..5L) r.onPacket(20_000 + id, frame(id, bytes(500, id), false, 0).single().second)
        parts.drop(1).forEach { (_, pkt) -> r.onPacket(370_000, pkt) }
        r.poll(380_000)
        assertTrue(r.droppedFrames > 0)
        assertTrue(r.keyNeeded || r.recoveryNeeded)
    }

    @Test fun doesNotDiscardAnIncompleteFrameUntilItsAssemblyFinishes() {
        val r = RdptReceiver(7)
        assertEquals(listOf(0L), r.onPacket(1_000, frame(0, bytes(500, 64), true, 0).single().second).map { it.id })
        val parts = frame(1, bytes(3300, 65), false, 0)
        r.setQueueDelay(RdptReceiver.STALE_QUEUE_MS + 1)
        assertTrue(r.onPacket(2_000, parts[0].second).isEmpty())
        assertEquals(0L, r.droppedFrames)

        r.resetPathDelay()
        val got = parts.drop(1).flatMap { (_, packet) -> r.onPacket(3_000, packet) }
        assertEquals(listOf(1L), got.map { it.id })
        assertEquals(0L, r.droppedFrames)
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
        val fb = r.feedback(20_000)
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

        // Once an RFI request times out, escalate to IDR.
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

    @Test fun lossWindowToleratesReorderingAndIgnoresDuplicates() {
        val loss = LossWindow()
        loss.add(100)
        for (seq in 102L..108L) { loss.add(seq); loss.add(seq) }
        loss.add(101) // arrives after seven newer shards, but before the reorder window closes
        for (seq in 109L..140L) loss.add(seq)
        val c = loss.take()
        assertEquals(0L, c.lost)
        assertEquals(0L, c.runs)
        assertEquals(41L - LossWindow.REORDER, c.received)
    }

    @Test fun waitsThroughShortJitterBeforeNackingAnIncompleteBlock() {
        val r = RdptReceiver(7)
        val f0 = frame(0, bytes(5000, 51), true, 0)
        for ((index, p) in f0) if (index != 2) r.onPacket(0, p)
        assertTrue(r.feedback(10_000).nacks.isEmpty())
        assertEquals(listOf(RdptWire.Nack(0, 0, 4)), r.feedback(20_000).nacks)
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
