package dev.rdpplus.client.rdpt

import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException

/** Prefer IPv4 when available unless the caller explicitly enables direct IPv6. */
internal fun rdptPreferIpv4Candidates(
    candidates: List<InetSocketAddress>,
    allowIpv6Direct: Boolean,
    hasRelay: Boolean
): List<InetSocketAddress> =
    if (!allowIpv6Direct && (hasRelay || candidates.any { it.address is java.net.Inet4Address })) {
        candidates.filter { it.address !is java.net.Inet6Address }
    } else candidates

/**
 * Client end of the RDPT UDP path (host end: core/include/rdpplus/rdpt/udp_link.hpp).
 * One thread owns the socket's receive side, the crypto and the [RdptReceiver]: it checks
 * every host candidate until one answers, then keeps the path open with feedback and pings.
 */
internal class RdptLink(key: ByteArray, private val session: Long, private val events: Events) {
    /** Second-network STUN before [attachSecond]; blocking, on the caller's thread. */
    companion object {
        const val FAILOVER_MS = 1500L
        const val PATH_SWITCH_MS = 300L
        private const val RELAY_PROOF_MS = 750L
        const val DIRECT_PREFER_MS = 250L
        fun stunOn(s: DatagramSocket, servers: List<Pair<String, Int>>, timeoutMs: Long): List<RdptControl.Candidate> {
            val random = java.security.SecureRandom()
            val txns = ArrayList<ByteArray>()
            for ((host, port) in servers) {
                val addresses = try { InetAddress.getAllByName(host).toList() } catch (_: Exception) { emptyList() }
                for (address in addresses.take(4)) {
                    val txn = ByteArray(12).also { random.nextBytes(it) }; txns.add(txn)
                    val r = Stun.request(txn)
                    try { s.send(DatagramPacket(r, r.size, InetSocketAddress(address, port))) } catch (_: Exception) {}
                }
            }
            val found = ArrayList<RdptControl.Candidate>()
            if (txns.isEmpty()) return found
            val deadline = System.nanoTime() / 1_000_000 + timeoutMs
            val b = ByteArray(1500)
            val old = s.soTimeout
            try {
                while (found.size < minOf(2, txns.size)) {
                    val left = deadline - System.nanoTime() / 1_000_000
                    if (left <= 0) break
                    s.soTimeout = left.toInt().coerceAtLeast(1)
                    val p = DatagramPacket(b, b.size)
                    try { s.receive(p) } catch (_: SocketTimeoutException) { break }
                    for (t in txns) Stun.mapped(b, p.length, t)?.let { if (it !in found) found.add(it) }
                }
            } finally { try { s.soTimeout = old } catch (_: Exception) {} }
            return found
        }
    }
    interface Events {
        fun locked(path: String)
        fun frame(frame: RdptReceiver.Frame)
        /** No packet for [RdptPolicy.SUSPECT_MS]: the link stays up, packets may still resume (once per quiet spell). */
        fun suspect(silentMs: Long) {}
        /** No packet for [RdptPolicy.HARD_MS]: give up. */
        fun silent()
        fun pathChanged(path: String) {}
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
    private val delay = QueueDelay()
    @Volatile private var running = true
    // The UDP socket binds before the host answers on the control channel. Publish the
    // candidates, admission policy and preference window together to the receive thread.
    private data class ProbePlan(
        val direct: List<InetSocketAddress>, val allowIpv6: Boolean,
        val probeUntil: Long, val directPreferUntil: Long
    )
    @Volatile private var plan: ProbePlan? = null
    @Volatile var peer: InetSocketAddress? = null; private set
    private var peerCounter = 0L
    @Volatile var rttMs = 0.0; private set
    @Volatile var lastHeardMs = 0L; private set
    @Volatile var streaming = false
    @Volatile var active = false
    private var counter = 0L
    private var suspectReported = false
    private var silentReported = false
    private val stunLock = Object()
    private val stunTxns = ArrayList<ByteArray>()
    private val stunFound = ArrayList<RdptControl.Candidate>()
    // Statistics, read from the UI thread.
    @Volatile var packets = 0L; private set
    @Volatile var bytes = 0L; private set
    @Volatile var lostPackets = 0L; private set
    @Volatile var recovered = 0L; private set
    @Volatile var dropped = 0L; private set
    @Volatile var queueMs = 0; private set
    private val thread = Thread({ loop() }, "rdpt-link").apply { isDaemon = true }

    fun start() = thread.start()
    fun close() { running = false; try { thread.join(500) } catch (_: InterruptedException) {}; socket.close(); detachSecond() }

    // Second network (cellular next to Wi-Fi; host side in udp_link.hpp): its own socket bound to
    // that network, envelopes with direction 3 and their own counter. The host sends key frames
    // and repairs over both; when the main network goes quiet, feedback moves here and the host follows.
    private class Second(val socket: DatagramSocket, val crypto: RdptCrypto, val queue: java.util.concurrent.ConcurrentLinkedQueue<Pair<ByteArray, InetSocketAddress>>) {
        @Volatile var running = true
        var counter = 0L
        val thread = Thread({
            val b = ByteArray(2048)
            while (running) {
                val p = DatagramPacket(b, b.size)
                try { socket.receive(p); queue.add(b.copyOf(p.length) to (p.socketAddress as InetSocketAddress)) }
                catch (_: SocketTimeoutException) {} catch (_: Exception) { if (!running) break }
            }
        }, "rdpt-second").apply { isDaemon = true }
    }
    @Volatile private var second: Second? = null
    private val secondQueue = java.util.concurrent.ConcurrentLinkedQueue<Pair<ByteArray, InetSocketAddress>>()
    private val keyBytes = key.copyOf()
    @Volatile private var secondProbeUntil = 0L
    @Volatile var secondPeer: InetSocketAddress? = null; private set
    private var secondCounter = 0L
    @Volatile var secondHeardMs = 0L; private set
    @Volatile var secondRttMs = 0.0; private set
    @Volatile var secondPackets = 0L; private set
    private var secondLockReported = false
    private var nextSecondPing = 0L
    val secondAlive: Boolean get() = secondPeer != null && nowMs() - secondHeardMs < 1500
    fun secondKind(): String = secondPeer?.let { "cell_" + RdptControl.addressClass(it.address.hostAddress?.substringBefore('%') ?: "") } ?: "-"

    /** [s] is bound and already tied to the second network (Network.bindSocket). */
    fun attachSecond(s: DatagramSocket) {
        detachSecond()
        try { s.soTimeout = 200 } catch (_: Exception) {}
        val sec = Second(s, RdptCrypto(keyBytes), secondQueue)
        second = sec
        secondProbeUntil = nowMs() + 8000
        try { socket.soTimeout = 2 } catch (_: Exception) {}
        sec.thread.start()
    }
    fun detachSecond() {
        val sec = second ?: return
        second = null; secondPeer = null
        sec.running = false
        try { sec.socket.close() } catch (_: Exception) {}
        try { if (!socket.isClosed) socket.soTimeout = 4 } catch (_: Exception) {}
    }
    private fun sendSecond(plain: ByteArray, to: InetSocketAddress) {
        val sec = second ?: return
        val sealed = sec.crypto.seal(RdptCrypto.TO_HOST_ALT, ++sec.counter, plain)
        try { sec.socket.send(DatagramPacket(sealed, sealed.size, to)) } catch (_: Exception) {}
    }
    fun wantKey() { keyWanted = true }
    /** Time since the last valid packet (this link's clock; 0 before the first). */
    fun heardAgoMs(): Long = if (lastHeardMs > 0) nowMs() - lastHeardMs else 0L
    fun setRfiEnabled(enabled: Boolean) { receiver.rfiEnabled = enabled }
    @Volatile private var keyWanted = false

    /** Server-reflexive candidates; call from a worker thread after [start]. */
    fun stun(servers: List<Pair<String, Int>>, timeoutMs: Long): List<RdptControl.Candidate> {
        val random = java.security.SecureRandom()
        var sent = 0
        for ((host, port) in servers) {
            val addresses = try { InetAddress.getAllByName(host).toList() } catch (_: Exception) { emptyList() }
            for (address in addresses.take(4)) {
                val txn = ByteArray(12).also { random.nextBytes(it) }
                synchronized(stunLock) { stunTxns.add(txn) }
                val request = Stun.request(txn)
                try { repeat(2) { socket.send(DatagramPacket(request, request.size, InetSocketAddress(address, port))) }; sent++ } catch (_: Exception) {}
            }
        }
        val deadline = System.nanoTime() / 1_000_000 + timeoutMs
        synchronized(stunLock) {
            while (running && stunFound.size < minOf(2, sent)) {
                val left = deadline - System.nanoTime() / 1_000_000
                if (left <= 0) break
                stunLock.wait(left)
            }
            stunTxns.clear()
            return stunFound.toList()
        }
    }
    fun setRemote(candidates: List<RdptControl.Candidate>, probeMs: Long = 5000, allowIpv6Direct: Boolean = false) {
        val resolved = candidates.mapNotNull { c -> try { InetSocketAddress(InetAddress.getByName(c.ip), c.port) } catch (_: Exception) { null } }
        val direct = rdptPreferIpv4Candidates(resolved, allowIpv6Direct, relays.isNotEmpty()).distinct()
        val now = nowMs()
        plan = ProbePlan(direct, allowIpv6Direct || direct.any { it.address is java.net.Inet6Address },
            now + probeMs, if (direct.isNotEmpty()) now + directPreferMs else now)
    }

    // Relay (core/include/rdpplus/rdpt/relay.hpp): direct paths get a short preference window
    // during handshake. After direct failure, stay on the verified relay.
    @Volatile private var relays: List<InetSocketAddress> = emptyList()
    @Volatile private var relayActive: InetSocketAddress? = null
    private var relayToken = ByteArray(16)
    private var relayUser = ""
    private var relayPass = ""
    private var bindNonce = 0L
    private var nextBindMs = 0L
    private var lastBindMs = 0L
    private var relayVerifiedMs: Long? = null
    private var bindUnanswered = 0
    private var binds = 0
    @Volatile var relayBound = false; private set
    @Volatile var relayPeerBound = false; private set
    @Volatile var relayRefused = 0; private set
    @Volatile var pathChanges = 0; private set
    @Volatile private var relayFallbackLocked = false
    private var peerHeardMs = 0L
    private var feedbackNow = false
    private var directPreferMs = DIRECT_PREFER_MS
    @Volatile var blockDirect = false   // tests
    @Volatile var blockRelay = false    // tests
    fun setDirectPreferMs(ms: Long) { directPreferMs = ms }

    fun setRelay(entries: List<RdptControl.Candidate>, token: ByteArray, username: String, password: String) {
        relayToken = token.copyOf(); relayUser = username; relayPass = password
        relays = entries.take(RdptRelay.MAX_RELAYS).mapNotNull { c -> try { InetSocketAddress(InetAddress.getByName(c.ip), c.port) } catch (_: Exception) { null } }
    }
    val relayed: Boolean get() { val p = peer; return p != null && p in relays }
    /** lan4, ipv6, wan4, cgnat4, relay4, relay6 or "-"; never an address. */
    fun pathKind(): String {
        val p = peer ?: return "-"
        if (p in relays) return if (p.address is java.net.Inet4Address) "relay4" else "relay6"
        return RdptControl.addressClass(p.address.hostAddress?.substringBefore('%') ?: "")
    }
    private fun sendBinds(now: Long) {
        val all = relays
        val suspect = peer != null && !relayed && now - peerHeardMs > 300
        if (all.isEmpty() || relayRefused != 0 || (now < nextBindMs && (!suspect || now - lastBindMs < 250))) return
        lastBindMs = now
        if (!relayBound && bindUnanswered >= 25) return  // relay absent or UDP blocked: give up after ~5 s
        bindUnanswered++; binds++
        for (to in relayActive?.let { listOf(it) } ?: all) {
            val p = RdptRelay.bind(RdptRelay.CLIENT, relayToken, ++bindNonce, relayUser, relayPass)
            try { socket.send(DatagramPacket(p, p.size, to)) } catch (_: Exception) {}
        }
        nextBindMs = now + if (relayBound && (relayPeerBound || binds > 50)) 5000 else 200
    }
    private fun onRelayReply(p: ByteArray, n: Int, from: InetSocketAddress) {
        val r = RdptRelay.reply(p, n) ?: return
        if (!r.token.contentEquals(relayToken) || r.role != RdptRelay.CLIENT) return
        // IPv4 and IPv6 replies can arrive out of order. Only the selected relay's
        // registration describes readiness for the path being probed.
        if (relayActive != null && relayActive != from) return
        bindUnanswered = 0
        if (r.type == RdptRelay.REFUSED) { relayRefused = if (r.value != 0) r.value else 255; return }
        if (relayActive == null) relayActive = from
        relayBound = true; relayPeerBound = r.value != 0
        if (!relayPeerBound) relayVerifiedMs = null
    }

    private fun nowMs() = System.nanoTime() / 1_000_000
    private fun nowUs() = System.nanoTime() / 1_000
    private fun send(plain: ByteArray, to: InetSocketAddress) {
        val sealed = crypto.seal(RdptCrypto.TO_HOST, ++counter, plain)
        try { socket.send(DatagramPacket(sealed, sealed.size, to)) } catch (_: Exception) {}
    }
    private fun loop() {
        val buffer = ByteArray(2048)
        val packet = DatagramPacket(buffer, buffer.size)
        var nextPing = 0L
        var nextFeedback = 0L
        var pingSeq = 0L
        var lastViaSecond = false
        while (running) {
            try {
                packet.setData(buffer, 0, buffer.size)
                socket.receive(packet)
                handle(buffer, packet.length, packet.socketAddress as InetSocketAddress)
            } catch (_: SocketTimeoutException) {
            } catch (_: Exception) { if (!running) break }
            while (true) { val (d, from) = secondQueue.poll() ?: break; handle(d, d.size, from, viaSecond = true) }
            val now = nowMs()
            val currentPeer = peer
            if (currentPeer != null && currentPeer !in relays && !relayFallbackLocked && relayBound && relayPeerBound && now - peerHeardMs > FAILOVER_MS &&
                relayVerifiedMs?.let { now - it <= RELAY_PROOF_MS } == true) {
                val relay = relayActive ?: relays.firstOrNull()
                if (relay != null) {
                    peer = relay
                    relayFallbackLocked = true
                    pathChanges++
                    peerHeardMs = now
                    peerCounter = 0; rttMs = 0.0
                    delay.reset(); queueMs = 0
                    feedbackNow = true
                    events.pathChanged(pathKind())
                }
            }
            val target = peer
            val probes = plan
            if (second != null && now >= nextSecondPing) {
                val sp = secondPeer
                val targets = if (sp != null) listOf(sp) else if (now < secondProbeUntil) probes?.direct.orEmpty() else emptyList()
                for (t in targets) sendSecond(RdptWire.encodePing(RdptWire.PING, 0, pingSeq++, nowUs()), t)
                nextSecondPing = now + if (sp == null) 50 else 250
            }
            if (probes != null && now >= nextPing) {
                val suspect = target != null && (now - peerHeardMs > 300)
                val relay = if (relayBound) relayActive?.let { listOf(it) } ?: relays else emptyList()
                val targets = ArrayList<InetSocketAddress>()
                if (target != null) {
                    targets.add(target)
                    if (suspect && target !in relays && relayPeerBound) targets.addAll(relay)
                } else if (now < probes.probeUntil) { targets.addAll(probes.direct); targets.addAll(relay) }
                for (t in targets) send(RdptWire.encodePing(RdptWire.PING, 0, pingSeq++, nowUs()), t)
                nextPing = now + if (target == null) 50 else if (suspect) 100 else 250
            }
            sendBinds(now)
            val sp = secondPeer
            if ((target != null || sp != null) && (feedbackNow || now >= nextFeedback)) {
                feedbackNow = false
                for (f in receiver.poll(nowUs())) events.frame(f)
                if (keyWanted) { keyWanted = false; receiver.requireKey() }
                var fb = receiver.feedback(nowUs())
                fb = fb.copy(delayMs = delay.value())
                lostPackets += fb.lost
                // Main network quiet for the failover interval while the second one answers.
                val viaSecond = sp != null && second != null && (target == null || (now - peerHeardMs > FAILOVER_MS && now - secondHeardMs < FAILOVER_MS))
                if (viaSecond != lastViaSecond) {
                    lastViaSecond = viaSecond
                    delay.reset(); queueMs = 0
                }
                if (viaSecond) sendSecond(RdptWire.encodeFeedback(fb), sp!!) else send(RdptWire.encodeFeedback(fb), target!!)
                recovered = receiver.recoveredShards; dropped = receiver.droppedFrames
                // Repairs are only asked for while something is missing; otherwise a light heartbeat.
                nextFeedback = now + if (fb.nacks.isNotEmpty() || fb.keyRequest || fb.refInvalid) 10 else 30
            }
            if (streaming && lastHeardMs > 0) {
                val quiet = now - lastHeardMs
                val hardLimit = if (active) RdptPolicy.HARD_MS else RdptPolicy.SUSPECT_MS
                if (active) {
                    if (quiet <= RdptPolicy.SUSPECT_MS) suspectReported = false
                    else if (!suspectReported) { suspectReported = true; events.suspect(quiet) }
                }
                if (quiet > hardLimit && !silentReported) { silentReported = true; events.silent() }
            }
        }
    }
    private fun handle(p: ByteArray, n: Int, from: InetSocketAddress, viaSecond: Boolean = false) {
        if (viaSecond) { handleSecond(p, n, from); return }
        if (Stun.isStun(p, n)) {
            synchronized(stunLock) {
                for (txn in stunTxns) {
                    val c = Stun.mapped(p, n, txn) ?: continue
                    if (c !in stunFound) stunFound.add(c)
                    stunLock.notifyAll()
                }
            }
            return
        }
        val fromRelay = from in relays
        if (RdptRelay.isControl(p, n)) { if (fromRelay) onRelayReply(p, n, from); return }
        val probes = plan ?: return
        // Relay-only also rules out unsolicited direct probes, responses and media.
        // Leave the source port unrestricted on direct paths for NAT rebinding.
        if (!fromRelay && (probes.direct.isEmpty() || (!probes.allowIpv6 && from.address is java.net.Inet6Address))) return
        if (if (fromRelay) blockRelay else blockDirect) return
        if (n < RdptCrypto.OVERHEAD || (p[0].toInt() and 0xFF) != RdptCrypto.MAGIC || p[1].toInt() != RdptCrypto.TO_CLIENT) return
        val opened = crypto.open(p, n) ?: return
        if (!replay.check(opened.counter)) return
        replay.accept(opened.counter)
        val plain = opened.plain
        val pktType = RdptWire.type(plain, plain.size) ?: return
        packets++; bytes += n + 48
        val now = nowMs()
        val current = peer
        var take = current == null
        if (current == null) {
            if (fromRelay && now < probes.directPreferUntil) take = false
        } else if (current != from) {
            val onRelay = current in relays
            val mediaHandover = fromRelay && pktType == RdptWire.SHARD
            // A newer authenticated packet proves the sender, but not that it is a better path.
            // Hosts may briefly emit over direct and relay at once, and candidate rebinding can
            // produce packets from more than one address. Keep the current route while it is
            // delivering packets. The watchdog promotes a verified relay after the same quiet
            // interval, so accepting a relay shard here must obey that failover threshold too.
            val switchQuiet = if (fromRelay && current !in relays) FAILOVER_MS else PATH_SWITCH_MS
            val activePathQuiet = now - peerHeardMs > switchQuiet
            val relayProven = relayBound && relayPeerBound &&
                relayVerifiedMs?.let { now - it <= RELAY_PROOF_MS } == true
            take = opened.counter > peerCounter && activePathQuiet &&
                (onRelay == fromRelay || (mediaHandover && relayProven))
        }
        if (take) {
            if (current != null) {
                if (fromRelay) relayFallbackLocked = true
                pathChanges++; delay.reset(); queueMs = 0; rttMs = 0.0
            }
            peer = from; peerCounter = opened.counter
            feedbackNow = true
        }
        val fromPeer = peer == from
        if (fromPeer) {
            lastHeardMs = now; peerCounter = maxOf(peerCounter, opened.counter); peerHeardMs = now
        }
        if (current == null && take) events.locked(pathKind())
        else if (current != null && take) events.pathChanged(pathKind())
        when (pktType) {
            RdptWire.PING -> if (plain.size == RdptWire.COMMON_SIZE + 4) { plain[3] = RdptWire.PONG.toByte(); send(plain, from) }
            RdptWire.PONG -> if (plain.size == RdptWire.COMMON_SIZE + 4) {
                val rtt = ((nowUs() - RdptWire.get(plain, 12, 4)) and 0xFFFFFFFFL) / 1000.0
                if (fromRelay && from == relayActive && rtt <= RELAY_PROOF_MS) relayVerifiedMs = now
                if (rtt < 5000 && fromPeer) {
                    rttMs = if (rttMs <= 0) maxOf(rtt, 0.001) else rttMs + 0.2 * (rtt - rttMs)
                    receiver.rttMs = rttMs
                }
            }
            RdptWire.SHARD -> shard(plain, true)
        }
    }
    private fun shard(plain: ByteArray, countLoss: Boolean) {
        val h = RdptWire.decodeShard(plain, plain.size) ?: return
        delay.arrival(nowMs(), h.captureMs)
        queueMs = delay.value()
        // Copies of one shard over the second network recover frames without diluting primary loss stats.
        for (f in receiver.onPacket(nowUs(), plain, plain.size, countLoss)) events.frame(f)
    }
    private fun handleSecond(p: ByteArray, n: Int, from: InetSocketAddress) {
        if (n < RdptCrypto.OVERHEAD || (p[0].toInt() and 0xFF) != RdptCrypto.MAGIC || p[1].toInt() != RdptCrypto.TO_CLIENT) return
        val opened = crypto.open(p, n) ?: return
        if (!replay.check(opened.counter)) return  // the host's counter is shared by both paths
        replay.accept(opened.counter)
        val plain = opened.plain
        packets++; secondPackets++; bytes += n + 48
        val now = nowMs()
        lastHeardMs = now
        val sp = secondPeer
        if (sp == null || (sp != from && opened.counter > secondCounter)) secondPeer = from
        if (secondPeer == from) { secondCounter = maxOf(secondCounter, opened.counter); secondHeardMs = now }
        if (peer == null && !secondLockReported) { secondLockReported = true; events.locked(secondKind()) }
        when (RdptWire.type(plain, plain.size)) {
            RdptWire.PING -> if (plain.size == RdptWire.COMMON_SIZE + 4) { plain[3] = RdptWire.PONG.toByte(); sendSecond(plain, from) }
            RdptWire.PONG -> if (plain.size == RdptWire.COMMON_SIZE + 4) {
                val rtt = ((nowUs() - RdptWire.get(plain, 12, 4)) and 0xFFFFFFFFL) / 1000.0
                if (rtt < 5000) secondRttMs = if (secondRttMs <= 0) maxOf(rtt, 0.001) else secondRttMs + 0.2 * (rtt - secondRttMs)
            }
            RdptWire.SHARD -> shard(plain, false)
        }
    }
}
