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
        fun suspect(silentMs: Long) {}
        fun silent()
    }
    private val socket = DatagramSocket(null as java.net.SocketAddress?).apply {
        bind(InetSocketAddress(0)); soTimeout = 4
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
    @Volatile var prioEnabled = false
    @Volatile var swfecEnabled = false
    @Volatile var fecRecovered = 0L; private set
    private var lastShardArrivalUs = 0L
    private var meanShardIntervalMs = 0.0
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
    fun wantKey() { keyWanted = true }
    fun heardAgoMs(): Long = if (lastHeardMs > 0) nowMs() - lastHeardMs else 0L
    fun setRfiEnabled(enabled: Boolean) { receiver.rfiEnabled = enabled }
    fun setDeliveryEnabled(enabled: Boolean) { receiver.deliveryEnabled = enabled }
    val t1Dropped: Long get() = receiver.t1Dropped
    @Volatile private var keyWanted = false
    private data class RelayEndpoint(val address: InetSocketAddress, var bound: Boolean = false, var paired: Boolean = false)
    @Volatile private var relays: List<RelayEndpoint> = emptyList()
    private var relayToken = ByteArray(16)
    private var relayUser = ""
    private var relayPass = ""
    private var bindNonce = 0L
    private var nextBindMs = 0L
    @Volatile var relayBound = false; private set
    @Volatile var relayPeerBound = false; private set
    @Volatile var relayRefused = 0; private set
    @Volatile private var answerReceived = false

    fun setRelay(entries: List<RdptControl.Candidate>, token: ByteArray, username: String, password: String) {
        require(relays.isEmpty() && thread.state == Thread.State.NEW)
        require(entries.isNotEmpty() && token.size == 16 && username.isNotEmpty() && password.isNotEmpty())
        relayToken = token.copyOf(); relayUser = username; relayPass = password
        relays = entries.take(RdptRelay.MAX_RELAYS).map { c -> RelayEndpoint(InetSocketAddress(InetAddress.getByName(c.ip), c.port)) }
    }
    fun negotiated() { answerReceived = true }
    val relayed: Boolean get() = peer != null
    fun pathKind(): String = peer?.let { if (it.address is java.net.Inet4Address) "relay4" else "relay6" } ?: "-"

    private fun sendBinds(now: Long) {
        if (relays.isEmpty() || relayRefused != 0 || now < nextBindMs) return
        val selected = peer
        for (endpoint in relays) {
            val to = endpoint.address
            if (selected != null && selected != to) continue
            val p = RdptRelay.bind(RdptRelay.CLIENT, relayToken, ++bindNonce, relayUser, relayPass)
            sendDatagram(p, to)
        }
        nextBindMs = now + if (selected != null) 5000 else 200
    }
    private fun onRelayReply(p: ByteArray, n: Int, endpoint: RelayEndpoint) {
        val r = RdptRelay.reply(p, n) ?: return
        if (!r.token.contentEquals(relayToken) || r.role != RdptRelay.CLIENT) return
        if (r.type == RdptRelay.REFUSED) { relayRefused = if (r.value != 0) r.value else 255; return }
        endpoint.bound = true
        endpoint.paired = r.value != 0
        val selected = peer
        relayBound = if (selected != null) endpoint.bound else relays.any { it.bound }
        relayPeerBound = if (selected != null) endpoint.paired else relays.any { it.paired }
    }
    private fun nowMs() = System.nanoTime() / 1_000_000
    private fun nowUs() = System.nanoTime() / 1_000
    private fun sendDatagram(p: ByteArray, to: InetSocketAddress) {
        try { socket.send(DatagramPacket(p, p.size, to)) }
        catch (e: java.io.IOException) { if (running) events.suspect(heardAgoMs()) }
    }
    private fun send(plain: ByteArray, to: InetSocketAddress) =
        sendDatagram(crypto.seal(RdptCrypto.TO_HOST, ++counter, plain, priority = 0), to)

    private fun loop() {
        val buffer = ByteArray(2048)
        val packet = DatagramPacket(buffer, buffer.size)
        var nextPing = 0L
        var nextFeedback = 0L
        var pingSeq = 0L
        while (running) {
            try {
                packet.setData(buffer, 0, buffer.size)
                socket.receive(packet)
                handle(buffer, packet.length, packet.socketAddress as InetSocketAddress)
            } catch (_: SocketTimeoutException) {
            } catch (e: java.io.IOException) {
                if (!running) break
                if (!silentReported) { silentReported = true; events.silent() }
            }
            val now = nowMs()
            sendBinds(now)
            val target = peer
            if (answerReceived && now >= nextPing) {
                for (endpoint in relays) if (endpoint.bound && endpoint.paired && relayRefused == 0 &&
                    (target == null || target == endpoint.address)) {
                    send(RdptWire.encodePing(RdptWire.PING, 0, pingSeq++, nowUs()), endpoint.address)
                }
                nextPing = now + if (target == null) 50 else 250
            }
            if (target != null && now >= nextFeedback) {
                for (f in receiver.poll(nowUs())) events.frame(f)
                if (keyWanted) { keyWanted = false; receiver.requireKey() }
                val fb = receiver.feedback(nowUs()).copy(delayMs = delay.value())
                lostPackets += fb.lost
                send(RdptWire.encodeFeedback(fb), target)
                recovered = receiver.recoveredShards; dropped = receiver.droppedFrames
                nextFeedback = now + if (fb.nacks.isNotEmpty()) 10 else 40
            }
            if (streaming && lastHeardMs > 0) {
                val quiet = now - lastHeardMs
                if (quiet <= RdptPolicy.SUSPECT_MS) suspectReported = false
                else if (!suspectReported) { suspectReported = true; events.suspect(quiet) }
                val hardLimit = if (active) RdptPolicy.HARD_MS else RdptPolicy.SUSPECT_MS
                if (quiet > hardLimit && !silentReported) { silentReported = true; events.silent() }
            }
        }
    }
    private fun handle(p: ByteArray, n: Int, from: InetSocketAddress) {
        val endpoint = relays.firstOrNull { it.address == from } ?: return
        val selected = peer
        if (selected != null && selected != from) return
        if (RdptRelay.isControl(p, n)) { onRelayReply(p, n, endpoint); return }
        if (!answerReceived || !endpoint.bound || !endpoint.paired || relayRefused != 0) return
        if (n < RdptCrypto.OVERHEAD || (p[0].toInt() and 0xFF) != RdptCrypto.MAGIC ||
            ((p[1].toInt() and 0xFF) and 0x03) != RdptCrypto.TO_CLIENT ||
            ((p[1].toInt() and 0xFF) and 0x3C) != 0) return
        val opened = crypto.open(p, n) ?: return
        if (!replay.check(opened.counter)) return
        val plain = opened.plain
        val pktType = RdptWire.type(plain, plain.size) ?: return
        val shard = when (pktType) {
            RdptWire.PING, RdptWire.PONG -> { if (plain.size != RdptWire.COMMON_SIZE + 4) return; null }
            RdptWire.SHARD -> RdptWire.decodeShard(plain, plain.size)?.takeIf { it.session == session } ?: return
            RdptWire.WINDOW_PARITY -> RdptWire.decodeWindowParity(plain, plain.size)?.takeIf { it.session == session } ?: return
            else -> return
        }
        replay.accept(opened.counter)
        when (pktType) {
            RdptWire.PING -> if (plain.size == RdptWire.COMMON_SIZE + 4) { plain[3] = RdptWire.PONG.toByte(); send(plain, from) }
            RdptWire.PONG -> if (plain.size == RdptWire.COMMON_SIZE + 4) {
                val rtt = ((nowUs() - RdptWire.get(plain, 12, 4)) and 0xFFFFFFFFL) / 1000.0
                val maxRtt = if (peer == null) 750.0 else 3000.0
                if (rtt > maxRtt) return
                if (peer == null) {
                    peer = from
                    relayBound = endpoint.bound
                    relayPeerBound = endpoint.paired
                    events.locked(pathKind())
                }
                rttMs = if (rttMs <= 0) maxOf(rtt, 0.001) else rttMs + 0.2 * (rtt - rttMs)
                receiver.rttMs = rttMs
            }
            RdptWire.SHARD -> {
                if (peer == null) return
                val h = shard as RdptWire.ShardHeader
                val arrivalUs = nowUs()
                if (lastShardArrivalUs != 0L) {
                    val interval = (arrivalUs - lastShardArrivalUs) / 1000.0
                    val delta = kotlin.math.abs(interval - meanShardIntervalMs)
                    meanShardIntervalMs += 0.1 * (interval - meanShardIntervalMs)
                    jitterEwmaMs += 0.1 * (delta - jitterEwmaMs)
                    receiver.jitterMs = jitterEwmaMs.toInt().coerceIn(0, 1000)
                } else meanShardIntervalMs = 1.0
                lastShardArrivalUs = arrivalUs
                delay.arrival(nowMs(), h.captureMs)
                queueMs = delay.value(); receiver.setQueueDelay(queueMs)
                for (f in receiver.onPacket(nowUs(), plain, plain.size)) events.frame(f)
                if (swfecEnabled) for (recoveredShard in fec.onShard(plain)) {
                    fecRecovered++
                    for (f in receiver.onPacket(nowUs(), recoveredShard, recoveredShard.size, countLoss = false)) events.frame(f)
                }
            }
            RdptWire.WINDOW_PARITY -> if (peer != null && swfecEnabled) for (recoveredShard in fec.onParity(plain)) {
                fecRecovered++
                for (f in receiver.onPacket(nowUs(), recoveredShard, recoveredShard.size, countLoss = false)) events.frame(f)
            }
        }
        packets++; bytes += n + 48
        lastHeardMs = nowMs()
    }
}
