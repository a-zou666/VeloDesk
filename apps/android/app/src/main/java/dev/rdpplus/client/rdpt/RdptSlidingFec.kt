package dev.rdpplus.client.rdpt

/** Sliding-window erasure recovery for SHARD wire tails. */
internal object RdptSlidingFec {
    fun coefficient(seed: Long, j: Int): Int {
        var h = (seed + (j.toLong() * 0x9E3779B9L)) and 0xFFFFFFFFL
        h = h xor (h ushr 16)
        h = (h * 0x85EBCA6BL) and 0xFFFFFFFFL
        h = h xor (h ushr 13)
        return ((h % 254L) + 1L).toInt()
    }
    /** Cauchy SWRS coefficient used by the v3 negotiated window parity. */
    fun cauchyCoefficient(row: Int, index: Int): Int {
        require(row in 0..RdptWire.MAX_SWRS_ROW && index in 0 until RdptWire.MAX_DATA_SHARDS_PER_BLOCK)
        return Gf256.inv((RdptWire.MAX_DATA_SHARDS_PER_BLOCK + row) xor index)
    }
}

internal class SlidingFecDecoder(private val session: Long, swrs: Boolean = false) {
    private companion object {
        const val HISTORY = 256
        const val MAX_EQUATIONS = 48
        const val TAIL_HEADER = RdptWire.SHARD_HEADER_SIZE - RdptWire.COMMON_SIZE
    }

    private class Equation(val header: RdptWire.WindowParityHeader) {
        // One bit per column, including bit 63 of a full SWRS window.
        var missing = -1L ushr (64 - header.windowLen)
    }
    private class Row(val coefficients: ByteArray, val rhs: ByteArray)
    private val sequences = LongArray(HISTORY) { -1L }
    private val tails = arrayOfNulls<ByteArray>(HISTORY)
    private val equations = ArrayList<Equation>(MAX_EQUATIONS)
    private var high = -1L
    private var swrsEnabled = swrs

    fun setSwrsEnabled(enabled: Boolean) {
        if (enabled == swrsEnabled) return
        sequences.fill(-1L)
        tails.fill(null)
        equations.clear()
        high = -1L
        swrsEnabled = enabled
    }

    private fun slot(seq: Long) = seq.toInt() and (HISTORY - 1)
    private fun sequence(e: Equation, j: Int) = (e.header.baseSeq + j) and 0xFFFFFFFFL
    private fun coefficient(e: Equation, j: Int) =
        if (swrsEnabled) RdptSlidingFec.cauchyCoefficient(e.header.seed.toInt(), j)
        else RdptSlidingFec.coefficient(e.header.seed, j)

    // All active sequences must fit in one ring revolution, even across u32 wrap.
    private fun admit(base: Long, count: Int): Boolean {
        val end = (base + count - 1) and 0xFFFFFFFFL
        if (high < 0 || (end - high).toInt() > 0) {
            high = end
            equations.removeAll { ((high - it.header.baseSeq) and 0xFFFFFFFFL) >= HISTORY }
        }
        return ((high - base) and 0xFFFFFFFFL) < HISTORY
    }

    fun onShard(p: ByteArray, n: Int = p.size, idle: Boolean = false): List<ByteArray> {
        val h = RdptWire.decodeShard(p, n, idle) ?: return emptyList()
        if (h.session != session || !admit(h.seq, 1) || sequences[slot(h.seq)] == h.seq) return emptyList()
        if (!remember(h.seq, p.copyOfRange(RdptWire.COMMON_SIZE, n))) return emptyList()
        return solve(idle)
    }

    fun onParity(p: ByteArray, n: Int = p.size, idle: Boolean = false): List<ByteArray> {
        val h = RdptWire.decodeWindowParity(p, n, swrsEnabled) ?: return emptyList()
        return onValidatedParity(h, idle)
    }

    /** Takes ownership of the decoded parity bytes for elimination. */
    fun onValidatedParity(h: RdptWire.WindowParityHeader, idle: Boolean): List<ByteArray> {
        if (h.session != session || !admit(h.baseSeq, h.windowLen)) return emptyList()
        val e = Equation(h)
        for (j in 0 until h.windowLen) {
            val seq = sequence(e, j)
            val index = slot(seq)
            if (sequences[index] == seq && !subtract(e, j, tails[index]!!)) return emptyList()
        }
        if (e.missing == 0L) return emptyList()
        if (equations.size == MAX_EQUATIONS) equations.removeAt(0)
        equations.add(e)
        return solve(idle)
    }

    private fun subtract(e: Equation, j: Int, tail: ByteArray): Boolean {
        if (tail.size > e.header.parity.size) return false
        Gf256.mulAdd(e.header.parity, tail, tail.size, coefficient(e, j))
        e.missing = e.missing and (1L shl j).inv()
        return true
    }

    private fun remember(seq: Long, tail: ByteArray): Boolean {
        sequences[slot(seq)] = seq
        tails[slot(seq)] = tail
        var changed = false
        equations.removeAll { e ->
            val j = (seq - e.header.baseSeq).toInt()
            if (j !in 0 until e.header.windowLen || e.missing and (1L shl j) == 0L) return@removeAll false
            changed = true
            !subtract(e, j, tail) || e.missing == 0L
        }
        return changed
    }

    private fun solve(idle: Boolean): List<ByteArray> {
        if (equations.isEmpty()) return emptyList()
        val columns = IntArray(HISTORY) { -1 }
        val unknown = LongArray(HISTORY)
        var width = 0
        val payload = equations.maxOf { it.header.payloadLen }
        // Reduce overlapping equations together. Shorter tails are zero padded.
        val rows = Array(equations.size) { i ->
            val e = equations[i]
            val row = Row(ByteArray(HISTORY), e.header.parity.copyOf(payload))
            for (j in 0 until e.header.windowLen) {
                if (e.missing and (1L shl j) == 0L) continue
                val seq = sequence(e, j)
                val index = slot(seq)
                if (columns[index] < 0) {
                    columns[index] = width
                    unknown[width++] = seq
                }
                row.coefficients[columns[index]] = coefficient(e, j).toByte()
            }
            row
        }
        val pivots = IntArray(rows.size)
        var rank = 0
        for (col in 0 until width) {
            if (rank == rows.size) break
            val r = (rank until rows.size).firstOrNull { rows[it].coefficients[col] != 0.toByte() } ?: continue
            val pivot = rows[r]
            rows[r] = rows[rank]
            rows[rank] = pivot
            val inverse = Gf256.inv(pivot.coefficients[col].toInt() and 255)
            fun normalize(bytes: ByteArray, range: IntRange) {
                for (i in range) bytes[i] = Gf256.mul(bytes[i].toInt() and 255, inverse).toByte()
            }
            normalize(pivot.coefficients, col until width)
            normalize(pivot.rhs, pivot.rhs.indices)
            for (row in rows) {
                if (row === pivot) continue
                val factor = row.coefficients[col].toInt() and 255
                if (factor == 0) continue
                Gf256.mulAdd(row.coefficients, pivot.coefficients, width, factor)
                Gf256.mulAdd(row.rhs, pivot.rhs, payload, factor)
            }
            pivots[rank++] = col
        }

        val recovered = ArrayList<ByteArray>()
        for (r in 0 until rank) {
            val col = pivots[r]
            if ((col + 1 until width).any { rows[r].coefficients[it].toInt() != 0 }) continue
            val tail = rows[r].rhs
            if (tail.size <= TAIL_HEADER) continue
            val len = RdptWire.get(tail, TAIL_HEADER - 2, 2).toInt()
            val size = TAIL_HEADER + len
            if (len == 0 || size > tail.size || (size until tail.size).any { tail[it].toInt() != 0 }) continue
            val seq = unknown[col]
            val out = java.io.ByteArrayOutputStream(RdptWire.COMMON_SIZE + size)
            RdptWire.common(out, RdptWire.SHARD, session, seq)
            out.write(tail, 0, size)
            val packet = out.toByteArray()
            if (RdptWire.decodeShard(packet, idle = idle) == null) continue
            remember(seq, tail.copyOf(size))
            recovered.add(packet)
        }
        return recovered
    }
}
