package dev.rdpplus.client

import kotlin.math.roundToInt

/**
 * Coalesces captured-pointer deltas into one relative mouse report per tick.
 * A real mouse reports counts, not screen positions: merging sums the deltas so
 * fast movement is never lost, and a backed-up channel drops the backlog
 * instead of replaying stale camera motion later.
 */
class RelativeMoves(private val clock: () -> Long, private val bufferedBytes: () -> Long,
                    private val emit: (Int, Int) -> Boolean) {
    private var dx = 0f
    private var dy = 0f
    private var lastSent = 0L
    private var sent = 0L
    private var merged = 0L
    private var dropped = 0L
    private var clamped = 0L
    private var maxBuffered = 0L
    /** Sub-pixel residue must not keep a zero-delta tick alive. */
    val hasPending get() = dx.roundToInt() != 0 || dy.roundToInt() != 0
    val nextDelay get() = (4L - (clock() - lastSent)).coerceIn(1L, 4L)

    fun offer(x: Float, y: Float): Boolean {
        if (x.isFinite()) dx += x
        if (y.isFinite()) dy += y
        if (hasPending && clock() - lastSent < 4) merged++
        return flush()
    }

    fun flush(force: Boolean = false): Boolean {
        var ix = dx.roundToInt()
        var iy = dy.roundToInt()
        if (ix == 0 && iy == 0) return true
        val now = clock()
        val buffered = bufferedBytes()
        maxBuffered = maxOf(maxBuffered, buffered)
        if (!force && (now - lastSent < 4 || buffered > 512)) return true
        // Reliable input is congested: a late look delta is worse than none.
        if (force && buffered > 512) { dx = 0f; dy = 0f; dropped++; return true }
        // A broken device axis can report a whole desktop of movement in one
        // sample; one such sample must not turn into a camera spin.
        val over = ix < -4096 || ix > 4096 || iy < -4096 || iy > 4096
        if (over) { ix = ix.coerceIn(-4096, 4096); iy = iy.coerceIn(-4096, 4096) }
        if (!emit(ix, iy)) return false
        if (over) { dx = 0f; dy = 0f; clamped++ } else { dx -= ix; dy -= iy }
        lastSent = now
        sent++
        return true
    }

    fun reset() { dx = 0f; dy = 0f; lastSent = 0; sent = 0; merged = 0; dropped = 0; clamped = 0; maxBuffered = 0 }
    fun snapshot() = "INPUT relativeSent=$sent merged=$merged dropped=$dropped clamped=$clamped pending=$hasPending maxBufferedBytes=$maxBuffered"
}
