package dev.rdpplus.audioout

import org.junit.Assert.*
import org.junit.Test

class AudioUiStateTest {
    private val closed=AudioUiState(false,false,false,false,true,true)
    @Test fun consentAndStartupCannotBeStartedTwice() {
        assertTrue(closed.toggleEnabled);assertTrue(closed.modeEnabled)
        for(state in listOf(closed.copy(waiting=true),closed.copy(starting=true),closed.copy(stopping=true))) {
            assertFalse(state.toggleEnabled);assertFalse(state.modeEnabled);assertFalse(state.outputEnabled)
        }
    }
    @Test fun activeAllowsRouteChangesAndStopEvenIfOutputDisappears() {
        val active=closed.copy(active=true)
        assertTrue(active.toggleEnabled);assertTrue(active.outputEnabled);assertFalse(active.modeEnabled)
        assertTrue(active.copy(hasOutput=false).toggleEnabled)
        assertFalse(closed.copy(hasOutput=false).toggleEnabled)
        assertFalse(closed.copy(serviceReady=false).toggleEnabled)
    }
}
