package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class AvForegroundServiceTest {
    @Test fun missingPermissionsNeverStartsService() {
        val c = AvForegroundController()
        assertEquals(AvSyncAction.None, c.onSync(effMic = false, effCam = false, inForeground = true))
    }

    @Test fun backgroundStartIsBlockedWhenNotRunning() {
        val c = AvForegroundController()
        assertEquals(AvSyncAction.None, c.onSync(effMic = true, effCam = false, inForeground = false))
    }

    @Test fun rapidToggleOffWhileStartPendingCallsStartForegroundThenStops() {
        val c = AvForegroundController()
        assertEquals(AvSyncAction.StartService, c.onSync(effMic = false, effCam = true, inForeground = true))
        // Toggling off before onStartCommand arrives must NOT call stopService; wait for onStartCommand.
        assertEquals(AvSyncAction.None, c.onSync(effMic = false, effCam = false, inForeground = true))
        val decision = c.onStartCommand(AvForegroundController.TYPE_MIC or AvForegroundController.TYPE_CAM)
        assertTrue(decision.stopImmediately)
        assertEquals(AvForegroundController.TYPE_CAM, decision.fgType)
    }

    @Test fun backgroundCameraLossShrinksTypeInPlaceWithoutRestartingService() {
        val c = AvForegroundController()
        assertEquals(AvSyncAction.StartService, c.onSync(effMic = true, effCam = true, inForeground = true))
        val start = c.onStartCommand(AvForegroundController.TYPE_MIC or AvForegroundController.TYPE_CAM)
        assertFalse(start.stopImmediately)
        assertEquals(AvForegroundController.TYPE_MIC or AvForegroundController.TYPE_CAM, start.fgType)

        // System camera disconnects in background while mic remains active.
        val update = c.onSync(effMic = true, effCam = false, inForeground = false)
        assertEquals(
            AvSyncAction.UpdateInPlace(fgType = AvForegroundController.TYPE_MIC, mic = true, cam = false),
            update
        )
    }

    @Test fun backgroundCameraLossStopsInPlaceWhenMicIsOff() {
        val c = AvForegroundController()
        assertEquals(AvSyncAction.StartService, c.onSync(effMic = false, effCam = true, inForeground = true))
        c.onStartCommand(AvForegroundController.TYPE_CAM)

        assertEquals(AvSyncAction.StopInPlace, c.onSync(effMic = false, effCam = false, inForeground = false))
    }

    @Test fun backgroundCannotAddNewForegroundTypeToRunningService() {
        val c = AvForegroundController()
        assertEquals(AvSyncAction.StartService, c.onSync(effMic = true, effCam = false, inForeground = true))
        c.onStartCommand(AvForegroundController.TYPE_MIC or AvForegroundController.TYPE_CAM)

        val update = c.onSync(effMic = true, effCam = true, inForeground = false)
        assertEquals(
            AvSyncAction.UpdateInPlace(fgType = AvForegroundController.TYPE_MIC, mic = true, cam = false),
            update
        )
    }
}
