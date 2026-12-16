package dev.rdpplus.client.rdpt

/** Relay negotiation on the rdpplus-rdpt-v1 data channel. */
internal object RdptControl {
    const val LABEL = "rdpplus-rdpt-v1"
    /** Pause the original WebRTC desktop until the initial video carrier has been selected. */
    const val STRICT = "rdpt-strict"
    data class Candidate(val ip: String, val port: Int)
    data class Answer(val rfi: Boolean, val prio: Boolean = false, val t1: Boolean = false, val deliv: Boolean = false, val swfec: Boolean = false, val hevc: Boolean = false)
    private fun hasHevcDecoder(): Boolean = try {
        android.media.MediaCodecList(android.media.MediaCodecList.REGULAR_CODECS).codecInfos.any { info ->
            !info.isEncoder && info.supportedTypes.any { it.equals(android.media.MediaFormat.MIMETYPE_VIDEO_HEVC, true) }
        }
    } catch (_: Throwable) { false }

    fun kind(text: String) = text.substringBefore('\n').substringBefore(' ')
    fun hex(p: ByteArray) = p.joinToString("") { "%02x".format(it.toInt() and 0xFF) }
    fun encodeOffer(key: ByteArray, session: Long, relayToken: ByteArray, relays: List<Candidate>): String = buildString {
        require(key.size == 32 && session in 1..0xFFFFFFFFL && relayToken.size == 16 && relays.isNotEmpty())
        append("rdpt-offer 1\nkey ").append(hex(key)).append("\nsession ").append(session).append('\n')
        append("relay ").append(hex(relayToken)).append('\n')
        for (r in relays.take(RdptRelay.MAX_RELAYS)) append("rcand ").append(r.ip).append(' ').append(r.port).append('\n')
        append("rfi 1\nprio 1\nt1 1\ndeliv 1\nswfec 1\n")
        if (hasHevcDecoder()) append("hevc 1\n")
    }
    private fun plausible(ip: String) = ip.isNotEmpty() && ip.length <= 45 && ip.all { it.isDigit() || it in 'a'..'f' || it in 'A'..'F' || it == '.' || it == ':' }
    fun parseCandidate(rest: String): Candidate? {
        val parts = rest.trim().split(' ').filter { it.isNotEmpty() }
        if (parts.size != 2 || !plausible(parts[0])) return null
        val port = parts[1].toIntOrNull() ?: return null
        return if (port in 1..65535) Candidate(parts[0], port) else null
    }
    fun decodeAnswer(text: String): Answer? {
        if (text.length > 4096) return null
        val lines = text.split('\n').map { it.trimEnd('\r') }
        if (lines.firstOrNull() != "rdpt-answer 1" || "relay 1" !in lines ||
            lines.any { it.startsWith("cand ") || it.startsWith("rcand ") }) return null
        fun enabled(name: String) = "$name 1" in lines
        return Answer(enabled("rfi"), enabled("prio"), enabled("t1"), enabled("deliv"), enabled("swfec"), enabled("hevc"))
    }
    fun pathLabel(kind: String): String = "抗丢包线路 · " +
        if (kind == "relay4" || kind == "relay6") "经服务器中转" else "连接中"
}

/** Receiver-side queueing delay, mirroring QueueDelay in core/include/rdpplus/rdpt/rate.hpp. */
internal class QueueDelay {
    private val base = ArrayDeque<LongArray>()  // [window start, window minimum], monotone minimum over 15 s
    private var windowStart = 0L
    private var windowMin = 0L
    private var last = 0L
    private var lastArrivalMs = 0L
    private var started = false
    fun arrival(nowMs: Long, captureMs: Long) {
        val d = nowMs - captureMs
        if (started && nowMs - lastArrivalMs > 2_500) {
            // Decay stale delay smoothly after an idle source, then establish a fresh base.
            last = (last * kotlin.math.exp(-(nowMs - lastArrivalMs).toDouble() / 1_000.0)).toLong()
            base.clear(); started = false
        }
        // Large steps indicate a sender clock jump or wrap; positive queue growth is congestion.
        if (base.isNotEmpty() && kotlin.math.abs(d - base.first()[1]) > 600_000) {
            base.clear(); last = 0L; started = false
        }
        lastArrivalMs = nowMs
        if (!started || nowMs - windowStart >= 100) {
            if (started) close(nowMs)
            started = true; windowStart = nowMs; windowMin = d
        } else if (d < windowMin) windowMin = d
    }
    fun value(): Int = last.coerceIn(0, 65535).toInt()
    fun reset() { base.clear(); windowStart = 0L; windowMin = 0L; last = 0L; lastArrivalMs = 0L; started = false }
    private fun close(nowMs: Long) {
        while (base.isNotEmpty() && base.first()[0] < nowMs - 15_000) base.removeFirst()
        while (base.isNotEmpty() && base.last()[1] >= windowMin) base.removeLast()
        base.addLast(longArrayOf(windowStart, windowMin))
        last = windowMin - base.first()[1]
    }
}
