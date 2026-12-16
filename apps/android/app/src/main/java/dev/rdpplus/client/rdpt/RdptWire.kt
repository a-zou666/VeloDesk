package dev.rdpplus.client.rdpt

/** RDPT datagram format; see core/include/rdpplus/rdpt/wire.hpp for the byte layout. */
internal object RdptWire {
    const val MAGIC = 0x5452
    const val VERSION = 1
    const val SHARD = 1
    const val FEEDBACK = 2
    const val PING = 3
    const val PONG = 4
    const val WINDOW_PARITY = 5
    const val COMMON_SIZE = 12
    const val SHARD_HEADER_SIZE = 32
    const val FEEDBACK_HEADER_SIZE = 28
    const val NACK_SIZE = 8
    const val MAX_NACKS = 64
    const val WHOLE_FRAME = 0xFF
    const val MAX_SHARD_PAYLOAD = 1100
    const val MAX_DATA_SHARDS_PER_BLOCK = 64
    const val VIDEO_HEADER_SIZE = 8

    fun get(p: ByteArray, at: Int, n: Int): Long { var v = 0L; for (i in 0 until n) v = v or ((p[at + i].toLong() and 0xFF) shl (8 * i)); return v }
    fun put(out: java.io.ByteArrayOutputStream, v: Long, n: Int) { for (i in 0 until n) out.write(((v shr (8 * i)) and 0xFF).toInt()) }

    data class Layout(val shardLen: Int, val ks: IntArray) {
        val shards get() = ks.sum()
        fun firstShard(block: Int) = (0 until block).sumOf { ks[it] }
    }
    fun layout(size: Long): Layout? {
        if (size <= 0) return null
        val n = ((size + MAX_SHARD_PAYLOAD - 1) / MAX_SHARD_PAYLOAD).toInt()
        val blocks = (n + MAX_DATA_SHARDS_PER_BLOCK - 1) / MAX_DATA_SHARDS_PER_BLOCK
        if (blocks > 255) return null
        return Layout(((size + n - 1) / n).toInt(), IntArray(blocks) { n / blocks + if (it < n % blocks) 1 else 0 })
    }

    data class ShardHeader(val session: Long, val seq: Long, val frame: Long, val size: Long, val captureMs: Long,
                           val block: Int, val blocks: Int, val k: Int, val index: Int, val flags: Int, val len: Int) {
        val key get() = flags and 1 != 0
        val recovery get() = flags and 2 != 0
        val droppable get() = flags and 4 != 0
        val gdr get() = flags and 8 != 0
    }
    fun type(p: ByteArray, n: Int): Int? {
        if (n < COMMON_SIZE || get(p, 0, 2).toInt() != MAGIC || (p[2].toInt() and 0xFF) != VERSION) return null
        val t = p[3].toInt() and 0xFF
        return if (t in 1..5) t else null
    }
    fun decodeShard(p: ByteArray, n: Int): ShardHeader? {
        if (type(p, n) != SHARD || n < SHARD_HEADER_SIZE) return null
        val h = ShardHeader(get(p, 4, 4), get(p, 8, 4), get(p, 12, 4), get(p, 16, 4), get(p, 20, 4),
            p[24].toInt() and 0xFF, p[25].toInt() and 0xFF, p[26].toInt() and 0xFF, p[27].toInt() and 0xFF, p[28].toInt() and 0xFF, get(p, 30, 2).toInt())
        if (n != SHARD_HEADER_SIZE + h.len || h.len <= 0 || h.blocks <= 0 ||
            h.k <= 0 || h.k > MAX_DATA_SHARDS_PER_BLOCK || h.block >= h.blocks || h.index == 255) return null
        return h
    }
    fun encodeShard(h: ShardHeader, shard: ByteArray): ByteArray {
        val o = java.io.ByteArrayOutputStream(SHARD_HEADER_SIZE + h.len)
        common(o, SHARD, h.session, h.seq)
        put(o, h.frame, 4); put(o, h.size, 4); put(o, h.captureMs, 4)
        put(o, h.block.toLong(), 1); put(o, h.blocks.toLong(), 1); put(o, h.k.toLong(), 1); put(o, h.index.toLong(), 1)
        put(o, h.flags.toLong(), 1); put(o, 0, 1); put(o, h.len.toLong(), 2)
        o.write(shard, 0, h.len)
        return o.toByteArray()
    }

    data class Nack(val frame: Long, val block: Int, val have: Int)
    /** [delayMs]: queueing delay measured by the receiver (QueueDelay), read by the sender's rate control. */
    data class Feedback(
        val session: Long, val seq: Long, val received: Long, val lost: Long, val runs: Long,
        val keyRequest: Boolean, val nacks: List<Nack>, val delayMs: Int = 0,
        val refInvalid: Boolean = false, val hasAck: Boolean = false, val ackFrame: Long = 0L,
        val hasDelivery: Boolean = false, val deliveredBytes: Long = 0L, val deliveryWindowMs: Int = 0
    )
    fun encodeFeedback(f: Feedback): ByteArray {
        val count = minOf(f.nacks.size, MAX_NACKS)
        val flags = (if (f.keyRequest) 1 else 0) or (if (f.hasAck) 2 else 0) or (if (f.refInvalid) 4 else 0) or (if (f.hasDelivery) 8 else 0)
        val o = java.io.ByteArrayOutputStream(FEEDBACK_HEADER_SIZE + count * NACK_SIZE + (if (f.hasAck) 4 else 0) + (if (f.hasDelivery) 6 else 0))
        common(o, FEEDBACK, f.session, f.seq)
        put(o, f.received, 4); put(o, f.lost, 4); put(o, f.runs, 4)
        put(o, flags.toLong(), 1); put(o, count.toLong(), 1); put(o, f.delayMs.coerceIn(0, 65535).toLong(), 2)
        for (i in 0 until count) { val n = f.nacks[i]; put(o, n.frame, 4); put(o, n.block.toLong(), 1); put(o, n.have.toLong(), 1); put(o, 0, 2) }
        if (f.hasAck) put(o, f.ackFrame, 4)
        if (f.hasDelivery) { put(o, f.deliveredBytes, 4); put(o, f.deliveryWindowMs.toLong(), 2) }
        return o.toByteArray()
    }
    fun decodeFeedback(p: ByteArray, n: Int): Feedback? {
        if (type(p, n) != FEEDBACK || n < FEEDBACK_HEADER_SIZE) return null
        val flags = p[24].toInt() and 0xFF
        val hasAck = flags and 2 != 0
        val hasDelivery = flags and 8 != 0
        val count = p[25].toInt() and 0xFF
        val expected = FEEDBACK_HEADER_SIZE + count * NACK_SIZE + (if (hasAck) 4 else 0) + (if (hasDelivery) 6 else 0)
        if (count > MAX_NACKS || n != expected) return null
        val nacks = (0 until count).map { val at = FEEDBACK_HEADER_SIZE + it * NACK_SIZE; Nack(get(p, at, 4), p[at + 4].toInt() and 0xFF, p[at + 5].toInt() and 0xFF) }
        val ackFrame = if (hasAck) get(p, FEEDBACK_HEADER_SIZE + count * NACK_SIZE, 4) else 0L
        val deliveryAt = FEEDBACK_HEADER_SIZE + count * NACK_SIZE + if (hasAck) 4 else 0
        return Feedback(get(p, 4, 4), get(p, 8, 4), get(p, 12, 4), get(p, 16, 4), get(p, 20, 4),
            flags and 1 != 0, nacks, get(p, 26, 2).toInt(), flags and 4 != 0, hasAck, ackFrame, hasDelivery, if (hasDelivery) get(p, deliveryAt, 4) else 0L, if (hasDelivery) get(p, deliveryAt + 4, 2).toInt() else 0)
    }
    /** PING / PONG: + u32 sender clock in microseconds, echoed unchanged. */
    fun encodePing(type: Int, session: Long, seq: Long, timeUs: Long): ByteArray {
        val o = java.io.ByteArrayOutputStream(COMMON_SIZE + 4)
        common(o, type, session, seq); put(o, timeUs and 0xFFFFFFFFL, 4)
        return o.toByteArray()
    }
    /** Video frame payload: u16 width | u16 height | u8 flags (bit0 key) | 3 x 0 | H.264 Annex B. */
    data class VideoHeader(val width: Int, val height: Int, val key: Boolean, val codec: Int = 0)
    fun decodeVideoHeader(p: ByteArray): VideoHeader? {
        if (p.size <= VIDEO_HEADER_SIZE) return null
        val h = VideoHeader(get(p, 0, 2).toInt(), get(p, 2, 2).toInt(), p[4].toInt() and 1 != 0, p[5].toInt() and 0xFF)
        return if (h.width > 0 && h.height > 0) h else null
    }
    data class WindowParityHeader(val session: Long, val seq: Long, val baseSeq: Long, val windowLen: Int, val payloadLen: Int, val seed: Long, val parity: ByteArray)
    fun decodeWindowParity(p: ByteArray, n: Int): WindowParityHeader? {
        if (type(p,n) != WINDOW_PARITY || n < 24) return null
        val w=get(p,16,2).toInt(); val len=get(p,18,2).toInt()
        if (w !in 1..64 || len !in 1..1150 || n != 24+len) return null
        return WindowParityHeader(get(p,4,4),get(p,8,4),get(p,12,4),w,len,get(p,20,4),p.copyOfRange(24,n))
    }
    fun encodeWindowParity(h: WindowParityHeader): ByteArray {
        require(h.windowLen in 1..64 && h.payloadLen in 1..1150 && h.parity.size >= h.payloadLen)
        return java.io.ByteArrayOutputStream(24+h.payloadLen).also { o -> common(o,WINDOW_PARITY,h.session,h.seq); put(o,h.baseSeq,4); put(o,h.windowLen.toLong(),2); put(o,h.payloadLen.toLong(),2); put(o,h.seed,4); o.write(h.parity,0,h.payloadLen) }.toByteArray()
    }
    private fun common(o: java.io.ByteArrayOutputStream, type: Int, session: Long, seq: Long) {
        put(o, MAGIC.toLong(), 2); put(o, VERSION.toLong(), 1); put(o, type.toLong(), 1); put(o, session, 4); put(o, seq, 4)
    }
}
