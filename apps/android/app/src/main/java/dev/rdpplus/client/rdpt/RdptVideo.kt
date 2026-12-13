package dev.rdpplus.client.rdpt

import android.content.Context
import android.net.ConnectivityManager
import android.os.Handler
import dev.rdpplus.client.ConnectionDiagnostics
import org.webrtc.EglBase
import org.webrtc.VideoFrame
import java.net.Inet4Address
import java.net.InetAddress
import java.net.NetworkInterface

/**
 * One RDPT video attempt, owned by RemoteSession on the main thread:
 * offer (key, session, candidates) -> answer -> connectivity checks -> "rdpt-start" ->
 * first decoded frame -> "rdpt-active". Desktop video is RDPT-only ("rdpt-strict" is sent before each
 * offer, the host never resumes WebRTC video): any failure stops the attempt and [changed] reports false,
 * RemoteSession then retries or ends the session (see [RdptPolicy]). While ACTIVE, a quiet spell shorter
 * than [RdptPolicy.HARD_MS] only logs RDPT_SUSPECT and asks for key frames; the link keeps running.
 */
internal class RdptVideo(private val context: Context, private val egl: EglBase.Context,
                         private val diagnostics: ConnectionDiagnostics, private val main: Handler,
                         private val turnUrls: List<String>, private val send: (String) -> Boolean,
                         private val relay: Relay?,
                         private val present: (VideoFrame) -> Unit, private val changed: (Boolean, String) -> Unit,
                         private val forceRelayOnly: Boolean = false) {
    /** The room's TURN credentials and the RDPT relay entries from /v1/ice (rdptRelay). */
    data class Relay(val entries: List<RdptControl.Candidate>, val username: String, val password: String)
    enum class PathMode(val pref: Int, val label: String) {
        AUTO(0, "auto"), DIRECT_ONLY(1, "direct"), RELAY_ONLY(2, "relay")
    }
    companion object {
        /** Always on: the old "rdptMode" setting is gone and a stored value from an old install is ignored. */
        @Suppress("UNUSED_PARAMETER")
        fun enabled(context: Context) = true
        /** Dual-network hot switching is disabled. */
        fun dualEnabled(context: Context) = false
        /** Settings "连接线路": 0 automatic; legacy direct-only and relay-only values both use relay-only. */
        fun pathMode(context: Context): PathMode = when (context.getSharedPreferences("connection", Context.MODE_PRIVATE).getInt("rdptPathMode", 0)) {
            1, 2 -> PathMode.RELAY_ONLY
            else -> PathMode.AUTO
        }
    }
    private enum class State { GATHERING, OFFERED, PROBING, STARTING, ACTIVE, STOPPED }
    private var state = State.GATHERING
    private val key = ByteArray(32).also { java.security.SecureRandom().nextBytes(it) }
    private val session = (java.security.SecureRandom().nextInt().toLong() and 0xFFFFFFFFL).coerceAtLeast(1)
    private val relayToken = ByteArray(16).also { java.security.SecureRandom().nextBytes(it) }
    private val mode = if (forceRelayOnly) PathMode.RELAY_ONLY else pathMode(context)
    private val useRelay = mode != PathMode.DIRECT_ONLY && relay != null && relay.entries.isNotEmpty() && relay.username.isNotEmpty()
    private var link: RdptLink? = null
    private var decoder: RdptDecoder? = null
    @Volatile private var stopped = false
    @Volatile private var firstShown = false
    @Volatile private var lastFrameMs = 0L
    @Volatile private var frames = 0L
    @Volatile private var suspectAt = 0L   // elapsedRealtime when the current quiet spell began, 0 = none
    private var keyAskedAt = 0L
    private var localCount = 0
    private var stunCount = 0
    private var path = "-"
    private var startedAt = 0L
    private var activeAt = 0L
    private var lastStats: LongArray? = null
    private var anomalyStats: LongArray? = null
    private var lastAnomalyMs = 0L
    private val recoveryTimes = ArrayDeque<Long>()
    private val watchdog = object : Runnable {
        override fun run() {
            if (stopped) return
            val now = android.os.SystemClock.elapsedRealtime()
            when (state) {
                State.GATHERING, State.OFFERED -> if (now - startedAt > 4500) stop("no_answer", true)
                State.PROBING -> if (now - startedAt > 5000) stop("no_path", true)
                State.STARTING -> if (now - startedAt > 9000) stop("no_video", true)
                State.ACTIVE -> {
                    link?.let { checkWeakNetwork(it, now) }
                    val idle = now - lastFrameMs
                    val stallMs = if (suspectAt != 0L) now - suspectAt else idle
                    if (idle > RdptPolicy.SUSPECT_MS) markSuspect("stall", idle)
                    if (suspectAt != 0L) {
                        // Packets are arriving but nothing decodes steadily: ask for a key frame once a second.
                        val l = link
                        if (l != null && l.heardAgoMs() < 1000 && now - keyAskedAt >= 1000) { keyAskedAt = now; l.wantKey() }
                    }
                    if (stallMs > RdptPolicy.HARD_MS) stop(if (link?.let { it.heardAgoMs() < 1000 } == true) "client_stall" else "silent", true)
                }
                State.STOPPED -> return
            }
            main.postDelayed(this, 250)
        }
    }

    fun begin() {
        startedAt = android.os.SystemClock.elapsedRealtime()
        if (mode == PathMode.RELAY_ONLY && !useRelay) { stop("no_relay", true); return }
        val l = try { RdptLink(key, session, events) } catch (e: Exception) { stop("socket", true); return }
        link = l
        if (useRelay) l.setRelay(relay!!.entries, relayToken, relay.username, relay.password)
        l.start()
        main.postDelayed(watchdog, 250)
        Thread({
            val local = if (mode == PathMode.RELAY_ONLY) emptyList() else localCandidates(l.port)
            val stun = if (mode == PathMode.RELAY_ONLY || useRelay) emptyList() else l.stun(turnUrls.mapNotNull { RdptControl.stunServer(it) }.distinct(), 600)
            val all = (local + stun).distinct().take(RdptControl.MAX_CANDIDATES)
            main.post {
                if (stopped) return@post
                localCount = local.size; stunCount = stun.size
                if (all.isEmpty() && !useRelay) { stop("no_candidates", true); return@post }
                state = State.OFFERED
                diagnostics.event("RDPT_OFFER local=${local.size} stun=${stun.size} relays=${if (useRelay) relay!!.entries.size else 0} mode=${mode.label}")
                val offer = if (useRelay) RdptControl.encodeOffer(key, session, all, relayToken, relay!!.entries) else RdptControl.encodeOffer(key, session, all)
                if (!send(RdptControl.STRICT)) { stop("channel", false); return@post }
                diagnostics.event("RDPT_STRICT sent")
                if (!send(offer)) stop("channel", false)
            }
        }, "rdpt-gather").apply { isDaemon = true }.start()
    }
    /** Text from the host on the RDPT channel (main thread). */
    fun control(text: String) {
        if (stopped) return
        when (RdptControl.kind(text)) {
            "rdpt-answer" -> {
                val cands = RdptControl.decodeAnswer(text) ?: run { stop("bad_answer", true); return }
                state = State.PROBING
                diagnostics.event("RDPT_ANSWER candidates=${cands.size} relay=${if (RdptControl.answerRelay(text)) 1 else 0} rfi=${if (RdptControl.answerRfi(text)) 1 else 0}")
                link?.setRfiEnabled(RdptControl.answerRfi(text))
                link?.setRemote(if (mode == PathMode.RELAY_ONLY) emptyList() else cands, allowIpv6Direct = mode == PathMode.DIRECT_ONLY)
            }
            "rdpt-rfi" -> {
                val on = text.trim().endsWith(" 1")
                link?.setRfiEnabled(on)
                diagnostics.event("RDPT_RFI_MODE rfi=${if (on) 1 else 0}")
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
        releaseSecond()
        val relayAtStop = relayState(); val pathAtStop = link?.pathKind() ?: path
        link?.close(); link = null
        decoder?.close(); decoder = null
        diagnostics.event("RDPT_STOP reason=$reason active=$wasActive frames=$frames up_ms=${if (activeAt > 0) android.os.SystemClock.elapsedRealtime() - activeAt else 0} " +
            "relay=$relayAtStop path=$pathAtStop local=$localCount stun=$stunCount relays=${if (useRelay) relay!!.entries.size else 0}")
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
        val line = RdptControl.pathLabel(l.pathKind().takeIf { it != "-" } ?: path) + if (l.secondAlive) " + 移动数据备份" else ""
        return String.format(java.util.Locale.US, "RTT %.0f ms · %d FPS · %.1f Mbps · %s\n原始丢包 %.1f%% · 已纠错 %d 片 · 放弃 %d 帧 · 排队 %d ms · %s",
            l.rttMs, fps, mbps, line, loss, l.recovered, l.dropped, l.queueMs, decoder?.name ?: "-")
    }
    /** Current path kind (lan4, ipv6, wan4, relay4...), for the session's line badge. */
    fun path(): String = link?.pathKind() ?: path
    private fun checkWeakNetwork(l: RdptLink, now: Long) {
        if (state != State.ACTIVE) return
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
    }
    fun sample(): String {
        val l = link ?: return "RDPT_SAMPLE none"
        checkWeakNetwork(l, android.os.SystemClock.elapsedRealtime())
        val relayState = relayState()
        val secondState = if (l.secondAlive) "${l.secondKind()}/${l.secondRttMs.toInt()}ms/${l.secondPackets}" else "-"
        return "RDPT_SAMPLE path=${l.pathKind()} relay=$relayState second=$secondState changes=${l.pathChanges} rtt_ms=${l.rttMs.toInt()} packets=${l.packets} lost=${l.lostPackets} recovered=${l.recovered} dropped=${l.dropped} queue_ms=${l.queueMs} frames=$frames decoder=${decoder?.name ?: "-"}"
    }

    /** "-" (no relay offered), refused, binding (no reply: UDP to the relay blocked or relay down), bound, ready. */
    private fun relayState(): String {
        val l = link ?: return "-"
        return if (!useRelay) "-" else if (l.relayRefused != 0) "refused" else if (l.relayBound) (if (l.relayPeerBound) "ready" else "bound") else "binding"
    }
    private fun markSuspect(source: String, quietMs: Long) {
        if (stopped || suspectAt != 0L || state != State.ACTIVE) return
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
                val d = try { RdptDecoder(egl, ::shown, { link?.wantKey() }, { reason -> main.post { stop(reason.substringBefore('_'), true) } }) }
                        catch (e: Exception) { stop("decoder", true); return@post }
                decoder = d
                link?.streaming = true
                state = State.STARTING
                if (!send("rdpt-start")) stop("channel", false)
            }
        }
        override fun frame(frame: RdptReceiver.Frame) { decoder?.submit(frame) }
        override fun suspect(silentMs: Long) { main.post { markSuspect("silent", silentMs) } }
        override fun silent() { main.post { stop("silent", true) } }
        override fun pathChanged(path: String) {
            main.post {
                if (stopped) return@post
                this@RdptVideo.path = path
                diagnostics.event("RDPT_PATH_CHANGE now=$path changes=${link?.pathChanges ?: 0}")
                if (state == State.ACTIVE) changed(true, path)
            }
        }
    }
    private fun shown(frame: VideoFrame) {
        if (stopped) return
        lastFrameMs = android.os.SystemClock.elapsedRealtime(); frames++
        present(frame)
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
                link?.let { requestSecond(it) }
                diagnostics.event("RDPT_ACTIVE path=$path elapsed_ms=${android.os.SystemClock.elapsedRealtime() - startedAt} decoder=${decoder?.name ?: "-"}")
                changed(true, path)
            }
        }
    }
    // Second network: with Wi-Fi as the default network, keep cellular up as well and give the
    // link a socket bound to it (RdptLink.attachSecond). Requested only once RDPT shows frames.
    private var secondCallback: ConnectivityManager.NetworkCallback? = null
    private fun requestSecond(l: RdptLink) {
        if (secondCallback != null || !dualEnabled(context)) return
        val cm = context.getSystemService(ConnectivityManager::class.java) ?: return
        val caps = try { cm.getNetworkCapabilities(cm.activeNetwork) } catch (_: Exception) { null } ?: return
        if (!caps.hasTransport(android.net.NetworkCapabilities.TRANSPORT_WIFI)) return
        val servers = turnUrls.mapNotNull { RdptControl.stunServer(it) }.distinct()
        val request = android.net.NetworkRequest.Builder()
            .addTransportType(android.net.NetworkCapabilities.TRANSPORT_CELLULAR)
            .addCapability(android.net.NetworkCapabilities.NET_CAPABILITY_INTERNET).build()
        val callback = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: android.net.Network) {
                Thread({
                    try {
                        val s = java.net.DatagramSocket(null as java.net.SocketAddress?)
                        s.bind(java.net.InetSocketAddress(0))
                        network.bindSocket(s)
                        val stun = RdptLink.stunOn(s, servers, 700)
                        val local = (cm.getLinkProperties(network)?.linkAddresses ?: emptyList()).map { it.address }
                            .filter { !it.isLoopbackAddress && !it.isLinkLocalAddress && !it.isSiteLocalAddress && !it.isAnyLocalAddress }
                            .mapNotNull { a -> a.hostAddress?.substringBefore('%')?.let { RdptControl.Candidate(it, s.localPort) } }
                        val cands = (stun + local).distinct().take(8)
                        main.post {
                            if (stopped || link !== l) { s.close(); return@post }
                            l.attachSecond(s)
                            if (cands.isNotEmpty()) send(RdptControl.encodeSecond(cands))
                            diagnostics.event("RDPT_SECOND up candidates=${cands.size}")
                        }
                    } catch (e: Exception) { main.post { diagnostics.event("RDPT_SECOND failed ${e.javaClass.simpleName}") } }
                }, "rdpt-second-up").apply { isDaemon = true }.start()
            }
            override fun onLost(network: android.net.Network) {
                main.post { if (!stopped) { link?.detachSecond(); diagnostics.event("RDPT_SECOND lost") } }
            }
        }
        try { cm.requestNetwork(request, callback); secondCallback = callback; diagnostics.event("RDPT_SECOND requested") }
        catch (e: Exception) { diagnostics.event("RDPT_SECOND unavailable ${e.javaClass.simpleName}") }
    }
    private fun releaseSecond() {
        val cb = secondCallback ?: return
        secondCallback = null
        try { context.getSystemService(ConnectivityManager::class.java)?.unregisterNetworkCallback(cb) } catch (_: Exception) {}
    }
    private fun localCandidates(port: Int): List<RdptControl.Candidate> {
        val addresses = ArrayList<InetAddress>()
        try {
            val cm = context.getSystemService(ConnectivityManager::class.java)
            cm?.getLinkProperties(cm.activeNetwork)?.linkAddresses?.forEach { addresses.add(it.address) }
        } catch (_: Exception) {}
        if (addresses.isEmpty()) try {
            for (nif in NetworkInterface.getNetworkInterfaces()) if (nif.isUp && !nif.isLoopback) addresses.addAll(nif.inetAddresses.toList())
        } catch (_: Exception) {}
        val v4 = addresses.filterIsInstance<Inet4Address>()
            .filter { it.isSiteLocalAddress && !it.isLoopbackAddress && !it.isLinkLocalAddress && !it.isAnyLocalAddress && !it.isMulticastAddress }
            .take(4)
        return v4.mapNotNull { a -> a.hostAddress?.substringBefore('%')?.let { RdptControl.Candidate(it, port) } }
    }
}
