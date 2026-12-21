package dev.rdpplus.client

import java.nio.ByteBuffer
import java.nio.ByteOrder

object Wire {
    const val WELCOME = 1; const val MOVE = 2; const val BUTTON = 3
    const val WHEEL = 4; const val KEY = 5; const val RELEASE_ALL = 6
    const val CURSOR = 7; const val PING = 8; const val PONG = 9
    const val TEXT = 10
    // Host capability bit 4 permits CURSOR_SUBSCRIBE; only subscribers receive CURSOR_IMAGE.
    const val CURSOR_IMAGE = 11; const val CURSOR_SUBSCRIBE = 12
    const val POINTER = 13
    const val TOUCH = 14
    const val TOUCH_UPDATE = 0
    const val TOUCH_DOWN = 1
    const val TOUCH_UP = 2
    const val TOUCH_CANCEL = 3
    /** Captured pointer deltas; games read these as raw mouse input. */
    const val RELATIVE_MOVE = 15
    /** 0 = absolute positioning, 1 = relative input. */
    const val MOUSE_MODE = 16
    /** Ask a capable host which build is serving this session. */
    const val HOST_INFO_REQUEST = 17
    const val HOST_INFO = 18
    const val CAPABILITY_POINTER = 16
    /** Video over RDPT, the host's own UDP transport (rdpt/RdptVideo.kt). */
    const val CAPABILITY_RDPT = 64
    const val CAPABILITY_TOUCH = 128
    const val CAPABILITY_CURSOR_IMAGES = 4
    const val CAPABILITY_TEXT_EDITABLE = 256
    /** The host accepts RELATIVE_MOVE / MOUSE_MODE. */
    const val CAPABILITY_RELATIVE_MOUSE = 512
    /** The host answers HOST_INFO_REQUEST with its build string. */
    const val CAPABILITY_HOST_INFO = 1024
    /** The host cursor is locked by a game or another relative-input application. */
    const val CAPABILITY_CURSOR_LOCKED = 2048
    private val sizes = mapOf(1 to 8, 2 to 8, 3 to 10, 4 to 16, 5 to 4, 6 to 0, 7 to 20, 8 to 8, 9 to 8, 12 to 0, 13 to 16, 15 to 8, 16 to 1, 17 to 0)
    fun payload(size: Int) = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN)
    fun encode(type: Int, epoch: Long, seq: Long, payload: ByteArray): ByteBuffer {
        require(validSize(type, payload.size))
        return ByteBuffer.allocate(24 + payload.size).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(0x31504452); put(1); put(type.toByte()); putShort(payload.size.toShort())
            putLong(epoch); putLong(seq); put(payload); flip()
        }
    }
    data class Message(val type: Int, val epoch: Long, val seq: Long, val payload: ByteBuffer)
    fun decode(source: ByteBuffer): Message? {
        val b = source.slice().order(ByteOrder.LITTLE_ENDIAN)
        if (b.remaining() < 24 || b.int != 0x31504452 || b.get().toInt() != 1) return null
        val type = b.get().toInt() and 255; val size = b.short.toInt() and 65535
        val epoch = b.long; val seq = b.long
        if (!validSize(type, size) || b.remaining() != size) return null
        return Message(type, epoch, seq, b.slice().order(ByteOrder.LITTLE_ENDIAN))
    }
    private fun validSize(type: Int, size: Int) = when (type) {
        TEXT -> size in 2..4096 && size % 2 == 0
        CURSOR_IMAGE -> size in CursorImages.HEADER..4096
        TOUCH -> size in 13..121 && (size - 1) % 12 == 0
        HOST_INFO -> size in 1..196
        else -> size == sizes[type]
    }
    fun textPayloads(text: String): List<ByteArray> {
        // Code-point chunks never split an emoji's UTF-16 surrogate pair.
        val out = mutableListOf<ByteArray>(); val chunk = StringBuilder()
        var i = 0
        while (i < text.length) {
            val codePoint = Character.codePointAt(text, i)
            val count = Character.charCount(codePoint)
            require(codePoint != 0 && codePoint !in 0xd800..0xdfff)
            if (chunk.length + count > 2048) { out += chunk.toString().toByteArray(Charsets.UTF_16LE); chunk.clear() }
            chunk.appendCodePoint(codePoint); i += count
        }
        if (chunk.isNotEmpty()) out += chunk.toString().toByteArray(Charsets.UTF_16LE)
        return out
    }
}
