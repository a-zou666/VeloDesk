package dev.rdpplus.client

/** Show a temporary status marker when the selected video has stopped producing frames. */
class VideoStallWatch {
    @Volatile private var lastFrame=0L
    fun frame(now:Long) {lastFrame=now}
    fun reconnecting(now:Long):Boolean {
        val last=lastFrame
        return last>0 && now>=last && now-last>750
    }
}
