package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test

class RdptDecodeGateTest {
    private fun frame(
        id: Long,
        key: Boolean,
        recovery: Boolean = false,
        captureMs: Long = 0L,
        droppable: Boolean = false
    ) = RdptReceiver.Frame(id, key, byteArrayOf(), captureMs, recovery, droppable)

    @Test fun pendingFramesTracksQueuedFramesAndDefaultCapacityIsTwentyFour() {
        val gate = RdptDecodeGate()
        repeat(RdptDecodeGate.DEFAULT_MAX_FRAMES) { assertTrue(gate.offer(frame(it.toLong(), key = it == 0))) }
        assertEquals(24, gate.pendingFrames)
        assertTrue(gate.offer(frame(24, true)))
        assertEquals(1, gate.pendingFrames) // incoming IDR supersedes stale frames
        assertEquals(24L, gate.poll()!!.id)
        assertEquals(0, gate.pendingFrames)
    }

    @Test fun newIdrSupersedesOlderQueuedFramesEvenBelowCapacity() {
        val gate = RdptDecodeGate(capacity = 24)
        assertTrue(gate.offer(frame(0, key = true, captureMs = 100)))
        assertTrue(gate.offer(frame(1, key = false, captureMs = 116)))
        assertTrue(gate.offer(frame(2, key = false, captureMs = 132)))
        assertEquals(3, gate.pendingFrames)

        assertTrue(gate.offer(frame(3, key = true, captureMs = 148)))
        assertEquals(1, gate.pendingFrames)
        assertEquals(3L, gate.poll()!!.id)
    }

    @Test fun softBacklogDropsConfirmedDroppableT1FramesBeforeResetting() {
        var now = 1000L
        val gate = RdptDecodeGate(capacity = 24, softLagMs = 70L, hardLagMs = 180L, clockMs = { now })
        assertTrue(gate.offer(frame(0, key = true, captureMs = 100)))
        assertTrue(gate.offer(frame(1, key = false, captureMs = 116, droppable = true)))
        assertTrue(gate.offer(frame(2, key = false, captureMs = 133, droppable = false)))
        assertTrue(gate.offer(frame(3, key = false, captureMs = 150, droppable = true)))
        assertTrue(gate.offer(frame(4, key = false, captureMs = 166, droppable = false)))
        assertEquals(5, gate.pendingFrames)

        // Reaching 75 ms media span triggers soft T1 pruning without wiping references or requesting IDR.
        assertTrue(gate.offer(frame(5, key = false, captureMs = 175, droppable = false)))
        assertEquals(2L, gate.t1Dropped)
        assertEquals(listOf(0L, 2L, 4L, 5L), List(4) { gate.poll()!!.id })
        assertNull(gate.poll())
    }

    @Test fun softBacklogSkipsIncomingDroppableFrameWhenLagPersists() {
        var now = 1000L
        val gate = RdptDecodeGate(capacity = 24, softLagMs = 70L, hardLagMs = 180L, clockMs = { now })
        assertTrue(gate.offer(frame(0, key = true, captureMs = 100)))
        assertTrue(gate.offer(frame(1, key = false, captureMs = 175, droppable = true)))
        assertEquals(1L, gate.t1Dropped)
        assertEquals(1, gate.pendingFrames)
        assertEquals(0L, gate.poll()!!.id)
    }

    @Test fun hardBacklogResetsQueueAndRequestsIdrOnce() {
        var now = 1000L
        val gate = RdptDecodeGate(capacity = 24, softLagMs = 70L, hardLagMs = 180L, clockMs = { now })
        assertTrue(gate.offer(frame(0, key = true, captureMs = 100)))
        assertTrue(gate.offer(frame(1, key = false, captureMs = 150, droppable = true)))
        assertTrue(gate.offer(frame(2, key = false, captureMs = 200, droppable = false)))
        // 185 ms local queue residence lag -> drops T1, still 185 ms >= 180 ms -> hard reset & request IDR once.
        now += 185L
        assertFalse(gate.offer(frame(3, key = false, captureMs = 285, droppable = false)))
        assertEquals(0, gate.pendingFrames)
        assertTrue(gate.offer(frame(4, key = false, captureMs = 300, droppable = false)))
        assertEquals(0, gate.pendingFrames)
        assertTrue(gate.offer(frame(5, key = true, captureMs = 320, droppable = false)))
        assertEquals(1, gate.pendingFrames)
        assertEquals(5L, gate.poll()!!.id)
    }

    @Test fun hardBacklogWithArrivingDroppableT1ResetsQueueAndRequestsIdrOnce() {
        var now = 1000L
        val gate = RdptDecodeGate(capacity = 24, softLagMs = 70L, hardLagMs = 180L, clockMs = { now })
        assertTrue(gate.offer(frame(0, key = true, captureMs = 100)))
        assertTrue(gate.offer(frame(1, key = false, captureMs = 200, droppable = false)))
        // 185 ms local queue residence lag on an arriving droppable T1 must trigger hard reset & IDR request, not silently drop.
        now += 185L
        assertFalse(gate.offer(frame(2, key = false, captureMs = 285, droppable = true)))
        assertEquals(0, gate.pendingFrames)
        assertEquals(0L, gate.t1Dropped)
        assertTrue(gate.offer(frame(3, key = false, captureMs = 300, droppable = false)))
        assertEquals(0, gate.pendingFrames)
    }

    @Test fun freshlyAssembledIdrFollowedByHighCaptureSpanDeltaDoesNotHardReset() {
        var now = 1000L
        val gate = RdptDecodeGate(capacity = 24, softLagMs = 70L, hardLagMs = 180L, clockMs = { now })
        // Large IDR serialized over >180 ms on the wire, followed immediately (5 ms wall time) by a delta 250 ms later in capture time.
        assertTrue(gate.offer(frame(0, key = true, captureMs = 100)))
        now += 5L
        assertTrue(gate.offer(frame(1, key = false, captureMs = 350, droppable = false)))
        assertEquals(2, gate.pendingFrames)
        assertEquals(listOf(0L, 1L), List(2) { gate.poll()!!.id })
        assertNull(gate.poll())

        // Also verify captureMs=0 IDR followed by captureMs=250 delta within 5 ms local wall time.
        assertTrue(gate.offer(frame(2, key = true, captureMs = 0)))
        now += 5L
        assertTrue(gate.offer(frame(3, key = false, captureMs = 250, droppable = false)))
        assertEquals(2, gate.pendingFrames)
        assertEquals(listOf(2L, 3L), List(2) { gate.poll()!!.id })
        assertNull(gate.poll())
    }

    @Test fun safetyFrameCapResetsWhenNoDroppableFramesCanFreeRoom() {
        val gate = RdptDecodeGate(capacity = 24, softLagMs = 70L, hardLagMs = 180L, clockMs = { 0L })
        repeat(24) { assertTrue(gate.offer(frame(it.toLong(), key = it == 0, captureMs = 0L))) }
        assertFalse(gate.offer(frame(24, key = false, captureMs = 0L)))
        assertEquals(0, gate.pendingFrames)
    }

    @Test fun safetyFrameCapPrunesDroppableFramesInsteadOfWiping() {
        val gate = RdptDecodeGate(capacity = 4, softLagMs = 70L, hardLagMs = 180L, clockMs = { 0L })
        assertTrue(gate.offer(frame(0, key = true, captureMs = 0L)))
        assertTrue(gate.offer(frame(1, key = false, captureMs = 0L, droppable = true)))
        assertTrue(gate.offer(frame(2, key = false, captureMs = 0L)))
        assertTrue(gate.offer(frame(3, key = false, captureMs = 0L)))
        assertTrue(gate.offer(frame(4, key = false, captureMs = 0L)))
        assertEquals(1L, gate.t1Dropped)
        assertEquals(listOf(0L, 2L, 3L, 4L), List(4) { gate.poll()!!.id })
    }

    @Test fun onlySkipsWhenANewerReadyOutputWillReplaceItSoon() {
        assertFalse(RdptDecodeGate.shouldRenderOutput(true, 50, 0))
        assertTrue(RdptDecodeGate.shouldRenderOutput(false, 1, 0))
        assertTrue(RdptDecodeGate.shouldRenderOutput(false, 50, 0))
        assertFalse(RdptDecodeGate.shouldRenderOutput(true, 19, 10, maxStallRenderMs = 10))
        assertTrue(RdptDecodeGate.shouldRenderOutput(true, 20, 10, maxStallRenderMs = 10))
    }

    @Test fun startsAtKeyAndAcceptsDependentFramesAfterKeySubmission() {
        val gate = RdptDecodeGate()
        assertFalse(gate.canSubmit(false, false))
        assertTrue(gate.canSubmit(true, true))
        gate.submitted(true)
        assertTrue(gate.canSubmit(false, false))
    }

    @Test fun droppedAccessUnitRequiresKeyBeforeDependentFramesResume() {
        val gate = RdptDecodeGate()
        assertTrue(gate.canSubmit(true, true))
        gate.submitted(true)
        assertTrue(gate.canSubmit(false, false))

        gate.discontinuity()
        assertFalse(gate.canSubmit(false, false))
        assertTrue(gate.canSubmit(true, true))
        gate.submitted(true)
        assertTrue(gate.canSubmit(false, false))
    }

    @Test fun receiverRecoveryFrameCanReopenDecoderAfterReceiverRequestedRfi() {
        val gate = RdptDecodeGate()
        assertTrue(gate.canSubmit(false, false, recovery = true))
        gate.submitted(false)
        assertTrue(gate.canSubmit(false, false))
        gate.discontinuity()
        assertTrue(gate.canSubmit(false, false, recovery = true))
    }

    @Test fun inconsistentFrameAndPayloadKeyMetadataDoesNotPoisonReferences() {
        val gate = RdptDecodeGate()
        assertFalse(gate.canSubmit(true, false))
        assertFalse(gate.canSubmit(false, false))
        assertTrue(gate.canSubmit(true, true))
        gate.submitted(true)
        assertTrue(gate.canSubmit(false, false))

        assertFalse(gate.canSubmit(false, true))
        assertFalse(gate.canSubmit(false, false))
    }

    @Test fun queueOverflowRequestsRepairOnceAndRetainsIncomingIdr() {
        val gate = RdptDecodeGate(capacity = 1)
        assertTrue(gate.offer(frame(0, true)))
        assertFalse(gate.offer(frame(1, false)))
        assertTrue(gate.offer(frame(2, false))) // wait without repeatedly requesting a key
        assertNull(gate.poll())
        assertTrue(gate.offer(frame(3, true)))
        assertEquals(3L, gate.poll()!!.id)
        assertTrue(gate.offer(frame(4, false)))
        assertFalse(gate.offer(frame(5, false))) // a full queue creates another discontinuity
    }

    @Test fun queueOverflowPreservesTheRecoveryKeyInsteadOfDiscardingIt() {
        val gate = RdptDecodeGate(capacity = 1)
        assertTrue(gate.offer(frame(0, false)))
        assertTrue(gate.offer(frame(1, true)))
        assertEquals(1L, gate.poll()!!.id)
        assertTrue(gate.offer(frame(2, false)))
        assertEquals(2L, gate.poll()!!.id)
    }
}
