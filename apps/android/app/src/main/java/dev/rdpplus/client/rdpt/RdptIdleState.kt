package dev.rdpplus.client.rdpt

/** A reliable IDLE request, its exact presented frame and a fresh verified PONG
 * must all agree. Media and control can arrive in either order. */
internal class RdptIdleState(private val livenessFreshMs: Long = 3_000L) {
    enum class Mode { LIVE, WAITING_FINAL, IDLE }
    private var mode = Mode.LIVE
    private var epoch = -1L
    private var finalFrame = -1L
    private var highest = -1L
    private var lastPresented = -1L
    private var requestedAt = 0L
    private var verifiedAt: Long? = null
    private var recovering = false

    @Synchronized fun mode(): Mode = mode
    @Synchronized fun isIdle(): Boolean = mode == Mode.IDLE
    fun suppressWatchdogs(): Boolean = isIdle()
    @Synchronized fun epoch(): Long = epoch

    @Synchronized fun control(text: String, nowMs: Long = android.os.SystemClock.elapsedRealtime()): Boolean {
        val request = RdptControl.decodeIdle(text)
        if (request == null) {
            val live = RdptControl.decodeLive(text) ?: return false
            if (live < epoch || (live == epoch && mode == Mode.LIVE)) return false
            epoch = live
            cancel()
            return true
        }

        if (request.epoch < epoch) return false
        if (request.epoch == epoch) {
            // A renewal cannot restart the wait, change the reference or undo LIVE.
            if (mode == Mode.LIVE || request.finalFrame != finalFrame) return false
        } else {
            if (before(request.finalFrame, highest) || before(request.finalFrame, finalFrame)) return false
            epoch = request.epoch
            finalFrame = request.finalFrame
            mode = Mode.WAITING_FINAL
            requestedAt = nowMs
            verifiedAt = null
        }
        refresh(nowMs)
        return true
    }

    @Synchronized fun authenticatedLiveness(liveEpoch: Long, nowMs: Long = android.os.SystemClock.elapsedRealtime()): Boolean {
        if (liveEpoch != epoch || mode == Mode.LIVE || nowMs < requestedAt) return false
        verifiedAt = nowMs
        refresh(nowMs)
        return true
    }

    /** A newer UDP shard can precede LIVE on the reliable channel. */
    @Synchronized fun observe(frameId: Long) {
        if (highest == -1L || before(highest, frameId)) highest = frameId
        if (mode != Mode.LIVE && before(finalFrame, frameId)) cancel()
    }

    @Synchronized fun presented(frameId: Long, nowMs: Long = android.os.SystemClock.elapsedRealtime()): Boolean {
        if (before(frameId, lastPresented)) return false
        observe(frameId)
        lastPresented = frameId
        refresh(nowMs)
        return mode == Mode.IDLE
    }

    @Synchronized fun invalidatePresentation() {
        lastPresented = -1L
        verifiedAt = null
        if (mode == Mode.IDLE) mode = Mode.WAITING_FINAL
    }

    @Synchronized fun update(nowMs: Long, recoveryPending: Boolean) {
        recovering = recoveryPending
        refresh(nowMs)
    }

    private fun before(a: Long, b: Long) = b >= 0L && (a - b).toInt() < 0

    private fun cancel() {
        mode = Mode.LIVE
        verifiedAt = null
    }

    private fun refresh(nowMs: Long) {
        if (mode == Mode.LIVE) return
        val fresh = verifiedAt?.let { nowMs - it in 0L..livenessFreshMs } == true
        mode = if (!recovering && lastPresented == finalFrame && fresh) Mode.IDLE else Mode.WAITING_FINAL
    }
}
