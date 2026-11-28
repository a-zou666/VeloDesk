package dev.rdpplus.client

/** In-session SDP request identity; an untagged reply is the legacy host protocol. */
class MediaRequests {
    private var serial = 0L
    private var active: Long? = null
    private var answered = false
    fun begin(): Long { serial += 1; active = serial; answered = false; return serial }
    fun isCurrent(request: Long) = active == request
    fun currentId(): Long = checkNotNull(active)
    fun clear() { active = null; answered = false }
    fun offer(sdp: String): String {
        val request = checkNotNull(active)
        check(parse(sdp) === Reply.Legacy)
        val at = sdp.indexOf("\r\nm=")
        require(at >= 0)
        return sdp.substring(0, at + 2) + "a=x-rdpplus-media-request:$request\r\n" + sdp.substring(at + 2)
    }
    fun accept(sdp: String): Boolean {
        if (active == null || answered) return false
        val accepted = when (val reply = parse(sdp)) {
            Reply.Legacy -> true
            Reply.Invalid -> false
            is Reply.Id -> reply.request == active
        }
        if (accepted) answered = true
        return accepted
    }
    private sealed interface Reply {
        data object Legacy : Reply
        data object Invalid : Reply
        data class Id(val request: Long) : Reply
    }
    private fun parse(sdp: String): Reply {
        val prefix = "a=x-rdpplus-media-request:"
        val lines = sdp.lineSequence().filter { it.startsWith(prefix) }.toList()
        if (lines.isEmpty()) return Reply.Legacy
        if (lines.size != 1) return Reply.Invalid
        val token = lines.single().removePrefix(prefix)
        if (token.isEmpty() || token.any { it !in '0'..'9' }) return Reply.Invalid
        val request = token.toLongOrNull()
        return if (request != null && request > 0) Reply.Id(request) else Reply.Invalid
    }
}
