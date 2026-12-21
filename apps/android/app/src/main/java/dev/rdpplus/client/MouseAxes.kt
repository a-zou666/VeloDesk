package dev.rdpplus.client

import android.view.InputDevice
import android.view.MotionEvent

/** Choose a device's dedicated delta axes once, including when the next delta is zero. */
class MouseAxes {
    private val explicitDevices = HashSet<Pair<Int, Int>>()
    fun reset() = explicitDevices.clear()
    fun explicit(event: MotionEvent): Boolean {
        val device = event.device
        val declared = device?.getMotionRange(MotionEvent.AXIS_RELATIVE_X, event.source) != null &&
            device.getMotionRange(MotionEvent.AXIS_RELATIVE_Y, event.source) != null
        var populated = event.getAxisValue(MotionEvent.AXIS_RELATIVE_X) != 0f ||
            event.getAxisValue(MotionEvent.AXIS_RELATIVE_Y) != 0f
        for(i in 0 until event.historySize) populated = populated ||
            event.getHistoricalAxisValue(MotionEvent.AXIS_RELATIVE_X,i) != 0f ||
            event.getHistoricalAxisValue(MotionEvent.AXIS_RELATIVE_Y,i) != 0f
        val key = event.deviceId to event.source
        if(useExplicitRelative((event.source and InputDevice.SOURCE_MOUSE_RELATIVE) == InputDevice.SOURCE_MOUSE_RELATIVE, declared, populated))
            explicitDevices.add(key)
        return key in explicitDevices
    }
    companion object {
        // SOURCE_MOUSE_RELATIVE normally carries deltas in X/Y, even on devices
        // that advertise unused RELATIVE_X/Y ranges. Require observed values.
        fun useExplicitRelative(isRelativeSource: Boolean, declared: Boolean, populated: Boolean): Boolean =
            populated || (!isRelativeSource && declared)

        fun delta(event: MotionEvent, axis: Int): Float {
            var result = 0f
            for(i in 0 until event.historySize) result += event.getHistoricalAxisValue(axis,i)
            return result + event.getAxisValue(axis)
        }
    }
}
