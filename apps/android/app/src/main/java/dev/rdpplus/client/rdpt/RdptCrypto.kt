package dev.rdpplus.client.rdpt

import javax.crypto.Cipher
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec

/**
 * AES-256-GCM envelope of every RDPT datagram; byte layout in core/include/rdpplus/rdpt/envelope.hpp:
 * u8 0xD7 | u8 direction | u64 counter LE | ciphertext | 16-byte tag, nonce = direction,0,0,0,counter.
 * Not thread-safe: one instance belongs to the link's network thread.
 */
internal class RdptCrypto(key: ByteArray) {
    companion object {
        const val MAGIC = 0xD7
        const val HEADER = 10
        const val TAG = 16
        const val OVERHEAD = HEADER + TAG
        const val TO_CLIENT = 1
        const val TO_HOST = 2
        fun head(direction: Int, counter: Long, priority: Int = 0) = ByteArray(HEADER).also { h ->
            require(priority in 0..3 && direction in 1..2)
            h[0] = MAGIC.toByte(); h[1] = ((priority shl 6) or (direction and 3)).toByte()
            for (i in 0 until 8) h[2 + i] = (counter ushr (8 * i)).toByte()
        }
        fun nonce(direction: Int, counter: Long) = ByteArray(12).also { n ->
            n[0] = (direction and 3).toByte()
            for (i in 0 until 8) n[4 + i] = (counter ushr (8 * i)).toByte()
        }
    }
    init { require(key.size == 32) }
    private val spec = SecretKeySpec(key, "AES")
    private val encrypt = Cipher.getInstance("AES/GCM/NoPadding")
    private val decrypt = Cipher.getInstance("AES/GCM/NoPadding")

    fun seal(direction: Int, counter: Long, plain: ByteArray, n: Int = plain.size, priority: Int = 0): ByteArray {
        val head = head(direction, counter, priority)
        encrypt.init(Cipher.ENCRYPT_MODE, spec, GCMParameterSpec(TAG * 8, nonce(direction, counter)))
        encrypt.updateAAD(head)
        val body = encrypt.doFinal(plain, 0, n)
        return head + body
    }
    class Opened(val direction: Int, val counter: Long, val plain: ByteArray, val priority: Int = 0)
    /** Null unless the tag verifies; the caller checks direction and replay. */
    fun open(p: ByteArray, n: Int): Opened? {
        if (n < OVERHEAD || (p[0].toInt() and 0xFF) != MAGIC) return null
        val rawDirByte = p[1].toInt() and 0xFF
        val direction = rawDirByte and 0x03
        val priority = (rawDirByte ushr 6) and 0x03
        if ((rawDirByte and 0x3C) != 0 || direction != TO_CLIENT && direction != TO_HOST) return null
        var counter = 0L
        for (i in 0 until 8) counter = counter or ((p[2 + i].toLong() and 0xFF) shl (8 * i))
        return try {
            decrypt.init(Cipher.DECRYPT_MODE, spec, GCMParameterSpec(TAG * 8, nonce(direction, counter)))
            decrypt.updateAAD(p, 0, HEADER)
            Opened(direction, counter, decrypt.doFinal(p, HEADER, n - HEADER), priority)
        } catch (_: java.security.GeneralSecurityException) { null }
    }
}

/** Accepts each counter once, and nothing older than 1024 behind the newest (envelope.hpp). */
internal class ReplayWindow {
    companion object { const val SIZE = 1024L }
    private val bits = LongArray((SIZE / 64).toInt())
    private var top = 0L
    private var any = false
    fun check(c: Long): Boolean = !any || java.lang.Long.compareUnsigned(c, top) > 0 ||
        (java.lang.Long.compareUnsigned(top - c, SIZE) < 0 && !bit(c))
    fun accept(c: Long) {
        if (!any) { any = true; top = c; bits.fill(0); set(c); return }
        if (java.lang.Long.compareUnsigned(c, top) > 0) {
            val delta = c - top
            if (java.lang.Long.compareUnsigned(delta, SIZE) >= 0) bits.fill(0) else {
                var i = 1L
                while (java.lang.Long.compareUnsigned(i, delta) <= 0) { clear(top + i); i++ }
            }
            top = c
        }
        set(c)
    }
    private fun slot(c: Long) = (java.lang.Long.remainderUnsigned(c, SIZE) / 64).toInt()
    private fun shift(c: Long) = (java.lang.Long.remainderUnsigned(c, 64)).toInt()
    private fun bit(c: Long) = (bits[slot(c)] ushr shift(c)) and 1L == 1L
    private fun set(c: Long) { bits[slot(c)] = bits[slot(c)] or (1L shl shift(c)) }
    private fun clear(c: Long) { bits[slot(c)] = bits[slot(c)] and (1L shl shift(c)).inv() }
}
