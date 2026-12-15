package dev.rdpplus.client.rdpt

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class RdptCandidateGatherTest {
    private val local = listOf(RdptControl.Candidate("192.168.1.8", 5000))
    private val publicV4 = listOf(RdptControl.Candidate("203.0.113.8", 6000))

    @Test fun automaticModeDiscoversDirectPathsWhileRelayIsPreparedSeparately() {
        var localProbes = 0
        var stunProbes = 0
        val (locals, stun) = RdptVideo.gatherDirectCandidates(
            RdptVideo.PathMode.AUTO,
            { localProbes++; local },
            { stunProbes++; publicV4 }
        )

        assertEquals(local, locals)
        assertEquals(publicV4, stun)
        assertEquals(1, localProbes)
        assertEquals(1, stunProbes)
    }

    @Test fun relayOnlyModeDoesNotProbeLocalOrStunAddresses() {
        var probed = false
        val (locals, stun) = RdptVideo.gatherDirectCandidates(
            RdptVideo.PathMode.RELAY_ONLY,
            { probed = true; local },
            { probed = true; publicV4 }
        )

        assertTrue(locals.isEmpty())
        assertTrue(stun.isEmpty())
        assertFalse(probed)
    }

    @Test fun anUnavailableStunServerLeavesLocalCandidatesAvailable() {
        val (locals, stun) = RdptVideo.gatherDirectCandidates(
            RdptVideo.PathMode.AUTO, { local }, { emptyList() }
        )

        assertEquals(local, locals)
        assertTrue(stun.isEmpty())
    }
}
