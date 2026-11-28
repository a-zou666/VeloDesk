package dev.rdpplus.client

import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Reassembles host cursor images (see core/include/rdpplus/cursor_image.hpp).
 * The bounded insertion-order cache mirrors the host, which only sends a full
 * image for ids it has not sent before; the ordered channel keeps both in step.
 */
class CursorImages {
    /** Premultiplied RGBA, the in-memory layout of Bitmap.Config.ARGB_8888. */
    class Image(val id: Long, val width: Int, val height: Int, val hotX: Int, val hotY: Int, val scaleQ10: Int, val rgba: ByteArray)
    sealed class Result {
        /** `image == null` returns to the built-in shapes. */
        class Selected(val image: Image?) : Result()
        object Pending : Result()
        class Invalid(val reason: String) : Result()
    }
    private val cache = object : LinkedHashMap<Long, Image>() {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<Long, Image>?) = size > CACHE
    }
    private var pending: Header? = null
    private var data = ByteArray(0)
    private var filled = 0
    private var nextChunk = 0

    private data class Header(val id: Long, val width: Int, val height: Int, val hotX: Int, val hotY: Int, val scaleQ10: Int, val chunks: Int)

    fun accept(source: ByteBuffer): Result {
        val b = source.slice().order(ByteOrder.LITTLE_ENDIAN)
        if (b.remaining() < HEADER) return invalid("short")
        val id = b.int.toLong() and 0xffffffffL
        val width = b.short.toInt() and 0xffff; val height = b.short.toInt() and 0xffff
        val hotX = b.short.toInt() and 0xffff; val hotY = b.short.toInt() and 0xffff
        val scale = b.short.toInt() and 0xffff
        val chunk = b.short.toInt() and 0xffff; val chunks = b.short.toInt() and 0xffff
        if (chunks == 0) {
            pending = null
            if (width != 0 || height != 0 || hotX != 0 || hotY != 0 || scale != 0 || chunk != 0 || b.hasRemaining()) return invalid("select")
            if (id == 0L) return Result.Selected(null)
            return cache[id]?.let { Result.Selected(it) } ?: invalid("unknown")
        }
        val header = Header(id, width, height, hotX, hotY, scale, chunks)
        val size = width * height * 4
        if (id == 0L || width !in 1..MAX_SIDE || height !in 1..MAX_SIDE || hotX >= width || hotY >= height ||
            scale !in 64..8192 || chunks != (size + CHUNK - 1) / CHUNK) return invalid("header")
        if (chunk == 0) { pending = header; data = ByteArray(size); filled = 0; nextChunk = 0 }
        if (pending != header || chunk != nextChunk) return invalid("order")
        val expected = minOf(CHUNK, size - filled)
        if (b.remaining() != expected) return invalid("length")
        b.get(data, filled, expected); filled += expected; nextChunk++
        if (nextChunk < chunks) return Result.Pending
        pending = null
        // Wire pixels are BGRA; swap to RGBA and keep premultiplication valid.
        val rgba = ByteArray(size)
        for (i in 0 until size step 4) {
            val a = data[i + 3].toInt() and 255
            rgba[i] = minOf(data[i + 2].toInt() and 255, a).toByte()
            rgba[i + 1] = minOf(data[i + 1].toInt() and 255, a).toByte()
            rgba[i + 2] = minOf(data[i].toInt() and 255, a).toByte()
            rgba[i + 3] = a.toByte()
        }
        val image = Image(id, width, height, hotX, hotY, scale, rgba)
        cache[id] = image
        return Result.Selected(image)
    }
    fun clear() { cache.clear(); pending = null }
    private fun invalid(reason: String): Result { pending = null; return Result.Invalid(reason) }

    companion object {
        const val HEADER = 18
        const val CHUNK = 4096 - HEADER
        const val MAX_SIDE = 64
        const val CACHE = 64
    }
}
