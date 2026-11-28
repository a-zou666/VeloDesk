package dev.rdpplus.client

import android.content.pm.ActivityInfo
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionDisplaySettingsTest {
    @Test fun everyDeviceStartsFullscreenByDefault() {
        assertTrue(SessionDisplaySettings.fullscreen(null))
        assertTrue(SessionDisplaySettings.fullscreen(true))
        assertFalse(SessionDisplaySettings.fullscreen(false))
    }
    @Test fun phoneDefaultsToLandscapeAndTabletKeepsSystemOrientation() {
        assertEquals(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE,SessionDisplaySettings.orientation(true,false))
        assertEquals(ActivityInfo.SCREEN_ORIENTATION_FULL_USER,SessionDisplaySettings.orientation(true,true))
        assertEquals(ActivityInfo.SCREEN_ORIENTATION_FULL_USER,SessionDisplaySettings.orientation(false,false))
    }
}
