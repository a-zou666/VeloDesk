package dev.rdpplus.client

/** Numeric event metadata only; no characters, text, device names or key contents. */
class KeyDiagnostics {
    private val events = ArrayDeque<String>()
    private val unforwarded = ArrayDeque<String>()
    private val buttonStates = mutableMapOf<Int, Int>()
    private var keys = 0
    private var forwarded = 0
    private var consumed = 0
    private var buttonChanges = 0

    fun key(keyCode: Int, scanCode: Int, source: Int, deviceId: Int, flags: Int, action: Int,
            entry: String, sent: Boolean, handled: Boolean, keyName: String = "unknown", fallback: Boolean = false, restored: String = "none") {
        keys++; if (sent) forwarded++; if (handled) consumed++
        val line = "KEY keyCode=$keyCode scanCode=$scanCode source=${source.toString(16)} deviceId=$deviceId flags=${flags.toString(16)} action=$action forwarded=$sent consumed=$handled entry=$entry keyName=$keyName fallback=$fallback restored=$restored"
        append(line)
        if (!sent) { if (unforwarded.size == 32) unforwarded.removeFirst(); unforwarded.addLast(line) }
    }

    fun buttons(source: Int, deviceId: Int, state: Int, flags: Int, action: Int, entry: String, sent: Boolean) {
        val old = buttonStates.put(deviceId, state)
        if (state == (old ?: 0)) return
        buttonChanges++
        append("BUTTON source=${source.toString(16)} deviceId=$deviceId flags=${flags.toString(16)} action=$action state=${state.toString(16)} forwarded=$sent entry=$entry")
    }

    private fun append(line: String) {
        if (events.size == 64) events.removeFirst()
        events.addLast(line)
    }

    fun snapshot(): String = buildString {
        appendLine("KEY events=$keys forwarded=$forwarded consumed=$consumed buttonChanges=$buttonChanges")
        events.forEach { appendLine(it) }
        if (unforwarded.isNotEmpty()) { appendLine("KEY_UNFORWARDED"); unforwarded.forEach { appendLine(it) } }
    }.trimEnd()
}
