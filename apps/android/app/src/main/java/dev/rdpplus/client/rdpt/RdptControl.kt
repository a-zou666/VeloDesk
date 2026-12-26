package dev.rdpplus.client.rdpt

/** Relay negotiation on the rdpplus-rdpt-v1 data channel. */
internal object RdptControl {
    const val LABEL = "rdpplus-rdpt-v1"
    /** Pause the original WebRTC desktop until the initial video carrier has been selected. */
    const val STRICT = "rdpt-strict"
    data class Candidate(val ip: String, val port: Int)
    data class Answer(val rfi: Boolean, val prio: Boolean = false, val t1: Boolean = false, val deliv: Boolean = false, val swfec: Boolean = false, val hevc: Boolean = false,
                      val idle: Boolean = false, val decack: Boolean = false, val pack: Boolean = false, val swrs: Boolean = false, val fast: Boolean = false)
    private fun hasHevcDecoder(): Boolean = try {
        android.media.MediaCodecList(android.media.MediaCodecList.REGULAR_CODECS).codecInfos.any { info ->
            !info.isEncoder && info.supportedTypes.any { it.equals(android.media.MediaFormat.MIMETYPE_VIDEO_HEVC, true) }
        }
    } catch (_: Throwable) { false }

    fun kind(text: String) = text.substringBefore('\n').substringBefore(' ')
    data class IdleMessage(val epoch: Long, val finalFrame: Long)

    // Match control_u32/from_chars, including its ASCII grammar and ten-digit limit.
    private fun controlU32(value: String): Long? {
        if (value.length !in 1..10 || value.any { it !in '0'..'9' }) return null
        return value.toULongOrNull()?.takeIf { it <= 0xFFFF_FFFFuL }?.toLong()
    }

    fun decodeIdle(text: String): IdleMessage? {
        if (!text.startsWith("rdpt-idle ")) return null
        val separator = text.indexOf(' ', 10)
        if (separator < 0) return null
        val epoch = controlU32(text.substring(10, separator)) ?: return null
        val frame = controlU32(text.substring(separator + 1)) ?: return null
        return IdleMessage(epoch, frame)
    }

    fun decodeLive(text: String): Long? =
        if (text.startsWith("rdpt-live ")) controlU32(text.substring(10)) else null

    fun hex(p: ByteArray) = p.joinToString("") { "%02x".format(it.toInt() and 0xFF) }
    fun encodeOffer(key: ByteArray, session: Long, relayToken: ByteArray, relays: List<Candidate>): String =
        encodeOffer(key, session, relayToken, relays.take(2), v3 = false)

    // Legacy v1 wire offers can carry two address records. The viewer advertises
    // only its configured endpoint, with the full v3 capability set.
    fun encodeOffer(key: ByteArray, session: Long, relayToken: ByteArray, relay: Candidate): String =
        encodeOffer(key, session, relayToken, listOf(relay), v3 = true)

    private fun encodeOffer(key: ByteArray, session: Long, relayToken: ByteArray, relays: List<Candidate>, v3: Boolean): String = buildString {
        require(key.size == 32 && session in 1..0xFFFFFFFFL && relayToken.size == 16 && relays.isNotEmpty())
        append("rdpt-offer 1\nkey ").append(hex(key)).append("\nsession ").append(session).append('\n')
        append("relay ").append(hex(relayToken)).append('\n')
        for (r in relays) append("rcand ").append(r.ip).append(' ').append(r.port).append('\n')
        append("rfi 1\nprio 1\nt1 1\ndeliv 1\nswfec 1\n")
        if (hasHevcDecoder()) append("hevc 1\n")
        if (v3) append("idle 1\ndecack 1\npack 1\nswrs 1\nfast 1\n")
    }
    private fun plausible(ip: String) = ip.isNotEmpty() && ip.length <= 45 && ip.all { it.isDigit() || it in 'a'..'f' || it in 'A'..'F' || it == '.' || it == ':' }
    fun parseCandidate(rest: String): Candidate? {
        val parts = rest.trim().split(' ').filter { it.isNotEmpty() }
        if (parts.size != 2 || !plausible(parts[0])) return null
        val port = parts[1].toIntOrNull() ?: return null
        return if (port in 1..65535) Candidate(parts[0], port) else null
    }
    fun decodeAnswer(text: String): Answer? {
        if (text.length > 4096 || text.toByteArray().size > 4096 || text.substringBefore('\n') != "rdpt-answer 1") return null
        val lines = text.split('\n').drop(1).map { it.removeSuffix("\r") }
        if ("relay 1" !in lines ||
            lines.any { it.startsWith("cand ") || it.startsWith("rcand ") }) return null
        fun enabled(name: String) = "$name 1" in lines
        val answer = Answer(enabled("rfi"), enabled("prio"), enabled("t1"), enabled("deliv"), enabled("swfec"), enabled("hevc"),
            enabled("idle"), enabled("decack"), enabled("pack"), enabled("swrs"), enabled("fast"))
        return answer.takeIf { !it.idle || it.decack }?.takeIf { !it.swrs || it.swfec }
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
