package dev.rdpplus.client.rdpt

/** Startup compatibility selection and playback deadlines for a fixed video carrier. */
internal object RdptPolicy {
    /** Packets or frames missing this long: show "recovering", keep the link (RdptLink, RdptVideo). */
    const val SUSPECT_MS = 2_500L
    /** Last-resort socket watchdog, independent of the earlier presentation watchdog. */
    const val HARD_MS = 15_000L
    /** Sustained severe congestion is evidence for the startup playback deadline. */
    const val SEVERE_NETWORK_SUSTAIN_MS = 1_500L
    /** Bound host resume and the first compatibility frame on the original connection. */
    const val FALLBACK_TIMEOUT_MS = 10_000L
    const val KEY_INTERVAL_MS = 1_250L
    const val FIRST_FRAME_MS = 4_500L
    const val FIRST_FRAME_PROGRESS_MS = 6_000L
    const val VIDEO_STALL_MS = 1_750L
    const val IDLE_STALL_MS = 3_500L
    private const val SEVERE_MIN_PACKETS = 8L
    private const val SEVERE_LOSS_FRACTION = 0.50
    private const val SEVERE_LOSS_QUEUE_MS = 150
    private const val SEVERE_QUEUE_MS = 750

    /** Only startup failures can choose the original WebRTC track. */
    fun shouldFallbackToWebrtc(everActive: Boolean, reason: String): Boolean =
        !everActive && reason !in setOf("channel_closed", "channel_create", "channel", "bad_answer")

    fun severeNetwork(loss: Double, queueMs: Int, packets: Long): Boolean =
        packets >= SEVERE_MIN_PACKETS &&
            ((loss >= SEVERE_LOSS_FRACTION && queueMs >= SEVERE_LOSS_QUEUE_MS) || queueMs >= SEVERE_QUEUE_MS)

    /** The text for a stop reason (RdptVideo.stop, "host_" + the host's text, or RemoteSession's own). */
    fun message(reason: String): String = when {
        reason == "socket" -> "本机无法建立视频通道，请重新连接。"
        reason == "no_relay" -> "服务器未提供视频中转通道，请检查服务器配置。"
        reason == "no_path" || reason == "host_no_path" -> "无法建立服务器视频通道，请检查网络后重新连接。"
        reason == "severe_loss" -> "视频持续丢包，请检查网络后重新连接。"
        reason == "fallback_timeout" || reason == "fallback_rejected" -> "兼容视频连接未能建立，请检查网络后重试。"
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

    fun start(now: Long) {
        started = now
        lastSample = now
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
        val sustainedSevere = severeSince?.let {
            now - it >= RdptPolicy.SEVERE_NETWORK_SUSTAIN_MS
        } == true
        if (count == 0L) {
            if (sustainedSevere) return "severe_loss"
            val receiving = lastMediaAt?.let { now - it < 500L } == true
            val limit = if (receiving) RdptPolicy.FIRST_FRAME_PROGRESS_MS else RdptPolicy.FIRST_FRAME_MS
            return if (now - started >= limit) "no_video" else null
        }
        val idle = now - lastFrame
        // A path can be congested while still delivering a deliberately low frame rate.
        // Let the playback deadline decide when the visible stream has stopped.
        if (sustainedSevere && idle >= RdptPolicy.IDLE_STALL_MS) return "severe_loss"
        // Distinguish media silence from a reachable relay that is still sending frames.
        if (heardAgo >= RdptPolicy.SUSPECT_MS && idle >= RdptPolicy.SUSPECT_MS) return "silent"
        val video = movingAt?.let { now - it <= 4_000L } == true
        val receiving = lastMediaAt?.let { it > lastFrame && now - it <= 750L } == true
        val limit = if (video && receiving) RdptPolicy.VIDEO_STALL_MS else RdptPolicy.IDLE_STALL_MS
        return if (idle >= limit) "client_stall" else null
    }
}
