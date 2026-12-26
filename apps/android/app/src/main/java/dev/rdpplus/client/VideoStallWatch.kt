package dev.rdpplus.client

/** Show a temporary status marker when the selected video has stopped producing frames. */
class VideoStallWatch {
    @Volatile private var lastFrame=0L
    private var lastIdle = 0L
    fun frame(now:Long) {lastFrame=now}
    fun reconnecting(now:Long, idle:Boolean = false):Boolean {
        if (idle) {
            lastIdle = now
            return false
        }
        val last = maxOf(lastFrame, lastIdle)
        return lastFrame > 0 && now >= last && now - last > 750
    }
}
