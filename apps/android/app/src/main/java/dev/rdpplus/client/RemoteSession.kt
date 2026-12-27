package dev.rdpplus.client

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.view.SurfaceHolder
import org.webrtc.*
import java.util.concurrent.CompletableFuture
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import dev.rdpplus.client.rdpt.RdptControl
import dev.rdpplus.client.rdpt.RdptPolicy
import dev.rdpplus.client.rdpt.RdptVideo

internal fun shouldExpireIceTimeout(graceExpired: Boolean, rdptHealthy: Boolean): Boolean = graceExpired && !rdptHealthy

class RemoteSession(context: Context, private val renderer: SurfaceViewRenderer,
                    private val status: (String) -> Unit, private val receive: (Wire.Message) -> Unit,
                    private val disconnected: (String, Boolean) -> Unit, private val diagnostics: ConnectionDiagnostics,
                    private val metrics: (String) -> Unit = {},
                    private val clipboardReceived: (String) -> Unit = {}, private val clipboardReady: () -> Unit = {},
                    private val reconnecting: (Boolean, String) -> Unit = { _, _ -> },
                    private val avChanged: (Boolean, Boolean, String?) -> Unit = { _, _, _ -> }) {
    private val main = Handler(Looper.getMainLooper())
    /** Physical screen size for the host, so the picture is encoded 1:1 for this screen. */
    private val displayLine = DisplayHint.line(context)
    private val io = Executors.newSingleThreadExecutor()
    private val releaseWorker = Executors.newSingleThreadExecutor { task -> Thread(task, "session-release") }
    private var cameraRelease = CompletableFuture.completedFuture<Void>(null)
    private val egl = EglBase.create()
    private val factory: PeerConnectionFactory
    private var peer: PeerConnection? = null
    private var channel: DataChannel? = null
    private var pointer: DataChannel? = null
    private var pointerEpoch = 0L
    private var pointerSequence = 0L
    private var clipboard: DataChannel? = null
    private var clipboardEnabled=true
    private var clipboardOpened=false
    private var pairing: Pairing? = null
    private var diagnosticUploader: DiagnosticUploader? = null
    private var detachDiagnosticUpload: (() -> Unit)? = null
    private var ice: Pairing.Ice? = null
    private val videoSelection = DesktopVideoSelection()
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
            // The selected carrier stays fixed until this session closes.
            markReconnecting(videoStallWatch.reconnecting(now, !presentationReady || rdpt?.isIdle() == true))
            main.postDelayed(this,100)
        }
    }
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
        val terminal = AutoReconnect.terminalFailure(error)
        if (!terminal && failIfConnectionExpired(now)) return
        val stage=connectionClock.stage
        if(error is java.net.SocketTimeoutException) {
            diagnostics.event("CONNECT_TIMEOUT stage=${stage.code} elapsed_ms=${connectionClock.elapsed(now)} cause=http_request")
        }
        connectionClock.stop()
        failure(ConnectionErrors.exception(error, stage), terminal)
    }
    /** 3 s on fixed links, 15 s on cellular: a crowded cell stalls for seconds and then recovers. */
    private var iceGraceMs = 12_000L
    private var iceGrace = ConnectionGrace(iceGraceMs)
    private var lastIceDegradedLogMs = 0L
    private val iceTimeout: Runnable = Runnable {
        val now = android.os.SystemClock.elapsedRealtime()
        if (!closed.get() && iceGrace.expired(now) && rdpt?.isHealthy(now) == true) {
            if (now - lastIceDegradedLogMs >= 10_000L) { diagnostics.event("ICE_DEGRADED_RDPT_ALIVE"); lastIceDegradedLogMs = now }
            main.postDelayed(iceTimeout, 3_000L)
        } else if (!closed.get() && shouldExpireIceTimeout(iceGrace.expired(now), rdpt?.isHealthy(now) == true)) {
            diagnostics.event("END_REASON ICE_RECOVERY_TIMEOUT")
            failure("网络通道未恢复，请重新连接")
        }
    }
    private val offerSent = AtomicBoolean(false)
    private var inputCongested = false
    private var gatheringComplete = false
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
            setAudioSendActive(tx, true)
            localAudioSource = src; localAudioTrack = trk; micEnabled = true
            AvForegroundService.sync(appContext, micEnabled, cameraEnabled)
            diagnostics.event("UPLINK_MIC on")
        } else {
            setAudioSendActive(audioTransceiver, false)
            try { audioTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
            try { localAudioTrack?.setEnabled(false); localAudioTrack?.dispose() } catch (_: Exception) {}
            try { localAudioSource?.dispose() } catch (_: Exception) {}
            localAudioTrack = null; localAudioSource = null; micEnabled = false
            updateCommunicationAudio(false)
            AvForegroundService.sync(appContext, micEnabled, cameraEnabled)
            diagnostics.event("UPLINK_MIC off")
        }
        return micEnabled
    }
    private fun detachCamera() {
        checkMainThread()
        val cam = cameraUplink ?: return
        if (cameraEnabled) {
            try {
                if (videoTransceiver?.sender?.setTrack(null, false) != true) diagnostics.event("UPLINK_CAM detach_failed")
            } catch (error: RuntimeException) {
                diagnostics.event("UPLINK_CAM detach_error=" + error.javaClass.simpleName)
            }
        }
        cameraUplink = null
        cameraEnabled = false
        cameraRelease = CompletableFuture.runAsync(cam::stop, releaseWorker).whenComplete { _, error ->
            if (error != null) diagnostics.event("UPLINK_CAM stop_error=" + (error.cause ?: error).javaClass.simpleName)
        }
    }

    fun setCameraEnabled(enabled: Boolean, front: Boolean = true): Boolean {
        checkMainThread()
        if (closed.get()) return false
        if (enabled == cameraEnabled) return cameraEnabled
        if (enabled) {
            val tx = videoTransceiver ?: return false
            if (!cameraRelease.isDone || cameraRelease.isCompletedExceptionally) return false
            val cam = CameraUplink(appContext, egl.eglBaseContext, factory)
            cameraUplink = cam
            try {
                val trk = cam.start(front) {
                    main.post {
                        if (!closed.get() && cameraUplink === cam && cameraEnabled) {
                            diagnostics.event("UPLINK_CAM disconnected")
                            setCameraEnabled(false)
                            avChanged(micEnabled, false, "平板摄像头已断开")
                        }
                    }
                }
                if (trk == null || !tx.sender.setTrack(trk, false)) return false
                cameraEnabled = true
            } catch (error: Exception) {
                diagnostics.event("UPLINK_CAM start_error=" + error.javaClass.simpleName)
                return false
            } finally {
                if (!cameraEnabled) detachCamera()
            }
            diagnostics.event("UPLINK_CAM on front=" + cam.frontFacing)
        } else {
            detachCamera()
            diagnostics.event("UPLINK_CAM off")
        }
        AvForegroundService.sync(appContext, micEnabled, cameraEnabled)
        return cameraEnabled
    }
    fun switchCamera(onSwitched: ((Boolean) -> Unit)? = null): Boolean {
        val cam = cameraUplink ?: return false
        return cam.switchCamera(
            onDone = { front ->
                main.post {
                    if (!closed.get() && cameraEnabled && cameraUplink === cam) {
                        diagnostics.event("UPLINK_CAM switch front=$front")
                        onSwitched?.invoke(front)
                    }
                }
            },
            onError = { err ->
                main.post {
                    if (!closed.get() && cameraEnabled && cameraUplink === cam) {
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
        )
    }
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
    // The original WebRTC desktop track stays hidden while RDPT is selected for startup.
    private var rdpt: RdptVideo? = null
    private var rdptChannel: DataChannel? = null
    private var rdptPermitted = false
    private var rdptActiveSince = 0L
    @Volatile private var rdptGaveUp = false
    @Volatile private var webrtcDesktopVideo = false
    private val webrtcFallbackFrameSeen = AtomicBoolean()
    private val rdptOpenTimeout = Runnable {
        if (!closed.get() && !open(rdptChannel) && videoSelection.selectWebrtc()) {
            diagnostics.event("COMPATIBILITY_BEGIN reason=rdpt_channel_timeout")
            activateCompatibility()
        }
    }
    private val rdptFallbackTimeout = Runnable {
        if (!closed.get() && videoSelection.webrtcSelected && !webrtcFallbackFrameSeen.get()) rdptGiveUp("fallback_timeout")
    }
    private val renderSink = VideoSink { frame ->
        if (!closed.get() && webrtcDesktopVideo && videoSelection.webrtcSelected) {
            if (!present(frame)) return@VideoSink
            if (webrtcFallbackFrameSeen.compareAndSet(false, true)) main.post {
                if (!closed.get()) {
                    main.removeCallbacks(rdptFallbackTimeout)
                    diagnostics.event("VIDEO_SELECTED carrier=webrtc topology=relay")
                    previousVideo = null; trendBase = null; recentBase = null
                    report("已连接")
                }
            }
        }
    }
    private companion object {
        const val RDPT_RECOVERING = "画面恢复中…"
    }
    private val presentationLock = Any()
    private var activityVisible = true
    private var surfaceAvailable = false
    @Volatile private var presentationReady = false
    private var submission = 0L
    private val surfaceEvents = object : SurfaceHolder.Callback {
        override fun surfaceCreated(holder: SurfaceHolder) {
            surfaceAvailable = true
            updatePresentation()
        }
        override fun surfaceDestroyed(holder: SurfaceHolder) {
            surfaceAvailable = false
            updatePresentation()
        }
        override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = Unit
    }

    fun setViewerVisible(visible: Boolean) {
        checkMainThread()
        activityVisible = visible
        updatePresentation()
    }

    private fun updatePresentation() = synchronized(presentationLock) {
        val ready = !closed.get() && activityVisible && surfaceAvailable
        if (presentationReady != ready) {
            presentationReady = ready
            submission++
            rdpt?.setPresentationAvailable(ready)
        }
    }

    private fun recordPresentation() {
        sinkFrames.incrementAndGet()
        videoStallWatch.frame(android.os.SystemClock.elapsedRealtime())
        if (reconnectShown.get()) main.post { if (!closed.get()) markReconnecting(false) }
    }

    private fun present(frame: VideoFrame, rendered: (() -> Unit)? = null): Boolean = synchronized(presentationLock) {
        if (closed.get() || !presentationReady || !renderer.holder.surface.isValid) return false
        if (rendered != null) {
            // RDPT uses a single SurfaceTextureHelper texture. Its next frame cannot
            // arrive until the renderer releases this one. Supersede any listener
            // left by a dropped submission, including callbacks from an old surface.
            val id = ++submission
            renderer.addFrameListener({
                synchronized(presentationLock) {
                    if (id == submission && !closed.get() && presentationReady && renderer.holder.surface.isValid) {
                        recordPresentation()
                        rendered()
                    }
                }
            }, 0f) // Post-draw notification without allocating a bitmap or reading pixels.
        }
        renderer.onFrame(frame)
        if (rendered == null) recordPresentation()
        true
    }
    private val statsTick = object: Runnable {
        override fun run() {
            if (closed.get()) return
            val now=android.os.SystemClock.elapsedRealtime()
            if(now >= nextWifiSnapshot) { diagnostics.wifi(WifiSnapshot.read(appContext));nextWifiSnapshot=now+10_000 }
            val statsPeer=peer
            statsPeer?.getStats { report -> main.post {
                if(closed.get() || statsPeer !== peer)return@post
                if(!audioReported){val audio=report.statsMap.values.firstOrNull{it.type=="inbound-rtp"&&(it.members["kind"]=="audio"||it.members["mediaType"]=="audio")};val samples=(audio?.members?.get("totalSamplesReceived") as? Number)?.toLong()?:0;if(samples>4800){audioReported=true;diagnostics.event("AUDIO_RECEIVED samples=$samples")}}
                val video=report.statsMap.values.firstOrNull { it.type=="inbound-rtp" && (it.members["kind"]=="video" || it.members["mediaType"]=="video") }
                val pairId=report.statsMap.values.firstOrNull { it.type=="transport" }?.members?.get("selectedCandidatePairId") as? String
                val pair=report.statsMap[pairId] ?: report.statsMap.values.firstOrNull { it.type=="candidate-pair"&&it.members["state"]=="succeeded"&&it.members["nominated"]==true }
                rdpt?.let { r ->
                    val label=r.label();diagnostics.media(label)
                    diagnostics.sample(r.sample()+" "+inputLatencySample());main.post { if(!closed.get())metrics(label) }
                }
                // WebRTC desktop statistics matter only when its original track is visible.
                if(!webrtcFallbackFrameSeen.get()) { previousVideo=null;return@post }
                if (video!=null) {
                    val input=inputLatency.snapshot(android.os.SystemClock.elapsedRealtime())
                    val inputSample=inputSampleText(input)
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
                    diagnostics.sample("MEDIA_SAMPLE mode=webrtc buffer_ms=${LatencyMetrics.label(buffer)} decode_ms=${LatencyMetrics.label(decode)} loss_percent=${LatencyMetrics.label(loss)} fps=$fps rtt_ms=$rtt packets_lost=${video.members["packetsLost"] ?: "unknown"} packets_received=${video.members["packetsReceived"] ?: "unknown"} pointer_transport=relay $inputSample")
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
    private fun inputLatencySample() = inputSampleText(inputLatency.snapshot(android.os.SystemClock.elapsedRealtime())).let { "pointer_transport=relay $it" }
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
        renderer.holder.addCallback(surfaceEvents)
        surfaceAvailable = renderer.holder.surface.isValid
        updatePresentation()
        renderer.setScalingType(RendererCommon.ScalingType.SCALE_ASPECT_FIT)
        renderer.setEnableHardwareScaler(true)
        main.post(videoStallTick)
    }
    private fun report(text: String) { main.post { if (!closed.get()) status(text) } }
    private fun failure(text: String, terminal: Boolean = false) {
        main.post { if (!closed.get()) {
            diagnostics.event("SESSION_FAILURE $text")
            markReconnecting(false); disconnected(text, terminal)
            diagnosticUploader?.flush()
        } }
    }
    private fun observer(done: (SessionDescription?) -> Unit) = object : SdpObserver {
        override fun onCreateSuccess(sdp: SessionDescription) { main.post { if(!closed.get())done(sdp) } }
        override fun onSetSuccess() { main.post { if(!closed.get())done(null) } }
        override fun onCreateFailure(error: String) = failure("协商失败：$error")
        override fun onSetFailure(error: String) = failure("协商失败：$error")
    }
    /** [cellular] asks the host for a lower ceiling (see quality.hpp); older hosts ignore the line. */
    fun connect(link: String, quality: String = QualityTiers.DEFAULT, cellular: Boolean = false,
                startedAt: Long = android.os.SystemClock.elapsedRealtime(), reconnectAttempt: Int = 0,
                accessTicket: String = "", suppliedIce: Pairing.Ice? = null) {
        checkMainThread()
        check(peer == null)
        require(quality in QualityTiers.supportedValues);this.quality=quality;this.cellular=cellular;iceGraceMs=if(cellular)15_000L else 12_000L;iceGrace=ConnectionGrace(iceGraceMs)
        if (cellular) diagnostics.event("NETWORK_CAP cellular 4Mbps/60fps")
        connectionClock.begin(startedAt); main.post(connectionTick)
        val client = Pairing(link,diagnostics,accessTicket,suppliedIce)
        pairing = client
        val diagnosticDirectory = client.diagnosticDestination().directory(appContext.filesDir)
        val logFailure: (String) -> Unit = { message -> android.util.Log.w("VeloDeskDiagnostics", message); Unit }
        val diagnosticQueue = DiagnosticSpool.current(diagnosticDirectory, DiagnosticDevice.id(appContext), diagnostics.deviceLabel(), logFailure)
        val uploader = DiagnosticUploader(diagnosticQueue,
            send = { payload -> client.request("POST", "/v1/diag-log", payload, budgetMs = 3000L, contentType = "application/json") },
            failure = logFailure, historyDirectory = diagnosticDirectory, routineUploads = false)
        diagnosticUploader = uploader
        detachDiagnosticUpload = diagnostics.observeUploads { line -> uploader.offer(line) }
        diagnostics.event("SESSION_OPEN reconnect_attempt=$reconnectAttempt ${diagnostics.uploadContext()}")
        diagnostics.event("MODE RELAY_ONLY")
        report("正在连接中继服务器…")
        io.execute {
            try {
                val ice = pairing!!.ice(connectionClock.remaining(android.os.SystemClock.elapsedRealtime()))
                diagnostics.event("ICE_CONFIG urls=${ice.urls.size}")
                main.post { if (!closed.get()) try { beginConnection(ice) } catch (e: Exception) { diagnostics.event("ICE_CREATE_ERROR ${e.javaClass.simpleName}");connectionException(e) } }
            } catch (e: Exception) { diagnostics.event("ICE_CONFIG_ERROR ${e.javaClass.simpleName}");connectionException(e) }
        }
    }
    /** All WebRTC media and data use the same server relay. */
    private fun configuration(ice: Pairing.Ice) = PeerConnection.RTCConfiguration(ice.urls.map { url ->
        PeerConnection.IceServer.builder(url).setUsername(ice.username).setPassword(ice.password).createIceServer()
    }).apply {
        sdpSemantics = PeerConnection.SdpSemantics.UNIFIED_PLAN
        iceTransportsType = PeerConnection.IceTransportsType.RELAY
    }
    private fun beginConnection(ice: Pairing.Ice) {
        checkMainThread()
        connectionClock.enter(ConnectionWatchdog.Stage.GATHERING,android.os.SystemClock.elapsedRealtime())
        this.ice = ice
        gatheringStarted = android.os.SystemClock.elapsedRealtime()
        lastCandidateAt = gatheringStarted
        val config = configuration(ice)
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
                    if(closed.get())return@post
                    when(val incoming=receiver.track()) {
                        is AudioTrack -> { audioTrack=incoming;incoming.setEnabled(audioEnabled);diagnostics.event("AUDIO_TRACK") }
                        is VideoTrack -> {
                            if(track !== incoming) {
                                track?.removeSink(renderSink)
                                track=incoming
                                incoming.addSink(renderSink)
                            }
                            diagnostics.event("VIDEO_TRACK")
                        }
                    }
                }
            }
        }) ?: error("无法创建 WebRTC 会话")
        diagnostics.event("PEER_CREATED topology=relay")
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
        // Do not wait for the host's capability bitmap before opening the RDPT
        // SCTP stream. The stream setup and decoder infrastructure can overlap
        // ICE authentication and the first-frame path.
        createRdptChannel()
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
                val recovered = iceGrace.clear()
                main.removeCallbacks(iceTimeout)
                if (recovered) diagnostics.event("ICE_RECOVERED")
                report(if (recovered) "连接已恢复" else "已连接，等待桌面")
            }
            PeerConnection.IceConnectionState.DISCONNECTED, PeerConnection.IceConnectionState.FAILED -> {
                val now = android.os.SystemClock.elapsedRealtime()
                if (state == PeerConnection.IceConnectionState.FAILED) {
                    iceGrace.clear(); main.removeCallbacks(iceTimeout)
                    diagnostics.event("END_REASON ICE_FAILED")
                    failure("网络通道失败，请重新连接（ICE FAILED）")
                } else if (iceGrace.begin(now)) {
                    diagnostics.event("ICE_RECOVERY_WAIT ${iceGraceMs}ms")
                    report("网络波动，正在等待恢复…")
                    main.postDelayed(iceTimeout, iceGraceMs)
                }
            }
            else -> {}
        }
    }
    private fun sessionClosedReason(reason: String): String = when (reason) {
        "capture_failed:rdp_disconnected" -> "被控端远程桌面已断开，无法继续采集画面"
        "capture_failed:desktop_unavailable" -> "被控端当前桌面不可访问，无法继续采集画面"
        "capture_failed:backend_unavailable" -> "被控端抓屏失败，无法继续采集画面"
        "host_stopped" -> "被控端已停止共享"
        else -> "远端会话已关闭"
    }
    private fun open(dc: DataChannel?) = dc != null && dc.state() == DataChannel.State.OPEN
    /** Each numbered input message is applied once. */
    private fun deliver(buffer: DataChannel.Buffer, receivedAt: Long, path: InputLatency.Path, input: DataChannel) {
        if (!buffer.binary) {
            if (buffer.data.remaining() > 256) return
            val notice=ByteArray(buffer.data.remaining());buffer.data.get(notice)
            val text = String(notice, Charsets.UTF_8)
            if(SessionTakeover.notice(notice)) {
                main.post {
                    if(closed.get() || input !== channel)return@post
                    input.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap(SessionTakeover.ACK.toByteArray()),false))
                    diagnostics.event("SESSION_TAKEOVER");failure(SessionTakeover.MESSAGE)
                }
            } else if (input === channel && text.startsWith("session-closed:")) {
                val reason = sessionClosedReason(text.removePrefix("session-closed:"))
                main.post {
                    if (closed.get() || input !== channel) return@post
                    val ack = input.send(DataChannel.Buffer(
                        java.nio.ByteBuffer.wrap("session-closed-ack".toByteArray(Charsets.UTF_8)), false))
                    diagnostics.event("SESSION_CLOSED_ACK sent=$ack")
                    failure(reason, terminal = true)
                    // Keep the failure callback ahead of teardown so the terminal reason reaches
                    // the activity, while still closing if the callback does not own the session.
                    main.post { if (!closed.get()) close() }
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
            // Capture the RTT before the main queue to keep UI scheduling out of it.
            // receivedAt was captured before posting; the main queue is outside this RTT.
            if(message?.type==Wire.PONG)inputLatency.pong(message.payload.getLong(0),receivedAt,path)
        } }
    }
    private fun inputClosed() {
        if (open(channel)) { diagnostics.event("INPUT_PATH_CLOSED"); return }
        diagnostics.event("END_REASON INPUT_CHANNEL_CLOSED"); failure("输入通道已关闭")
    }
    private fun checkMainThread() { check(Looper.myLooper() === Looper.getMainLooper()) { "WebRTC ownership must stay on main" } }
    private fun releaseNative(pc: PeerConnection?) {
        // Camera stop and decoder shutdown already own earlier slots on this same worker.
        val release = SessionTeardown.enqueue(releaseWorker,
            close = { diagnostics.event("PEER_DISPOSE_BEGIN"); pc?.close() },
            dispose = { pc?.dispose(); diagnostics.event("PEER_DISPOSE_END") },
            afterDispose = {
                renderer.release()
                cameraRelease.join()
                factory.dispose()
                egl.release()
            },
            closeFailure = { diagnostics.event("PEER_CLOSE_ERROR type=" + it.javaClass.simpleName) })
        release.whenComplete { _, error ->
            if (error != null) {
                val type = (error.cause ?: error).javaClass.simpleName
                android.util.Log.e("VeloDesk", "NATIVE_RELEASE_ERROR type=$type")
            }
        }
        main.postDelayed({
            if (!release.isDone) diagnostics.event("PEER_DISPOSE_TIMEOUT ms=" + SessionTeardown.PEER_TIMEOUT_MS)
        }, SessionTeardown.PEER_TIMEOUT_MS)
        releaseWorker.shutdown()
    }
    private fun scheduleOfferProbe() {
        if (closed.get() || offerSent.get()) return
        main.removeCallbacks(offerProbe)
        val remaining = (OfferGate.DEADLINE_MS - (android.os.SystemClock.elapsedRealtime() - gatheringStarted)).coerceAtLeast(0)
        // The relay candidate callback is the completion signal. Once gathering
        // is complete, submit on the next main-loop turn instead of waiting for
        // an arbitrary quiet batch.
        main.postDelayed(offerProbe, if (gatheringComplete) 0L else minOf(25L, remaining))
    }
    private fun submitOffer() {
        if (closed.get() || offerSent.get()) return
        val sdp = peer?.localDescription?.description.orEmpty()
        val candidates = sdp.lineSequence().filter { it.startsWith("a=candidate:") }.toList()
        val relays = candidates.count { it.contains(" typ relay") }
        val now = android.os.SystemClock.elapsedRealtime()
        when (OfferGate.decideRelayComplete(now - gatheringStarted, gatheringComplete, relays)) {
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
                    val remaining = connectionClock.remaining(android.os.SystemClock.elapsedRealtime())
                    val (result, answer) = try {
                        client.request("GET", "/v1/answer?id=$body", budgetMs = remaining)
                    } catch (timeout: java.net.SocketTimeoutException) {
                        // Retry just the idempotent read. Do not repost the offer or restart the clock.
                        diagnostics.event("ANSWER_POLL_TIMEOUT")
                        continue
                    }
                    if (!connectionClock.active() || closed.get()) return@execute
                    if (result != 200 && result != 204) throw SignalHttpException(result)
                    if (failIfConnectionExpired(android.os.SystemClock.elapsedRealtime())) return@execute
                    if (result == 200) {
                        diagnostics.event("ANSWER_HTTP 200")
                        diagnostics.description("REMOTE_ANSWER", answer)
                        connectionClock.enter(ConnectionWatchdog.Stage.ICE,android.os.SystemClock.elapsedRealtime())
                        main.post { if (!closed.get()) peer?.setRemoteDescription(observer {}, SessionDescription(SessionDescription.Type.ANSWER, answer)) }
                        return@execute
                    }
                    // No whole second of long-poll budget is left near the deadline.
                    if (remaining < 3000L) Thread.sleep(minOf(100L, connectionClock.remaining(android.os.SystemClock.elapsedRealtime())))
                }
            } catch (e: Exception) { diagnostics.event("SIGNAL_ERROR ${e.javaClass.simpleName}");connectionException(e) }
        }
    }
    /** Host capability 64 enables RDPT, with an explicit host-resume handshake for WebRTC fallback. */
    fun enableRdptCapability() {
        if(closed.get()||rdptPermitted)return
        rdptPermitted=true
        if (rdptChannel == null) createRdptChannel()
        rdptChannel?.let { dc ->
            if (open(dc)) startRdpt()
        }
    }
    /** Create SCTP early so RDPT authentication and decoder setup overlap host capability delivery. */
    private fun createRdptChannel() {
        if (closed.get() || rdptChannel != null) return
        rdptChannel=peer?.createDataChannel(RdptControl.LABEL,DataChannel.Init())?.also { dc ->
            dc.registerObserver(object:DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount:Long){}
                override fun onStateChange(){main.post{ if(!closed.get()&&dc===rdptChannel) {
                    diagnostics.event("RDPT_CHANNEL_STATE ${dc.state()}")
                    when(dc.state()) {
                        DataChannel.State.OPEN -> if (rdptPermitted) startRdpt()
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
                            "rdpt-fallback-ready" -> activateCompatibility()
                            "rdpt-fallback-rejected" -> rdptGiveUp("fallback_rejected")
                            else -> rdpt?.control(text)
                        }
                    }
                }
            })
            // The channel can turn OPEN before the observer is registered (the SCTP transport is already up),
            // and that state change is then never delivered: check once here, like the clipboard channel does.
            main.post{ if(!closed.get()&&dc===rdptChannel){ diagnostics.event("RDPT_CHANNEL_CREATED ${dc.state()}"); if(rdptPermitted && open(dc))startRdpt() } }
            main.postDelayed(rdptOpenTimeout,10_000)
        }
        if(rdptChannel==null){diagnostics.event("RDPT_CHANNEL_CREATE_FAILED");if(rdptPermitted && videoSelection.selectWebrtc())activateCompatibility()}
    }
    /** Hosts without RDPT keep the original relay video track. */
    fun rdptUnsupported() {
        if (closed.get() || rdptPermitted || rdptGaveUp || !videoSelection.selectWebrtc()) return
        diagnostics.event("COMPATIBILITY_BEGIN reason=host_capability")
        activateCompatibility()
    }
    private fun rdptGiveUp(reason:String) {
        if (closed.get() || rdptGaveUp) return
        rdptGaveUp = true
        main.removeCallbacks(rdptOpenTimeout)
        main.removeCallbacks(rdptFallbackTimeout)
        val ended = rdpt; rdpt = null; rdptActiveSince = 0L
        ended?.stop(reason, true)
        diagnostics.event("RDPT_GIVE_UP reason=$reason ever_active=${videoSelection.rdptSelected}")
        failure(RdptPolicy.message(reason))
    }
    private fun startRdpt() {
        if (closed.get() || rdptGaveUp || videoSelection.webrtcSelected || videoSelection.rdptSelected || rdpt != null) return
        main.removeCallbacks(rdptOpenTimeout)
        if (!open(rdptChannel)) { rdptGiveUp("channel"); return }
        diagnostics.event("RDPT_BEGIN topology=relay")
        rdpt = RdptVideo(egl.eglBaseContext, diagnostics, main, releaseWorker,
            send = ::sendRdptControl,
            relay = ice?.let { i ->
                i.rdptRelay.firstOrNull()?.let { dev.rdpplus.client.rdpt.RdptRelay.parseEntry(it) }
                    ?.let { RdptVideo.Relay(it, i.username, i.password) }
            },
            present = { frame, rendered ->
                if (!closed.get() && !rdptGaveUp && videoSelection.acceptRdptFrame()) present(frame, rendered)
            },
            changed = ::rdptChanged)
        rdpt?.setPresentationAvailable(presentationReady)
        rdpt?.begin()
    }
    /** A failure after RDPT has produced a frame ends this session without changing carriers. */
    private fun rdptChanged(active:Boolean, reason:String) {
        if (active) {
            if (closed.get() || rdptGaveUp || !videoSelection.rdptSelected) return
            rdptActiveSince = android.os.SystemClock.elapsedRealtime()
            diagnostics.event("VIDEO_SELECTED carrier=rdpt topology=relay")
            report("已连接")
            return
        }
        rdpt = null
        diagnosticUploader?.flush()
        if (closed.get() || rdptGaveUp || videoSelection.webrtcSelected) return
        rdptActiveSince = 0L
        if (videoSelection.rdptSelected) {
            diagnostics.event("RDPT_SESSION_FAILED reason=$reason")
            failure(RdptPolicy.message(reason))
        } else if (RdptPolicy.shouldFallbackToWebrtc(false, reason)) selectCompatibility(reason)
        else rdptGiveUp(reason)
    }
    private fun sendRdptControl(text: String): Boolean {
        val dc = rdptChannel ?: return false
        return open(dc) && dc.send(DataChannel.Buffer(java.nio.ByteBuffer.wrap(text.toByteArray(Charsets.UTF_8)), false))
    }
    private fun selectCompatibility(reason: String) {
        if (closed.get() || rdptGaveUp || !videoSelection.selectWebrtc()) return
        main.removeCallbacks(rdptOpenTimeout)
        val ended = rdpt; rdpt = null
        ended?.stop("startup_compatibility", true)
        diagnostics.event("COMPATIBILITY_BEGIN reason=$reason")
        if (!sendRdptControl("rdpt-fallback")) { rdptGiveUp("channel"); return }
        report("正在建立视频连接…")
        main.postDelayed(rdptFallbackTimeout, RdptPolicy.FALLBACK_TIMEOUT_MS)
    }
    private fun activateCompatibility() {
        if (closed.get() || rdptGaveUp || !videoSelection.webrtcSelected || webrtcDesktopVideo) return
        webrtcDesktopVideo = true
        main.removeCallbacks(rdptOpenTimeout)
        main.removeCallbacks(rdptFallbackTimeout)
        main.postDelayed(rdptFallbackTimeout, RdptPolicy.FALLBACK_TIMEOUT_MS)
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
    fun enablePointerCapability(epoch: Long) {
        if (closed.get() || pointer != null) return
        pointerEpoch = epoch
        pointer = peer?.let{createPointer(it)}
    }
    private fun createPointer(connection: PeerConnection): DataChannel =
        connection.createDataChannel("rdpplus-pointer-v1", DataChannel.Init().apply { ordered=false;maxRetransmits=0 }).also { dc ->
            dc.registerObserver(object: DataChannel.Observer {
                override fun onBufferedAmountChange(previousAmount: Long) {}
                override fun onStateChange() { main.post {
                    if(!closed.get() && dc === pointer)diagnostics.event("POINTER_CHANNEL transport=relay ${dc.state()}")
                } }
                override fun onMessage(buffer: DataChannel.Buffer) {
                    if (!buffer.binary) return
                    val ack=Wire.decode(buffer.data) ?: return
                    if (ack.type==Wire.PONG && ack.epoch==pointerEpoch) inputLatency.pong(ack.payload.long,android.os.SystemClock.elapsedRealtime(),InputLatency.Path.POINTER)
                }
            })
        }
    private fun movementChannel() = pointer
    fun inputBufferedBytes(): Long = if(closed.get()) 0 else if(open(movementChannel()))movementChannel()!!.bufferedAmount() else channel?.takeIf(::open)?.bufferedAmount() ?: 0
    fun unreliablePointerActive() = open(movementChannel())
    /** Reliable keys and buttons share the original relay connection. */
    fun send(type: Int, epoch: Long, sequence: Long, payload: ByteArray = byteArrayOf()): Boolean {
        if (closed.get()) return false
        val movement = movementChannel()
        if (type == Wire.MOVE && open(movement)) {
            if (movement!!.bufferedAmount() > 512) return false
            val stamped=Wire.payload(16).put(payload).putLong(android.os.SystemClock.elapsedRealtime()).array()
            return movement.send(DataChannel.Buffer(Wire.encode(Wire.POINTER,epoch,++pointerSequence,stamped),true))
        }
        val reliable = channel?.takeIf(::open) ?: return false
        val buffered = reliable.bufferedAmount()
        if (!InputBackpressure.usable(buffered)) { failure("输入通道拥堵，已暂停控制"); return false }
        if (buffered > InputBackpressure.PREFERRED && !inputCongested) { inputCongested = true; diagnostics.event("INPUT_CONGESTED buffered=$buffered") }
        else if (buffered <= InputBackpressure.PREFERRED) inputCongested = false
        val message = Wire.encode(type, epoch, sequence, payload)
        return reliable.send(DataChannel.Buffer(message, true))
    }
    fun close() {
        checkMainThread()
        if (!closed.compareAndSet(false, true)) return
        renderer.holder.removeCallback(surfaceEvents)
        updatePresentation()
        connectionClock.stop();main.removeCallbacks(connectionTick)
        main.removeCallbacks(offerProbe)
        main.removeCallbacks(statsTick)
        main.removeCallbacks(iceTimeout)
        main.removeCallbacks(videoStallTick)
        main.removeCallbacks(rdptOpenTimeout);main.removeCallbacks(rdptFallbackTimeout)
        iceGrace.clear()
        diagnostics.event("CLOSE")
        try { audioTransceiver?.sender?.setTrack(null, false) } catch (_: Exception) {}
        try { localAudioTrack?.setEnabled(false); localAudioTrack?.dispose() } catch (_: Exception) {}
        try { localAudioSource?.dispose() } catch (_: Exception) {}
        localAudioTrack = null; localAudioSource = null; micEnabled = false
        updateCommunicationAudio(false)
        detachCamera()
        AvForegroundService.sync(appContext, false, false)
        rdpt?.stop("close",false);rdpt=null
        rdptChannel?.unregisterObserver();rdptChannel?.close();rdptChannel?.dispose();rdptChannel=null
        pointer?.unregisterObserver();pointer?.close();pointer?.dispose();pointer=null
        track?.removeSink(renderSink); track=null
        try { audioTrack?.setEnabled(false) } catch (_: Exception) {}
        audioTrack=null
        clipboard?.unregisterObserver();clipboard?.close();clipboard?.dispose();clipboard=null
        channel?.unregisterObserver(); channel?.close()
        channel?.dispose();channel=null
        val primary=peer;peer=null
        releaseNative(primary)
        detachDiagnosticUpload?.invoke(); detachDiagnosticUpload = null
        val flushed = diagnosticUploader?.close(); diagnosticUploader = null
        // Keep room authentication alive while the final diagnostics batches are sent.
        io.execute {
            if (flushed != null) try { flushed.get(30, java.util.concurrent.TimeUnit.SECONDS) }
            catch (error: Exception) { android.util.Log.w("VeloDeskDiagnostics", "DIAGNOSTICS_FLUSH_WAIT_ERROR type=${error.javaClass.simpleName}") }
            try { id?.let { pairing?.request("DELETE", "/v1/session?id=$it") } } catch (_: Exception) {}
        }
        io.shutdown()
    }
}
