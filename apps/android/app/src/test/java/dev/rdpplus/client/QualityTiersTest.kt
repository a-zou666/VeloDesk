package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class QualityTiersTest {
    @Test fun smoothIsTheDefaultAndFirstTier() {
        assertEquals("smooth", QualityTiers.DEFAULT)
        assertEquals(QualityTiers.DEFAULT, QualityTiers.values.first())
        assertArrayEquals(arrayOf("smooth", "clear60", "fast", "saver"), QualityTiers.values)
    }

    @Test fun labelsAlignWithSelectableTiers() {
        assertEquals(QualityTiers.values.size, QualityTiers.dashboardLabels.size)
        assertEquals(QualityTiers.values.size, QualityTiers.sessionLabels.size)
        assertEquals("画质上限 · 跟手 · 1080p 60（推荐）", QualityTiers.dashboardLabels.first())
        assertEquals(QualityTiers.dashboardLabels.first(), QualityTiers.sessionLabels.first())
    }

    @Test fun selectableLabelStatesThatThePresetIsACeiling() {
        assertTrue(QualityTiers.dashboardLabels.all { it.startsWith("画质上限 · ") })
        assertEquals(QualityTiers.dashboardLabels.toList(), QualityTiers.sessionLabels.toList())
    }

    @Test fun allSelectableTiersAreAcceptedByConnect() {
        for (value in QualityTiers.values) {
            assertTrue("RemoteSession.connect must accept $value", value in QualityTiers.supportedValues)
        }
    }

    @Test fun retiredTiersMapOntoCurrentOnes() {
        assertEquals("fast", QualityTiers.current("ultra"))
        assertEquals("clear60", QualityTiers.current("clear120"))
        assertEquals("smooth", QualityTiers.current(null))
        assertEquals("smooth", QualityTiers.current("bogus"))
        assertEquals("saver", QualityTiers.current("saver"))
        // Positions stored by 0.3.29 and earlier: smooth, fast, ultra, clear120, saver.
        assertEquals("smooth", QualityTiers.fromOldPosition(0))
        assertEquals("fast", QualityTiers.fromOldPosition(1))
        assertEquals("fast", QualityTiers.fromOldPosition(2))
        assertEquals("clear60", QualityTiers.fromOldPosition(3))
        assertEquals("saver", QualityTiers.fromOldPosition(4))
        assertEquals("smooth", QualityTiers.fromOldPosition(9))
        assertEquals(QualityTiers.values.indexOf("fast"), QualityTiers.index("ultra"))
    }
}
