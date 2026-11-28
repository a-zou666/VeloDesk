package dev.rdpplus.client.rdpt

/**
 * RDPT negotiation text on the "rdpplus-rdpt-v1" data channel; see core/include/rdpplus/rdpt/control.hpp.
 */
internal object RdptControl {
    const val LABEL = "rdpplus-rdpt-v1"
    const val MAX_CANDIDATES = 12
    /** Sent before each offer: desktop video is RDPT-only, the host keeps WebRTC video paused for the session. */
    const val STRICT = "rdpt-strict"
    data class Candidate(val ip: String, val port: Int)

    fun kind(text: String) = text.substringBefore('\n').substringBefore(' ')
    fun hex(p: ByteArray) = p.joinToString("") { "%02x".format(it.toInt() and 0xFF) }
    fun encodeOffer(key: ByteArray, session: Long, candidates: List<Candidate>, relayToken: ByteArray? = null, relays: List<Candidate> = emptyList()): String = buildString {
        append("rdpt-offer 1\nkey ").append(hex(key)).append("\nsession ").append(session).append('\n')
        for (c in candidates.take(MAX_CANDIDATES)) append("cand ").append(c.ip).append(' ').append(c.port).append('\n')
        if (relayToken != null && relays.isNotEmpty()) {
            append("relay ").append(hex(relayToken)).append('\n')
            for (r in relays.take(RdptRelay.MAX_RELAYS)) append("rcand ").append(r.ip).append(' ').append(r.port).append('\n')
        }
        append("rfi 1\n")
    }
    /** The second network is up: the host probes these so its NAT lets them in (control.hpp). */
    fun encodeSecond(candidates: List<Candidate>): String = buildString {
        append("rdpt-second 1\n")
        for (c in candidates.take(MAX_CANDIDATES)) append("cand ").append(c.ip).append(' ').append(c.port).append('\n')
    }
    /** The host binds to the relay too (an answer may then have no "cand" line). */
    fun answerRelay(text: String) = text.split('\n').any { it.trimEnd('\r') == "relay 1" }
    /** The host supports Reference Frame Invalidation (LTR/DPB) and extended 4-byte ack feedback. */
    fun answerRfi(text: String) = text.split('\n').any { it.trimEnd('\r') == "rfi 1" }
    private fun plausible(ip: String) = ip.isNotEmpty() && ip.length <= 45 && ip.all { it.isDigit() || it in 'a'..'f' || it in 'A'..'F' || it == '.' || it == ':' }
    fun parseCandidate(rest: String): Candidate? {
        val parts = rest.trim().split(' ').filter { it.isNotEmpty() }
        if (parts.size != 2 || !plausible(parts[0])) return null
        val port = parts[1].toIntOrNull() ?: return null
        return if (port in 1..65535) Candidate(parts[0], port) else null
    }
    fun decodeAnswer(text: String): List<Candidate>? {
        if (text.length > 4096) return null
        val lines = text.split('\n').map { it.trimEnd('\r') }
        if (lines.firstOrNull() != "rdpt-answer 1") return null
        val cands = lines.drop(1).filter { it.startsWith("cand ") }.mapNotNull { parseCandidate(it.substring(5)) }.take(MAX_CANDIDATES)
        return if (cands.isEmpty() && !answerRelay(text)) null else cands
    }
    /** The session's line badge for a path kind (statistics panel, top of the tool panel). */
    fun pathLabel(kind: String): String = "抗丢包线路 · " + when {
        kind == "relay4" || kind == "relay6" -> "经服务器中转"
        kind == "ipv6" || kind == "ula6" -> "直连 IPv6"
        kind == "lan4" -> "直连 局域网"
        kind == "wan4" || kind == "cgnat4" -> "直连 公网"
        kind.startsWith("cell_") -> "移动数据"
        kind == "loopback" -> "本机"
        else -> "连接中"
    }
    /** Logs name the kind of path, never the address. */
    fun addressClass(ip: String): String {
        if (':' in ip) return when {
            ip == "::1" -> "loopback"
            ip.startsWith("fe80", true) -> "link6"
            ip.startsWith("fc", true) || ip.startsWith("fd", true) -> "ula6"
            else -> "ipv6"
        }
        val parts = ip.split('.').mapNotNull { it.toIntOrNull() }
        if (parts.size != 4) return "unknown"
        val (a, b) = parts
        return when {
            a == 127 -> "loopback"
            a == 10 || (a == 172 && b in 16..31) || (a == 192 && b == 168) -> "lan4"
            a == 100 && b in 64..127 -> "cgnat4"
            else -> "wan4"
        }
    }
    /** "turn:host:port?transport=udp" -> host, port; TCP relays have no STUN on UDP. */
    fun stunServer(url: String): Pair<String, Int>? {
        val scheme = url.substringBefore(':', "")
        if ((scheme != "turn" && scheme != "stun") || "transport=tcp" in url) return null
        var rest = url.substringAfter(':').substringBefore('?').substringAfter('@')
        val host: String; var port = 3478
        if (rest.startsWith("[")) {
            val close = rest.indexOf(']'); if (close < 0) return null
            host = rest.substring(1, close)
            if (close + 1 < rest.length && rest[close + 1] == ':') port = rest.substring(close + 2).toIntOrNull() ?: return null
        } else {
            val colon = rest.lastIndexOf(':')
            host = if (colon < 0) rest else rest.substring(0, colon)
            if (colon >= 0) port = rest.substring(colon + 1).toIntOrNull() ?: return null
        }
        return if (host.isNotEmpty() && port in 1..65535) host to port else null
    }
}

/** Minimal STUN Binding (RFC 5389), mirroring core/include/rdpplus/rdpt/stun.hpp. */
internal object Stun {
    private const val COOKIE = 0x2112A442
    fun request(txn: ByteArray): ByteArray = byteArrayOf(0, 1, 0, 0, 0x21, 0x12, 0xA4.toByte(), 0x42) + txn
    fun isStun(p: ByteArray, n: Int) = n >= 20 && (p[0].toInt() and 0xC0) == 0 && p[4] == 0x21.toByte() && p[5] == 0x12.toByte() && p[6] == 0xA4.toByte() && p[7] == 0x42.toByte()
    /** The mapped address of a Binding success for [txn]: textual IP and port. */
    fun mapped(p: ByteArray, n: Int, txn: ByteArray): RdptControl.Candidate? {
        if (!isStun(p, n) || p[0].toInt() != 1 || p[1].toInt() != 1) return null
        for (i in 0 until 12) if (p[8 + i] != txn[i]) return null
        val len = ((p[2].toInt() and 0xFF) shl 8) or (p[3].toInt() and 0xFF)
        if (20 + len > n) return null
        var plain: RdptControl.Candidate? = null
        var at = 20
        while (at + 4 <= 20 + len) {
            val type = ((p[at].toInt() and 0xFF) shl 8) or (p[at + 1].toInt() and 0xFF)
            val alen = ((p[at + 2].toInt() and 0xFF) shl 8) or (p[at + 3].toInt() and 0xFF)
            if (at + 4 + alen > 20 + len) break
            if ((type == 0x0020 || type == 0x0001) && alen >= 8) {
                val x = type == 0x0020
                val v6 = p[at + 5].toInt() == 2
                var port = ((p[at + 6].toInt() and 0xFF) shl 8) or (p[at + 7].toInt() and 0xFF)
                if (x) port = port xor 0x2112
                val ipn = if (v6) 16 else 4
                if (alen >= 4 + ipn) {
                    val ip = ByteArray(ipn) { i ->
                        val mask = if (!x) 0 else if (i < 4) (COOKIE ushr (24 - 8 * i)) and 0xFF else txn[i - 4].toInt() and 0xFF
                        ((p[at + 8 + i].toInt() and 0xFF) xor mask).toByte()
                    }
                    val text = java.net.InetAddress.getByAddress(ip).hostAddress ?: return null
                    val c = RdptControl.Candidate(text.substringBefore('%'), port)
                    if (x) return c
                    plain = c
                }
            }
            at += 4 + ((alen + 3) and 3.inv())
        }
        return plain
    }
}

/** Receiver-side queueing delay, mirroring QueueDelay in core/include/rdpplus/rdpt/rate.hpp. */
internal class QueueDelay {
    private val base = ArrayDeque<LongArray>()  // [window start, window minimum], monotone minimum over 10 s
    private var windowStart = 0L
    private var windowMin = 0L
    private var last = 0L
    private var started = false
    fun arrival(nowMs: Long, captureMs: Long) {
        val d = nowMs - captureMs
        if (base.isNotEmpty() && kotlin.math.abs(d - base.first()[1]) > 600_000) base.clear()
        if (!started || nowMs - windowStart >= 100) {
            if (started) close(nowMs)
            started = true; windowStart = nowMs; windowMin = d
        } else if (d < windowMin) windowMin = d
    }
    fun value(): Int = last.coerceIn(0, 65535).toInt()
    fun reset() { base.clear(); windowStart = 0L; windowMin = 0L; last = 0L; started = false }
    private fun close(nowMs: Long) {
        while (base.isNotEmpty() && base.first()[0] < nowMs - 15_000) base.removeFirst()
        while (base.isNotEmpty() && base.last()[1] >= windowMin) base.removeLast()
        base.addLast(longArrayOf(windowStart, windowMin))
        last = windowMin - base.first()[1]
    }
}
