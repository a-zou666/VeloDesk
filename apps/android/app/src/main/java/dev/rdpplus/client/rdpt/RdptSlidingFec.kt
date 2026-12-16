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
}

internal class SlidingFecDecoder(private val session: Long) {
    private data class Equation(val base: Long, val count: Int, val seed: Long, val payload: ByteArray)
    private val shards = LinkedHashMap<Long, ByteArray>()
    private val equations = ArrayDeque<Equation>()
    private var high = -1L

    private fun unwrap(raw: Long): Long {
        if (high < 0) return raw
        val diff = (raw - (high and 0xFFFFFFFFL)).toInt()
        val cand = high + diff
        return if (cand < 0L) raw else cand
    }
    fun onShard(p: ByteArray, n: Int = p.size): List<ByteArray> {
        val h = RdptWire.decodeShard(p, n)?.takeIf { it.session == session } ?: return emptyList()
        val seq = unwrap(h.seq); if (seq > high) high = seq
        shards[seq] = p.copyOfRange(12, n)
        trim()
        return solve()
    }
    fun onParity(p: ByteArray, n: Int = p.size): List<ByteArray> {
        val h = RdptWire.decodeWindowParity(p, n)?.takeIf { it.session == session } ?: return emptyList()
        val base = unwrap(h.baseSeq)
        if (base > high) high = base
        equations.addLast(Equation(base, h.windowLen, h.seed, h.parity.copyOf()))
        while (equations.size > 48) equations.removeFirst()
        trim()
        return solve()
    }
    private fun trim() {
        val floor = high - 255
        shards.keys.removeAll { it < floor }
        while (equations.isNotEmpty() && equations.first().base + equations.first().count <= floor) equations.removeFirst()
    }
    private fun solve(): List<ByteArray> {
        val recovered = ArrayList<ByteArray>()
        var progress: Boolean
        do {
            progress = false
            for (e in equations) {
                val unknown = (0 until e.count).map { e.base + it }.filter { it !in shards }
                if (unknown.isEmpty() || unknown.size > 6 || e.payload.isEmpty()) continue
                val rows = ArrayList<IntArray>(); val rhs = ArrayList<ByteArray>()
                for (q in equations) {
                    val ids = (0 until q.count).map { q.base + it }
                    val missing = ids.filter { it !in shards }
                    if (missing.isEmpty() || missing.size > 6 || missing.any { it !in unknown }) continue
                    val v = q.payload.copyOf()
                    ids.forEachIndexed { j, id -> shards[id]?.let { s -> Gf256.mulAdd(v, s, minOf(v.size, s.size), RdptSlidingFec.coefficient(q.seed, j)) } }
                    val coeff = IntArray(unknown.size)
                    ids.forEachIndexed { j, id -> val at = unknown.indexOf(id); if (at >= 0) coeff[at] = RdptSlidingFec.coefficient(q.seed, j) }
                    rows.add(coeff); rhs.add(v)
                }
                val rank = minOf(rows.size, unknown.size)
                var pivot = 0
                for (col in unknown.indices) {
                    val r = (pivot until rows.size).firstOrNull { rows[it][col] != 0 } ?: continue
                    val tr = rows[pivot]; rows[pivot] = rows[r]; rows[r] = tr
                    val tb = rhs[pivot]; rhs[pivot] = rhs[r]; rhs[r] = tb
                    val inv = Gf256.inv(rows[pivot][col])
                    for (c in col until unknown.size) rows[pivot][c] = Gf256.mul(rows[pivot][c], inv)
                    for (b in rhs[pivot].indices) rhs[pivot][b] = Gf256.mul(rhs[pivot][b].toInt() and 0xFF, inv).toByte()
                    for (i in rows.indices) if (i != pivot && rows[i][col] != 0) { val f=rows[i][col]; for(c in col until unknown.size) rows[i][c] = rows[i][c] xor Gf256.mul(f,rows[pivot][c]); Gf256.mulAdd(rhs[i],rhs[pivot],minOf(rhs[i].size,rhs[pivot].size),f) }
                    pivot++
                }
                for (i in rows.indices) {
                    if (rows[i].count { it != 0 } != 1) continue
                    val col = rows[i].indexOfFirst { it != 0 }
                    if (rows[i][col] != 1) continue
                    val tail = rhs[i]
                    val len = if (tail.size >= 20) (tail[18].toInt() and 0xFF) or ((tail[19].toInt() and 0xFF) shl 8) else 0
                    val trimmedTail = if (tail.size >= 20 && len > 0 && 20 + len <= tail.size) tail.copyOf(20 + len) else tail
                    val datagram = ByteArray(12 + trimmedTail.size)
                    datagram[0]=0x52; datagram[1]=0x54; datagram[2]=RdptWire.VERSION.toByte(); datagram[3]=RdptWire.SHARD.toByte()
                    for (j in 0..3) { datagram[4+j]=(session ushr (8*j)).toByte(); datagram[8+j]=(unknown[col] ushr (8*j)).toByte() }
                    trimmedTail.copyInto(datagram,12)
                    if (RdptWire.decodeShard(datagram, datagram.size) != null) { shards[unknown[col]]=trimmedTail; recovered.add(datagram); progress=true }
                }
                if (progress) break
            }
        } while (progress)
        trim()
        return recovered
    }
}
