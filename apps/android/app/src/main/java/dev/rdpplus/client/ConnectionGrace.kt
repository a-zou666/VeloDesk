package dev.rdpplus.client

/** A transient ICE notification may recover; repeated notifications cannot extend the deadline. */
class ConnectionGrace(private val timeoutMs: Long = 3000) {
    private var started: Long? = null
    fun begin(now: Long): Boolean {
        if (started != null) return false
        started = now
        return true
    }
    fun expired(now: Long): Boolean = started?.let { now - it >= timeoutMs } ?: false
    fun clear(): Boolean { val pending = started != null; started = null; return pending }
}
