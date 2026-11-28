package dev.rdpplus.client

import android.view.MotionEvent

data class RawTouchPointer(val id: Int, val x: Float, val y: Float)

/**
 * Tracks active touchscreen contacts and produces Windows-compatible multi-touch
 * wire frames (every frame carries all active contacts).
 */
class DirectTouchTracker {
    private val active = LinkedHashMap<Int, Pair<Int, Int>>()

    val hasActive: Boolean get() = active.isNotEmpty()

    fun clear() {
        active.clear()
    }

    fun cancelPayload(): ByteArray? {
        if (active.isEmpty()) return null
        val entries = active.entries.map { (id, xy) -> Triple(id, Wire.TOUCH_CANCEL, xy) }
        active.clear()
        return encode(entries)
    }

    fun staleCancelOnDown(actionMasked: Int): ByteArray? {
        if (actionMasked != MotionEvent.ACTION_DOWN || active.isEmpty()) return null
        return cancelPayload()
    }

    fun onEvent(
        actionMasked: Int,
        actionIndex: Int,
        pointers: List<RawTouchPointer>,
        rect: DesktopGeometry,
        remoteW: Int,
        remoteH: Int
    ): ByteArray? {
        if (remoteW <= 0 || remoteH <= 0) return null

        fun clamp(p: RawTouchPointer): Pair<Int, Int> {
            val rx = rect.remoteX(p.x).toInt().coerceIn(0, remoteW - 1)
            val ry = rect.remoteY(p.y).toInt().coerceIn(0, remoteH - 1)
            return rx to ry
        }

        val byId = HashMap<Int, RawTouchPointer>(pointers.size)
        for (p in pointers) byId[p.id] = p

        fun refreshActive() {
            for ((id, _) in active) {
                byId[id]?.let { active[id] = clamp(it) }
            }
        }

        return when (actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (actionIndex !in pointers.indices) return null
                val p = pointers[actionIndex]
                if (active.isEmpty() && !rect.contains(p.x, p.y)) return null
                val wasActive = active.containsKey(p.id)
                if (!wasActive && active.size >= MAX_CONTACTS) return null
                refreshActive()
                active[p.id] = clamp(p)
                val entries = active.entries.map { (id, xy) ->
                    val state = if (id == p.id && !wasActive) Wire.TOUCH_DOWN else Wire.TOUCH_UPDATE
                    Triple(id, state, xy)
                }
                encode(entries)
            }
            MotionEvent.ACTION_MOVE -> {
                if (active.isEmpty()) return null
                refreshActive()
                val entries = active.entries.map { (id, xy) -> Triple(id, Wire.TOUCH_UPDATE, xy) }
                encode(entries)
            }
            MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_UP -> {
                if (active.isEmpty() || actionIndex !in pointers.indices) return null
                val lifted = pointers[actionIndex]
                refreshActive()
                if (!active.containsKey(lifted.id)) {
                    return if (actionMasked == MotionEvent.ACTION_UP) cancelPayload() else null
                }
                val endAll = actionMasked == MotionEvent.ACTION_UP
                val entries = active.entries.map { (id, xy) ->
                    val state = if (id == lifted.id || endAll) Wire.TOUCH_UP else Wire.TOUCH_UPDATE
                    Triple(id, state, xy)
                }
                if (endAll) active.clear() else active.remove(lifted.id)
                encode(entries)
            }
            MotionEvent.ACTION_CANCEL -> cancelPayload()
            else -> null
        }
    }

    private fun encode(entries: List<Triple<Int, Int, Pair<Int, Int>>>): ByteArray {
        val count = entries.size.coerceAtMost(MAX_CONTACTS)
        val buf = Wire.payload(1 + count * 12)
        buf.put(count.toByte())
        for (i in 0 until count) {
            val (id, state, xy) = entries[i]
            buf.putShort(id.toShort())
            buf.put(state.toByte())
            buf.put(0)
            buf.putInt(xy.first)
            buf.putInt(xy.second)
        }
        return buf.array()
    }

    companion object {
        const val MAX_CONTACTS = 10
    }
}
