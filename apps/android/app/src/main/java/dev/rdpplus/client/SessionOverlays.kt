package dev.rdpplus.client

/**
 * Session information never appears on its own. STATUS is opened and closed by
 * the user (toolbar button or a tap on the picture); the only automatic marker
 * is the small reconnect pill, which is not part of this class.
 */
class SessionOverlays(private val gestureAlreadyDismissed: Boolean = false) {
    enum class Kind { STATUS, WARNING, GESTURE, TOOLS, KEYBOARD, MOUSE, DIAGNOSTICS, INTERRUPTED }
    data class Entry(val kind: Kind, val shownAt: Long, val requiresAction: Boolean = false)
    private val entries = linkedMapOf<Kind, Entry>()
    var gestureDismissed = gestureAlreadyDismissed
        private set
    fun show(kind: Kind, now: Long, requiresAction: Boolean = false) {
        if (kind == Kind.GESTURE && gestureDismissed) return
        entries[kind] = Entry(kind, now, requiresAction)
    }
    fun close(kind: Kind) { entries.remove(kind); if (kind == Kind.GESTURE) gestureDismissed = true }
    fun alpha(kind: Kind, now: Long): Float {
        val entry = entries[kind] ?: return 0f
        val duration = when (kind) {
            Kind.STATUS, Kind.WARNING -> Long.MAX_VALUE
            Kind.TOOLS -> 6000L
            else -> Long.MAX_VALUE
        }
        if (duration == Long.MAX_VALUE) return 1f
        return ((duration + 200 - (now - entry.shownAt)).toFloat() / 200f).coerceIn(0f, 1f)
    }
    fun persistentInformationCount(now: Long) = 0
    fun hasCloseOrAction(kind: Kind) = kind in listOf(Kind.GESTURE, Kind.TOOLS, Kind.KEYBOARD, Kind.MOUSE, Kind.DIAGNOSTICS, Kind.INTERRUPTED)
}
