package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test

class RdptDecodeGateTest {
    private fun frame(id: Long, key: Boolean, recovery: Boolean = false) = RdptReceiver.Frame(id, key, byteArrayOf(), 0, recovery)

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
