package dev.rdpplus.client

// Tracks ownership: releasing the on-screen Win must not release a physical Win
// still held by the user. Repeats resume only after a fresh down following blur.
class HeldKeys {
    data class Event(val scan: Int, val down: Boolean, val repeat: Boolean = false)
    private val physical = mutableSetOf<Int>()
    private var combo: Int? = null
    var winLatched = false
        private set

    fun toggleWin(): List<Event> {
        winLatched = !winLatched
        combo = null
        return if (WIN in physical) emptyList() else listOf(Event(WIN, winLatched))
    }

    fun physical(scan: Int, down: Boolean, repeat: Boolean): List<Event> {
        val out = mutableListOf<Event>()
        if (down) {
            if (scan in physical) {
                if (repeat) out += Event(scan, true, true)
            } else if (!repeat) {
                physical += scan
                if (scan != WIN || !winLatched) out += Event(scan, true)
                if (winLatched && combo == null && scan !in modifiers) combo = scan
            }
        } else if (physical.remove(scan)) {
            if (scan != WIN || !winLatched) out += Event(scan, false)
            if (winLatched && scan == combo) {
                winLatched = false; combo = null
                if (WIN !in physical) out += Event(WIN, false)
            }
        }
        return out
    }

    fun clear() { physical.clear(); winLatched = false; combo = null }

    // Physical typing never inherits the virtual keyboard's latched Win and never
    // synthesizes modifier presses from Android metaState (which may be stale).
    fun hardware(scan: Int, down: Boolean, repeat: Boolean): List<Event> {
        val out=mutableListOf<Event>()
        if(winLatched) {
            winLatched=false;combo=null
            if(WIN !in physical) out+=Event(WIN,false)
        }
        out+=physical(scan,down,repeat)
        return out
    }
    fun pressed(vararg scans:Int):Boolean = scans.any { it in physical }

    /** An on-screen chord never releases keys owned by a physical keyboard. */
    fun tap(scans: IntArray): List<Event> {
        val added = scans.distinct().filter { it !in physical && !(it == WIN && winLatched) }
        val out = added.map { Event(it, true) } + added.reversed().map { Event(it, false) }
        if (winLatched && scans.any { it !in modifiers }) {
            winLatched = false; combo = null
            return if (WIN !in physical) out + Event(WIN, false) else out
        }
        return out
    }

    companion object {
        const val WIN = 0x15b
        private val modifiers = setOf(0x1d, 0x11d, 0x2a, 0x36, 0x38, 0x138, WIN, 0x15c)
    }
}
