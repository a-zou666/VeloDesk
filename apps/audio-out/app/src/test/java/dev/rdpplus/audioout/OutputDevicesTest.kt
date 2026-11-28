package dev.rdpplus.audioout

import org.junit.Assert.*
import org.junit.Test

class OutputDevicesTest {
    @Test fun defaultAlwaysSelectsBuiltInSpeakerBeforeDockOrBluetooth() {
        val devices=listOf(OutputDevices.Device(8,OutputDevices.Kind.BLUETOOTH,"BT"),OutputDevices.Device(9,OutputDevices.Kind.OTHER,"Dock"),OutputDevices.Device(2,OutputDevices.Kind.SPEAKER,"Speaker"))
        assertEquals(2,OutputDevices.defaultSpeaker(devices))
        assertEquals(listOf(2,8),OutputDevices.available(devices).map { it.id })
    }
    @Test fun onlyAvailableUserFacingOutputsAreShown() {
        val devices=listOf(OutputDevices.Device(1,OutputDevices.Kind.WIRED,"Input",false),OutputDevices.Device(2,OutputDevices.Kind.EARPIECE,"Earpiece"),OutputDevices.Device(3,OutputDevices.Kind.OTHER,"HDMI"))
        assertEquals(listOf(2),OutputDevices.available(devices).map { it.id })
        assertNull(OutputDevices.selected(devices,1))
        assertNull(OutputDevices.selected(devices,3))
    }
    @Test fun vanishedDeviceDoesNotSilentlySelectAnotherOutput() {
        val devices=listOf(OutputDevices.Device(2,OutputDevices.Kind.SPEAKER,"Speaker"))
        assertNull(OutputDevices.selected(devices,8))
        assertNull(OutputDevices.defaultSpeaker(emptyList()))
    }
    @Test fun explicitSelectionPreservesTheRequestedAvailableDevice() {
        val device=OutputDevices.Device(8,OutputDevices.Kind.WIRED,"Headphones")
        assertEquals(device,OutputDevices.selected(listOf(device),8))
    }
}
