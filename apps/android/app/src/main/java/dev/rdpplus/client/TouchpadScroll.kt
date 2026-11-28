package dev.rdpplus.client

import kotlin.math.abs
import kotlin.math.exp
import kotlin.math.hypot

/** Fractional wheel units accumulate until a frame; inertia integrates exponential velocity. */
class TouchpadScroll(initialMode: Mode = Mode.NOTCH) {
    enum class Mode(val label: String) { NOTCH("整格"), SMOOTH("平滑") }
    var mode = initialMode
        private set
    data class Delta(val x: Int, val y: Int)
    private var pendingX = 0.0
    private var pendingY = 0.0
    private var velocityX = 0.0
    private var velocityY = 0.0
    private var frameAt = 0L
    private var dragSentAt: Long? = null
    private val quantum get() = if(mode == Mode.NOTCH) 120 else 1
    private val gain get() = if(mode == Mode.NOTCH) 120.0 / DP_PER_NOTCH else UNITS_PER_DP
    val hasWork get() = velocityX != 0.0 || velocityY != 0.0 || abs(pendingX) >= quantum || abs(pendingY) >= quantum
    fun setMode(value: Mode) { if(value != mode) { newTouch(); mode=value } }

    fun dragPixels(dx: Float, dy: Float, density: Float) {
        pendingX += dx / density * gain
        pendingY += dy / density * gain
    }
    /** First MOVE sends immediately; MOVEs in the next 4 ms merge until the next
     * MOVE, a scheduled frame or pointer-up flush. */
    fun takeDrag(now: Long, force: Boolean = false): Delta {
        if(!force && dragSentAt?.let { now-it < MERGE_MS } == true) return Delta(0,0)
        val out = takePending()
        if(out.x != 0 || out.y != 0) dragSentAt=now
        return out
    }
    private fun takePending(): Delta {
        val dx = (pendingX / quantum).toInt()*quantum
        val dy = (pendingY / quantum).toInt()*quantum
        pendingX -= dx; pendingY -= dy
        return Delta(dx,dy)
    }

    fun fling(vxPixelsPerSecond: Float, vyPixelsPerSecond: Float, density: Float, now: Long): Boolean {
        val vx = vxPixelsPerSecond / density.toDouble()
        val vy = vyPixelsPerSecond / density.toDouble()
        if (hypot(vx, vy) < MIN_FLING_DP_S) return false
        velocityX = vx; velocityY = vy; frameAt = now
        return true
    }

    fun takeFrame(now: Long): Delta {
        if (velocityX != 0.0 || velocityY != 0.0) {
            val fade = decay(now - frameAt)
            val distance = (1 - fade) / FRICTION_PER_SECOND
            pendingX += velocityX * distance * gain
            pendingY += velocityY * distance * gain
            velocityX *= fade; velocityY *= fade
            if (hypot(velocityX, velocityY) < STOP_DP_S) { velocityX = 0.0; velocityY = 0.0 }
        }
        frameAt = now
        return takePending()
    }

    fun newTouch() {
        pendingX = 0.0; pendingY = 0.0; velocityX = 0.0; velocityY = 0.0; frameAt = 0L; dragSentAt=null
    }

    companion object {
        const val FRAME_MS = 8L
        const val MERGE_MS = 4L
        // Preserve 15 dp per notch for notched mode, with a lighter 10 units/dp smooth gain.
        const val DP_PER_NOTCH = 15.0
        const val UNITS_PER_DP = 10.0
        // e^-3t gives a natural ~1.2-1.5 s glide instead of abrupt stopping.
        const val FRICTION_PER_SECOND = 3.0
        const val MIN_FLING_DP_S = 55.0
        const val STOP_DP_S = 5.0
        fun decay(elapsedMs: Long) = exp(-FRICTION_PER_SECOND * elapsedMs / 1000.0)
    }
}
