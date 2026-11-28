package dev.rdpplus.client

import android.view.InputDevice
import android.view.KeyEvent

/** Routing only; the resolved key is still translated by KeyMap. */
object HardwareKeyRouting {
    enum class Route { PASS, CONSUME, FORWARD }
    data class Event(val keyCode: Int, val source: Int, val deviceId: Int, val flags: Int, val mouseDevice: Boolean, val scanCode: Int = 0)

    // OEMs remap physical keys to Android navigation/app-launch keys. Only these
    // identities may use evdev position; ordinary keys retain the resolved layout.
    val SYSTEM_REWRITTEN_KEYS = setOf(KeyEvent.KEYCODE_BACK, KeyEvent.KEYCODE_HOME,
        KeyEvent.KEYCODE_SEARCH, KeyEvent.KEYCODE_ALL_APPS, KeyEvent.KEYCODE_APP_SWITCH,
        KeyEvent.KEYCODE_MENU, KeyEvent.KEYCODE_FORWARD)
    fun physical(event: Event): Boolean = event.deviceId >= 0 &&
        event.flags and KeyEvent.FLAG_SOFT_KEYBOARD == 0 &&
        event.source and InputDevice.SOURCE_KEYBOARD == InputDevice.SOURCE_KEYBOARD &&
        !event.mouseDevice && !PointerRouting.isMouseSource(event.source)
    fun scan(event: Event, substitute: Int = 0): Int? {
        if (!physical(event)) return null
        if ((substitute == 1 && event.keyCode == KeyEvent.KEYCODE_ALT_RIGHT) ||
            (substitute == 2 && event.keyCode == KeyEvent.KEYCODE_CAPS_LOCK)) return 0x15b
        if (event.keyCode == KeyEvent.KEYCODE_BACK && event.flags and KeyEvent.FLAG_FALLBACK != 0) return 1
        if (event.keyCode in SYSTEM_REWRITTEN_KEYS) return KeyMap.scanCode(event.scanCode, KeyEvent.KEYCODE_UNKNOWN)
        return KeyMap.scanCode(event.scanCode, event.keyCode)
    }

    fun decide(event: Event, connected: Boolean, captured: Boolean, canForward: Boolean): Route {
        if (!connected) return Route.PASS
        fun from(source: Int) = event.source and source == source
        val mouse = event.mouseDevice || from(InputDevice.SOURCE_MOUSE) || from(InputDevice.SOURCE_MOUSE_RELATIVE) || from(InputDevice.SOURCE_TOUCHPAD)
        if (mouse && event.keyCode in listOf(KeyEvent.KEYCODE_BACK, KeyEvent.KEYCODE_FORWARD))
            return Route.CONSUME
        if (!physical(event)) return Route.PASS
        if (scan(event) == 1 || event.keyCode in SYSTEM_REWRITTEN_KEYS && scan(event) != null) return Route.FORWARD
        return if (canForward) Route.FORWARD else Route.PASS
    }
}
