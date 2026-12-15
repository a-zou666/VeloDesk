package dev.rdpplus.client.rdpt

/**
 * These are the rules for RDPT retries, fallback to WebRTC, and user-facing status. Pure, so they
 * are unit-tested.
 */
internal object RdptPolicy {
    const val STARTUP_ATTEMPTS = 3
    /** Delay after the 1st and 2nd failed startup attempt; the 3rd hands control to fallback. */
    val STARTUP_DELAYS_MS = longArrayOf(500, 1500)
    /** An attempt that stayed ACTIVE this long resets the backoff. */
    const val STABLE_MS = 30_000L
    /** Packets or frames missing this long: show "recovering", keep the link (RdptLink, RdptVideo). */
    const val SUSPECT_MS = 2_500L
    /** Last-resort socket watchdog, independent of the earlier presentation watchdog. */
    const val HARD_MS = 15_000L
    /** Severe-network evidence must persist this long before RDPT is stopped for fallback. */
    const val SEVERE_NETWORK_SUSTAIN_MS = 1_500L
    /** Bound the full host-resume, media-switch, and first-frame fallback sequence. */
    const val FALLBACK_TIMEOUT_MS = 10_000L
    const val KEY_INTERVAL_MS = 1_250L
    const val FIRST_FRAME_MS = 4_500L
    const val FIRST_FRAME_PROGRESS_MS = 6_000L
    const val VIDEO_STALL_MS = 1_750L
    const val IDLE_STALL_MS = 3_500L
    const val PATH_GRACE_MS = 1_250L
    private const val SEVERE_MIN_PACKETS = 8L
    private const val SEVERE_LOSS_FRACTION = 0.50
    private const val SEVERE_LOSS_QUEUE_MS = 150
    private const val SEVERE_QUEUE_MS = 750

    /** The host answered no and a retry cannot change that (before RDPT was ever ACTIVE). */
    fun definitive(reason: String) = reason in setOf("host_no_candidates", "host_invalid_offer", "host_relay_required", "host_socket", "host_encoder")

    /**
     * Delay before another startup attempt, or null to hand control to fallback. [failures] counts
     * consecutive failed attempts including the one that just ended (>= 1).
     */
    fun nextDelayMs(everActive: Boolean, failures: Int, reason: String): Long? {
        require(failures >= 1)
        if (everActive || reason == "severe_loss" || reason == "no_video") return null
        if (definitive(reason) || failures >= STARTUP_ATTEMPTS) return null
        return STARTUP_DELAYS_MS[failures - 1]
    }

    /** A broken or repeatedly unavailable RDPT path must fall back instead of looping. */
    fun shouldFallbackToWebrtc(everActive: Boolean, failures: Int, reason: String): Boolean = when {
        reason == "channel_closed" || reason == "channel_create" -> false
        everActive || reason == "severe_loss" || reason == "no_video" -> true
        definitive(reason) || failures >= STARTUP_ATTEMPTS -> true
        else -> false
    }

    fun severeNetwork(loss: Double, queueMs: Int, packets: Long): Boolean =
        packets >= SEVERE_MIN_PACKETS &&
            ((loss >= SEVERE_LOSS_FRACTION && queueMs >= SEVERE_LOSS_QUEUE_MS) || queueMs >= SEVERE_QUEUE_MS)

    const val UNSUPPORTED_HOST = "这台电脑的主机端版本过旧或不支持抗丢包线路，请升级主机端。"

    /** The text for a stop reason (RdptVideo.stop, "host_" + the host's text, or RemoteSession's own). */
    fun message(reason: String): String = when {
        reason == "no_candidates" || reason == "socket" -> "本机网络无法创建 UDP 通道，无法使用抗丢包线路。"
        reason == "no_relay" -> "当前已设为仅服务器中转，但服务器未提供中转通道。"
        reason == "no_path" || reason == "host_no_path" -> "无法建立 UDP 通道：直连和服务器中转都不通，当前网络可能屏蔽了 UDP。"
        reason == "severe_loss" -> "UDP 丢包严重，正在切换备用视频线路…"
        reason == "fallback_timeout" || reason == "fallback_rejected" -> "备用视频线路未能建立，请检查网络后重试。"
        reason == "no_answer" || reason == "channel" -> "主机端没有响应抗丢包线路请求，主机端可能版本过旧。"
        reason == "host_relay_required" -> "主机要求经服务器中转，但中转不可用。"
        reason == "host_encoder" -> "主机端视频编码器启动失败。"
        reason == "no_video" -> "抗丢包线路已建立，但画面未能显示，请检查网络后重试。"
        reason == "decoder" -> "抗丢包线路已连通，但画面解码失败。"
        reason == "silent" || reason == "host_silent" || reason == "client_stall" -> "抗丢包线路持续中断，请检查网络后重新连接。"
        reason == "channel_closed" || reason == "host_channel_closed" -> "抗丢包线路的控制通道已关闭，请重新连接。"
        reason == "channel_create" -> "无法创建抗丢包线路的控制通道，请重新连接。"
        reason.startsWith("host_") -> "主机端拒绝了抗丢包线路（原因：${reason.removePrefix("host_")}）。"
        else -> "抗丢包线路建立失败（$reason）。"
    }
}

/** Main-thread presentation watchdog. An authenticated ping proves reachability, never playback.
 * Sample cumulative counters rather than per-tick FPS so a delayed main thread cannot hide a freeze.
 */
internal class RdptPlaybackGuard {
    private var started = 0L
    private var lastSample = 0L
    private var lastCount = 0L
    private var movingAt: Long? = null
    private var severeSince: Long? = null
    private var lastMediaAt: Long? = null
    private var graceUntil = 0L

    fun start(now: Long) {
        started = now
        lastSample = now
    }

    fun routeChanged(now: Long) {
        severeSince = null
        lastMediaAt = null
        graceUntil = now + RdptPolicy.PATH_GRACE_MS
    }

    fun sample(now: Long, count: Long, lastFrame: Long, heardAgo: Long, media: Boolean, severe: Boolean): String? {
        val elapsed = now - lastSample
        val progress = count - lastCount
        val moving = elapsed > 0 && progress * 1000 >= 8 * elapsed
        if (moving) movingAt = now
        if (media) lastMediaAt = now
        lastSample = now
        lastCount = count
        if (severe && !moving) {
            if (severeSince == null) severeSince = now
        } else severeSince = null
        if (now < graceUntil) return null
        if (severeSince?.let { now - it >= RdptPolicy.SEVERE_NETWORK_SUSTAIN_MS } == true)
            return "severe_loss"
        if (count == 0L) {
            val receiving = lastMediaAt?.let { now - it < 500L } == true
            val limit = if (receiving) RdptPolicy.FIRST_FRAME_PROGRESS_MS else RdptPolicy.FIRST_FRAME_MS
            return if (now - started >= limit) "no_video" else null
        }
        val idle = now - lastFrame
        // Leave room for the link's 1.5 s direct -> relay promotion. A path change
        // then gets a separate grace period for the host to encode a new key frame.
        if (heardAgo >= RdptPolicy.SUSPECT_MS && idle >= RdptPolicy.SUSPECT_MS) return "silent"
        val video = movingAt?.let { now - it <= 4_000L } == true
        val receiving = lastMediaAt?.let { it > lastFrame && now - it <= 750L } == true
        val limit = if (video && receiving) RdptPolicy.VIDEO_STALL_MS else RdptPolicy.IDLE_STALL_MS
        return if (idle >= limit) "client_stall" else null
    }
}
