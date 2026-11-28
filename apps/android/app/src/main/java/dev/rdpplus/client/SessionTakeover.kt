package dev.rdpplus.client

/** Authenticated text control notice on the existing encrypted input channel. */
object SessionTakeover {
    const val NOTICE = "session-takeover"
    const val ACK = "session-takeover-ack"
    const val MESSAGE = "已被其他设备接管"
    fun notice(bytes: ByteArray) = bytes.contentEquals(NOTICE.toByteArray(Charsets.UTF_8))
}
