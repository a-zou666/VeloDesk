package dev.rdpplus.client.rdpt

/**
 * Systematic Cauchy Reed-Solomon erasure code; identical to core/include/rdpplus/rdpt/rs.hpp.
 * Data shards 0..k-1, parity k..254; any k distinct shards rebuild the block.
 */
internal object ReedSolomon {
    const val MAX_SHARDS = 255
    fun cauchy(k: Int, parityRow: Int, dataIndex: Int): Int = Gf256.inv((k + parityRow) xor dataIndex)

    fun encodeParity(data: List<ByteArray>, len: Int, index: Int): ByteArray {
        val k = data.size
        val out = ByteArray(len)
        for (i in 0 until k) Gf256.mulAdd(out, data[i], len, cauchy(k, index - k, i))
        return out
    }

    /** `shards[index]` is null when missing. Returns the k data shards, or null with fewer than k shards. */
    fun recover(k: Int, len: Int, shards: Array<ByteArray?>): Array<ByteArray>? {
        val data = arrayOfNulls<ByteArray>(k)
        val missing = ArrayList<Int>()
        for (i in 0 until k) { val s = shards.getOrNull(i); if (s != null) data[i] = s else missing.add(i) }
        if (missing.isEmpty()) return Array(k) { data[it]!! }
        val parity = ArrayList<Int>()
        var p = k
        while (p < shards.size && parity.size < missing.size) { if (shards[p] != null) parity.add(p); p++ }
        if (parity.size < missing.size) return null
        val e = missing.size
        val a = Array(e) { IntArray(e) }
        val b = Array(e) { ByteArray(len) }
        for (r in 0 until e) {
            val row = parity[r] - k
            shards[parity[r]]!!.copyInto(b[r], 0, 0, len)
            for (i in 0 until k) { val d = data[i]; if (d != null) Gf256.mulAdd(b[r], d, len, cauchy(k, row, i)) }
            for (c in 0 until e) a[r][c] = cauchy(k, row, missing[c])
        }
        for (col in 0 until e) {
            var pivot = col
            while (pivot < e && a[pivot][col] == 0) pivot++
            if (pivot == e) return null
            a[pivot] = a[col].also { a[col] = a[pivot] }
            b[pivot] = b[col].also { b[col] = b[pivot] }
            val inv = Gf256.inv(a[col][col])
            for (c in 0 until e) a[col][c] = Gf256.mul(a[col][c], inv)
            val scaled = ByteArray(len)
            Gf256.mulAdd(scaled, b[col], len, inv)
            b[col] = scaled
            for (r in 0 until e) {
                if (r == col || a[r][col] == 0) continue
                val f = a[r][col]
                for (c in 0 until e) a[r][c] = a[r][c] xor Gf256.mul(f, a[col][c])
                Gf256.mulAdd(b[r], b[col], len, f)
            }
        }
        for (c in 0 until e) data[missing[c]] = b[c]
        return Array(k) { data[it]!! }
    }
}
