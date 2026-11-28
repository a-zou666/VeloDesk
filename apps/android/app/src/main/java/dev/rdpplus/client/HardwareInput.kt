package dev.rdpplus.client

import android.view.InputDevice

/** Which physical pointing / typing devices are attached (Bluetooth, 2.4G receiver, USB). */
internal object HardwareInput {
    fun scan(): Pair<Boolean, Boolean> {
        var mouse = false; var keyboard = false
        for (id in InputDevice.getDeviceIds()) {
            val device = InputDevice.getDevice(id) ?: continue
            if (device.isVirtual) continue
            val pointer = device.supportsSource(InputDevice.SOURCE_MOUSE) || device.supportsSource(InputDevice.SOURCE_MOUSE_RELATIVE) || device.supportsSource(InputDevice.SOURCE_TOUCHPAD)
            classify(pointer, device.keyboardType == InputDevice.KEYBOARD_TYPE_ALPHABETIC).let { (p, k) -> mouse = mouse || p; keyboard = keyboard || k }
        }
        return mouse to keyboard
    }
    /** Pure part, for tests: a device counts once as mouse and/or keyboard. */
    fun classify(pointer: Boolean, alphabetic: Boolean) = pointer to alphabetic
}
