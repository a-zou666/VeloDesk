package dev.rdpplus.client

/**
 * Automatic reconnect after a session that had been working drops.
 *
 * RemoteSession already rides out short ICE drops (3 s, or 60 s while the TCP backup carries
 * input). When it still fails, the same pairing link is used again with a short back-off, so a
 * Wi-Fi hand-over, a phone waking up or a router restart does not leave the user at a failure
 * page. A session that never connected, a takeover or a credential error is shown instead.
 */
internal class AutoReconnect(
    private val delaysMs: LongArray = longArrayOf(1_000, 2_000, 3_000, 5_000, 8_000, 10_000),
    private val stableMs: Long = 30_000,
) {
    private var attempts = 0
    private var connectedAt = -1L
    private var everConnected = false
    val attempt: Int get() = attempts
    val maxAttempts: Int get() = delaysMs.size

    fun connected(now: Long) { everConnected = true; connectedAt = now }

    /** Delay before the next attempt, or null when the failure must be shown to the user. */
    fun failed(now: Long, reason: String): Long? {
        if (connectedAt >= 0 && now - connectedAt >= stableMs) attempts = 0
        connectedAt = -1
        if (!everConnected || !allowed(reason) || attempts >= delaysMs.size) return null
        return delaysMs[attempts++]
    }

    /** The user pressed "reconnect" or started a new connection: a fresh series. */
    fun reset() { attempts = 0; connectedAt = -1 }

    fun exhausted(): Boolean = everConnected && attempts >= delaysMs.size

    companion object {
        private val terminal = listOf("接管", "验证", "凭证", "授权", "无效的远端显示信息", "请先更新", "不支持抗丢包线路", "UDP 通道")
        fun allowed(reason: String): Boolean = terminal.none { reason.contains(it) }
    }
}
