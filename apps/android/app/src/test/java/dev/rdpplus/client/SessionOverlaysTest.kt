package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class SessionOverlaysTest {
    @Test fun statusStaysUntilTheUserClosesIt() {
        val state=SessionOverlays();state.show(SessionOverlays.Kind.STATUS,100)
        for(now in listOf(100L,3200L,60000L,3600000L))assertEquals(1f,state.alpha(SessionOverlays.Kind.STATUS,now),0f)
        state.close(SessionOverlays.Kind.STATUS)
        assertEquals(0f,state.alpha(SessionOverlays.Kind.STATUS,60000L),0f)
        state.show(SessionOverlays.Kind.STATUS,60001);assertEquals(1f,state.alpha(SessionOverlays.Kind.STATUS,60001),0f)
    }
    @Test fun gestureClosesOnceAndPersistedDismissalPreventsIt() {
        val state=SessionOverlays();state.show(SessionOverlays.Kind.GESTURE,0)
        assertEquals(1f,state.alpha(SessionOverlays.Kind.GESTURE,99999),0f)
        state.close(SessionOverlays.Kind.GESTURE);assertTrue(state.gestureDismissed)
        val next=SessionOverlays(state.gestureDismissed);next.show(SessionOverlays.Kind.GESTURE,0)
        assertEquals(0f,next.alpha(SessionOverlays.Kind.GESTURE,0),0f)
    }
    @Test fun everyUserOpenedPanelHasCloseAndToolsExpire() {
        val state=SessionOverlays()
        for(kind in listOf(SessionOverlays.Kind.TOOLS,SessionOverlays.Kind.KEYBOARD,SessionOverlays.Kind.MOUSE,SessionOverlays.Kind.DIAGNOSTICS,SessionOverlays.Kind.INTERRUPTED)) {
            assertTrue(state.hasCloseOrAction(kind));state.show(kind,0)
            state.close(kind);assertEquals(0f,state.alpha(kind,0),0f)
        }
        state.show(SessionOverlays.Kind.TOOLS,0);assertEquals(0f,state.alpha(SessionOverlays.Kind.TOOLS,6200),0f)
    }
    @Test fun noPersistentInformationObstruction() {
        val state=SessionOverlays()
        state.show(SessionOverlays.Kind.STATUS,0);state.show(SessionOverlays.Kind.WARNING,0)
        for(now in listOf(3201L,5000L,30000L,600000L))assertEquals(0,state.persistentInformationCount(now))
        state.show(SessionOverlays.Kind.INTERRUPTED,0,true)
        assertTrue(state.hasCloseOrAction(SessionOverlays.Kind.INTERRUPTED))
    }
}
