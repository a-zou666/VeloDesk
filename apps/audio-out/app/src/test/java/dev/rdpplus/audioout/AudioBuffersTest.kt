package dev.rdpplus.audioout

import org.junit.Assert.*
import org.junit.Test

class AudioBuffersTest {
    @Test fun qualityIsDefaultWithEightyMsPrefillAndHundredMsPlaybackFloor() {
        val plan=AudioBuffers.plan(1920,960)
        assertEquals(480,plan.chunkFrames)
        assertEquals(3840,plan.prefillFrames)
        assertEquals(19200,plan.playbackBytes)
        assertFalse(AudioBuffers.parameters(AudioMode.QUALITY).lowLatency)
        assertEquals(32000,AudioBuffers.plan(1920,8000).playbackBytes)
    }
    @Test fun lowLatencyHasThirtyMsPrefillAndAtLeastDoubleTheMinimum() {
        val plan=AudioBuffers.plan(1920,8000,mode=AudioMode.LOW_LATENCY)
        assertEquals(1440,plan.prefillFrames)
        assertEquals(16000,plan.playbackBytes)
        assertTrue(AudioBuffers.parameters(AudioMode.LOW_LATENCY).lowLatency)
    }
    @Test fun usesReportedNativeRateForBothBuffersAndChunkSizes() {
        val rate=AudioBuffers.sampleRate("44100")
        val plan=AudioBuffers.plan(1921,961,rate)
        assertEquals(44100,plan.sampleRate)
        assertEquals(441,plan.chunkFrames)
        assertEquals(3528,plan.prefillFrames)
        assertEquals(17640,plan.playbackBytes)
        assertEquals(0,plan.recordBytes%4)
    }
    @Test fun missingSystemRateUsesTheExplicitDefault() {
        assertEquals(48000,AudioBuffers.sampleRate(null))
    }
    @Test fun estimateIncludesRingAndNativeBuffers() {
        assertEquals(130.0,AudioBuffers.estimatedMs(960,960,3840,48000),0.001)
    }
    @Test(expected=IllegalArgumentException::class) fun unsupportedFormatFailsExplicitly() {
        AudioBuffers.plan(-2,960)
    }
    @Test(expected=IllegalArgumentException::class) fun invalidReportedRateIsNotSilentlyReplaced() {
        AudioBuffers.sampleRate("0")
    }
}
