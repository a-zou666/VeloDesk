package dev.rdpplus.client

/** A multi-finger gesture stays multi-finger until the next DOWN, even after one finger lifts. */
class TouchpadContacts {
    enum class Motion { SINGLE, SCROLL, RESET, IGNORE }
    var multi = false; private set
    private var count = 1
    fun begin() { multi = false; count = 1 }
    fun changedPointers(remaining: Int) { multi = true; count = remaining }
    fun move(pointers: Int): Motion {
        if (pointers >= 2) multi = true
        if (pointers != count) { count = pointers; return Motion.RESET }
        return when { pointers >= 2 -> Motion.SCROLL; multi -> Motion.IGNORE; else -> Motion.SINGLE }
    }
}
