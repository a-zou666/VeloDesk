package dev.rdpplus.client.rdpt

import android.os.Handler
import dev.rdpplus.client.ConnectionDiagnostics
import org.webrtc.EglBase
import org.webrtc.VideoFrame

/** One relay-only RDPT video attempt. After the first frame its carrier stays fixed. */
internal class RdptVideo(private val egl: EglBase.Context,
                         private val diagnostics: ConnectionDiagnostics, private val main: Handler,
                         private val releaseWorker: java.util.concurrent.Executor,
                         private val send: (String) -> Boolean,
                         private val relay: Relay?,
                         private val present: (VideoFrame, () -> Unit) -> Unit, private val changed: (Boolean, String) -> Unit) {
    /** The room's TURN credentials and the RDPT relay entries from /v1/ice (rdptRelay). */
    data class Relay(val endpoint: RdptControl.Candidate, val username: String, val password: String)
    private enum class State { GATHERING, OFFERED, PROBING, STARTING, ACTIVE, STOPPED }
    private var state = State.GATHERING
    private val key = ByteArray(32).also { java.security.SecureRandom().nextBytes(it) }
    private val session = (java.security.SecureRandom().nextInt().toLong() and 0xFFFFFFFFL).coerceAtLeast(1)
    private val relayToken = ByteArray(16).also { java.security.SecureRandom().nextBytes(it) }
    private val useRelay = relay != null && relay.username.isNotEmpty() && relay.password.isNotEmpty()
    @Volatile private var link: RdptLink? = null
    @Volatile private var decoder: RdptDecoder? = null
    @Volatile private var stopped = false
    @Volatile private var presentationAvailable = true
    @Volatile private var firstShown = false
    @Volatile private var lastFrameMs = 0L
    @Volatile private var frames = 0L
    @Volatile private var suspectAt = 0L   // elapsedRealtime when the current quiet spell began, 0 = none
    private var keyAskedAt = 0L
    private var path = "-"
    private var answer: RdptControl.Answer? = null
    private var startedAt = 0L
    private var activeAt = 0L
    @Volatile private var lastPacketMs = 0L
    private var lastStats: LongArray? = null
    private var anomalyStats: LongArray? = null
    private var lastAnomalyMs = 0L
    private val playback = RdptPlaybackGuard()
    private val recoveryTimes = ArrayDeque<Long>()
    @Volatile private var liveSinceMs = 0L
    private fun playbackSince() = maxOf(lastFrameMs, liveSinceMs)
    private val watchdog = object : Runnable {
        override fun run() {
            if (stopped) return
            val now = android.os.SystemClock.elapsedRealtime()
            if (isIdle() || (!presentationAvailable && (state == State.ACTIVE || state == State.STARTING))) {
                suspectAt = 0L
                recoveryTimes.clear()
                main.postDelayed(this, 1000)
                return
            }
            if (state == State.STARTING || state == State.ACTIVE) link?.let { checkWeakNetwork(it, now) }
            if (stopped) return
            when (state) {
                State.GATHERING, State.OFFERED -> if (now - startedAt > 4500) stop("no_answer", true)
                State.PROBING -> if (now - startedAt > 5000) stop("no_path", true)
                State.STARTING, State.ACTIVE -> {
                    val l = link
                    val idle = if (state == State.ACTIVE) now - playbackSince() else now - keyAskedAt
                    if (idle >= 1_000L) markSuspect("stall", idle)
                    // Let the receiver finish a recoverable key frame. Repeated requests during
                    // a deep queue would replace it with another large frame before it could drain.
                    if (l != null && idle >= 1_000L && l.heardAgoMs() < 1_000L &&
                        now - keyAskedAt >= RdptPolicy.KEY_INTERVAL_MS && (l.queueMs < 200 || now - keyAskedAt >= 2_500L)) {
                        keyAskedAt = now
                        l.wantKey()
                        diagnostics.event("RDPT_KEY_REQUEST state=$state packets=${l.packets} frames=$frames")
                    }
                }
                State.STOPPED -> return
            }
            main.postDelayed(this, 250)
        }
    }

    fun setPresentationAvailable(available: Boolean) {
        if (stopped || available == presentationAvailable) return
        presentationAvailable = available
        link?.invalidatePresentation()
        if (available && (state == State.ACTIVE || state == State.STARTING)) {
            liveSinceMs = android.os.SystemClock.elapsedRealtime()
            keyAskedAt = liveSinceMs
            playback.start(liveSinceMs)
            link?.wantKey()
            diagnostics.event("RDPT_KEY_REQUEST reason=surface_restored")
        }
    }

    fun begin() {
        startedAt = android.os.SystemClock.elapsedRealtime()
        if (!useRelay || relay == null) { stop("no_relay", true); return }
        val l = try { RdptLink(key, session, events) } catch (e: Exception) { stop("socket", true); return }
        link = l
        decoder = try {
            RdptDecoder(egl, ::shown, { link?.wantKey() }, { reason -> main.post { stop(reason.substringBefore('_'), true) } })
        } catch (e: Exception) { stop("decoder", true); return }
        try { l.setRelay(relay.endpoint, relayToken, relay.username, relay.password) }
        catch (e: Exception) { diagnostics.event("RDPT_RELAY_ERROR "+e.javaClass.simpleName); stop("no_relay", true); return }
        l.start()
        main.postDelayed(watchdog, 250)
        state = State.OFFERED
        diagnostics.event("RDPT_OFFER relays=1 mode=relay")
        val offer = RdptControl.encodeOffer(key, session, relayToken, relay.endpoint)
        if (!send(RdptControl.STRICT)) { stop("channel", false); return }
        diagnostics.event("RDPT_STRICT sent")
        if (!send(offer)) stop("channel", false)
    }
    fun isHealthy(nowMs: Long = android.os.SystemClock.elapsedRealtime(), maxIdleMs: Long = 2_500L): Boolean =
        state == State.ACTIVE && (isIdle() || nowMs - lastPacketMs <= maxIdleMs || nowMs - lastFrameMs <= maxIdleMs)
    fun isIdle(): Boolean = link?.idle == true
    /** Text from the host on the RDPT channel (main thread). */
    fun control(text: String) {
        if (stopped) return
        when (RdptControl.kind(text)) {
            "rdpt-answer" -> {
                if (state != State.OFFERED) return
                val answer = RdptControl.decodeAnswer(text) ?: run { stop("bad_answer", true); return }
                this.answer = answer
                decoder?.lockCodec(if (answer.hevc) 1 else 0)
                state = State.PROBING
                link?.negotiated(answer)
                diagnostics.event("RDPT_ANSWER relay=1 rfi=${if (answer.rfi) 1 else 0} prio=${if(answer.prio)1 else 0} t1=${if(answer.t1)1 else 0} deliv=${if(answer.deliv)1 else 0} swfec=${if(answer.swfec)1 else 0} swrs=${if(answer.swrs)1 else 0} idle=${if(answer.idle)1 else 0} decack=${if(answer.decack)1 else 0} pack=${if(answer.pack)1 else 0} fast=${if(answer.fast)1 else 0} hevc=${if(answer.hevc)1 else 0} t1_drops=${link?.t1Dropped ?: 0} swfec_rec=${link?.fecRecovered ?: 0}")
            }
            "rdpt-rfi" -> {
                val on = text == "rdpt-rfi 1" && answer?.rfi == true
                link?.setRfiEnabled(on)
                diagnostics.event("RDPT_RFI_MODE rfi=${if (on) 1 else 0}")
            }
            "rdpt-idle", "rdpt-live" -> {
                if (link?.idleControl(text) == true) {
                    diagnostics.event("RDPT_IDLE control=${RdptControl.kind(text)} active=${isIdle()}")
                }
            }
            "rdpt-reject" -> stop("host_" + text.substringAfter(' ', "rejected").take(32), false)
            "rdpt-stop" -> stop(if (text.contains("silent")) "host_silent" else "host_" + text.substringAfter(' ', "stop").take(32), false)
        }
    }
    fun stop(reason: String, tell: Boolean) {
        if (stopped) return
        stopped = true
        val wasActive = state == State.ACTIVE
        state = State.STOPPED
        main.removeCallbacks(watchdog)
        if (tell) send("rdpt-stop $reason")
        val totals = link?.let { " packets=${it.packets} lost=${it.lostPackets} recovered=${it.recovered} dropped=${it.dropped} queue_ms=${it.queueMs}" }.orEmpty()
        val relayAtStop = relayState(); val pathAtStop = link?.pathKind() ?: path
        link?.close(); link = null
        decoder?.close(releaseWorker); decoder = null
        diagnostics.event("RDPT_STOP reason=$reason active=$wasActive frames=$frames up_ms=${if (activeAt > 0) android.os.SystemClock.elapsedRealtime() - activeAt else 0} " +
            "relay=$relayAtStop path=$pathAtStop relays=${if (useRelay) 1 else 0}$totals")
        changed(false, reason)
    }

    /** One line for the session's statistics panel. */
    fun label(): String {
        val l = link ?: return "RDPT —"
        val now = android.os.SystemClock.elapsedRealtime()
        val sample = longArrayOf(now, frames, l.bytes, l.packets, l.lostPackets)
        val old = lastStats
        lastStats = sample
        if (old == null || now <= old[0]) return "RDPT · 统计中…"
        val dt = (now - old[0]) / 1000.0
        val fps = ((sample[1] - old[1]) / dt).toInt()
        val mbps = (sample[2] - old[2]) * 8 / dt / 1e6
        val got = sample[3] - old[3]; val lost = sample[4] - old[4]
        val loss = if (got + lost > 0) lost * 100.0 / (got + lost) else 0.0
        val line = RdptControl.pathLabel(l.pathKind().takeIf { it != "-" } ?: path)
        return String.format(java.util.Locale.US, "RTT %.0f ms · %d FPS · %.1f Mbps · %s\n原始丢包 %.1f%% · 已纠错 %d 片 · 放弃 %d 帧 · 排队 %d ms · %s",
            l.rttMs, fps, mbps, line, loss, l.recovered, l.dropped, l.queueMs, decoder?.name ?: "-")
    }
    /** Selected relay address family for the session statistics. */
    fun path(): String = link?.pathKind() ?: path
    private fun checkWeakNetwork(l: RdptLink, now: Long) {
        val stats = longArrayOf(now, l.bytes, l.packets, l.lostPackets)
        val previous = anomalyStats
        if (previous != null && now - previous[0] < 250L) return
        anomalyStats = stats
        val elapsed = if (previous != null) (now - previous[0]) / 1000.0 else 0.0
        val received = if (previous != null) (stats[2] - previous[2]).coerceAtLeast(0) else 0L
        val lost = if (previous != null) (stats[3] - previous[3]).coerceAtLeast(0) else 0L
        val recentLoss = if (received + lost > 0) lost.toDouble() / (received + lost) else 0.0
        val recentMbps = if (previous != null && elapsed > 0) (stats[1] - previous[1]).coerceAtLeast(0) * 8.0 / elapsed / 1_000_000.0 else 0.0
        if ((l.rttMs >= 180 || l.queueMs >= 100 || recentLoss >= 0.10 || recentMbps in 0.01..0.8) && now - lastAnomalyMs >= 5000L) {
            diagnostics.glitch(String.format(java.util.Locale.US, "ANOMALY_WEAK_NET path=%s rtt_ms=%d queue_ms=%d loss_pct=%.1f mbps=%.2f",
                l.pathKind(), l.rttMs.toInt(), l.queueMs, recentLoss * 100.0, recentMbps))
            lastAnomalyMs = now
        }
        val severe = RdptPolicy.severeNetwork(recentLoss, l.queueMs, received + lost)
        // Pings and acknowledgments are tiny. Only a non-trivial media burst counts as
        // key-frame progress, so 4 Hz heartbeats cannot extend the first-frame deadline.
        val media = previous != null && stats[1] - previous[1] > 1024L
        val reason = playback.sample(now, frames, playbackSince(), l.heardAgoMs(), media, severe) ?: return
        if (!firstShown) {
            stop(reason, true)
        } else {
            val idle = now - playbackSince()
            // A live relay heartbeat does not prove that the decoder is presenting video.
            // Keep recovery bounded, then reconnect if output has not resumed.
            if (idle >= RdptPolicy.HARD_MS && keyAskedAt > 0L) {
                stop("client_stall", true)
            } else if (now - keyAskedAt >= RdptPolicy.KEY_INTERVAL_MS) {
                keyAskedAt = now
                l.wantKey()
                diagnostics.event("RDPT_PLAYBACK_RECOVERY reason=$reason idle_ms=$idle")
            }
        }
    }
    fun sample(): String {
        val l = link ?: return "RDPT_SAMPLE none"
        val relayState = relayState()
        val a = answer
        return "RDPT_SAMPLE path=${l.pathKind()} relay=$relayState rtt_ms=${l.rttMs.toInt()} packets=${l.packets} lost=${l.lostPackets} recovered=${l.recovered} swfec_rec=${l.fecRecovered} dropped=${l.dropped} t1_drops=${l.t1Dropped} queue_ms=${l.queueMs} frames=$frames prio=${if(a?.prio==true)1 else 0} t1=${if(a?.t1==true)1 else 0} deliv=${if(a?.deliv==true)1 else 0} swfec=${if(a?.swfec==true)1 else 0} hevc=${if(a?.hevc==true)1 else 0} decoder=${decoder?.name ?: "-"}"
    }

    /** "-" (no relay offered), refused, binding (no reply: UDP to the relay blocked or relay down), bound, ready. */
    private fun relayState(): String {
        val l = link ?: return "-"
        return if (!useRelay) "-" else if (l.relayRefused != 0) "refused" else if (l.relayBound) (if (l.relayPeerBound) "ready" else "bound") else "binding"
    }
    private fun markSuspect(source: String, quietMs: Long) {
        if (stopped || isIdle() || suspectAt != 0L || state != State.ACTIVE) return
        recoveryTimes.clear()
        suspectAt = android.os.SystemClock.elapsedRealtime() - quietMs
        diagnostics.event("RDPT_SUSPECT silent_ms=$quietMs source=$source path=${link?.pathKind() ?: path} relay=${relayState()}")
    }

    private val events = object : RdptLink.Events {
        override fun locked(path: String) {
            main.post {
                if (stopped || state == State.STARTING || state == State.ACTIVE) return@post
                this@RdptVideo.path = path
                diagnostics.event("RDPT_PATH $path rtt_ms=${link?.rttMs?.toInt() ?: -1}")
                link?.streaming = true
                keyAskedAt = android.os.SystemClock.elapsedRealtime()
                playback.start(keyAskedAt)
                state = State.STARTING
                if (!send("rdpt-start")) stop("channel", false)
            }
        }
        override fun frame(frame: RdptReceiver.Frame) { lastPacketMs = android.os.SystemClock.elapsedRealtime(); decoder?.submit(frame) }
        override fun resumed() { liveSinceMs = android.os.SystemClock.elapsedRealtime() }
        override fun suspect(silentMs: Long) { main.post { markSuspect("silent", silentMs) } }
        override fun silent() { main.post { stop("silent", true) } }

    }
    private fun shown(frame: VideoFrame) {
        if (stopped || !presentationAvailable) return
        // The MediaCodec PTS identifies this texture. Do not retain the texture in the callback.
        val frameId = frame.timestampNs / 1_000L
        present(frame) { rendered(frameId) }
    }

    private fun rendered(frameId: Long) {
        if (stopped || !presentationAvailable) return
        link?.presented(frameId)
        lastFrameMs = android.os.SystemClock.elapsedRealtime(); frames++
        if (suspectAt != 0L) main.post {
            if (stopped || suspectAt == 0L) return@post
            val t = android.os.SystemClock.elapsedRealtime()
            recoveryTimes.addLast(t)
            while (recoveryTimes.isNotEmpty() && t - recoveryTimes.first() > 1500L) recoveryTimes.removeFirst()
            if (recoveryTimes.size >= 3) {
                diagnostics.event("RDPT_RECOVERED after_ms=${t - suspectAt} path=${link?.pathKind() ?: path}")
                suspectAt = 0L
                recoveryTimes.clear()
            }
        }
        if (!firstShown) {
            firstShown = true
            link?.active = true
            main.post {
                if (stopped) return@post
                state = State.ACTIVE
                activeAt = android.os.SystemClock.elapsedRealtime()
                send("rdpt-active")
                diagnostics.event("RDPT_ACTIVE path=$path elapsed_ms=${android.os.SystemClock.elapsedRealtime() - startedAt} decoder=${decoder?.name ?: "-"}")
                changed(true, path)
            }
        }
    }
}
