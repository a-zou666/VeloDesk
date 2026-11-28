package dev.rdpplus.client.rdpt

/** GF(2^8) with polynomial 0x11D; identical to core/include/rdpplus/rdpt/gf256.hpp. */
internal object Gf256 {
    val exp = IntArray(512)
    val log = IntArray(256)
    init {
        var x = 1
        for (i in 0 until 255) {
            exp[i] = x; log[x] = i
            x = x shl 1
            if (x and 0x100 != 0) x = x xor 0x11D
        }
        for (i in 255 until 512) exp[i] = exp[i - 255]
    }
    fun mul(a: Int, b: Int): Int = if (a == 0 || b == 0) 0 else exp[log[a] + log[b]]
    /** `a` must be non-zero. */
    fun inv(a: Int): Int = exp[255 - log[a]]
    /** out[i] ^= c * input[i] for n bytes. */
    fun mulAdd(out: ByteArray, input: ByteArray, n: Int, c: Int) {
        if (c == 0) return
        val lc = log[c]
        for (i in 0 until n) {
            val v = input[i].toInt() and 0xFF
            if (v != 0) out[i] = (out[i].toInt() xor exp[lc + log[v]]).toByte()
        }
    }
}
