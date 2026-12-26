package dev.rdpplus.client.rdpt

/** Reorder-tolerant loss accounting; identical to rdpplus::rdpt::LossWindow. */
internal class LossWindow {
    companion object { const val REORDER = 8L; private const val SLOTS = 4096 }
    private val slots = LongArray(SLOTS) { -1 }
    private var hi = -1L
    private var final = -1L
    private var received = 0L; private var lost = 0L; private var runs = 0L
    private var previousLost = false
    fun add(raw: Long): Boolean {
        // Leave room for a delayed original just before a startup u32 wrap.
        val seq = if (hi < 0) ((1L shl 32) + raw).also { final = it - 1 }
                  else hi + (raw - (hi and 0xFFFFFFFFL)).toInt()
        if (seq < 0 || seq <= hi - SLOTS || slots[(seq % SLOTS).toInt()] == seq) return false
        if (hi >= 0 && seq > hi + SLOTS - REORDER) {
            while (final < hi) closeOne()
            lost += seq - hi - REORDER
            if (!previousLost) runs++
            previousLost = true
            final = seq - REORDER
        }
        // A late original counts once toward throughput even after loss was finalized.
        slots[(seq % SLOTS).toInt()] = seq
        if (seq > hi) hi = seq
        while (final < hi - REORDER) closeOne()
        return true
    }
    private fun closeOne() {
        final++
        if (slots[(final % SLOTS).toInt()] == final) {
            received++
            previousLost = false
        } else {
            lost++
            if (!previousLost) runs++
            previousLost = true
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
        // Reserve the complete padded payload on the first shard. Even a maximum
        // wire frame fits, while sparse frames cannot each grow to that size.
        const val MAX_PENDING_BYTES = 24L * 1024 * 1024
        const val MAX_PENDING_FRAMES = 64
        private fun wrapDiff(a: Long, b: Long): Long = (a - b).toInt().toLong()
        private fun wrapBefore(a: Long, b: Long): Boolean = wrapDiff(a, b) < 0
    }
    class Frame(
        val id: Long,
        val key: Boolean,
        val data: ByteArray,
        val captureMs: Long,
        val recovery: Boolean = false,
        val droppable: Boolean = false,
        val finalStatic: Boolean = false
    )
    private class Block(val k: Int) { var shards: Array<ByteArray?>? = arrayOfNulls(ReedSolomon.MAX_SHARDS); var count = 0; var done = false; var data: Array<ByteArray>? = null }
    private class Pending(h: RdptWire.ShardHeader, val layout: RdptWire.Layout, val firstUs: Long) {
        val size = h.size
        val flags = h.flags
        val key = h.key
        val recovery = h.recovery
        val droppable = h.droppable
        val finalStatic = h.finalStatic
        val captureMs = h.captureMs
        var lastUs = firstUs; var done = false; var data: ByteArray? = null
        val reservedBytes = layout.shards.toLong() * layout.shardLen
        val blocks = arrayOfNulls<Block>(layout.ks.size)
        var completeBlocks = 0
    }
    private val frames = java.util.TreeMap<Long, Pending>()
    private var pendingBytes = 0L
    private val loss = LossWindow()
    private var next = 0L; private var feedbackSeq = 0L; private var lastDelivered = 0L
    private var started = false; private var deliveredAny = false
    @Volatile var rfiEnabled = false
    @Volatile var rttMs = 60.0
    @Volatile var deliveryEnabled = false
    @Volatile var decackEnabled = false
    @Volatile var idleEnabled = false
    @Volatile private var decodedFrame: Long? = null
    @Volatile private var idleEpoch: Long? = null
    @Volatile var jitterMs = 0
        set(value) { field = value.coerceIn(0, 1000) }
    private var queueDelayMs = 0
    private var staleQueueSinceUs = 0L
    var keyNeeded = true; private set
    var recoveryNeeded = false; private set
    private var recoveryRequestedAt = 0L
    var recoveredShards = 0L; private set
    var droppedFrames = 0L; private set
    var t1Dropped = 0L; private set
    private var deliveredBytes = 0L
    private var keyResetRequested = false
    private var deliveryWindowStartUs = 0L
    private var deliveryWindowStarted = false

    /** Excess one-way delay measured by RdptLink's clock-offset-independent QueueDelay. */
    @Synchronized fun setQueueDelay(delayMs: Int) { queueDelayMs = delayMs.coerceAtLeast(0); if (queueDelayMs <= effectiveStaleQueueMs()) staleQueueSinceUs = 0L }
    @Synchronized fun resetPathDelay() { queueDelayMs = 0; staleQueueSinceUs = 0L }
    @Synchronized fun setNegotiated(answer: RdptControl.Answer) {
        rfiEnabled = answer.rfi; deliveryEnabled = answer.deliv; decackEnabled = answer.decack; idleEnabled = answer.idle && answer.decack
    }

    @Synchronized fun onPacket(nowUs: Long, p: ByteArray, n: Int = p.size, countLoss: Boolean = true): List<Frame> {
        val out = ArrayList<Frame>()
        val h = RdptWire.decodeShard(p, n, idleEnabled) ?: return out
        if (h.session != session) return out
        val frameId = if (!started) h.frame else next + wrapDiff(h.frame, next)
        val pending = frames[frameId]
        if (pending != null && (pending.size != h.size || pending.flags != h.flags)) return out
        val layout = pending?.layout ?: RdptWire.layout(h.size) ?: return out
        if (layout.ks.size != h.blocks || layout.shardLen != h.len || layout.ks[h.block] != h.k) return out

        // Only valid originals advance the loss bitmap. A synthetic repair does
        // not consume the sequence number of a later on-wire original.
        if (countLoss && loss.add(h.seq) && deliveryEnabled) {
            if (!deliveryWindowStarted) { deliveryWindowStartUs = nowUs; deliveryWindowStarted = true }
            deliveredBytes = (deliveredBytes + h.len).coerceAtMost(0xFFFFFFFFL)
        }
        if (!started) { started = true; next = frameId }
        if (!deliveredAny && !keyResetRequested && h.key && wrapBefore(frameId, next)) next = frameId
        if (wrapBefore(frameId, next)) return out
        val pf = pending ?: Pending(h, layout, nowUs).also { incoming ->
            while (frames.size >= MAX_PENDING_FRAMES || pendingBytes + incoming.reservedBytes > MAX_PENDING_BYTES) {
                // Discard the oldest broken dependency chain. Advance past missing
                // IDs too, so a late shard cannot immediately reclaim its budget.
                val oldest = minOf(frameId, frames.firstKey())
                droppedFrames += oldest - next + 1
                drop(oldest)
                requireKey()
                if (oldest == frameId) return out
            }
            frames[frameId] = incoming
            pendingBytes += incoming.reservedBytes
        }
        if (pf.done) { deliver(nowUs, out); return out }
        val b = pf.blocks[h.block] ?: Block(h.k).also { pf.blocks[h.block] = it }
        val shards = b.shards
        if (!b.done && shards != null && shards[h.index] == null) {
            pf.lastUs = nowUs
            shards[h.index] = p.copyOfRange(RdptWire.SHARD_HEADER_SIZE, RdptWire.SHARD_HEADER_SIZE + h.len)
            if (++b.count >= h.k) complete(pf, b)
        }
        if (pf.completeBlocks == pf.blocks.size) assemble(pf)
        deliver(nowUs, out)
        return out
    }
    @Synchronized fun poll(nowUs: Long): List<Frame> = ArrayList<Frame>().also { deliver(nowUs, it) }
    @Synchronized fun recoveryPending() = keyNeeded || recoveryNeeded || frames.isNotEmpty()
    @Synchronized fun requireKey() { keyResetRequested = true; keyNeeded = true; recoveryNeeded = false; recoveryRequestedAt = 0L }

    @Synchronized fun feedback(nowUs: Long): RdptWire.Feedback {
        val c = loss.take()
        val nacks = ArrayList<RdptWire.Nack>()
        val hi = if (frames.isEmpty()) next else frames.lastKey()
        val settleUs = (rttMs * 250.0).toLong().coerceIn(5_000L, 40_000L)
        for ((id, pf) in frames) {
            if (pf.done || isUseless(pf) || nacks.size >= RdptWire.MAX_NACKS) continue
            if (pf.droppable && (nowUs - pf.firstUs > 15_000L || id < hi)) continue
            val waitUs = if (id < hi) 2000L else if (pf.key && keyNeeded) settleUs else 5000L
            if (nowUs - pf.lastUs < waitUs) continue
            for ((i, block) in pf.blocks.withIndex()) {
                if (nacks.size >= RdptWire.MAX_NACKS) break
                if (block?.done != true) nacks.add(RdptWire.Nack(id, i, block?.count ?: 0))
            }
        }
        if (!keyNeeded && !recoveryNeeded) {
            var id = next
            while (id < hi && nacks.size < RdptWire.MAX_NACKS) { if (!frames.containsKey(id)) nacks.add(RdptWire.Nack(id, RdptWire.WHOLE_FRAME, 0)); id++ }
        }
        val duration = if (!deliveryWindowStarted) 1 else ((nowUs - deliveryWindowStartUs) / 1000L).coerceIn(1,65535).toInt()
        val refInvalid = rfiEnabled && recoveryNeeded && !keyNeeded && deliveredAny
        val decoded = decodedFrame.takeIf { decackEnabled }
        val epoch = idleEpoch.takeIf { idleEnabled && decoded != null && !keyNeeded && !refInvalid }
        return RdptWire.Feedback(
            session, feedbackSeq++, c.received, c.lost, c.runs, keyNeeded, nacks,
            refInvalid = refInvalid, hasAck = rfiEnabled && deliveredAny && !keyNeeded,
            ackFrame = lastDelivered and 0xFFFFFFFFL,
            hasDelivery = deliveryEnabled, deliveredBytes = if (deliveryEnabled) deliveredBytes else 0L,
            deliveryWindowMs = if (deliveryEnabled) duration else 0,
            hasDecoded = decoded != null, decodedFrame = decoded ?: 0L,
            hasIdle = epoch != null, idleEpoch = epoch ?: 0L
        ).also {
            if (deliveryEnabled) {
                deliveredBytes = 0
                deliveryWindowStartUs = nowUs
                deliveryWindowStarted = true
            }
        }
    }
    @Synchronized fun setDecodedFrame(frame: Long?) {
        if (frame == null || decodedFrame?.let { wrapBefore(frame, it) } != true) decodedFrame = frame
    }
    @Synchronized fun setIdleEpoch(epoch: Long?) { idleEpoch = epoch }

    private fun complete(pf: Pending, b: Block) {
        val shards = b.shards ?: return
        val had = (0 until b.k).count { shards[it] != null }
        val data = ReedSolomon.recover(b.k, pf.layout.shardLen, shards) ?: return
        recoveredShards += b.k - had
        b.data = data; b.done = true; b.shards = null; pf.completeBlocks++
    }
    private fun assemble(pf: Pending) {
        val out = ByteArray(pf.size.toInt())
        var at = 0
        for (b in pf.blocks) for (s in checkNotNull(b).data!!) { val n = minOf(s.size, out.size - at); if (n > 0) { s.copyInto(out, at, 0, n); at += n } }
        pf.data = out; pf.done = true
        pf.blocks.fill(null)
    }
    private fun isUseless(pf: Pending) = (keyNeeded && !pf.key && (!pf.recovery || keyResetRequested)) || (recoveryNeeded && !pf.key && !pf.recovery)
    private fun effectiveStaleQueueMs(): Int = if (deliveryEnabled) (3*jitterMs+120).coerceIn(140,320) else STALE_QUEUE_MS
    private fun isStale(pf: Pending, nowUs: Long): Boolean {
        if (!deliveredAny || !pf.done || pf.key || pf.recovery || queueDelayMs <= effectiveStaleQueueMs()) return false
        if (!deliveryEnabled) return true
        return staleQueueSinceUs != 0L &&
            nowUs - staleQueueSinceUs >= 350_000L &&
            frames.size >= 4
    }
    private fun drop(id: Long) {
        frames.remove(id)?.let { pendingBytes -= it.reservedBytes }
        next = id + 1
    }
    private fun effectiveGiveUpUs(): Long =
        if (rfiEnabled && deliveredAny) ((rttMs * 2200.0).toLong() + 40_000L).coerceIn(120_000L, 450_000L) else GIVE_UP_US
    private fun requestRepair(nowUs: Long) {
        // Only an actual key frame can restore a reference explicitly discarded by the decoder.
        if (keyResetRequested) return
        if (rfiEnabled && deliveredAny) {
            recoveryNeeded = true
            if (recoveryRequestedAt == 0L) recoveryRequestedAt = nowUs
        } else {
            keyNeeded = true
        }
    }
    private fun deliver(nowUs: Long, out: MutableList<Frame>) {
        if (queueDelayMs > effectiveStaleQueueMs()) {
            if (staleQueueSinceUs == 0L) staleQueueSinceUs = nowUs
        } else {
            staleQueueSinceUs = 0L
        }
        val limitUs = effectiveGiveUpUs()
        if (recoveryNeeded && !keyNeeded && recoveryRequestedAt > 0L && nowUs - recoveryRequestedAt > RFI_TIMEOUT_US) {
            keyNeeded = true
        }
        while (true) {
            val pf = frames[next]
            if (pf != null && !pf.done && pf.droppable && frames.lastKey() > next) {
                val waitUs = minOf(25_000L, (rttMs * 500).toLong())
                if (nowUs - pf.firstUs > waitUs ||
                    frames.tailMap(next, false).values.any { it.done && nowUs - it.firstUs > 12_000L }) {
                    t1Dropped++
                    droppedFrames++
                    drop(next)
                    continue
                }
            }
            // Skip the broken chain immediately when a complete replacement is available.
            // An RFI frame is usable only with the reference we asked the encoder to keep.
            if ((pf == null || !pf.done || isUseless(pf)) && frames.isNotEmpty() && frames.lastKey() > next) {
                val ready = frames.entries.firstOrNull { (_, candidate) ->
                    candidate.done && !isStale(candidate, nowUs) &&
                        (candidate.key || (recoveryNeeded && candidate.recovery && !keyResetRequested))
                }
                if (ready != null) {
                    droppedFrames += ready.key - next
                    next = ready.key
                    while (frames.firstKey() < next) pendingBytes -= frames.pollFirstEntry()!!.value.reservedBytes
                    continue
                }
            }
            if (pf != null) {
                if (isUseless(pf)) { droppedFrames++; drop(next); continue }
                if (pf.done) {
                    if (isStale(pf, nowUs)) {
                        requestRepair(nowUs)
                        droppedFrames++
                        drop(next)
                        continue
                    }
                    if (pf.key || pf.recovery) { keyResetRequested = false; keyNeeded = false; recoveryNeeded = false; recoveryRequestedAt = 0L }
                    out.add(Frame(next, pf.key, pf.data!!, pf.captureMs, pf.recovery, pf.droppable, pf.finalStatic)); deliveredAny = true; lastDelivered = next; drop(next); continue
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
            val gapLimitUs = if (later != null && deliveredAny && later.key - next <= 2 && !keyNeeded && !recoveryNeeded)
                ((rttMs * 1500).toLong() + 25_000L).coerceIn(75_000L, limitUs) else limitUs
            if (later != null && nowUs - later.value.firstUs > gapLimitUs) {
                requestRepair(nowUs)
                droppedFrames += later.key - next
                next = later.key
                continue
            }
            return
        }
    }
}
