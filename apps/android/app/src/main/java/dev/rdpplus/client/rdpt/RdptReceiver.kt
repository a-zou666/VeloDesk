package dev.rdpplus.client.rdpt

/** Reorder-tolerant loss accounting; identical to rdpplus::rdpt::LossWindow. */
internal class LossWindow {
    companion object { const val REORDER = 8L; private const val SLOTS = 4096 }
    private val slots = LongArray(SLOTS) { -1 }
    private var hi = -1L
    private var final = -1L
    private var received = 0L; private var lost = 0L; private var runs = 0L
    private var previousLost = false
    fun add(raw: Long) {
        val seq = if (hi < 0) { final = raw - 1; raw } else hi + (raw - (hi and 0xFFFFFFFFL)).toInt()
        if (seq <= final) return
        slots[(seq % SLOTS).toInt()] = seq
        if (seq > hi) hi = seq
        while (final < hi - REORDER) {
            final++
            if (slots[(final % SLOTS).toInt()] == final) { received++; previousLost = false }
            else { lost++; if (!previousLost) runs++; previousLost = true }
        }
    }
    data class Counts(val received: Long, val lost: Long, val runs: Long)
    fun take(): Counts = Counts(received, lost, runs).also { received = 0; lost = 0; runs = 0 }
}

/**
 * RDPT receiver; the same behaviour as core/include/rdpplus/rdpt/receiver.hpp. Rebuilds frames from
 * any k shards per block, hands them out in order, gives a frame up 250 ms after its first shard,
 * then waits for a key frame. Call [feedback] every 10 ms and send the result to the sender.
 */
internal class RdptReceiver(private val session: Long) {
    companion object {
        const val GIVE_UP_US = 250_000L
        const val RFI_TIMEOUT_US = 500_000L
        const val STALE_QUEUE_MS = 180
    }
    class Frame(val id: Long, val key: Boolean, val data: ByteArray, val captureMs: Long, val recovery: Boolean = false)
    private class Block(val k: Int) { var shards: Array<ByteArray?>? = arrayOfNulls(ReedSolomon.MAX_SHARDS); var count = 0; var done = false; var data: Array<ByteArray>? = null }
    private class Pending(val size: Long, val layout: RdptWire.Layout, val key: Boolean, val recovery: Boolean, val captureMs: Long, val firstUs: Long) {
        var lastUs = firstUs; var done = false; var data: ByteArray? = null
        val blocks = layout.ks.map { Block(it) }
    }
    private val frames = java.util.TreeMap<Long, Pending>()
    private val loss = LossWindow()
    private var next = 0L; private var feedbackSeq = 0L; private var lastDelivered = 0L
    private var started = false; private var deliveredAny = false
    @Volatile var rfiEnabled = false
    @Volatile var rttMs = 60.0
    private var queueDelayMs = 0
    var keyNeeded = true; private set
    var recoveryNeeded = false; private set
    private var recoveryRequestedAt = 0L
    var recoveredShards = 0L; private set
    var droppedFrames = 0L; private set

    /** Excess one-way delay measured by RdptLink's clock-offset-independent QueueDelay. */
    fun setQueueDelay(delayMs: Int) { queueDelayMs = delayMs.coerceAtLeast(0) }
    fun resetPathDelay() { queueDelayMs = 0 }

    fun onPacket(nowUs: Long, p: ByteArray, n: Int = p.size, countLoss: Boolean = true): List<Frame> {
        val out = ArrayList<Frame>()
        val h = RdptWire.decodeShard(p, n) ?: return out
        if (h.session != session) return out
        if (countLoss) loss.add(h.seq)
        if (!started) { started = true; next = h.frame }
        // A dependent frame may arrive first and be dropped. The earlier IDR remains usable
        // until we deliver the first picture, even after discarding those early P frames.
        if (!deliveredAny && h.key && h.frame < next) next = h.frame
        if (h.frame < next) return out
        var pf = frames[h.frame]
        if (pf == null) {
            val lay = RdptWire.layout(h.size) ?: return out
            if (lay.ks.size != h.blocks || lay.shardLen != h.len) return out
            pf = Pending(h.size, lay, h.key, h.recovery, h.captureMs, nowUs); frames[h.frame] = pf
        }
        if (pf.done || h.block !in pf.blocks.indices || h.k != pf.layout.ks[h.block]) { deliver(nowUs, out); return out }
        val b = pf.blocks[h.block]
        val shards = b.shards
        if (!b.done && shards != null && shards[h.index] == null) {
            pf.lastUs = nowUs
            shards[h.index] = p.copyOfRange(RdptWire.SHARD_HEADER_SIZE, RdptWire.SHARD_HEADER_SIZE + h.len)
            if (++b.count >= h.k) complete(pf, b)
        }
        if (!pf.done && pf.blocks.all { it.done }) assemble(pf)
        deliver(nowUs, out)
        return out
    }
    fun poll(nowUs: Long): List<Frame> = ArrayList<Frame>().also { deliver(nowUs, it) }
    fun requireKey() { keyNeeded = true; recoveryNeeded = false; recoveryRequestedAt = 0L }

    fun feedback(nowUs: Long): RdptWire.Feedback {
        val c = loss.take()
        val nacks = ArrayList<RdptWire.Nack>()
        val hi = if (frames.isEmpty()) next else frames.lastKey()
        val settleUs = (rttMs * 250.0).toLong().coerceIn(5_000L, 40_000L)
        for ((id, pf) in frames) {
            if (pf.done || isUseless(pf) || nacks.size >= RdptWire.MAX_NACKS) continue
            val waitUs = if (id < hi) 2000L else if (pf.key && keyNeeded) settleUs else 5000L
            if (nowUs - pf.lastUs < waitUs) continue
            pf.blocks.forEachIndexed { i, b -> if (!b.done && nacks.size < RdptWire.MAX_NACKS) nacks.add(RdptWire.Nack(id, i, minOf(b.count, 254))) }
        }
        if (!keyNeeded && !recoveryNeeded) {
            var id = next
            while (id < hi && nacks.size < RdptWire.MAX_NACKS) { if (!frames.containsKey(id)) nacks.add(RdptWire.Nack(id, RdptWire.WHOLE_FRAME, 0)); id++ }
        }
        return RdptWire.Feedback(
            session, feedbackSeq++, c.received, c.lost, c.runs,
            keyNeeded, nacks, 0,
            rfiEnabled && recoveryNeeded && !keyNeeded && deliveredAny, rfiEnabled && deliveredAny && !keyNeeded, lastDelivered
        )
    }

    private fun complete(pf: Pending, b: Block) {
        val shards = b.shards ?: return
        val had = (0 until b.k).count { shards[it] != null }
        val data = ReedSolomon.recover(b.k, pf.layout.shardLen, shards) ?: return
        recoveredShards += b.k - had
        b.data = data; b.done = true; b.shards = null
    }
    private fun assemble(pf: Pending) {
        val out = ByteArray(pf.size.toInt())
        var at = 0
        for (b in pf.blocks) for (s in b.data!!) { val n = minOf(s.size, out.size - at); if (n > 0) { s.copyInto(out, at, 0, n); at += n } }
        pf.data = out; pf.done = true
        pf.blocks.forEach { it.data = null }
    }
    private fun isUseless(pf: Pending) = (keyNeeded && !pf.key) || (recoveryNeeded && !pf.key && !pf.recovery)
    private fun isStale(pf: Pending) = deliveredAny && pf.done && !pf.key && !pf.recovery && queueDelayMs > STALE_QUEUE_MS
    private fun drop(id: Long) { frames.remove(id); next = id + 1 }
    private fun effectiveGiveUpUs(): Long =
        if (rfiEnabled && deliveredAny) ((rttMs * 2200.0).toLong() + 40_000L).coerceIn(120_000L, 450_000L) else GIVE_UP_US
    private fun requestRepair(nowUs: Long) {
        if (rfiEnabled && deliveredAny && !keyNeeded) {
            recoveryNeeded = true
            if (recoveryRequestedAt == 0L) recoveryRequestedAt = nowUs
        } else {
            keyNeeded = true
        }
    }
    private fun deliver(nowUs: Long, out: MutableList<Frame>) {
        val limitUs = effectiveGiveUpUs()
        if (recoveryNeeded && !keyNeeded && recoveryRequestedAt > 0L && nowUs - recoveryRequestedAt > RFI_TIMEOUT_US) {
            requireKey()
        }
        while (true) {
            val pf = frames[next]
            // Skip the broken chain immediately when a complete replacement is available.
            // An RFI frame is usable only with the reference we asked the encoder to keep.
            if ((pf == null || !pf.done || isUseless(pf)) && frames.isNotEmpty() && frames.lastKey() > next) {
                val ready = frames.entries.firstOrNull { (_, candidate) ->
                    candidate.done && !isStale(candidate) &&
                        (candidate.key || (recoveryNeeded && !keyNeeded && candidate.recovery))
                }
                if (ready != null) {
                    droppedFrames += ready.key - next
                    next = ready.key
                    frames.headMap(next).clear()
                    continue
                }
            }
            if (pf != null) {
                if (isUseless(pf)) { droppedFrames++; drop(next); continue }
                if (pf.done) {
                    if (isStale(pf)) {
                        requestRepair(nowUs)
                        droppedFrames++
                        drop(next)
                        continue
                    }
                    if (pf.key || pf.recovery) { keyNeeded = false; recoveryNeeded = false; recoveryRequestedAt = 0L }
                    out.add(Frame(next, pf.key, pf.data!!, pf.captureMs, pf.recovery)); deliveredAny = true; lastDelivered = next; drop(next); continue
                }
                // Dependent P frames can arrive while a large first key is still in flight.
                // They cannot be decoded before this key, so their presence must not cancel
                // the key-frame progress window. Only a complete replacement can bypass it.
                val progressing = (pf.key || pf.recovery) && (keyNeeded || recoveryNeeded) &&
                    nowUs - pf.firstUs < 1_000_000L && nowUs - pf.lastUs <= limitUs
                if (!progressing && nowUs - pf.firstUs > limitUs) { requestRepair(nowUs); droppedFrames++; drop(next); continue }
                return
            }
            val later = frames.higherEntry(next)
            if (later != null && nowUs - later.value.firstUs > limitUs) {
                requestRepair(nowUs)
                droppedFrames += later.key - next
                next = later.key
                continue
            }
            return
        }
    }
}
