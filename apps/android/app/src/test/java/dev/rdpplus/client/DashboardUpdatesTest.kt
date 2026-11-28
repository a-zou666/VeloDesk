package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test

class DashboardUpdatesTest {
    @Test fun equalPayloadRequiresNoMutation() {
        val rows=listOf(DashboardUpdates.Row("a","online"),DashboardUpdates.Row("b","offline"))
        assertTrue(DashboardUpdates.diff(rows,rows.map { it.copy() }).unchanged)
    }
    @Test fun onlyChangedDeviceIsUpdated() {
        val before=listOf(DashboardUpdates.Row("a","online"),DashboardUpdates.Row("b","offline"))
        val delta=DashboardUpdates.diff(before,listOf(before[0],before[1].copy(value="online")))
        assertEquals(setOf("b"),delta.changed);assertFalse(delta.orderChanged);assertTrue(delta.removed.isEmpty())
    }
    @Test fun foregroundScheduleAndBackgroundBusy() {
        assertFalse(DashboardUpdates.affectsBusy(false));assertTrue(DashboardUpdates.affectsBusy(true))
        assertEquals(30000L,DashboardUpdates.interval(false));assertEquals(5000L,DashboardUpdates.interval(true))
        assertFalse(DashboardUpdates.due(false,false,999999,0,true))
        assertFalse(DashboardUpdates.due(true,true,999999,0,false))
        assertTrue(DashboardUpdates.due(true,false,30000,0,false))
    }
    @Test fun noDiffPreservesInteractionState() {
        val before=listOf(DashboardUpdates.Row("a","online"));val interaction=listOf("scroll=400","input=123","focus=code","options=open","dialog=open")
        val mutations=DashboardUpdates.diff(before,before.toList())
        val after=if(mutations.unchanged)interaction else emptyList()
        assertEquals(interaction,after)
    }
    @Test fun zeroOneManyExpiredAndConfirmation() {
        val one=TrustedDevices.Grant("a","电脑","windows",9000000,0)
        assertFalse(TrustedDevices.showSection(emptyList(),0));assertTrue(TrustedDevices.showSection(listOf(one),0))
        assertFalse(TrustedDevices.showRevokeAll(listOf(one),0));assertTrue(TrustedDevices.showRevokeAll(listOf(one,one.copy(id="b")),0))
        assertFalse(TrustedDevices.showSection(listOf(one),one.expires));assertFalse(TrustedDevices.revokeAllowed(false));assertTrue(TrustedDevices.revokeAllowed(true))
        assertEquals(one.expires-90*86400,one.authorizedAt)
    }
}
