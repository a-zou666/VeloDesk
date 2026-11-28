package dev.rdpplus.client

/** One latest absolute position; key/button boundaries flush it on the UI thread. */
class PointerMoves(private val clock: () -> Long, private val bufferedBytes: () -> Long,
                   private val transient: () -> Boolean = { false },
                   private val emit: (Int, Int) -> Boolean) {
    private var pending: Pair<Int, Int>? = null
    private var lastSent: Long? = null
    private var queuedAt = 0L
    private var sent = 0L
    private var merged = 0L
    private var boundaryDropped = 0L
    private var maxBuffered = 0L
    private var maxWait = 0L
    val hasPending get() = pending != null
    val nextDelay get() = (4L - (clock() - (lastSent ?: 0L))).coerceIn(1L, 4L)

    fun offer(x: Int, y: Int): Boolean {
        if (hasPending) merged++ else queuedAt = clock()
        pending = x to y
        return flush()
    }

    fun flush(force: Boolean = false): Boolean {
        val point = pending ?: return true
        val now = clock()
        val buffered = bufferedBytes()
        maxBuffered = maxOf(maxBuffered, buffered)
        // Stop feeding old positions into SCTP when it is already backed up.
        // A reliable key/button/release still flushes the latest position first.
        if (!force && ((lastSent != null && now - lastSent!! < 4) || buffered > 512)) return true
        // Button/wheel payloads carry their own coordinates. A stalled transient
        // MOVE must not hold a reliable event behind the pointer channel.
        if(force && transient() && buffered>512){pending=null;boundaryDropped++;return true}
        pending = null
        maxWait = maxOf(maxWait, now - queuedAt)
        if (!emit(point.first, point.second)) return false
        lastSent = now
        sent++
        return true
    }

    fun reset() { pending = null; lastSent = null; queuedAt = 0; sent = 0; merged = 0; boundaryDropped=0;maxBuffered = 0; maxWait = 0 }
    fun snapshot() = "INPUT movesSent=$sent merged=$merged boundaryDropped=$boundaryDropped pending=$hasPending maxBufferedBytes=$maxBuffered maxWaitMs=$maxWait"
}
