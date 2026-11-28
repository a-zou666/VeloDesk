package dev.rdpplus.client

/** Complete-frame callbacks do not happen during a packet stall. Watch decoder output instead. */
class VideoStallWatch(private val limitMs:Long=500) {
    @Volatile private var lastFrame=0L
    @Volatile private var receiverStart=0L
    fun frame(now:Long) {lastFrame=now}
    /** A fresh decoder gets its own recovery window; this does not fake a delivered frame. */
    fun receiverStarted(now:Long) {receiverStart=now}
    /** The reconnect marker follows decoder output, including during a path switch. */
    fun reconnecting(now:Long):Boolean {
        val last=lastFrame
        return last>0 && now>=last && now-last>750
    }
    fun stalledFor(now:Long):Long? {
        val last=maxOf(lastFrame,receiverStart)
        return if(last>0 && now>=last && now-last>=limitMs)now-last else null
    }
}
