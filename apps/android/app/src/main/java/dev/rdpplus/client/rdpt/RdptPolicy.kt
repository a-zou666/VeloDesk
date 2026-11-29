package dev.rdpplus.client.rdpt

/**
 * Desktop video is RDPT-only: these are the rules for when RemoteSession retries an RDPT attempt,
 * when it gives up and ends the session, and what the user is told. Pure, so they are unit-tested.
 */
internal object RdptPolicy {
    const val STARTUP_ATTEMPTS = 3
    /** Delay after the 1st and 2nd failed startup attempt; the 3rd failure ends the session. */
    val STARTUP_DELAYS_MS = longArrayOf(500, 1500)
    /** After RDPT was ACTIVE once: retry forever, the last delay repeats. */
    val RECOVERY_DELAYS_MS = longArrayOf(500, 1500, 3000, 5000)
    /** An attempt that stayed ACTIVE this long resets the backoff. */
    const val STABLE_MS = 30_000L
    /** Packets or frames missing this long: show "recovering", keep the link (RdptLink, RdptVideo). */
    const val SUSPECT_MS = 2_500L
    /** ... and this long: stop the attempt so RemoteSession rebuilds it. */
    const val HARD_MS = 15_000L

    /** The host answered no and a retry cannot change that (before RDPT was ever ACTIVE). */
    fun definitive(reason: String) = reason in setOf("host_no_candidates", "host_invalid_offer", "host_relay_required", "host_socket", "host_encoder")

    /**
     * Delay before the next attempt, or null to give up. [failures] counts consecutive failed
     * attempts including the one that just ended (>= 1); it restarts from 0 after a stable attempt.
     */
    fun nextDelayMs(everActive: Boolean, failures: Int, reason: String): Long? {
        require(failures >= 1)
        if (everActive) return RECOVERY_DELAYS_MS[minOf(failures - 1, RECOVERY_DELAYS_MS.lastIndex)]
        if (definitive(reason) || failures >= STARTUP_ATTEMPTS) return null
        return STARTUP_DELAYS_MS[failures - 1]
    }

    const val UNSUPPORTED_HOST = "这台电脑的主机端版本过旧或不支持抗丢包线路，请升级主机端。"

    /** The text for a stop reason (RdptVideo.stop, "host_" + the host's text, or RemoteSession's own). */
    fun message(reason: String): String = when {
        reason == "no_candidates" || reason == "socket" -> "本机网络无法创建 UDP 通道，无法使用抗丢包线路。"
        reason == "no_relay" -> "当前已设为仅服务器中转，但服务器未提供中转通道。"
        reason == "no_path" || reason == "host_no_path" -> "无法建立 UDP 通道：直连和服务器中转都不通，当前网络可能屏蔽了 UDP。"
        reason == "no_answer" || reason == "channel" -> "主机端没有响应抗丢包线路请求，主机端可能版本过旧。"
        reason == "host_relay_required" -> "主机要求经服务器中转，但中转不可用。"
        reason == "host_encoder" -> "主机端视频编码器启动失败。"
        reason == "decoder" || reason == "no_video" -> "抗丢包线路已连通，但画面解码失败。"
        reason == "silent" || reason == "host_silent" || reason == "client_stall" -> "抗丢包线路持续中断，请检查网络后重新连接。"
        reason == "channel_closed" || reason == "host_channel_closed" -> "抗丢包线路的控制通道已关闭，请重新连接。"
        reason == "channel_create" -> "无法创建抗丢包线路的控制通道，请重新连接。"
        reason.startsWith("host_") -> "主机端拒绝了抗丢包线路（原因：${reason.removePrefix("host_")}）。"
        else -> "抗丢包线路建立失败（$reason）。"
    }
}
