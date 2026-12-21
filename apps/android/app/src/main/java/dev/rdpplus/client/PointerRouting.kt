package dev.rdpplus.client

import android.view.InputDevice
import android.view.MotionEvent

/** Never interpret captured mouse deltas as screen coordinates during focus/capture transitions. */
object PointerRouting {
    enum class Mode { IGNORE, ABSOLUTE, RELATIVE_XY, RELATIVE_AXES }
    fun isMouseSource(source: Int): Boolean = source == InputDevice.SOURCE_MOUSE ||
        source == InputDevice.SOURCE_MOUSE_RELATIVE || source == InputDevice.SOURCE_TOUCHPAD
    fun mode(source: Int, captured: Boolean, captureActive: Boolean,
             toolType: Int = MotionEvent.TOOL_TYPE_MOUSE, explicitRelativeAxes: Boolean = false): Mode {
        fun from(mask: Int) = source and mask == mask
        val relative=from(InputDevice.SOURCE_MOUSE_RELATIVE)
        val mouse=from(InputDevice.SOURCE_MOUSE)
        val touchpad=from(InputDevice.SOURCE_TOUCHPAD)
        if(!isMouseSource(source)) return Mode.IGNORE
        if(!touchpad && toolType!=MotionEvent.TOOL_TYPE_MOUSE) return Mode.IGNORE
        if(captured) return when {
            relative -> if(explicitRelativeAxes) Mode.RELATIVE_AXES else Mode.RELATIVE_XY
            mouse || touchpad -> Mode.RELATIVE_AXES
            else -> Mode.IGNORE
        }
        if(captureActive || relative) return Mode.IGNORE
        // Uncaptured touchpads are delivered as SOURCE_MOUSE once Android has
        // positioned the system pointer. Raw pad coordinates are not screen pixels.
        return if(mouse) Mode.ABSOLUTE else Mode.IGNORE
    }
    /**
     * A host position may only replace the local one when every locally sent
     * movement has already been applied. In relative mode Windows owns the
     * cursor, so an acknowledged position is the truth (edge clamping included).
     */
    fun acceptPosition(ack: Long, latestMove: Long,
                       localMouse: Boolean = false, pendingMove: Boolean = false): Boolean =
        !localMouse && !pendingMove && ack>=latestMove
}
