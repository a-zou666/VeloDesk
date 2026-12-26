package dev.rdpplus.client.rdpt

import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException

/** One encrypted UDP socket to the selected server relay. */
internal class RdptLink(key: ByteArray, private val session: Long, private val events: Events) {
    interface Events {
        fun locked(path: String)
        fun frame(frame: RdptReceiver.Frame)
        fun resumed() {}
        fun suspect(silentMs: Long) {}
        fun silent()
    }
    private val socket = DatagramSocket(null as java.net.SocketAddress?).apply {
        bind(InetSocketAddress(0)); soTimeout = 1000
        try { trafficClass = 0x88 } catch (_: Exception) {}
        try { receiveBufferSize = 4 shl 20 } catch (_: Exception) {}
    }
    val port: Int get() = socket.localPort
    private val crypto = RdptCrypto(key)
    private val replay = ReplayWindow()
    private val receiver = RdptReceiver(session)
    private val fec = SlidingFecDecoder(session)
    private val delay = QueueDelay()
    @Volatile private var running = true
    @Volatile var peer: InetSocketAddress? = null; private set
    @Volatile var rttMs = 0.0; private set
    @Volatile var lastHeardMs = 0L; private set
    @Volatile var streaming = false
    @Volatile var active = false
    @Volatile private var capabilities: RdptControl.Answer? = null
    private val idleState = RdptIdleState()
    @Volatile var idle = false
        private set
    @Volatile var fecRecovered = 0L; private set
    private var lastFeedbackMs: Long? = null
    private var nacking = false
    private data class Ping(val seq: Long, val sentUs: Long, val idleEpoch: Long)
    private val pendingPings = arrayOfNulls<Ping>(32)
    private var lastShardArrivalMs = 0L
    private var lastCaptureMs = 0L
    private var jitterEwmaMs = 0.0
    private var counter = 0L
    private var suspectReported = false
    private var silentReported = false
    @Volatile var packets = 0L; private set
    @Volatile var bytes = 0L; private set
    @Volatile var lostPackets = 0L; private set
    @Volatile var recovered = 0L; private set
    @Volatile var dropped = 0L; private set
    @Volatile var queueMs = 0; private set
    private val thread = Thread({ loop() }, "rdpt-link").apply { isDaemon = true }

    fun start() = thread.start()
    fun close() {
        running = false
        socket.close()
        // Closing the socket unblocks receive(); the daemon worker exits and owns no
        // externally visible resource after that point. Do not block the main thread.
    }
    fun wantKey() { keyWanted.set(true) }
    fun heardAgoMs(): Long = if (lastHeardMs > 0) nowMs() - lastHeardMs else 0L
    fun setRfiEnabled(enabled: Boolean) { receiver.rfiEnabled = enabled && capabilities?.rfi == true }
    val t1Dropped: Long get() = receiver.t1Dropped
    private val keyWanted = java.util.concurrent.atomic.AtomicBoolean()
    private var relay: InetSocketAddress? = null
    private var relayToken = ByteArray(16)
    private var relayUser = ""
    private var relayPass = ""
    private var bindNonce = 0L
    private var nextBindMs = 0L
    @Volatile var relayBound = false; private set
    @Volatile var relayPeerBound = false; private set
    @Volatile var relayRefused = 0; private set

    fun setRelay(entries: List<RdptControl.Candidate>, token: ByteArray, username: String, password: String) {
        setRelay(entries.first(), token, username, password)
    }

    fun setRelay(entry: RdptControl.Candidate, token: ByteArray, username: String, password: String) {
        require(relay == null && thread.state == Thread.State.NEW)
        require(token.size == 16 && username.isNotEmpty() && password.isNotEmpty())
        relayToken = token.copyOf()
        relayUser = username
        relayPass = password
        relay = InetSocketAddress(InetAddress.getByName(entry.ip), entry.port)
    }

    fun negotiated(answer: RdptControl.Answer = RdptControl.Answer(rfi = false)) {
        check(capabilities == null)
        require((!answer.idle || answer.decack) && (!answer.swrs || answer.swfec))
        receiver.setNegotiated(answer)
        fec.setSwrsEnabled(answer.swrs)
        capabilities = answer
    }

    val relayed: Boolean get() = peer != null
    fun pathKind(): String = peer?.let { if (it.address is java.net.Inet4Address) "relay4" else "relay6" } ?: "-"

    private fun sendBind(now: Long) {
        val to = relay ?: return
        if (relayRefused != 0 || now < nextBindMs) return
        sendDatagram(RdptRelay.bind(RdptRelay.CLIENT, relayToken, ++bindNonce, relayUser, relayPass), to)
        nextBindMs = now + if (peer == null) 200 else 5000
    }

    private fun onRelayReply(p: ByteArray, n: Int) {
        val r = RdptRelay.reply(p, n) ?: return
        if (!r.token.contentEquals(relayToken) || r.role != RdptRelay.CLIENT) return
        if (r.type == RdptRelay.REFUSED) { relayRefused = if (r.value != 0) r.value else 255; return }
        relayBound = true
        relayPeerBound = r.value != 0
    }

    fun idleControl(text: String): Boolean = synchronized(idleState) {
        val now = nowMs()
        if (capabilities?.idle != true || !idleState.control(text, now)) return false
        updateIdle(now)
        true
    }

    fun presented(frameId: Long) = synchronized(idleState) {
        if (capabilities?.decack != true) return
        val frame = frameId and 0xFFFFFFFFL
        receiver.setDecodedFrame(frame)
        if (capabilities?.idle == true) {
            val now = nowMs()
            idleState.presented(frame, now)
            updateIdle(now)
        }
    }

    fun invalidatePresentation() = synchronized(idleState) {
        receiver.setDecodedFrame(null)
        idleState.invalidatePresentation()
        updateIdle(nowMs())
        lastFeedbackMs = null
    }

    // Control, renderer callbacks and feedback share the idle lock. A LIVE that
    // has already been processed cannot be followed by a stale idle ACK.
    private fun updateIdle(now: Long) {
        idleState.update(now, keyWanted.get() || receiver.recoveryPending())
        val activeIdle = idleState.suppressWatchdogs()
        receiver.setIdleEpoch(if (activeIdle) idleState.epoch() else null)
        if (idle == activeIdle) return
        if (!activeIdle) events.resumed()
        idle = activeIdle
        lastFeedbackMs = null
    }

    private fun nowMs() = System.nanoTime() / 1_000_000
    private fun nowUs() = System.nanoTime() / 1_000
    private fun sendDatagram(p: ByteArray, to: InetSocketAddress): Boolean = try {
        socket.send(DatagramPacket(p, p.size, to))
        true
    } catch (e: java.io.IOException) {
        if (running) events.suspect(heardAgoMs())
        false
    }
    private fun send(plain: ByteArray, to: InetSocketAddress) =
        sendDatagram(crypto.seal(RdptCrypto.TO_HOST, ++counter, plain, priority = 0), to)

    private fun loop() {
        val buffer = ByteArray(2048)
        val packet = DatagramPacket(buffer, buffer.size)
        var nextPing = 0L
        var pingSeq = 0L
        var timeout = 1000
        while (running) {
            val now = nowMs()
            sendBind(now)
            val target = peer
            val endpoint = relay
            if (capabilities != null && endpoint != null && relayBound && relayPeerBound && relayRefused == 0 && now >= nextPing) {
                val seq = pingSeq++ and 0xFFFFFFFFL
                val epoch = idleState.epoch()
                val sent = nowUs()
                if (send(RdptWire.encodePing(RdptWire.PING, 0, seq, sent), endpoint)) {
                    pendingPings[(seq % pendingPings.size).toInt()] = Ping(seq, sent, epoch)
                }
                nextPing = now + when {
                    target == null -> 50L
                    idle -> 1000L
                    else -> 250L
                }
            }
            val feedbackWait = if (target != null && streaming && relayRefused == 0) feedback(target, now) else 40L
            if (streaming && lastHeardMs > 0) {
                val quiet = now - lastHeardMs
                if (idle || quiet <= RdptPolicy.SUSPECT_MS) suspectReported = false
                else if (!suspectReported) { suspectReported = true; events.suspect(quiet) }
                val hardLimit = if (active) RdptPolicy.HARD_MS else RdptPolicy.SUSPECT_MS
                if (quiet > hardLimit && !silentReported) { silentReported = true; events.silent() }
            }
            val wait = minOf(feedbackWait, if (nextPing > now) nextPing - now else 40L).coerceIn(1, 1000).toInt()
            try {
                if (timeout != wait) {
                    socket.soTimeout = wait
                    timeout = wait
                }
                packet.setData(buffer, 0, buffer.size)
                socket.receive(packet)
                handle(buffer, packet.length, packet.socketAddress as InetSocketAddress)
            } catch (_: SocketTimeoutException) {
                // No packet arrived before the next feedback or probe deadline.
            } catch (e: java.io.IOException) {
                if (running && !silentReported) events.silent()
                break
            }
        }
    }

    private fun feedback(target: InetSocketAddress, now: Long): Long {
        if (keyWanted.getAndSet(false)) receiver.requireKey()
        val pending = receiver.recoveryPending()
        if (pending) for (frame in receiver.poll(nowUs())) events.frame(frame)
        synchronized(idleState) {
            if (idleState.mode() != RdptIdleState.Mode.LIVE) updateIdle(nowMs())
            val repairing = receiver.keyNeeded || receiver.recoveryNeeded || (nacking && pending)
            val interval = when {
                repairing -> 10L
                idle -> 1000L
                else -> 40L
            }
            val remaining = lastFeedbackMs?.let { interval - (now - it) } ?: 0L
            if (remaining > 0) return remaining
            val fb = receiver.feedback(nowUs()).copy(delayMs = delay.value())
            nacking = fb.nacks.isNotEmpty()
            lostPackets += fb.lost
            send(RdptWire.encodeFeedback(fb), target)
            recovered = receiver.recoveredShards
            dropped = receiver.droppedFrames
            lastFeedbackMs = now
            return if (nacking) 10L else interval
        }
    }

    private fun verifyPong(plain: ByteArray, from: InetSocketAddress): Boolean {
        val seq = RdptWire.get(plain, 8, 4)
        val index = (seq % pendingPings.size).toInt()
        val probe = pendingPings[index] ?: return false
        if (probe.seq != seq || (probe.sentUs and 0xFFFFFFFFL) != RdptWire.get(plain, 12, 4)) return false
        pendingPings[index] = null
        val now = nowUs()
        val rtt = (now - probe.sentUs) / 1000.0
        if (rtt < 0 || rtt > (if (peer == null) 750.0 else 3000.0)) return false
        rttMs = if (rttMs <= 0) maxOf(rtt, 0.001) else rttMs + 0.2 * (rtt - rttMs)
        receiver.rttMs = rttMs
        if (peer == null) {
            peer = from
            nextBindMs = now / 1000 + 5000
            events.locked(pathKind())
        }
        synchronized(idleState) {
            if (idleState.authenticatedLiveness(probe.idleEpoch, now / 1000)) updateIdle(now / 1000)
        }
        return true
    }

    private fun handle(p: ByteArray, n: Int, from: InetSocketAddress) {
        if (from != relay) return
        if (RdptRelay.isControl(p, n)) { onRelayReply(p, n); return }
        val caps = capabilities ?: return
        if (!relayBound || !relayPeerBound || relayRefused != 0) return
        if (n < RdptCrypto.OVERHEAD || (p[0].toInt() and 0xFF) != RdptCrypto.MAGIC ||
            ((p[1].toInt() and 0xFF) and 0x03) != RdptCrypto.TO_CLIENT ||
            ((p[1].toInt() and 0xFF) and 0x3C) != 0) return
        val opened = crypto.open(p, n) ?: return
        if (!replay.check(opened.counter)) return
        replay.accept(opened.counter)
        val plain = opened.plain
        val type = RdptWire.type(plain) ?: return
        val packetSession = RdptWire.get(plain, 4, 4)
        if (type == RdptWire.PING || type == RdptWire.PONG) {
            if (packetSession != 0L) return
            if (type == RdptWire.PING) {
                plain[3] = RdptWire.PONG.toByte()
                if (!send(plain, from)) return
            } else if (!verifyPong(plain, from)) return
        } else {
            if (peer == null || packetSession != session) return
            when (type) {
                RdptWire.SHARD -> {
                    val header = RdptWire.decodeShard(plain, idle = caps.idle) ?: return
                    processShard(plain, header, caps)
                }
                RdptWire.BUNDLE -> {
                    if (!caps.pack) return
                    val bundle = RdptWire.decodeBundle(plain, idle = caps.idle) ?: return
                    for (shard in bundle.shards) {
                        val header = RdptWire.decodeShard(shard, idle = caps.idle) ?: return
                        processShard(shard, header, caps)
                    }
                }
                RdptWire.WINDOW_PARITY -> {
                    if (!caps.swfec) return
                    val parity = RdptWire.decodeWindowParity(plain, swrs = caps.swrs) ?: return
                    processRecovered(fec.onValidatedParity(parity, caps.idle), caps)
                }
                else -> return
            }
        }
        packets++
        bytes += n + 48
        lastHeardMs = nowMs()
    }

    private fun processShard(plain: ByteArray, h: RdptWire.ShardHeader, caps: RdptControl.Answer) {
        val arrival = nowMs()
        if (lastShardArrivalMs != 0L) {
            val transit = (arrival - lastShardArrivalMs) - (h.captureMs - lastCaptureMs).toInt()
            jitterEwmaMs += (kotlin.math.abs(transit) - jitterEwmaMs) / 16.0
            receiver.jitterMs = jitterEwmaMs.toInt()
        }
        lastShardArrivalMs = arrival
        lastCaptureMs = h.captureMs
        delay.arrival(arrival, h.captureMs)
        queueMs = delay.value()
        receiver.setQueueDelay(queueMs)
        dispatch(plain, h, caps, recovered = false)
        if (caps.swfec) processRecovered(fec.onShard(plain, idle = caps.idle), caps)
    }

    private fun processRecovered(packets: List<ByteArray>, caps: RdptControl.Answer) {
        for (packet in packets) {
            val h = RdptWire.decodeShard(packet, idle = caps.idle) ?: continue
            fecRecovered++
            dispatch(packet, h, caps, recovered = true)
        }
    }

    private fun dispatch(plain: ByteArray, h: RdptWire.ShardHeader, caps: RdptControl.Answer, recovered: Boolean) {
        if (caps.idle) synchronized(idleState) {
            idleState.observe(h.frame)
            if (idle && !idleState.isIdle()) updateIdle(nowMs())
        }
        for (frame in receiver.onPacket(nowUs(), plain, countLoss = !recovered)) events.frame(frame)
    }
}
