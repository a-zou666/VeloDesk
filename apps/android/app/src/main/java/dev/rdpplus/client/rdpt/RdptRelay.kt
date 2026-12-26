package dev.rdpplus.client.rdpt

import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

/**
 * RDPT relay control datagrams; byte layout in core/include/rdpplus/rdpt/relay.hpp, server in
 * services/signal/rdpt_relay.go. The relay shares the TURN port and only forwards sealed envelopes.
 */
internal object RdptRelay {
    const val MAGIC = 0xA5
    const val VERSION = 1
    const val BIND = 1
    const val BOUND = 2
    const val REFUSED = 3
    const val HOST = 1
    const val CLIENT = 2
    const val HEAD = 20
    /** RDPT has one deterministic relay line. */
    const val MAX_RELAYS = 1

    data class Reply(val type: Int, val role: Int, val token: ByteArray, val value: Int)

    fun isControl(p: ByteArray, n: Int) = n >= HEAD + 1 && (p[0].toInt() and 0xFF) == MAGIC && p[1].toInt() == VERSION

    fun bind(role: Int, token: ByteArray, nonce: Long, username: String, password: String): ByteArray {
        require(token.size == 16)
        val user = username.toByteArray(Charsets.UTF_8).let { if (it.size > 128) it.copyOf(128) else it }
        val out = java.io.ByteArrayOutputStream()
        out.write(MAGIC); out.write(VERSION); out.write(BIND); out.write(role)
        out.write(token)
        for (i in 0 until 8) out.write(((nonce ushr (8 * i)) and 0xFF).toInt())
        out.write(user.size); out.write(user)
        val body = out.toByteArray()
        val mac = Mac.getInstance("HmacSHA1").apply { init(SecretKeySpec(password.toByteArray(Charsets.UTF_8), "HmacSHA1")) }.doFinal(body)
        return body + mac
    }

    fun reply(p: ByteArray, n: Int): Reply? {
        if (!isControl(p, n) || n != HEAD + 1) return null
        val type = p[2].toInt()
        if (type != BOUND && type != REFUSED) return null
        return Reply(type, p[3].toInt(), p.copyOfRange(4, 20), p[20].toInt() and 0xFF)
    }

    /** "1.2.3.4:3478" or "[2001:db8::1]:3478" from /v1/ice "rdptRelay". */
    fun parseEntry(entry: String): RdptControl.Candidate? {
        val host: String; val port: Int?
        if (entry.startsWith("[")) {
            val close = entry.indexOf("]:"); if (close < 0) return null
            host = entry.substring(1, close); port = entry.substring(close + 2).toIntOrNull()
        } else {
            val colon = entry.lastIndexOf(':'); if (colon <= 0 || entry.indexOf(':') != colon) return null
            host = entry.substring(0, colon); port = entry.substring(colon + 1).toIntOrNull()
        }
        if (port == null || port !in 1..65535) return null
        return RdptControl.parseCandidate("$host $port")
    }
}
