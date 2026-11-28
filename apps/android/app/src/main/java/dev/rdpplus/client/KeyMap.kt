package dev.rdpplus.client
import android.view.KeyEvent
object KeyMap {
    // Android Linux evdev scan codes, translated explicitly to Windows Set 1.
    private val extended = mapOf(96 to 0x11c, 97 to 0x11d, 98 to 0x135, 99 to 0x137,
        100 to 0x138, 102 to 0x147, 103 to 0x148, 104 to 0x149, 105 to 0x14b,
        106 to 0x14d, 107 to 0x14f, 108 to 0x150, 109 to 0x151, 110 to 0x152,
        111 to 0x153, 125 to 0x15b, 126 to 0x15c, 127 to 0x15d)
    private val fallback = mapOf(
        KeyEvent.KEYCODE_ESCAPE to 1, KeyEvent.KEYCODE_ENTER to 0x1c,
        KeyEvent.KEYCODE_TAB to 0xf, KeyEvent.KEYCODE_DEL to 0xe,
        KeyEvent.KEYCODE_SPACE to 0x39, KeyEvent.KEYCODE_SHIFT_LEFT to 0x2a,
        KeyEvent.KEYCODE_SHIFT_RIGHT to 0x36, KeyEvent.KEYCODE_CTRL_LEFT to 0x1d,
        KeyEvent.KEYCODE_CTRL_RIGHT to 0x11d, KeyEvent.KEYCODE_ALT_LEFT to 0x38,
        KeyEvent.KEYCODE_ALT_RIGHT to 0x138, KeyEvent.KEYCODE_META_LEFT to 0x15b,
        KeyEvent.KEYCODE_META_RIGHT to 0x15c, KeyEvent.KEYCODE_FORWARD_DEL to 0x153,
        KeyEvent.KEYCODE_DPAD_UP to 0x148, KeyEvent.KEYCODE_DPAD_DOWN to 0x150,
        KeyEvent.KEYCODE_DPAD_LEFT to 0x14b, KeyEvent.KEYCODE_DPAD_RIGHT to 0x14d,
        KeyEvent.KEYCODE_MOVE_HOME to 0x147, KeyEvent.KEYCODE_MOVE_END to 0x14f,
        KeyEvent.KEYCODE_PAGE_UP to 0x149, KeyEvent.KEYCODE_PAGE_DOWN to 0x151,
        KeyEvent.KEYCODE_INSERT to 0x152, KeyEvent.KEYCODE_CAPS_LOCK to 0x3a,
        KeyEvent.KEYCODE_SCROLL_LOCK to 0x46, KeyEvent.KEYCODE_NUM_LOCK to 0x45,
        KeyEvent.KEYCODE_SYSRQ to 0x137, KeyEvent.KEYCODE_MINUS to 0x0c,
        KeyEvent.KEYCODE_EQUALS to 0x0d, KeyEvent.KEYCODE_LEFT_BRACKET to 0x1a,
        KeyEvent.KEYCODE_RIGHT_BRACKET to 0x1b, KeyEvent.KEYCODE_BACKSLASH to 0x2b,
        KeyEvent.KEYCODE_SEMICOLON to 0x27, KeyEvent.KEYCODE_APOSTROPHE to 0x28,
        KeyEvent.KEYCODE_GRAVE to 0x29, KeyEvent.KEYCODE_COMMA to 0x33,
        KeyEvent.KEYCODE_PERIOD to 0x34, KeyEvent.KEYCODE_SLASH to 0x35,
        KeyEvent.KEYCODE_NUMPAD_ENTER to 0x11c, KeyEvent.KEYCODE_NUMPAD_DIVIDE to 0x135,
        KeyEvent.KEYCODE_NUMPAD_MULTIPLY to 0x37, KeyEvent.KEYCODE_NUMPAD_SUBTRACT to 0x4a,
        KeyEvent.KEYCODE_NUMPAD_ADD to 0x4e, KeyEvent.KEYCODE_NUMPAD_DOT to 0x53)
    private val letters = intArrayOf(0x1e,0x30,0x2e,0x20,0x12,0x21,0x22,0x23,0x17,0x24,0x25,0x26,0x32,0x31,0x18,0x19,0x10,0x13,0x1f,0x14,0x16,0x2f,0x11,0x2d,0x15,0x2c)
    fun scan(event: KeyEvent): Int? {
        return scanCode(event.scanCode, event.keyCode)
    }
    fun scanCode(code: Int, keyCode: Int): Int? {
        // Android's resolved key identity is authoritative. Some receiver/driver
        // scan codes overlap Windows modifiers but identify an ordinary key here.
        fallback[keyCode]?.let { return it }
        if(keyCode in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F10) return 0x3b+keyCode-KeyEvent.KEYCODE_F1
        if(keyCode==KeyEvent.KEYCODE_F11) return 0x57
        if(keyCode==KeyEvent.KEYCODE_F12) return 0x58
        if(keyCode in KeyEvent.KEYCODE_NUMPAD_0..KeyEvent.KEYCODE_NUMPAD_9) return intArrayOf(0x52,0x4f,0x50,0x51,0x4b,0x4c,0x4d,0x47,0x48,0x49)[keyCode-KeyEvent.KEYCODE_NUMPAD_0]
        if (keyCode in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z) return letters[keyCode-KeyEvent.KEYCODE_A]
        if (keyCode in KeyEvent.KEYCODE_1..KeyEvent.KEYCODE_9) return keyCode-KeyEvent.KEYCODE_1+2
        if (keyCode == KeyEvent.KEYCODE_0) return 11
        if(keyCode != KeyEvent.KEYCODE_UNKNOWN) return null
        if (code in 1..83 || code in 86..88) return code
        extended[code]?.let { return it }
        return null
    }
}
