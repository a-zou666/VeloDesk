package dev.rdpplus.client

import android.content.Context
import android.os.Handler
import android.os.Looper
import org.webrtc.*
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import dev.rdpplus.client.rdpt.RdptControl
import dev.rdpplus.client.rdpt.RdptPolicy
import dev.rdpplus.client.rdpt.RdptVideo

class RemoteSession(context: Context, private val renderer: SurfaceViewRenderer,
                    private val status: (String) -> Unit, private val receive: (Wire.Message) -> Unit,
                    private val disconnected: (String) -> Unit, private val diagnostics: ConnectionDiagnostics,
                    private val metrics: (String) -> Unit = {},
                    private val clipboardReceived: (String) -> Unit = {}, private val clipboardReady: () -> Unit = {},
                    private val reconnecting: (Boolean, String) -> Unit = { _, _ -> },
                    private val avChanged: (Boolean, Boolean, String?) -> Unit = { _, _, _ -> }) {
    private val main = Handler(Looper.getMainLooper())
    /** Physical screen size for the host, so the picture is encoded 1:1 for this screen. */
    private val displayLine = DisplayHint.line(context)
    private val io = Executors.newSingleThreadExecutor()
    private val egl = EglBase.create()
    private val factory: PeerConnectionFactory
    private var peer: PeerConnection? = null
    private var channel: DataChannel? = null
    private var pointer: DataChannel? = null
    private var pointerBackup: DataChannel? = null
    private var pointerBackupPermitted = false
    private var pointerEpoch = 0L
    private var pointerSequence = 0L
    private var clipboard: DataChannel? = null
    private var clipboardEnabled=true
    private var clipboardOpened=false
    private var pairing: Pairing? = null
    @Volatile private var lastDiagUploadMs = 0L
    // Backup connection relayed over TCP at both ends: a copy of all input, plus
    // in-session signaling for moving media between the UDP and TCP paths.
    private var signal: DataChannel? = null
    private var backupPeer: PeerConnection? = null
    private var backupInput: DataChannel? = null
    private var backupSignal: DataChannel? = null
    private var backupOfferSent = false
    private var backupAttempts = 0
    private var ice: Pairing.Ice? = null
    private val mediaPath = MediaPath()
    private val bufferWatch = BufferWatch()
    private val videoStallWatch=VideoStallWatch()
    private val reconnectShown=AtomicBoolean(false)
    /** The only automatic session marker: a small non-blocking pill. */
    private fun markReconnecting(active:Boolean) {
        if(reconnectShown.getAndSet(active)!=active)reconnecting(active,RDPT_RECOVERING)
    }
    private val videoStallTick=object:Runnable {
        override fun run() {
            if(closed.get())return
            val now=android.os.SystemClock.elapsedRealtime()
            // Follow displayed video from either carrier. RDPT owns its recovery until
            // RemoteSession explicitly resumes WebRTC desktop video.
            markReconnecting(videoStallWatch.reconnecting(now))
            main.postDelayed(this,100)
        }
    }
    // Media moves to a fresh connection on each path change: mediaPeer carries it
    // once connected (null while the first connection does), pendingMedia is being set up.
    private var mediaPeer: PeerConnection? = null
    private var pendingMedia: PeerConnection? = null
    private var pendingVideo: VideoTrack? = null
    private var pendingAudio: AudioTrack? = null
    private var pendingVideoTransceiver: RtpTransceiver? = null
    private var pendingAudioTransceiver: RtpTransceiver? = null
    private var pendingConnected = false
    private var mediaPeerId = 0L
    private var mediaSwitchCount = 0
    @Volatile private var stressEnabled = false
    private var stressAwaitingDisplay = false
    private var stressNextTcpAt = 0L
    private var stressRetryAt = Long.MAX_VALUE
    private var restartMode: String? = null
    private val mediaRequests = MediaRequests()
    private var restartOfferSent = false
    private var mediaLostAt = 0L
    private var lastDelivered = 0L
    private var id: String? = null
    private val closed = AtomicBoolean(false)
    private val connectionClock = ConnectionWatchdog()
    private var connectingIce = "NEW"
    private var nextConnectionSample = 0L
    private val connectionTick = object : Runnable {
        override fun run() {
            if (closed.get() || !connectionClock.active()) return
            val now = android.os.SystemClock.elapsedRealtime()
            if (failIfConnectionExpired(now)) return
            if (now >= nextConnectionSample) {
                diagnostics.connecting(connectingIce); nextConnectionSample = now + 5000
            }
            main.postDelayed(this, 100)
        }
    }
    private fun failIfConnectionExpired(now: Long): Boolean {
        val timeout = connectionClock.timeout(now) ?: return false
        diagnostics.event("CONNECT_TIMEOUT stage=${timeout.stage.code} elapsed_ms=${timeout.elapsedMs} total_elapsed_ms=${timeout.totalElapsedMs} total=${timeout.total}")
        connectionClock.stop();failure(ConnectionErrors.timeout(timeout.stage));return true
    }
    private fun connectionReady(ready: Boolean) {
        if (ready) { main.removeCallbacks(connectionTick); diagnostics.event("CONNECT_READY") }
    }
    private fun connectionException(error: Exception) {
        if(closed.get()) return
        val now=android.os.SystemClock.elapsedRealtime()
        if(failIfConnectionExpired(now)) return
        val stage=connectionClock.stage
        if(error is java.net.SocketTimeoutException) {
            diagnostics.event("CONNECT_TIMEOUT stage=${stage.code} elapsed_ms=${connectionClock.elapsed(now)} cause=http_request")
        }
        connectionClock.stop();failure(ConnectionErrors.exception(error,stage))
    }
    /** 3 s on fixed links, 15 s on cellular: a crowded cell stalls for seconds and then recovers. */
    private var iceGraceMs = 3_000L
    private var iceGrace = ConnectionGrace(iceGraceMs)
    private val iceTimeout = Runnable {
        val now = android.os.SystemClock.elapsedRealtime()
        // With the backup carrying input, media gets a minute to move to another path.
        if (!closed.get() && iceGrace.expired(now) && (!open(backupInput) || now - mediaLostAt >= 60_000)) {
            diagnostics.event("END_REASON ICE_RECOVERY_TIMEOUT")
            failure("网络通道未恢复，请重新连接")
        }
    }
    private val offerSent = AtomicBoolean(false)
    private var inputCongested = false
    private var gatheringComplete = false
    private var hasTurn = false
    private var gatheringStarted = 0L
    private var lastCandidateAt = 0L
    private val offerProbe = Runnable { submitOffer() }
    private var audioTrack: AudioTrack? = null
    private var audioEnabled=true
    private var audioTransceiver: RtpTransceiver? = null
    private var videoTransceiver: RtpTransceiver? = null
    private var localAudioSource: AudioSource? = null
    private var localAudioTrack: AudioTrack? = null
    private var cameraUplink: CameraUplink? = null
    private var prevAudioMode: Int? = null
    private var prevSpeakerphone: Boolean? = null
    var micEnabled = false; private set
    var cameraEnabled = false; private set
    val cameraFrontFacing: Boolean get() = cameraUplink?.frontFacing ?: true
    /**
     * WebRTC opens the device microphone as soon as a SEND_RECV audio m-line is negotiated,
     * even with no track attached. Keeping the send encoding inactive while the mic toggle is
     * off stops the send stream, so the audio device module releases AudioRecord and other
     * apps (voice messages, calls) keep the microphone.
     */
    private fun setAudioSendActive(tx: RtpTransceiver?, active: Boolean) {
        val sender = tx?.sender ?: return
        try {
            val params = sender.parameters
            var changed = false
            for (encoding in params.encodings) if (encoding.active != active) { encoding.active = active; changed = true }
            if (changed && !sender.setParameters(params)) diagnostics.event("AUDIO_SEND_ACTIVE_FAILED active=$active")
        } catch (e: Exception) { diagnostics.event("AUDIO_SEND_ACTIVE_ERROR ${e.javaClass.simpleName}") }
    }
    private fun updateCommunicationAudio(enable: Boolean) {
        try {
            val am = appContext.getSystemService(Context.AUDIO_SERVICE) as? android.media.AudioManager ?: return
            if (enable) {
                if (prevAudioMode == null) {
                    prevAudioMode = am.mode
                    @Suppress("DEPRECATION")
                    prevSpeakerphone = am.isSpeakerphoneOn
                }
                am.mode = android.media.AudioManager.MODE_IN_COMMUNICATION
                val externalOut = am.getDevices(android.media.AudioManager.GET_DEVICES_OUTPUTS).any {
                    it.type == android.media.AudioDeviceInfo.TYPE_WIRED_HEADSET ||
                        it.type == android.media.AudioDeviceInfo.TYPE_WIRED_HEADPHONES ||
                        it.type == android.media.AudioDeviceInfo.TYPE_BLUETOOTH_SCO ||
                        it.type == android.media.AudioDeviceInfo.TYPE_BLUETOOTH_A2DP ||
                        it.type == android.media.AudioDeviceInfo.TYPE_USB_HEADSET
                }
                if (!externalOut) {
                    @Suppress("DEPRECATION")
                    am.isSpeakerphoneOn = true
                }
                diagnostics.event("AUDIO_MODE communication externalOut=$externalOut")
            } else if (prevAudioMode != null) {
                val restoreMode = prevAudioMode ?: android.media.AudioManager.MODE_NORMAL
                am.mode = if (restoreMode == android.media.AudioManager.MODE_IN_COMMUNICATION) android.media.AudioManager.MODE_NORMAL else restoreMode
                @Suppress("DEPRECATION")
                am.isSpeakerphoneOn = prevSpeakerphone ?: false
                prevAudioMode = null
                prevSpeakerphone = null
            }
        } catch (e: Exception) { diagnostics.event("AUDIO_MODE_ERROR ${e.javaClass.simpleName}") }
    }
    fun setAudioEnabled(enabled:Boolean){
        checkMainThread()
        if(closed.get())return
        audioEnabled=enabled;audioTrack?.setEnabled(enabled)
    }
    fun setMicEnabled(enabled: Boolean): Boolean {
        checkMainThread()
        if (closed.get()) return false
        if (enabled == micEnabled) return micEnabled
        if (enabled) {
            val tx = audioTransceiver ?: return false
            // Switch to communication mode before AudioRecord opens so hardware AEC binds cleanly.
            updateCommunicationAudio(true)
            val constraints = MediaConstraints().apply {
                mandatory.add(MediaConstraints.KeyValuePair("googEchoCancellation", "true"))
                mandatory.add(MediaConstraints.KeyValuePair("googAutoGainControl", "true"))
                mandatory.add(MediaConstraints.KeyValuePair("googNoiseSuppression", "true"))
                mandatory.add(MediaConstraints.KeyValuePair("googHighpassFilter", "true"))
            }
            val src = factory.createAudioSource(constraints)
            val trk = factory.createAudioTrack("tablet-mic", src)
            trk.setEnabled(true)
            if (!tx.sender.setTrack(trk, false)) {
                trk.dispose(); src.dispose()
                updateCommunicationAudio(false)
                return false
            }
            try { pendingAudioTransceiver?.sender?.setTrack(trk, false) } catch (_: Exception) {}
            setAudioSendActive(tx, true)
            setAudioSendActive(pendingAudioTransceiver, true)
            localAudioSource = src; localAudioTrack = trk; micEnabled = true
            AvForegroundService.sync(appContext, micEnabled, cameraEnabled)
            diagnostics.event("UPLINK_MIC on")
        } else {
            setAudioSendActive(audioTransceiver, false)
            setAudioSendActive(pendingAudioTransceiver, false)
            try { audioTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
            try { pendingAudioTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
            try { localAudioTrack?.setEnabled(false); localAudioTrack?.dispose() } catch (_: Exception) {}
            try { localAudioSource?.dispose() } catch (_: Exception) {}
            localAudioTrack = null; localAudioSource = null; micEnabled = false
            updateCommunicationAudio(false)
            AvForegroundService.sync(appContext, micEnabled, cameraEnabled)
            diagnostics.event("UPLINK_MIC off")
        }
        return micEnabled
    }
    fun setCameraEnabled(enabled: Boolean, front: Boolean = true): Boolean {
        checkMainThread()
        if (closed.get()) return false
        if (enabled) {
            val tx = videoTransceiver ?: return false
            val cam = cameraUplink ?: CameraUplink(appContext, egl.eglBaseContext, factory).also { cameraUplink = it }
            val trk = cam.start(front) { err ->
                main.post {
                    if (!closed.get() && cameraEnabled) {
                        diagnostics.event("UPLINK_CAM error=$err")
                        setCameraEnabled(false)
                        avChanged(micEnabled, false, "平板摄像头已断开")
                    }
                }
            } ?: return false
            if (!tx.sender.setTrack(trk, false)) {
                cam.stop(); return false
            }
            try { pendingVideoTransceiver?.sender?.setTrack(trk, false) } catch (_: Exception) {}
            cameraEnabled = true
            AvForegroundService.sync(appContext, micEnabled, cameraEnabled)
            diagnostics.event("UPLINK_CAM on front=${cam.frontFacing}")
        } else {
            try { videoTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
            try { pendingVideoTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
            cameraUplink?.stop()
            cameraEnabled = false
            AvForegroundService.sync(appContext, micEnabled, cameraEnabled)
            diagnostics.event("UPLINK_CAM off")
        }
        return cameraEnabled
    }
    fun switchCamera(onSwitched: ((Boolean) -> Unit)? = null): Boolean = cameraUplink?.switchCamera(
        onDone = { front ->
            main.post {
                if (!closed.get() && cameraEnabled) {
                    diagnostics.event("UPLINK_CAM switch front=$front")
                    onSwitched?.invoke(front)
                }
            }
        },
        onError = { err ->
            main.post {
                if (!closed.get() && cameraEnabled) {
                    diagnostics.event("UPLINK_CAM switch_error=$err")
                    if (err.contains("No camera", ignoreCase = true)) {
                        avChanged(micEnabled, cameraEnabled, "没有可切换的其他摄像头")
                    } else {
                        setCameraEnabled(false)
                        avChanged(micEnabled, false, "切换摄像头失败，已关闭上传")
                    }
                }
            }
        }
    ) == true
    private var track: VideoTrack? = null
    private var quality = QualityTiers.DEFAULT
    private var cellular = false
    private var previousVideo: RTCStats? = null
    private var trendBase: RTCStats? = null
    private var recentBase: RTCStats? = null
    private var recent = "最近 5 s：—"
    private val appContext = context.applicationContext
    private val inputLatency = InputLatency()
    private var audioReported=false
    private var nextWifiSnapshot = 0L
    private val sinkFrames = java.util.concurrent.atomic.AtomicLong()
    private val tracePeer=java.util.concurrent.atomic.AtomicLong()
    private val traceFirstSink=AtomicBoolean()
    // RDPT is preferred. If its path fails, the host can resume WebRTC video and the viewer moves
    // media to TURN/TCP while retaining the last rendered RDPT frame until the replacement arrives.
    private var rdpt: RdptVideo? = null
    private var rdptChannel: DataChannel? = null
    private var rdptPermitted = false
    private var rdptFailures = 0          // consecutive attempts that ended; 0 after a stable (30 s) one
    private var rdptAttempt = 0           // all attempts of this session, for the log
    private var rdptEverActive = false
    private var rdptActiveSince = 0L
    private var rdptGaveUp = false
    private var rdptFallbackActive = false
    private var rdptFallbackSwitchPending = false
    private var rdptFallbackSwitchAttempted = false
    private var webrtcDesktopVideo = false
    private var fallbackStaged = false
    private val fallbackProbeTcp = Runnable {
        if (!webrtcFallbackFrameSeen.get()) requestRdptFallbackSwitch()
    }
    private val webrtcFallbackFrameSeen = AtomicBoolean()
    private val rdptRetry = Runnable { startRdpt() }
    private val rdptOpenTimeout = Runnable { if(!closed.get()&&!open(rdptChannel)&&!rdptEverActive)rdptGiveUp("channel") }
    private val rdptFallbackTimeout = Runnable {
        if (!closed.get() && rdptFallbackActive && !webrtcFallbackFrameSeen.get()) fallbackFailed("fallback_timeout")
    }
    private val renderSink = VideoSink { _ -> }   // The host keeps WebRTC desktop video paused while RDPT owns it.
    private val fallbackFrameQueued = AtomicBoolean()
    private val webrtcFallbackSink = VideoSink { frame ->
        // Only the first decoded replacement frame may retire RDPT. Serialize the decision
        // with timeout/cancel on the main thread, and keep the callback's texture alive.
        if (webrtcFallbackFrameSeen.get()) present(frame)
        else if (fallbackFrameQueued.compareAndSet(false, true)) {
            frame.retain()
            if (!main.post {
                try {
                    if (!closed.get() && !rdptGaveUp && rdptFallbackActive && webrtcDesktopVideo) {
                        if (fallbackStaged && rdpt?.recoveredDuringHandover() == true) {
                            cancelFallback()
                        } else {
                            webrtcFallbackFrameSeen.set(true)
                            present(frame)
                            main.removeCallbacks(rdptFallbackTimeout)
                            main.removeCallbacks(fallbackProbeTcp)
                            rdptFallbackSwitchPending = false
                            if (fallbackStaged && !sendRdptControl("rdpt-fallback commit")) {
                                rdptGiveUp("channel")
                                return@post
                            }
                            rdpt?.stop("fallback_confirmed", false)
                            diagnostics.event("RDPT_FALLBACK_FRAME media=${mediaPath.mode} switch=${restartMode ?: "idle"}")
                        }
                    }
                } finally {
                    frame.release()
                    fallbackFrameQueued.set(false)
                }
            }) {
                frame.release()
                fallbackFrameQueued.set(false)
            }
        }
    }
    private companion object {
        const val RDPT_RECOVERING = "抗丢包线路恢复中…"
    }
    private fun present(frame: VideoFrame) {
        if(closed.get())return
        sinkFrames.incrementAndGet()
        videoStallWatch.frame(android.os.SystemClock.elapsedRealtime())
        if(reconnectShown.get())main.post { if(!closed.get())markReconnecting(false) }
        val peerId=tracePeer.get()
        val first=peerId>0 && traceFirstSink.compareAndSet(false,true)
        if(first)recovery(peerId,"decoded_sink")
        renderer.onFrame(frame)
        if(first) {
            val scale=if(stressEnabled)0.1f else 0f
            // Register after queuing this new-peer frame, so an already queued
            // old-peer frame cannot satisfy the stress display acknowledgement.
            renderer.addFrameListener({ bitmap ->
                val displayed=scale==0f || bitmap != null
                bitmap?.recycle()
                if(displayed) {
                    recovery(peerId,"displayed_listener")
                    main.post { if(!closed.get() && mediaPeerId==peerId)stressAwaitingDisplay=false }
                } else if(tracePeer.get()==peerId)traceFirstSink.set(false)
            },scale)
        }
    }
    private fun recovery(peerId:Long,stage:String) {
        diagnostics.event("VIDEO_RECOVERY peer=$peerId stage=$stage elapsed_realtime_ms=${android.os.SystemClock.elapsedRealtime()}")
    }
    private val statsTick = object: Runnable {
        override fun run() {
            if (closed.get()) return
            val now=android.os.SystemClock.elapsedRealtime()
            if(now >= nextWifiSnapshot) { diagnostics.wifi(WifiSnapshot.read(appContext));nextWifiSnapshot=now+10_000 }
            val statsPeer=mediaPeer ?: peer
            statsPeer?.getStats { report -> main.post {
                if(closed.get() || statsPeer !== (mediaPeer ?: peer))return@post
                if(!audioReported){val audio=report.statsMap.values.firstOrNull{it.type=="inbound-rtp"&&(it.members["kind"]=="audio"||it.members["mediaType"]=="audio")};val samples=(audio?.members?.get("totalSamplesReceived") as? Number)?.toLong()?:0;if(samples>4800){audioReported=true;diagnostics.event("AUDIO_RECEIVED samples=$samples")}}
                val video=report.statsMap.values.firstOrNull { it.type=="inbound-rtp" && (it.members["kind"]=="video" || it.members["mediaType"]=="video") }
                val pairId=report.statsMap.values.firstOrNull { it.type=="transport" }?.members?.get("selectedCandidatePairId") as? String
                val pair=report.statsMap[pairId] ?: report.statsMap.values.firstOrNull { it.type=="candidate-pair"&&it.members["state"]=="succeeded"&&it.members["nominated"]==true }
                rdpt?.let { r ->
                    val label=r.label();diagnostics.media(label)
                    diagnostics.sample(r.sample()+" "+inputLatencySample());main.post { if(!closed.get())metrics(label) }
                }
                // WebRTC video is paused by the host: its fps/loss/jitter-buffer numbers are meaningless and must
                // not drive TCP switching (choosePath) or buffer resets.
                if(!webrtcFallbackFrameSeen.get()) { previousVideo=null;return@post }
                if (video!=null) {
                    fun value(s:RTCStats?,name:String)=(s?.members?.get(name) as? Number)?.toDouble()
                    val old=previousVideo;val dt=if(old!=null)(video.timestampUs-old.timestampUs)/1e6 else 0.0
                    val frames=value(video,"framesDecoded");val oldFrames=value(old,"framesDecoded")
                    val bytes=value(video,"bytesReceived");val oldBytes=value(old,"bytesReceived")
                    val fps=if(dt>0&&frames!=null&&oldFrames!=null)((frames-oldFrames)/dt).coerceAtLeast(0.0).toInt().toString() else "—"
                    val rate=if(dt>0&&bytes!=null&&oldBytes!=null)String.format(java.util.Locale.US,"%.1f",((bytes-oldBytes)*8/dt/1e6).coerceAtLeast(0.0)) else "—"
                    val rtt=value(pair,"currentRoundTripTime")?.let { (it*1000).toInt().toString() }?:"—"
                    val localCandidate=report.statsMap[pair?.members?.get("localCandidateId") as? String]?.members
                    val local=localCandidate?.get("candidateType") as? String
                    val remote=report.statsMap[pair?.members?.get("remoteCandidateId") as? String]?.members?.get("candidateType") as? String
                    val path=if(pair==null)"—" else ConnectionDiagnostics.path(local,remote,localCandidate?.get("relayProtocol") as? String)
                    val buffer=LatencyMetrics.averageMs(video.members,old?.members,"jitterBufferDelay","jitterBufferEmittedCount")
                    val bufferTarget=LatencyMetrics.averageMs(video.members,old?.members,"jitterBufferTargetDelay","jitterBufferEmittedCount")
                    val bufferMinimum=LatencyMetrics.averageMs(video.members,old?.members,"jitterBufferMinimumDelay","jitterBufferEmittedCount")
                    val decode=LatencyMetrics.averageMs(video.members,old?.members,"totalDecodeTime","framesDecoded")
                    val loss=LatencyMetrics.lossPercent(video.members,old?.members)
                    if(dt>0)main.post { if(!closed.get() && statsPeer === (mediaPeer ?: peer)) {
                        choosePath(loss)
                        if (restartMode == null && bufferWatch.sample(android.os.SystemClock.elapsedRealtime(),buffer)) {
                            diagnostics.event("BUFFER_RESET delay_ms=$buffer method=fresh_media keyframe=new_stream")
                            switchMedia(if(mediaPath.mode == "udp" && open(backupInput)) "tcp" else mediaPath.mode,"buffer_backlog",true)
                        }
                    } }
                    val input=inputLatency.snapshot(android.os.SystemClock.elapsedRealtime())
                    val inputSample=inputSampleText(input)
                    diagnostics.sample("MEDIA_SAMPLE mode=${mediaPath.mode} buffer_ms=${LatencyMetrics.label(buffer)} decode_ms=${LatencyMetrics.label(decode)} loss_percent=${LatencyMetrics.label(loss)} fps=$fps rtt_ms=$rtt packets_lost=${video.members["packetsLost"] ?: "unknown"} packets_received=${video.members["packetsReceived"] ?: "unknown"} pointer_transport=${if(open(pointerBackup))"tcp" else "udp"} $inputSample")
                    val inputLabel=input.entries.joinToString("\n") { (path,sample) ->
                        "输入往返 p50 ${LatencyMetrics.label(sample.p50)} / p95 ${LatencyMetrics.label(sample.p95)} / max ${LatencyMetrics.label(sample.max)} ms · n=${sample.count} · ${path.label}"
                    }.ifEmpty { "输入往返 p50 — / p95 — / max — ms · n=0" }
                    val stages="$inputLabel\n目标缓冲 ${LatencyMetrics.label(bufferTarget)} ms · 最小缓冲 ${LatencyMetrics.label(bufferMinimum)} ms · playout 0–20 ms\n缓冲 ${LatencyMetrics.label(buffer)} ms · 解码 ${LatencyMetrics.label(decode)} ms · 丢包 ${LatencyMetrics.label(loss)}%"
                    diagnostics.drop("DROP inbound_received=${video.members["framesReceived"] ?: "unknown"} inbound_decoded=${video.members["framesDecoded"] ?: "unknown"} inbound_dropped=${video.members["framesDropped"] ?: "unknown"} sink_frames=${sinkFrames.get()} receiver_queue_drop=unknown decoder_drop=unknown renderer_drop=unknown source=RTCInboundRtpStreamStats screen_refresh_cause=unmeasured")
                    // Record when a visible glitch is likely, so stutters can be matched to causes later.
                    val freezes=LatencyMetrics.delta(video.members,old?.members,"freezeCount")?.toInt()?:0
                    val drops=LatencyMetrics.delta(video.members,old?.members,"framesDropped")?.toInt()?:0
                    if((loss?:0.0)>=1.0||freezes>0||drops>0)diagnostics.glitch("MEDIA_GLITCH loss=${LatencyMetrics.label(loss)}% freeze+$freezes drop+$drops nack+${LatencyMetrics.delta(video.members,old?.members,"nackCount")?.toInt()?:0} pli+${LatencyMetrics.delta(video.members,old?.members,"pliCount")?.toInt()?:0} fps=$fps rtt=$rtt kbps=${rate}")
                    val label="RTT $rtt ms · $fps FPS · $rate Mbps · ${value(video,"frameWidth")?.toInt()?:0}×${value(video,"frameHeight")?.toInt()?:0} · $path\n$stages"
                    val candidates=report.statsMap.values.filter{it.type=="local-candidate"}.groupingBy{it.members["candidateType"] as? String?:"other"}.eachCount()
                    val pairs=ConnectionDiagnostics.pairSummary(report.statsMap.values.filter{it.type=="candidate-pair"}.map{it.members},report.statsMap.values.filter{it.type=="local-candidate"}.associate{it.id to it.members})
                    // Cumulative counters hide when a long session went bad; a short window shows the current state.
                    val since=recentBase
                    if(since==null)recentBase=video
                    else if(video.timestampUs-since.timestampUs>=5_000_000L){
                        fun d(key:String)=LatencyMetrics.delta(video.members,since.members,key)?.toLong()?:0
                        val received=d("framesReceived");val dropped=d("framesDropped")
                        val share=if(received>0)String.format(java.util.Locale.US,"%.1f",dropped*100.0/received) else "—"
                        recent="最近 5 s：收帧 $received 丢帧 $dropped ($share%) 冻结 ${d("freezeCount")} 丢包 ${d("packetsLost")} nack ${d("nackCount")}"
                        recentBase=video
                    }
                    diagnostics.media("$label\n$recent\nICE selected local=${local?:"—"} remote=${remote?:"—"}; local host=${candidates["host"]?:0} srflx=${candidates["srflx"]?:0} relay=${candidates["relay"]?:0}; $pairs; lost=${value(video,"packetsLost")?.toLong()?:0}/${value(video,"packetsReceived")?.toLong()?:0} dropped=${value(video,"framesDropped")?.toLong()?:0} freezes=${value(video,"freezeCount")?.toLong()?:0} nack=${value(video,"nackCount")?.toLong()?:0} pli=${value(video,"pliCount")?.toLong()?:0}")
                    val base=trendBase
                    if(base==null)trendBase=video
                    else if(video.timestampUs-base.timestampUs>=300_000_000L){trend(video,base,input);trendBase=video}
                    previousVideo=video;main.post { if(!closed.get())metrics(label) }
                }
            } }
            main.postDelayed(this,500)
        }
    }
    private fun inputSampleText(input: Map<InputLatency.Path, InputLatency.Summary>) =
        input.entries.joinToString(" ") { (path,sample) -> "input_${path.name.lowercase()}_p95_ms=${LatencyMetrics.label(sample.p95)} input_${path.name.lowercase()}_n=${sample.count}" }
    private fun inputLatencySample() = inputSampleText(inputLatency.snapshot(android.os.SystemClock.elapsedRealtime())).let { "pointer_transport=${if(open(pointerBackup))"tcp" else "udp"} $it" }
    /** Five-minute window: shows whether drops, decode time or pacing drift as the session ages. */
    private fun trend(video: RTCStats, base: RTCStats, input: Map<InputLatency.Path, InputLatency.Summary>) {
        val now=video.members;val old=base.members
        fun d(key:String)=LatencyMetrics.delta(now,old,key)?.toLong()?:0
        val seconds=(video.timestampUs-base.timestampUs)/1e6
        val decoded=d("framesDecoded")
        val thermal=if(android.os.Build.VERSION.SDK_INT>=29)(appContext.getSystemService(Context.POWER_SERVICE) as? android.os.PowerManager)?.currentThermalStatus?.toString()?:"—" else "—"
        val runtime=Runtime.getRuntime();val heap=(runtime.totalMemory()-runtime.freeMemory())/1_048_576
        fun inputField(value: (InputLatency.Summary) -> String)=input.entries.joinToString(",") { (path,sample) -> "${path.code}:${value(sample)}" }.ifEmpty { "—" }
        diagnostics.trend("TREND fps=${(decoded/seconds).toInt()} drop+${d("framesDropped")} freeze+${d("freezeCount")} lost+${d("packetsLost")} nack+${d("nackCount")} pli+${d("pliCount")}" +
            " buffer=${LatencyMetrics.label(LatencyMetrics.averageMs(now,old,"jitterBufferDelay","jitterBufferEmittedCount"))}ms" +
            " decode=${LatencyMetrics.label(LatencyMetrics.averageMs(now,old,"totalDecodeTime","framesDecoded"))}ms" +
            " pacing=${LatencyMetrics.label(LatencyMetrics.frameIntervalJitterMs(now,old))}ms" +
            " decoder=${now["decoderImplementation"]?:"—"} thermal=$thermal heap=${heap}MB native=${android.os.Debug.getNativeHeapAllocatedSize()/1_048_576}MB" +
            " input_p50=${inputField { LatencyMetrics.label(it.p50) }} input_p95=${inputField { LatencyMetrics.label(it.p95) }}" +
            " input_max=${inputField { LatencyMetrics.label(it.max) }} input_n=${inputField { it.count.toString() }}" +
            " input_path=${input.keys.joinToString(",") { it.code }.ifEmpty { "none" }}")
    }
    init {
        diagnostics.attachLogDir(context.getExternalFilesDir("logs") ?: java.io.File(context.filesDir, "logs"))
        // FlexFEC repairs scattered loss without waiting a round trip for retransmission.
        PeerConnectionFactory.initialize(PeerConnectionFactory.InitializationOptions.builder(context.applicationContext)
            .setInjectableLogger({ message, severity, tag ->
                if(tag == "EglRenderer" && message.contains("Duration:") && message.contains("Dropped:"))diagnostics.renderer(message)
                if(severity == Logging.Severity.LS_ERROR)android.util.Log.e(tag,message)
            },Logging.Severity.LS_INFO)
            .setFieldTrials("WebRTC-FlexFEC-03-Advertised/Enabled/WebRTC-FlexFEC-03/Enabled/WebRTC-ForcePlayoutDelay/min_ms:0,max_ms:20/WebRTC-ZeroPlayoutDelay/min_pacing:1ms/").createInitializationOptions())
        val audioDevice=org.webrtc.audio.JavaAudioDeviceModule.builder(context.applicationContext)
            .setAudioSource(android.media.MediaRecorder.AudioSource.VOICE_COMMUNICATION)
            .setUseHardwareAcousticEchoCanceler(true)
            .setUseHardwareNoiseSuppressor(true)
            .setAudioAttributes(android.media.AudioAttributes.Builder().setUsage(android.media.AudioAttributes.USAGE_MEDIA).setContentType(android.media.AudioAttributes.CONTENT_TYPE_MUSIC).build())
            .createAudioDeviceModule()
        factory = PeerConnectionFactory.builder()
            .setAudioDeviceModule(audioDevice)
            .setVideoDecoderFactory(DefaultVideoDecoderFactory(egl.eglBaseContext))
            .setVideoEncoderFactory(DefaultVideoEncoderFactory(egl.eglBaseContext, true, true)).createPeerConnectionFactory()
        audioDevice.release()
        renderer.init(egl.eglBaseContext, null)
        renderer.setScalingType(RendererCommon.ScalingType.SCALE_ASPECT_FIT)
        renderer.setEnableHardwareScaler(true)
        main.post(videoStallTick)
    }
    private fun report(text: String) { main.post { if (!closed.get()) status(text) } }
    private fun uploadDiagLogAsync() {
        val now = android.os.SystemClock.elapsedRealtime()
        synchronized(this) {
            if (lastDiagUploadMs != 0L && now - lastDiagUploadMs < 60_000L) return
            val currentPairing = pairing ?: return
            val lines = diagnostics.recentLines(120)
            if (lines.isEmpty()) return
            lastDiagUploadMs = now
            val payload = org.json.JSONObject().put("source", "android").put("device", diagnostics.deviceLabel())
                .put("lines", org.json.JSONArray(lines)).toString()
            Thread({ try { currentPairing.request("POST", "/v1/diag-log", payload, budgetMs = 3000L) } catch (_: Exception) {} }, "diagnostics-upload").apply { isDaemon = true }.start()
        }
    }
    private fun failure(text: String) {
        main.post { if (!closed.get()) {
            diagnostics.event("SESSION_FAILURE $text")
            markReconnecting(false); disconnected(text)
            uploadDiagLogAsync()
        } }
    }
    private fun observer(done: (SessionDescription?) -> Unit) = object : SdpObserver {
        override fun onCreateSuccess(sdp: SessionDescription) { main.post { if(!closed.get())done(sdp) } }
        override fun onSetSuccess() { main.post { if(!closed.get())done(null) } }
        override fun onCreateFailure(error: String) = failure("协商失败：$error")
        override fun onSetFailure(error: String) = failure("协商失败：$error")
    }
    /** [cellular] asks the host for a lower ceiling (see quality.hpp); older hosts ignore the line. */
    fun connect(link: String, quality: String = QualityTiers.DEFAULT, cellular: Boolean = false, startedAt: Long = android.os.SystemClock.elapsedRealtime()) {
        checkMainThread()
        check(peer == null)
        require(quality in QualityTiers.supportedValues);this.quality=quality;this.cellular=cellular;iceGraceMs=if(cellular)15_000L else 3_000L;iceGrace=ConnectionGrace(iceGraceMs)
        if (cellular) diagnostics.event("NETWORK_CAP cellular 4Mbps/60fps")
        connectionClock.begin(startedAt); main.post(connectionTick)
        pairing = Pairing(link,diagnostics)
        diagnostics.event(if (pairing!!.isPublic) "MODE PUBLIC relayOnly=${pairing!!.relayOnly}" else "MODE LAN")
        report(if (pairing!!.isPublic) "正在连接公网服务器…" else "正在建立局域网连接…")
        io.execute {
            try {
                val ice = pairing!!.ice(connectionClock.remaining(android.os.SystemClock.elapsedRealtime()))
                diagnostics.event("ICE_CONFIG urls=${ice?.urls?.size ?: 0}")
                main.post { if (!closed.get()) try { beginConnection(ice) } catch (e: Exception) { diagnostics.event("ICE_CREATE_ERROR ${e.javaClass.simpleName}");connectionException(e) } }
            } catch (e: Exception) { diagnostics.event("ICE_CONFIG_ERROR ${e.javaClass.simpleName}");connectionException(e) }
        }
    }
    /** UDP mode keeps the pairing's normal candidates; TCP mode uses only the TCP relay. */
    private fun configuration(ice: Pairing.Ice?, tcp: Boolean) = PeerConnection.RTCConfiguration(when {
        ice == null -> emptyList()
        tcp -> listOf(PeerConnection.IceServer.builder(IceServers.tcpUrls(ice.urls)).setUsername(ice.username).setPassword(ice.password).createIceServer())
        else -> buildList {
            add(PeerConnection.IceServer.builder(ice.urls).setUsername(ice.username).setPassword(ice.password).createIceServer())
            val stun=IceServers.stunUrls(ice.urls)
            if(!pairing!!.relayOnly && stun.isNotEmpty())add(PeerConnection.IceServer.builder(stun).createIceServer())
        }
    }).apply {
        sdpSemantics = PeerConnection.SdpSemantics.UNIFIED_PLAN
        if (tcp || pairing!!.relayOnly) iceTransportsType = PeerConnection.IceTransportsType.RELAY
    }
    private fun beginConnection(ice: Pairing.Ice?) {
        checkMainThread()
        connectionClock.enter(ConnectionWatchdog.Stage.GATHERING,android.os.SystemClock.elapsedRealtime())
        hasTurn = ice != null && ice.urls.isNotEmpty()
        this.ice = ice
        gatheringStarted = android.os.SystemClock.elapsedRealtime()
        lastCandidateAt = gatheringStarted
        val config = configuration(ice, false)
        peer = factory.createPeerConnection(config, object : PeerConnection.Observer {
            override fun onSignalingChange(state: PeerConnection.SignalingState) { diagnostics.event("SIGNALING $state") }
            override fun onIceConnectionChange(state: PeerConnection.IceConnectionState) {
                diagnostics.event("ICE $state")
                main.post { handleIceState(state) }
            }
            override fun onIceConnectionReceivingChange(receiving: Boolean) {}
            override fun onIceGatheringChange(state: PeerConnection.IceGatheringState) {
                diagnostics.event("GATHERING $state")
                main.post {
                    if (!closed.get()) {
                        gatheringComplete = state == PeerConnection.IceGatheringState.COMPLETE
                        scheduleOfferProbe()
                    }
                }
            }
            override fun onIceCandidate(candidate: IceCandidate) {
                diagnostics.candidate(candidate.sdp)
                main.post {
                    if (!closed.get()) {
                        lastCandidateAt = android.os.SystemClock.elapsedRealtime()
                        scheduleOfferProbe()
                    }
                }
            }
            override fun onIceCandidateError(event: IceCandidateErrorEvent) {
                val transport = when {
                    event.url.contains("transport=tcp") -> "TURN_TCP"
                    event.url.contains("transport=udp") -> "TURN_UDP"
                    else -> "OTHER"
                }
                diagnostics.event("CANDIDATE_ERROR $transport ${event.errorCode}")
            }
            override fun onConnectionChange(state: PeerConnection.PeerConnectionState) {
                diagnostics.event("PEER $state")
                main.post { if(!closed.get() && state == PeerConnection.PeerConnectionState.CONNECTED)
                    connectionReady(connectionClock.peerConnected(android.os.SystemClock.elapsedRealtime())) }
            }
            override fun onIceCandidatesRemoved(candidates: Array<out IceCandidate>) {}
            override fun onAddStream(stream: MediaStream) {}
            override fun onRemoveStream(stream: MediaStream) {}
            override fun onDataChannel(dc: DataChannel) {}
            override fun onRenegotiationNeeded() {}
            override fun onAddTrack(receiver: RtpReceiver, streams: Array<out MediaStream>) {
                // Receiver and track wrappers belong to the PC. Read them only on
                // the owner thread, after checking that it still carries media.
                main.post {
                    if(closed.get() || mediaPeer != null)return@post
                    when(val incoming=receiver.track()) {
                        is AudioTrack -> { audioTrack=incoming;incoming.setEnabled(audioEnabled);diagnostics.event("AUDIO_TRACK") }
                        is VideoTrack -> {
                            if(track !== incoming) {
                                track?.removeSink(renderSink);track?.removeSink(webrtcFallbackSink)
                                track=incoming
                                incoming.addSink(if(webrtcDesktopVideo) webrtcFallbackSink else renderSink)
                            }
                            diagnostics.event("VIDEO_TRACK")
                        }
                    }
                }
            }
        }) ?: error("无法创建 WebRTC 会话")
        val vtx = peer!!.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO,
            RtpTransceiver.RtpTransceiverInit(RtpTransceiver.RtpTransceiverDirection.SEND_RECV))
        videoTransceiver = vtx
        val codecs=factory.getRtpReceiverCapabilities(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO).codecs
        vtx.setCodecPreferences(codecs.sortedBy {if(it.name.equals("H264",true))0 else 1})
        audioTransceiver = peer!!.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_AUDIO,
            RtpTransceiver.RtpTransceiverInit(RtpTransceiver.RtpTransceiverDirection.SEND_RECV))
        setAudioSendActive(audioTransceiver, micEnabled)
        channel = peer!!.createDataChannel("rdpplus-input-v1", DataChannel.Init()).also { dc ->
            dc.registerObserver(object : DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount: Long) {}
                override fun onStateChange() {
                    main.post { if (!closed.get()) {
                        val state = dc.state()
                        diagnostics.event("DATA_CHANNEL $state")
                        if (state == DataChannel.State.OPEN) connectionReady(connectionClock.inputOpen())
                        if (state == DataChannel.State.CLOSED) inputClosed()
                    } }
                }
                override fun onMessage(buffer: DataChannel.Buffer) {
                    val receivedAt=android.os.SystemClock.elapsedRealtime()
                    deliver(buffer,receivedAt,InputLatency.Path.PRIMARY,dc)
                }
            })
        }
        peer!!.createOffer(observer { sdp -> if (sdp != null) peer?.setLocalDescription(observer {}, sdp) }, MediaConstraints())
        report("正在建立加密连接…")
        main.post(statsTick)
        scheduleOfferProbe()
    }
    private fun handleIceState(state: PeerConnection.IceConnectionState) {
        if (closed.get()) return
        connectingIce=state.name
        if(state==PeerConnection.IceConnectionState.CHECKING) connectionClock.iceChecking(android.os.SystemClock.elapsedRealtime())
        if(state==PeerConnection.IceConnectionState.CONNECTED || state==PeerConnection.IceConnectionState.COMPLETED) connectionClock.iceConnected()
        when (state) {
            PeerConnection.IceConnectionState.CONNECTED, PeerConnection.IceConnectionState.COMPLETED -> {
                if (mediaPeer != null) return
                val recovered = iceGrace.clear()
                main.removeCallbacks(iceTimeout)
                if (recovered) diagnostics.event("ICE_RECOVERED")
                report(if (recovered) "连接已恢复" else "已连接，等待桌面")
            }
            PeerConnection.IceConnectionState.DISCONNECTED, PeerConnection.IceConnectionState.FAILED -> {
                val now = android.os.SystemClock.elapsedRealtime()
                if (open(backupInput)) {
                    // Input still flows over the backup; media moves to the TCP relay.
                    if (mediaPeer == null) mediaLost(state.name) else diagnostics.event("FIRST_PATH $state")
                } else if (state == PeerConnection.IceConnectionState.FAILED) {
                    iceGrace.clear(); main.removeCallbacks(iceTimeout)
                    diagnostics.event("END_REASON ICE_FAILED")
                    failure("网络通道失败，请重新连接（ICE FAILED）")
                } else if (iceGrace.begin(now)) {
                    mediaLostAt = now
                    diagnostics.event("ICE_RECOVERY_WAIT ${iceGraceMs}ms")
                    report("网络波动，正在等待恢复…")
                    main.postDelayed(iceTimeout, iceGraceMs)
                }
            }
            else -> {}
        }
    }
    private fun open(dc: DataChannel?) = dc != null && dc.state() == DataChannel.State.OPEN
    /** Input from either channel; each numbered message is applied once. */
    private fun deliver(buffer: DataChannel.Buffer, receivedAt: Long, path: InputLatency.Path, input: DataChannel) {
        if (!buffer.binary) {
            if(buffer.data.remaining()!=SessionTakeover.NOTICE.length)return
            val notice=ByteArray(buffer.data.remaining());buffer.data.get(notice)
            if(SessionTakeover.notice(notice)) {
                main.post {
                    if(closed.get() || (input !== channel && input !== backupInput))return@post
                    input.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap(SessionTakeover.ACK.toByteArray()),false))
                    diagnostics.event("SESSION_TAKEOVER");failure(SessionTakeover.MESSAGE)
                }
            }
            return
        }
        if (buffer.data.remaining() > 4120) { failure("输入消息过大"); return }
        val bytes = ByteArray(buffer.data.remaining()); buffer.data.get(bytes)
        main.post { if (!closed.get()) {
            val message = Wire.decode(java.nio.ByteBuffer.wrap(bytes))
            when {
                message == null -> failure("无效的输入消息")
                message.type != Wire.WELCOME && message.seq <= lastDelivered -> {}
                else -> { lastDelivered = message.seq; receive(message) }
            }
            // Measure every pong copy, including the one skipped by input deduplication.
            // receivedAt was captured before posting; the main queue is outside this RTT.
            if(message?.type==Wire.PONG)inputLatency.pong(message.payload.getLong(0),receivedAt,path)
        } }
    }
    private fun inputClosed() {
        if (open(channel) || open(backupInput)) { diagnostics.event("INPUT_PATH_CLOSED"); return }
        diagnostics.event("END_REASON INPUT_CHANNEL_CLOSED"); failure("输入通道已关闭")
    }
    private fun sdpObserver(failed: (String) -> Unit, done: (SessionDescription?) -> Unit) = object : SdpObserver {
        override fun onCreateSuccess(sdp: SessionDescription) { main.post { if (!closed.get()) done(sdp) } }
        override fun onSetSuccess() { main.post { if (!closed.get()) done(null) } }
        override fun onCreateFailure(error: String) { main.post { if (!closed.get()) failed(error) } }
        override fun onSetFailure(error: String) { main.post { if (!closed.get()) failed(error) } }
    }
    private fun sendSignal(text: String): Boolean {
        val dc = backupSignal?.takeIf { open(it) } ?: signal?.takeIf { open(it) } ?: return false
        return dc.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap(text.toByteArray()), false))
    }
    /** Host capability 8: it accepts a TCP-relayed backup connection. */
    fun enableBackupCapability() {
        if (closed.get() || signal != null || !hasTurn || IceServers.tcpUrls(ice?.urls.orEmpty()).isEmpty()) return
        signal = peer?.createDataChannel("rdpplus-signal-v1", DataChannel.Init())?.also { dc ->
            dc.registerObserver(object : DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount: Long) {}
                override fun onStateChange() { main.post { if (!closed.get() && dc.state() == DataChannel.State.OPEN) startBackup() } }
                override fun onMessage(buffer: DataChannel.Buffer) = signalMessage(buffer)
            })
            main.post { if (!closed.get() && dc.state() == DataChannel.State.OPEN) startBackup() }
        }
    }
    private val backupRetry = Runnable { startBackup() }
    private fun startBackup() {
        if (closed.get() || backupPeer != null || backupAttempts >= 5) return
        backupAttempts++
        diagnostics.event("BACKUP_CREATE attempt=$backupAttempts")
        io.execute {
            // Fresh credentials: relay allocations need an unexpired username.
            val fresh = try { pairing?.ice() } catch (e: Exception) { diagnostics.event("BACKUP_ICE_ERROR ${e.javaClass.simpleName}"); null }
            main.post { if (!closed.get()) { if (fresh != null) ice = fresh; createBackup() } }
        }
    }
    private fun createBackup() {
        checkMainThread()
        if (backupPeer != null || ice == null) return
        backupOfferSent = false
        var created: PeerConnection? = null
        created = factory.createPeerConnection(configuration(ice, true), object : PeerConnection.Observer {
            override fun onIceGatheringChange(state: PeerConnection.IceGatheringState) {
                if (state == PeerConnection.IceGatheringState.COMPLETE) main.post { if(!closed.get() && backupPeer === created)sendBackupOffer() }
            }
            override fun onConnectionChange(state: PeerConnection.PeerConnectionState) {
                diagnostics.event("BACKUP $state")
                if (state == PeerConnection.PeerConnectionState.FAILED) main.post { if (!closed.get() && backupPeer === created) { dropBackup(); main.postDelayed(backupRetry, 10_000) } }
            }
            override fun onSignalingChange(state: PeerConnection.SignalingState) {}
            override fun onIceConnectionChange(state: PeerConnection.IceConnectionState) {}
            override fun onIceConnectionReceivingChange(receiving: Boolean) {}
            override fun onIceCandidate(candidate: IceCandidate) {}
            override fun onIceCandidatesRemoved(candidates: Array<out IceCandidate>) {}
            override fun onAddStream(stream: MediaStream) {}
            override fun onRemoveStream(stream: MediaStream) {}
            override fun onDataChannel(dc: DataChannel) {}
            override fun onRenegotiationNeeded() {}
        }) ?: run { diagnostics.event("BACKUP_CREATE_FAILED"); return }
        val pc = created!!
        backupPeer = pc
        if(pointerBackupPermitted)pointerBackup=createPointer(pc,"tcp")
        backupInput = pc.createDataChannel("rdpplus-input-tcp-v1", DataChannel.Init()).also { dc ->
            dc.registerObserver(object : DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount: Long) {}
                override fun onStateChange() { main.post { if (!closed.get() && dc === backupInput) {
                    diagnostics.event("BACKUP_INPUT ${dc.state()}")
                    if (dc.state() == DataChannel.State.CLOSED) inputClosed()
                } } }
                override fun onMessage(buffer: DataChannel.Buffer) {
                    val receivedAt=android.os.SystemClock.elapsedRealtime()
                    deliver(buffer,receivedAt,InputLatency.Path.BACKUP,dc)
                }
            })
        }
        backupSignal = pc.createDataChannel("rdpplus-signal-v1", DataChannel.Init()).also { dc ->
            dc.registerObserver(object : DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount: Long) {}
                override fun onStateChange() {}
                override fun onMessage(buffer: DataChannel.Buffer) = signalMessage(buffer)
            })
        }
        pc.createOffer(sdpObserver({ if(backupPeer === pc)diagnostics.event("BACKUP_SDP_ERROR") }) { sdp ->
            if (backupPeer === pc && sdp != null) pc.setLocalDescription(sdpObserver({ if(backupPeer === pc)diagnostics.event("BACKUP_SDP_ERROR") }) {}, sdp)
        }, MediaConstraints())
        // Some networks never report COMPLETE; a TCP relay candidate is enough.
        main.postDelayed({ if (!closed.get() && backupPeer === pc) sendBackupOffer() }, 8000)
    }
    private fun sendBackupOffer() {
        val sdp = backupPeer?.localDescription?.description ?: return
        if (backupOfferSent || !sdp.contains(" typ relay")) return
        if (sendSignal("control-offer\n$sdp")) { backupOfferSent = true; diagnostics.event("BACKUP_OFFER") }
    }
    private fun dropBackup() {
        checkMainThread()
        val channels=listOfNotNull(backupInput, backupSignal, pointerBackup)
        val pc=backupPeer
        pointerBackup=null;backupInput=null;backupSignal=null;backupPeer=null
        for (dc in channels) { dc.unregisterObserver(); dc.close(); dc.dispose() }
        if(pc != null)disposeMediaPeer(pc, -1, "backup")
    }
    private fun signalMessage(buffer: DataChannel.Buffer) {
        if (buffer.binary || buffer.data.remaining() > 65536) return
        val bytes = ByteArray(buffer.data.remaining()); buffer.data.get(bytes)
        main.post { if (!closed.get()) {
            val text = String(bytes); val kind = text.substringBefore('\n'); val sdp = text.substringAfter('\n', "")
            when (kind) {
                "control-answer" -> backupPeer?.setRemoteDescription(sdpObserver({ diagnostics.event("BACKUP_SDP_ERROR") }) {}, SessionDescription(SessionDescription.Type.ANSWER, sdp))
                "media-answer" -> pendingMedia?.let { pc ->
                    if (mediaRequests.accept(sdp)) pc.setRemoteDescription(sdpObserver({ if (pendingMedia === pc) restartFailed("answer") }) {}, SessionDescription(SessionDescription.Type.ANSWER, sdp))
                    else diagnostics.event("MEDIA_ANSWER_IGNORED reason=duplicate_old_or_invalid_request")
                }
                "media-reject" -> restartFailed("rejected")
            }
        } }
    }
    private fun choosePath(loss: Double?) {
        val action = mediaPath.sample(android.os.SystemClock.elapsedRealtime(), loss)
        if (restartMode != null || !open(backupInput)) return
        when (action) {
            MediaPath.Action.TO_TCP -> { report("网络受限，正在切换到 TCP 线路…"); switchMedia("tcp", "loss") }
            MediaPath.Action.TO_UDP -> if (!rdptFallbackActive) switchMedia("udp", "retry")
            MediaPath.Action.NONE -> {}
        }
    }
    private val restartTimeout = Runnable { restartFailed("timeout") }
    private fun checkMainThread() { check(Looper.myLooper() === Looper.getMainLooper()) { "WebRTC ownership must stay on main" } }
    /** Persist both sides of native lifetime operations, not just the 30 s heartbeat. */
    private fun mediaEvent(event: String) {
        diagnostics.event(event)
        android.util.Log.i("RDPPlusMedia",event)
        ExitRecords.save(appContext,diagnostics.snapshot())
    }
    private fun disposeMediaPeer(pc: PeerConnection, peerId: Long, role: String) {
        checkMainThread()
        mediaEvent("MEDIA_PC_DISPOSE_BEGIN peer=$peerId role=$role thread=${Thread.currentThread().name}")
        pc.close()
        pc.dispose()
        mediaEvent("MEDIA_PC_DISPOSE_END peer=$peerId role=$role thread=${Thread.currentThread().name}")
    }
    /** Debug APK only. Timed stress uses the same offer, receiver and retirement path. */
    fun enableMediaSwitchStress() {
        checkMainThread()
        check(appContext.applicationInfo.flags and android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE != 0)
        check(!closed.get() && !stressEnabled)
        stressEnabled=true
        stressNextTcpAt=android.os.SystemClock.elapsedRealtime()+30_000
        mediaEvent("MEDIA_STRESS_ENABLED force_tcp_ms=30000 retry_udp_ms=10000")
        main.post(stressTick)
    }
    fun debugMediaSwitchCount(): Int { checkMainThread();return mediaSwitchCount }
    private val stressTick=object:Runnable {
        override fun run() {
            if(closed.get() || !stressEnabled)return
            val now=android.os.SystemClock.elapsedRealtime()
            if(restartMode == null && !stressAwaitingDisplay && open(backupInput)) {
                if(mediaPath.mode == "tcp" && now>=stressRetryAt) switchMedia("udp","retry")
                else if(mediaPath.mode == "udp" && now>=stressNextTcpAt) {
                    stressNextTcpAt=now+30_000
                    switchMedia("tcp","debug_force",true)
                }
            }
            main.postDelayed(this,100)
        }
    }
    /** The connection carrying media lost its path while the backup still carries input. */
    private fun mediaLost(reason: String) {
        val now = android.os.SystemClock.elapsedRealtime()
        if (iceGrace.begin(now)) { mediaLostAt = now; diagnostics.event("ICE_RECOVERY_WAIT backup"); main.postDelayed(iceTimeout, 60_000) }
        report("网络受限，正在切换线路…")
        switchMedia("tcp", reason)
    }
    /**
     * Moves media to a fresh connection, negotiated over the in-session signal channel.
     * An ICE restart would not do: WebRTC keeps a higher-ranked old pair that still
     * answers checks, even while it loses most packets.
     */
    private fun switchMedia(mode: String, reason: String, reset: Boolean = false) {
        checkMainThread()
        if (closed.get() || restartMode != null || (!reset && mode == "udp" && mediaPath.mode == "udp")) return
        if(stressEnabled && stressAwaitingDisplay)return
        if (!open(backupSignal) && !open(signal)) return
        restartMode = mode; restartOfferSent = false
        val request = mediaRequests.begin()
        mediaEvent("MEDIA_SWITCH $mode reason=$reason peer=$request")
        main.postDelayed(restartTimeout, 15_000)
        io.execute {
            // The host may have re-registered on the public server (new room) while this session
            // stayed up; /v1/ice then answers 404 for the old room. Direct paths do not need fresh
            // credentials, so keep the ones we have (as startBackup does) instead of failing.
            val fresh = try { pairing?.ice() } catch (e: Exception) {
                diagnostics.event("MEDIA_ICE_STALE ${(e as? SignalHttpException)?.status ?: e.javaClass.simpleName} cached=${ice != null}")
                if (ice == null) { main.post { if (mediaRequests.isCurrent(request)) restartFailed("ice_config_${e.javaClass.simpleName}") };return@execute }
                null
            }
            main.post {
                if (closed.get() || restartMode != mode || !mediaRequests.isCurrent(request)) return@post
                if (fresh != null) ice = fresh
                createMediaPeer(mode)
            }
        }
    }
    private fun createMediaPeer(mode: String) {
        checkMainThread()
        val traceId=mediaRequests.currentId()
        var created: PeerConnection? = null
        created = factory.createPeerConnection(configuration(ice, mode == "tcp"), object : PeerConnection.Observer {
            override fun onIceGatheringChange(state: PeerConnection.IceGatheringState) {
                if (state == PeerConnection.IceGatheringState.COMPLETE) main.post { sendMediaOffer(created, false) }
            }
            override fun onIceConnectionChange(state: PeerConnection.IceConnectionState) {
                diagnostics.event("MEDIA_ICE $state")
                main.post { if (!closed.get()) mediaIceState(created, state) }
            }
            override fun onAddTrack(receiver: RtpReceiver, streams: Array<out MediaStream>) {
                main.post {
                    if(closed.get() || created == null || (created !== pendingMedia && created !== mediaPeer))return@post
                    // Never dereference a receiver on the signaling callback thread:
                    // a timeout may have retired its native PC before this runs.
                    when(val incoming = receiver.track()) {
                        is VideoTrack -> {
                            receiver.SetObserver(object:RtpReceiver.Observer {
                                override fun onFirstPacketReceived(type:MediaStreamTrack.MediaType) {
                                    if(type==MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO)recovery(traceId,"rtp_first")
                                }
                            })
                            if(created === pendingMedia) { pendingVideo=incoming;if(pendingConnected)activateMedia() }
                        }
                        is AudioTrack -> {
                            if(created === pendingMedia) { pendingAudio=incoming;incoming.setEnabled(false) }
                            else { audioTrack=incoming;incoming.setEnabled(audioEnabled) }
                        }
                    }
                }
            }
            override fun onSignalingChange(state: PeerConnection.SignalingState) {}
            override fun onConnectionChange(state: PeerConnection.PeerConnectionState) {}
            override fun onIceConnectionReceivingChange(receiving: Boolean) {}
            override fun onIceCandidate(candidate: IceCandidate) {}
            override fun onIceCandidatesRemoved(candidates: Array<out IceCandidate>) {}
            override fun onAddStream(stream: MediaStream) {}
            override fun onRemoveStream(stream: MediaStream) {}
            override fun onDataChannel(dc: DataChannel) {}
            override fun onRenegotiationNeeded() {}
        }) ?: run { restartFailed("create"); return }
        val pc = created!!
        pendingMedia = pc; pendingVideo = null; pendingAudio = null;pendingConnected=false
        mediaEvent("MEDIA_PC_CREATED peer=$traceId mode=$mode thread=${Thread.currentThread().name}")
        val video = pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO, RtpTransceiver.RtpTransceiverInit(RtpTransceiver.RtpTransceiverDirection.SEND_RECV))
        val codecs = factory.getRtpReceiverCapabilities(MediaStreamTrack.MediaType.MEDIA_TYPE_VIDEO).codecs
        video.setCodecPreferences(codecs.sortedBy { if (it.name.equals("H264", true)) 0 else 1 })
        val audio = pc.addTransceiver(MediaStreamTrack.MediaType.MEDIA_TYPE_AUDIO, RtpTransceiver.RtpTransceiverInit(RtpTransceiver.RtpTransceiverDirection.SEND_RECV))
        pendingVideoTransceiver = video
        pendingAudioTransceiver = audio
        setAudioSendActive(audio, micEnabled)
        if (cameraEnabled) cameraUplink?.track?.let { try { video.sender.setTrack(it, false) } catch (_: Exception) {} }
        if (micEnabled) localAudioTrack?.let { try { audio.sender.setTrack(it, false) } catch (_: Exception) {} }
        pc.createOffer(sdpObserver({ if(pendingMedia === pc)restartFailed("offer") }) { sdp ->
            if (pendingMedia === pc && sdp != null) pc.setLocalDescription(sdpObserver({ if(pendingMedia === pc)restartFailed("offer") }) {}, sdp)
        }, MediaConstraints())
        // Some networks never report COMPLETE; any candidate is enough to try.
        main.postDelayed({ sendMediaOffer(pc, true) }, 6000)
    }
    private fun sendMediaOffer(pc: PeerConnection?, force: Boolean) {
        val mode = restartMode ?: return
        if (closed.get() || pc == null || pc !== pendingMedia || restartOfferSent) return
        val sdp = pc.localDescription?.description ?: return
        if (!sdp.contains("a=candidate:")) { if (force) restartFailed("candidates"); return }
        if (sendSignal("media-offer $mode\n${mediaRequests.offer(sdp)}")) restartOfferSent = true else restartFailed("signal")
    }
    private fun mediaIceState(pc: PeerConnection?, state: PeerConnection.IceConnectionState) {
        val connected = state == PeerConnection.IceConnectionState.CONNECTED || state == PeerConnection.IceConnectionState.COMPLETED
        val lost = state == PeerConnection.IceConnectionState.DISCONNECTED || state == PeerConnection.IceConnectionState.FAILED
        if (pc != null && pc === pendingMedia) {
            if (connected) { pendingConnected=true;activateMedia() } else if (state == PeerConnection.IceConnectionState.FAILED) restartFailed("ice")
        } else if (pc != null && pc === mediaPeer) {
            if (connected && iceGrace.clear()) { main.removeCallbacks(iceTimeout); diagnostics.event("ICE_RECOVERED"); report("连接已恢复") }
            if (lost && open(backupInput)) mediaLost(state.name)
        }
    }
    /** The new connection is up: show its video and play its audio; the host stops the old one. */
    private fun activateMedia() {
        checkMainThread()
        val mode = restartMode ?: return
        val pc = pendingMedia ?: return
        val nextVideo = pendingVideo ?: return
        val traceId=mediaRequests.currentId()
        recovery(traceId,"connected")
        sendSignal("media-keyframe\n$traceId")
        main.removeCallbacks(restartTimeout)
        restartMode = null; pendingMedia = null; mediaRequests.clear()
        val oldVideo=track;val oldAudio=audioTrack;val nextAudio=pendingAudio
        val oldVtx=videoTransceiver;val oldAtx=audioTransceiver
        videoTransceiver=pendingVideoTransceiver;audioTransceiver=pendingAudioTransceiver
        pendingVideoTransceiver=null;pendingAudioTransceiver=null
        try { oldVtx?.sender?.setTrack(null, false) } catch (_: Exception) {}
        try { oldAtx?.sender?.setTrack(null, false) } catch (_: Exception) {}
        track=null;audioTrack=null;pendingVideo=null;pendingAudio=null;pendingConnected=false
        mediaEvent("MEDIA_SINK_DETACH_BEGIN peer=$mediaPeerId")
        oldVideo?.removeSink(renderSink);oldVideo?.removeSink(webrtcFallbackSink)
        oldAudio?.setEnabled(false)
        mediaEvent("MEDIA_SINK_DETACH_END peer=$mediaPeerId")
        val old = mediaPeer
        val oldId=mediaPeerId
        mediaPeer=pc;mediaPeerId=traceId
        if(old != null)disposeMediaPeer(old,oldId,"active")
        tracePeer.set(traceId);traceFirstSink.set(false)
        stressAwaitingDisplay=stressEnabled
        videoStallWatch.receiverStarted(android.os.SystemClock.elapsedRealtime())
        mediaEvent("MEDIA_SINK_ATTACH_BEGIN peer=$traceId")
        track=nextVideo;nextVideo.addSink(if(webrtcDesktopVideo) webrtcFallbackSink else renderSink)
        audioTrack=nextAudio;nextAudio?.setEnabled(audioEnabled)
        mediaEvent("MEDIA_SINK_ATTACH_END peer=$traceId")
        previousVideo = null; trendBase = null; recentBase = null; bufferWatch.reset()
        if (iceGrace.clear()) diagnostics.event("ICE_RECOVERED")
        main.removeCallbacks(iceTimeout)
        val now=android.os.SystemClock.elapsedRealtime()
        val oldMode=mediaPath.mode
        mediaPath.switched(now, mode)
        if(stressEnabled && oldMode != mode) {
            stressRetryAt=if(mode=="tcp")now+10_000 else Long.MAX_VALUE
            if(mode=="tcp")stressNextTcpAt=now+30_000
        }
        mediaSwitchCount++
        mediaEvent("MEDIA_SWITCHED $mode peer=$traceId switches=$mediaSwitchCount")
        report(if (mode == "tcp") "已切换到 TCP 线路" else "已切回 UDP 线路")
        resumeDeferredRdptFallbackSwitch()
    }
    private fun restartFailed(reason: String) {
        checkMainThread()
        val mode = restartMode ?: return
        val failedId=mediaRequests.currentId()
        val failedPeer=pendingMedia
        main.removeCallbacks(restartTimeout)
        restartMode = null; mediaRequests.clear()
        try { pendingVideoTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
        try { pendingAudioTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
        pendingVideoTransceiver=null;pendingAudioTransceiver=null
        pendingMedia=null;pendingVideo=null;pendingAudio=null;pendingConnected=false
        mediaEvent("MEDIA_SWITCH_FAILED $mode reason=$reason peer=$failedId")
        mediaPath.failed(android.os.SystemClock.elapsedRealtime(), mode)
        // A failing reset must not be retried on every 500 ms stats tick.
        bufferWatch.failed(android.os.SystemClock.elapsedRealtime())
        if(failedPeer != null)disposeMediaPeer(failedPeer,failedId,"pending")
        resumeDeferredRdptFallbackSwitch()
        // Without media the backup keeps input alive; keep trying to bring media back.
        val carrier = mediaPeer ?: peer
        val state = carrier?.iceConnectionState()
        if (state == PeerConnection.IceConnectionState.DISCONNECTED || state == PeerConnection.IceConnectionState.FAILED)
            main.postDelayed({ if (!closed.get()) switchMedia("tcp", "retry") }, 5000)
    }
    private fun scheduleOfferProbe() {
        if (closed.get() || offerSent.get()) return
        main.removeCallbacks(offerProbe)
        val remaining = (OfferGate.DEADLINE_MS - (android.os.SystemClock.elapsedRealtime() - gatheringStarted)).coerceAtLeast(0)
        main.postDelayed(offerProbe, minOf(OfferGate.QUIET_MS, remaining))
    }
    private fun submitOffer() {
        if (closed.get() || offerSent.get()) return
        val sdp = peer?.localDescription?.description.orEmpty()
        val candidates = sdp.lineSequence().filter { it.startsWith("a=candidate:") }.toList()
        val relays = candidates.count { it.contains(" typ relay") }
        val now = android.os.SystemClock.elapsedRealtime()
        when (OfferGate.decide(now - gatheringStarted, now - lastCandidateAt, gatheringComplete,
            candidates.size, relays, hasTurn, pairing!!.relayOnly)) {
            OfferGate.Decision.WAIT -> { scheduleOfferProbe(); return }
            OfferGate.Decision.FAIL -> {
                diagnostics.event("CANDIDATE_COLLECTION_TIMEOUT")
                failure("没有收集到可用的网络地址，请重试或更换网络。")
                return
            }
            OfferGate.Decision.SEND -> {}
        }
        if (!offerSent.compareAndSet(false,true)) return
        connectionClock.enter(ConnectionWatchdog.Stage.OFFER,now)
        diagnostics.description("LOCAL_OFFER", sdp)
        io.execute {
            try {
                val client = pairing ?: return@execute
                val qualitySdp=sdp.replaceFirst("\r\nm=","\r\na=x-rdpplus-quality:$quality\r\na=x-rdpplus-client:android\r\n$displayLine${if(cellular)"a=x-rdpplus-network:cellular\r\n" else ""}m=")
                val (code, body) = client.request("POST", "/v1/offer", qualitySdp,connectionClock.remaining(android.os.SystemClock.elapsedRealtime()))
                diagnostics.event("OFFER_HTTP $code")
                if(code != 201) throw SignalHttpException(code)
                check(body.matches(Regex("[A-Za-z0-9_-]{43}"))) { "无效的协商标识" }
                id = body
                connectionClock.enter(ConnectionWatchdog.Stage.ANSWER,android.os.SystemClock.elapsedRealtime())
                while(!closed.get() && connectionClock.active()) {
                    if (closed.get()) return@execute
                    if(failIfConnectionExpired(android.os.SystemClock.elapsedRealtime())) return@execute
                    val (result, answer) = client.request("GET", "/v1/answer?id=$body",budgetMs=connectionClock.remaining(android.os.SystemClock.elapsedRealtime()))
                    if (result == 200) {
                        diagnostics.event("ANSWER_HTTP 200")
                        diagnostics.description("REMOTE_ANSWER", answer)
                        connectionClock.enter(ConnectionWatchdog.Stage.ICE,android.os.SystemClock.elapsedRealtime())
                        main.post { if (!closed.get()) peer?.setRemoteDescription(observer {}, SessionDescription(SessionDescription.Type.ANSWER, answer)) }
                        return@execute
                    }
                    if(result != 204) throw SignalHttpException(result); Thread.sleep(200)
                }
            } catch (e: Exception) { diagnostics.event("SIGNAL_ERROR ${e.javaClass.simpleName}");connectionException(e) }
        }
    }
    /** Host capability 64 enables RDPT, with an explicit host-resume handshake for WebRTC fallback. */
    fun enableRdptCapability() {
        if(closed.get()||rdptPermitted)return
        rdptPermitted=true
        rdptChannel=peer?.createDataChannel(RdptControl.LABEL,DataChannel.Init())?.also { dc ->
            dc.registerObserver(object:DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount:Long){}
                override fun onStateChange(){main.post{ if(!closed.get()&&dc===rdptChannel) {
                    diagnostics.event("RDPT_CHANNEL_STATE ${dc.state()}")
                    when(dc.state()) {
                        DataChannel.State.OPEN -> startRdpt()
                        DataChannel.State.CLOSED -> {
                            if (webrtcDesktopVideo) diagnostics.event("RDPT_CHANNEL_CLOSED media=webrtc")
                            else { val r=rdpt; if(r!=null)r.stop("channel_closed",false) else rdptGiveUp("channel_closed") }
                        }
                        else -> {}
                    }
                } }}
                override fun onMessage(buffer:DataChannel.Buffer){
                    if(buffer.binary||buffer.data.remaining()>8192)return
                    val bytes=ByteArray(buffer.data.remaining());buffer.data.get(bytes)
                    val text=String(bytes,Charsets.UTF_8)
                    main.post {
                        if (closed.get()) return@post
                        when (text) {
                            "rdpt-fallback-ready" -> rdptFallbackReady(false)
                            "rdpt-fallback-ready staged" -> rdptFallbackReady(true)
                            "rdpt-fallback-rejected" -> if (rdptFallbackActive && !webrtcFallbackFrameSeen.get()) fallbackFailed("fallback_rejected")
                            else -> rdpt?.control(text)
                        }
                    }
                }
            })
            // The channel can turn OPEN before the observer is registered (the SCTP transport is already up),
            // and that state change is then never delivered: check once here, like the clipboard channel does.
            main.post{ if(!closed.get()&&dc===rdptChannel){ diagnostics.event("RDPT_CHANNEL_CREATED ${dc.state()}"); if(open(dc))startRdpt() } }
            main.postDelayed(rdptOpenTimeout,10_000)
        }
        if(rdptChannel==null){diagnostics.event("RDPT_CHANNEL_CREATE_FAILED");rdptGiveUp("channel_create")}
    }
    /** The host's capability set is known and has no RDPT (old host, or no NVIDIA NVENC): without RDPT there is no video. */
    fun rdptUnsupported() {
        if(closed.get()||rdptPermitted||rdptGaveUp)return
        rdptGaveUp=true
        diagnostics.event("RDPT_GIVE_UP reason=host_capability")
        failure(RdptPolicy.UNSUPPORTED_HOST)
    }
    private fun rdptGiveUp(reason:String) {
        if(closed.get()||rdptGaveUp)return
        rdptGaveUp=true
        main.removeCallbacks(rdptRetry)
        main.removeCallbacks(rdptOpenTimeout)
        main.removeCallbacks(rdptFallbackTimeout)
        main.removeCallbacks(fallbackProbeTcp)
        rdptFallbackSwitchPending = false
        val ended = rdpt; rdpt = null; rdptActiveSince = 0L
        ended?.stop(reason, true)
        diagnostics.event("RDPT_GIVE_UP reason=$reason ever_active=$rdptEverActive failures=$rdptFailures attempts=$rdptAttempt")
        failure(RdptPolicy.message(reason))
    }
    private fun startRdpt() {
        if(closed.get()||rdptGaveUp||rdptFallbackActive||rdpt!=null)return
        main.removeCallbacks(rdptRetry)
        main.removeCallbacks(rdptOpenTimeout)
        if(!open(rdptChannel)){rdptGiveUp("channel");return}
        rdptAttempt++
        diagnostics.event("RDPT_BEGIN attempt=$rdptAttempt failures=$rdptFailures ever_active=$rdptEverActive")
        rdpt=RdptVideo(appContext,egl.eglBaseContext,diagnostics,main,ice?.urls?:emptyList(),
            send={ text -> val dc=rdptChannel; dc!=null&&open(dc)&&dc.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap(text.toByteArray(Charsets.UTF_8)),false)) },
            relay=ice?.let { i -> RdptVideo.Relay(i.rdptRelay.mapNotNull { dev.rdpplus.client.rdpt.RdptRelay.parseEntry(it) },i.username,i.password) },
            present={ frame -> if (!webrtcFallbackFrameSeen.get()) present(frame) },
            prepareFallback={ reason -> fallbackRdpt(reason, true) },
            changed={ active, reason -> rdptChanged(active,reason) },
            forceRelayOnly=pairing?.relayOnly == true)
        rdpt?.begin()
    }
    /** RdptVideo callback (main thread): active=true on the first frame / path change, false when the attempt ended. */
    private fun rdptChanged(active:Boolean,reason:String) {
        val now=android.os.SystemClock.elapsedRealtime()
        if(active) {
            if (closed.get() || rdptGaveUp || webrtcFallbackFrameSeen.get()) return
            if(rdptActiveSince==0L){rdptActiveSince=now;rdptEverActive=true}
            return
        }
        rdpt=null
        uploadDiagLogAsync()
        if(closed.get()||rdptGaveUp)return
        if(rdptActiveSince!=0L&&now-rdptActiveSince>=RdptPolicy.STABLE_MS)rdptFailures=0
        rdptActiveSince=0L
        if(reason=="channel_closed"){rdptGiveUp(reason);return}
        if (rdptFallbackActive) return
        rdptFailures++
        if (RdptPolicy.shouldFallbackToWebrtc(rdptEverActive, rdptFailures, reason)) {
            fallbackRdpt(reason)
            return
        }
        val delay=RdptPolicy.nextDelayMs(rdptEverActive,rdptFailures,reason)
        if(delay==null){rdptGiveUp(reason);return}
        diagnostics.event("RDPT_RETRY in_ms=$delay attempt=${rdptAttempt+1} failures=$rdptFailures reason=$reason ever_active=$rdptEverActive")
        if(!rdptEverActive)report("抗丢包线路建立中，正在重试…")
        main.postDelayed(rdptRetry,delay)
    }
    private fun sendRdptControl(text: String): Boolean {
        val dc = rdptChannel ?: return false
        return open(dc) && dc.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap(text.toByteArray(Charsets.UTF_8)), false))
    }
    private fun cancelFallback() {
        if (!sendRdptControl("rdpt-fallback cancel")) { rdptGiveUp("channel"); return }
        main.removeCallbacks(rdptFallbackTimeout)
        main.removeCallbacks(fallbackProbeTcp)
        rdptFallbackActive = false
        rdptFallbackSwitchPending = false
        rdptFallbackSwitchAttempted = false
        fallbackStaged = false
        if (webrtcDesktopVideo) {
            webrtcDesktopVideo = false
            track?.removeSink(webrtcFallbackSink)
            track?.addSink(renderSink)
        }
        rdpt?.cancelHandover()
        diagnostics.event("RDPT_FALLBACK_CANCEL reason=rdpt_recovered")
    }
    private fun fallbackFailed(reason: String) {
        if (rdpt?.recoveredDuringHandover() == true) cancelFallback() else rdptGiveUp(reason)
    }
    private fun fallbackRdpt(reason: String, prepare: Boolean = false) {
        if (closed.get() || rdptFallbackActive) return
        rdptFallbackActive = true
        main.removeCallbacks(rdptRetry)
        main.removeCallbacks(rdptOpenTimeout)
        diagnostics.event("RDPT_FALLBACK_BEGIN reason=$reason failures=$rdptFailures")
        val sent = sendRdptControl(if (prepare) "rdpt-fallback prepare" else "rdpt-fallback")
        if (!sent) { rdptGiveUp("channel"); return }
        report("抗丢包线路持续异常，正在启用备用视频线路…")
        // A route change already in progress has its own 15 second deadline. Give that
        // transaction time to settle before declaring the fallback itself unavailable.
        val timeoutMs = RdptPolicy.FALLBACK_TIMEOUT_MS + if (!prepare && restartMode != null) 15_000L else 0L
        diagnostics.event("RDPT_FALLBACK_WAIT timeout_ms=$timeoutMs media_switch=${restartMode ?: "idle"}")
        main.postDelayed(rdptFallbackTimeout, timeoutMs)
    }
    private fun rdptFallbackReady(staged: Boolean) {
        if (closed.get() || !rdptFallbackActive || rdptGaveUp || webrtcDesktopVideo) return
        fallbackStaged = staged
        if (staged && rdpt?.recoveredDuringHandover() == true) { cancelFallback(); return }
        webrtcDesktopVideo = true
        diagnostics.event("RDPT_FALLBACK_READY staged=$staged")
        track?.removeSink(renderSink)
        track?.addSink(webrtcFallbackSink)
        // A working WebRTC carrier may already be ready. Only negotiate another PC if
        // it cannot deliver a frame promptly or subsequent media stats warrant it.
        main.postDelayed(fallbackProbeTcp, 700L)
    }
    private fun requestRdptFallbackSwitch() {
        if (closed.get() || !rdptFallbackActive || !webrtcDesktopVideo || rdptFallbackSwitchAttempted || webrtcFallbackFrameSeen.get()) return
        if (mediaPath.mode == "tcp") {
            rdptFallbackSwitchPending = false
            diagnostics.event("RDPT_FALLBACK_MEDIA_ALREADY_TCP")
            return
        }
        if (restartMode != null) {
            rdptFallbackSwitchPending = true
            diagnostics.event("RDPT_FALLBACK_SWITCH_DEFERRED media_switch=$restartMode")
            return
        }
        if (!open(backupSignal) && !open(signal)) {
            diagnostics.event("RDPT_FALLBACK_PRIMARY reason=signal_unavailable")
            return
        }
        rdptFallbackSwitchPending = false
        rdptFallbackSwitchAttempted = true
        diagnostics.event("RDPT_FALLBACK_SWITCH_BEGIN from=${mediaPath.mode} to=tcp")
        switchMedia("tcp", "rdpt_fallback", true)
    }
    private fun resumeDeferredRdptFallbackSwitch() {
        if (rdptFallbackSwitchPending) main.post { requestRdptFallbackSwitch() }
    }
    /** True once RDPT is showing frames. */
    fun rdptActive()=rdptActiveSince!=0L
    fun enableClipboardCapability() {
        if(closed.get()||clipboard!=null)return
        diagnostics.event("CLIPBOARD_CREATE")
        clipboard=peer?.createDataChannel("rdpplus-clipboard-v1",DataChannel.Init())?.also { dc ->
            dc.registerObserver(object:DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount:Long){}
                override fun onStateChange(){main.post{clipboardConnected(dc)}}
                override fun onMessage(buffer:DataChannel.Buffer){
                    if(!buffer.binary||buffer.data.remaining()>65536||buffer.data.remaining()%2!=0)return
                    val bytes=ByteArray(buffer.data.remaining());buffer.data.get(bytes)
                    val chars=CharArray(bytes.size/2){i->((bytes[i*2].toInt() and 255) or ((bytes[i*2+1].toInt() and 255) shl 8)).toChar()}
                    val value=String(chars);if(!SharedClipboard.valid(value))return
                    main.post{if(!closed.get()&&clipboardEnabled){diagnostics.event("CLIPBOARD_RECEIVED units=${value.length}");clipboardReceived(value)}}
                }
            })
            main.post{clipboardConnected(dc)}
        }
    }
    private fun clipboardConnected(dc:DataChannel){
        if(closed.get()||clipboardOpened||dc.state()!=DataChannel.State.OPEN)return
        clipboardOpened=true;diagnostics.event("CLIPBOARD_OPEN")
        setClipboardEnabled(clipboardEnabled);if(clipboardEnabled)clipboardReady()
    }
    fun setClipboardEnabled(enabled:Boolean){
        clipboardEnabled=enabled
        clipboard?.takeIf{it.state()==DataChannel.State.OPEN}?.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap((if(enabled)"on" else "off").toByteArray()),false))
    }
    fun sendClipboard(value:String):Boolean {
        val dc=clipboard?:return false
        if(closed.get()||!clipboardEnabled||!SharedClipboard.valid(value)||dc.state()!=DataChannel.State.OPEN||dc.bufferedAmount()>65536)return false
        val sent=dc.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap(value.toByteArray(Charsets.UTF_16LE)),true))
        if(sent)diagnostics.event("CLIPBOARD_SENT units=${value.length}")
        return sent
    }
    /** Created only after capability 16, so an old host never sees this label. */
    fun enablePointerCapability(epoch: Long, backupPermitted: Boolean) {
        if (closed.get() || pointer != null) return
        pointerEpoch = epoch
        pointerBackupPermitted=backupPermitted
        pointer = peer?.let{createPointer(it,"udp")}
    }
    private fun createPointer(connection: PeerConnection, transport: String): DataChannel =
        connection.createDataChannel("rdpplus-pointer-v1", DataChannel.Init().apply { ordered=false;if(pointerBackupPermitted)maxRetransmitTimeMs=50 else maxRetransmits=0 }).also { dc ->
            dc.registerObserver(object: DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount: Long) {}
                override fun onStateChange() { main.post {
                    if(!closed.get() && (dc === pointer || dc === pointerBackup))diagnostics.event("POINTER_CHANNEL transport=$transport ${dc.state()}")
                } }
                override fun onMessage(buffer: DataChannel.Buffer) {
                    if (!buffer.binary) return
                    val ack=Wire.decode(buffer.data) ?: return
                    if (ack.type==Wire.PONG && ack.epoch==pointerEpoch) inputLatency.pong(ack.payload.long,android.os.SystemClock.elapsedRealtime(),InputLatency.Path.POINTER)
                }
            })
        }
    private fun movementChannel() = if(open(pointerBackup))pointerBackup else pointer
    fun inputBufferedBytes(): Long = if(closed.get()) 0 else if(open(movementChannel()))movementChannel()!!.bufferedAmount() else listOfNotNull(channel,backupInput).filter { open(it) }.minOfOrNull { it.bufferedAmount() } ?: 0
    fun unreliablePointerActive() = open(movementChannel())
    /** Sends on every open input channel; a stalled one is skipped while the other flows. */
    fun send(type: Int, epoch: Long, sequence: Long, payload: ByteArray = byteArrayOf()): Boolean {
        if (closed.get()) return false
        val movement = movementChannel()
        if (type == Wire.MOVE && open(movement)) {
            if (movement!!.bufferedAmount() > 512) return false
            val stamped=Wire.payload(16).put(payload).putLong(android.os.SystemClock.elapsedRealtime()).array()
            return movement.send(DataChannel.Buffer(Wire.encode(Wire.POINTER,epoch,++pointerSequence,stamped),true))
        }
        val ready = listOfNotNull(channel, backupInput).filter { open(it) }
        if (ready.isEmpty()) return false
        // A crowded cell backs SCTP up for seconds. Keys and buttons stay reliable and ordered, so
        // they queue on the least backed-up channel and arrive late instead of ending the session;
        // only a channel that stays past the hard limit means the link is gone.
        val usable = InputBackpressure.choose(ready.map { it.bufferedAmount() }).map { ready[it] }
        if (usable.isEmpty()) { failure("输入通道拥堵，已暂停控制"); return false }
        if (usable.size == 1 && usable[0].bufferedAmount() > InputBackpressure.PREFERRED && !inputCongested) { inputCongested = true; diagnostics.event("INPUT_CONGESTED buffered=${usable[0].bufferedAmount()}") }
        else if (usable.any { it.bufferedAmount() <= InputBackpressure.PREFERRED }) inputCongested = false
        val message = Wire.encode(type, epoch, sequence, payload)
        var sent = false
        for (dc in usable) if (dc.send(DataChannel.Buffer(message.duplicate(), true))) sent = true
        return sent
    }
    fun close() {
        checkMainThread()
        if (!closed.compareAndSet(false, true)) return
        connectionClock.stop();main.removeCallbacks(connectionTick)
        main.removeCallbacks(offerProbe)
        main.removeCallbacks(statsTick)
        main.removeCallbacks(iceTimeout)
        main.removeCallbacks(backupRetry)
        main.removeCallbacks(restartTimeout)
        main.removeCallbacks(videoStallTick)
        main.removeCallbacks(rdptRetry);main.removeCallbacks(rdptOpenTimeout);main.removeCallbacks(rdptFallbackTimeout);main.removeCallbacks(fallbackProbeTcp)
        main.removeCallbacks(stressTick)
        stressEnabled=false
        iceGrace.clear()
        diagnostics.event("CLOSE")
        try { pendingVideoTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
        try { pendingAudioTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
        pendingVideoTransceiver = null; pendingAudioTransceiver = null
        try { audioTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
        try { localAudioTrack?.setEnabled(false); localAudioTrack?.dispose() } catch (_: Exception) {}
        try { localAudioSource?.dispose() } catch (_: Exception) {}
        localAudioTrack = null; localAudioSource = null; micEnabled = false
        updateCommunicationAudio(false)
        try { videoTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
        cameraUplink?.stop(); cameraUplink = null; cameraEnabled = false
        AvForegroundService.sync(appContext, false, false)
        rdpt?.stop("close",false);rdpt=null
        uploadDiagLogAsync()
        rdptChannel?.unregisterObserver();rdptChannel?.close();rdptChannel?.dispose();rdptChannel=null
        pointer?.unregisterObserver();pointer?.close();pointer?.dispose();pointer=null
        signal?.unregisterObserver();signal?.close();signal?.dispose();signal=null
        dropBackup()
        val oldVideo=track;val oldAudio=audioTrack
        val pending=pendingMedia;val active=mediaPeer
        val pendingId=if(restartMode != null)mediaRequests.currentId() else 0L
        track=null;audioTrack=null;pendingVideo=null;pendingAudio=null
        pendingMedia=null;mediaPeer=null;pendingConnected=false;restartMode=null;mediaRequests.clear()
        mediaEvent("MEDIA_SINK_DETACH_BEGIN peer=$mediaPeerId role=close")
        oldVideo?.removeSink(renderSink);oldVideo?.removeSink(webrtcFallbackSink)
        oldAudio?.setEnabled(false)
        mediaEvent("MEDIA_SINK_DETACH_END peer=$mediaPeerId role=close")
        if(pending != null)disposeMediaPeer(pending,pendingId,"pending")
        if(active != null)disposeMediaPeer(active,mediaPeerId,"active")
        clipboard?.unregisterObserver();clipboard?.close();clipboard?.dispose();clipboard=null
        channel?.unregisterObserver(); channel?.close()
        // Queue deletion after any in-progress POST, so a late-created session is also removed.
        io.execute { try { id?.let { pairing?.request("DELETE", "/v1/session?id=$it") } } catch (_: Exception) {} }
        io.shutdown()
        channel?.dispose();channel=null
        val primary=peer;peer=null
        if(primary != null)disposeMediaPeer(primary,0,"primary")
        factory.dispose(); renderer.release(); egl.release()
    }
}
