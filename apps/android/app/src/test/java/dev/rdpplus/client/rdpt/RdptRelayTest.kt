package dev.rdpplus.client.rdpt

import dev.rdpplus.client.AutoReconnect
import dev.rdpplus.client.DeviceServiceException
import dev.rdpplus.client.DiagnosticDestination
import dev.rdpplus.client.DiagnosticSpool
import dev.rdpplus.client.DiagnosticUploadQueue
import dev.rdpplus.client.ManualDiagnosticUpload
import dev.rdpplus.client.Pairing
import dev.rdpplus.client.SessionTeardown
import dev.rdpplus.client.SignalHttpException
import java.util.UUID
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import org.junit.Assert.*
import org.junit.Test
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

/** RDPT relay: shared byte vectors, offer/answer lines, and RdptLink over a real loopback relay. */
class RdptRelayTest {
    private fun hex(p: ByteArray) = RdptControl.hex(p)

    @Test fun bindVectorMatchesCppAndGo() {
        val token = ByteArray(16) { it.toByte() }
        // Same bytes as tests/rdpt_tests.cpp and services/signal/rdpt_relay_test.go.
        assertEquals("a5010102000102030405060708090a0b0c0d0e0f080706050403020119313730303030303030303a726f6f6d3132333a636c69656e74badb6422446b50bd186f74a81f6092ccfca12ba9",
            hex(RdptRelay.bind(RdptRelay.CLIENT, token, 0x0102030405060708L, "1700000000:room123:client", "c2VjcmV0cGFzc3dvcmQ=")))
        val bound = byteArrayOf(0xA5.toByte(), 1, 2, 2) + token + byteArrayOf(1)
        val r = RdptRelay.reply(bound, bound.size)!!
        assertEquals(RdptRelay.BOUND, r.type); assertEquals(RdptRelay.CLIENT, r.role); assertEquals(1, r.value)
        assertArrayEquals(token, r.token)
        assertNull(RdptRelay.reply(bound, bound.size - 1))
    }

    @Test fun offerAndAnswerLines() {
        val token = ByteArray(16) { (0xA0 + it).toByte() }
        val relays = listOf(RdptControl.Candidate("203.0.113.10", 3478), RdptControl.Candidate("2001:db8::7", 3478), RdptControl.Candidate("9.9.9.9", 1))
        val text = RdptControl.encodeOffer(ByteArray(32), 5, token, relays)
        assertTrue(text.contains("relay a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\nrcand 203.0.113.10 3478\nrcand 2001:db8::7 3478\n"))
        assertFalse(text.contains("9.9.9.9"))
        assertFalse(RdptControl.decodeAnswer("rdpt-answer 1\nrelay 1\n")!!.rfi)
        assertNull(RdptControl.decodeAnswer("rdpt-answer 1\n"))
        assertTrue(RdptControl.decodeAnswer("rdpt-answer 1\nrelay 1\nrfi 1\n")!!.rfi)
        assertEquals(RdptControl.Candidate("203.0.113.10", 3478), RdptRelay.parseEntry("203.0.113.10:3478"))
        assertEquals(RdptControl.Candidate("2001:db8::7", 3478), RdptRelay.parseEntry("[2001:db8::7]:3478"))
        assertNull(RdptRelay.parseEntry("2001:db8::7:3478"))
        assertNull(RdptRelay.parseEntry("evil host:1"))
        assertNull(RdptRelay.parseEntry("1.2.3.4:99999"))
    }

    /** Minimal relay with the rules of services/signal/rdpt_relay.go. */
    internal class TestRelay(val password: String) : AutoCloseable {
        val socket = DatagramSocket(0, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 20 }
        val ends = arrayOfNulls<InetSocketAddress>(2)
        @Volatile var running = true
        @Volatile var forwarded = 0
        @Volatile var clientBinds = 0
        @Volatile var advertisePairing = true
        val thread = Thread {
            val b = ByteArray(2048)
            while (running) {
                val p = DatagramPacket(b, b.size)
                try { socket.receive(p) } catch (_: SocketTimeoutException) { continue } catch (_: Exception) { break }
                val from = p.socketAddress as InetSocketAddress
                val n = p.length
                if ((b[0].toInt() and 0xFF) == 0xA5 && b[2].toInt() == 1) {
                    val ulen = b[28].toInt() and 0xFF
                    if (n != 29 + ulen + 20) continue
                    val mac = Mac.getInstance("HmacSHA1").apply { init(SecretKeySpec(password.toByteArray(), "HmacSHA1")) }.doFinal(b.copyOf(29 + ulen))
                    if (!mac.contentEquals(b.copyOfRange(29 + ulen, n))) continue
                    val role = b[3] - 1
                    ends[role] = from
                    if (role == RdptRelay.CLIENT - 1) clientBinds++
                    val reply = b.copyOf(21); reply[2] = 2; reply[20] = if (advertisePairing && ends[1 - role] != null) 1 else 0
                    socket.send(DatagramPacket(reply, 21, from))
                } else if ((b[0].toInt() and 0xFF) == 0xD7) {
                    for (i in 0..1) if (ends[i] == from && ends[1 - i] != null) { socket.send(DatagramPacket(b, n, ends[1 - i])); forwarded++ }
                }
            }
        }.apply { isDaemon = true; start() }
        val port get() = socket.localPort
        override fun close() { running = false; thread.join(500); socket.close() }
    }

    /** A host stand-in: binds as host, pings the client over the relay and (optionally) directly. */
    internal class FakeHost(val key: ByteArray, val relay: InetSocketAddress, val token: ByteArray) : AutoCloseable {
        val socket = DatagramSocket(0, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 5 }
        val crypto = RdptCrypto(key)
        var counter = 0L
        @Synchronized fun nextCounter() = ++counter
        @Synchronized fun sendMediaFrame(to: InetSocketAddress, session: Long, frame: Long) {
            val data = ByteArray(4) { (it + frame).toByte() }
            val layout = RdptWire.layout(data.size.toLong())!!
            val padded = data.copyOf(layout.shards * layout.shardLen)
            for (i in 0 until layout.ks[0]) {
                val header = RdptWire.ShardHeader(session, frame, frame, data.size.toLong(),
                    System.currentTimeMillis(), 0, layout.ks.size, layout.ks[0], i, 1, layout.shardLen)
                val plain = RdptWire.encodeShard(header,
                    padded.copyOfRange(i * layout.shardLen, (i + 1) * layout.shardLen))
                val sealed = crypto.seal(RdptCrypto.TO_CLIENT, nextCounter(), plain)
                socket.send(DatagramPacket(sealed, sealed.size, to))
            }
        }
        @Volatile var running = true
        @Volatile var replyToProbes = true
        @Volatile var pongAgeUs = 0L
        @Volatile var beforePong: (() -> Unit)? = null
        val thread = Thread {
            var nonce = 0L; var next = 0L
            val b = ByteArray(2048)
            while (running) {
                val now = System.currentTimeMillis()
                if (now >= next) {
                    val bind = RdptRelay.bind(RdptRelay.HOST, token, ++nonce, "u:r:host", "pw")
                    socket.send(DatagramPacket(bind, bind.size, relay))
                    val ping = RdptWire.encodePing(RdptWire.PING, 0, nonce, System.nanoTime() / 1000)
                    val s1 = crypto.seal(RdptCrypto.TO_CLIENT, nextCounter(), ping)
                    socket.send(DatagramPacket(s1, s1.size, relay))
                    next = now + 20
                }
                val p = DatagramPacket(b, b.size)
                try { socket.receive(p) } catch (_: SocketTimeoutException) { continue }
                if (p.socketAddress != relay || !replyToProbes || RdptRelay.isControl(b, p.length)) continue
                val plain = crypto.open(b, p.length)?.plain ?: continue
                if (RdptWire.type(plain, plain.size) == RdptWire.PING) {
                    beforePong?.invoke()
                    plain[3] = RdptWire.PONG.toByte()
                    val echoed = RdptWire.get(plain, 12, 4) - pongAgeUs
                    for (i in 0 until 4) plain[12 + i] = (echoed ushr (8 * i)).toByte()
                    val pong = crypto.seal(RdptCrypto.TO_CLIENT, nextCounter(), plain)
                    socket.send(DatagramPacket(pong, pong.size, relay))
                }
            }
        }.apply { isDaemon = true; start() }
        override fun close() { running = false; thread.join(500); socket.close() }
    }

    private fun waitFor(ms: Long, cond: () -> Boolean): Boolean {
        val until = System.currentTimeMillis() + ms
        while (System.currentTimeMillis() < until) { if (cond()) return true; Thread.sleep(10) }
        return cond()
    }

    @Test fun waitsForNegotiationThenKeepsTheServerRelayPeer() {
        val key = ByteArray(32) { (it * 5).toByte() }
        val token = ByteArray(16) { (0x40 + it).toByte() }
        TestRelay("pw").use { relay ->
            val relayAddr = InetSocketAddress(InetAddress.getByName("127.0.0.1"), relay.port)
            val delivered = CountDownLatch(1)
            val lockedPaths = java.util.Collections.synchronizedList(mutableListOf<String>())
            val link = RdptLink(key, 7, object : RdptLink.Events {
                override fun locked(path: String) { lockedPaths.add(path) }
                override fun frame(frame: RdptReceiver.Frame) { delivered.countDown() }
                override fun silent() {}
            })
            link.setRelay(listOf(RdptControl.Candidate("127.0.0.1", relay.port)), token, "u:r:client", "pw")
            link.start()
            FakeHost(key, relayAddr, token).use { host ->
                // Authenticated relay traffic cannot select a path until the answer arrives.
                Thread.sleep(300)
                assertNull("unnegotiated relay traffic must not lock the path", link.peer)
                link.negotiated(RdptControl.Answer(rfi = false, idle = true, decack = true))
                assertTrue(waitFor(3000) { link.peer != null })
                assertEquals("relay4", link.pathKind())
                assertEquals(listOf("relay4"), lockedPaths.toList())
                assertTrue(link.relayed && link.relayBound)
                assertTrue(waitFor(1000) { relay.forwarded > 0 })
                host.sendMediaFrame(relayAddr, 7, 42)
                assertTrue(delivered.await(2, TimeUnit.SECONDS))
                link.presented(42)
                verifyIdleEpochAndSurface(link, host)
            }
            link.close()
        }
    }

    @Test fun encryptedTrafficFromAnotherEndpointCannotSelectOrReplaceTheRelay() {
        val key = ByteArray(32) { (it * 3).toByte() }
        val token = ByteArray(16) { (0x20 + it).toByte() }
        TestRelay("pw").use { relay ->
            val relayAddress = InetSocketAddress(InetAddress.getByName("127.0.0.1"), relay.port)
            val locks = java.util.concurrent.atomic.AtomicInteger()
            val link = RdptLink(key, 19, object : RdptLink.Events {
                override fun locked(path: String) { locks.incrementAndGet() }
                override fun frame(frame: RdptReceiver.Frame) {}
                override fun silent() {}
            })
            try {
                link.setRelay(listOf(RdptControl.Candidate("127.0.0.1", relay.port)), token, "u:r:client", "pw")
                link.start()
                link.negotiated()
                DatagramSocket(0, InetAddress.getByName("127.0.0.1")).use { other ->
                    val crypto = RdptCrypto(key)
                    var counter = 10_000L
                    fun injectDirect() {
                        val plain = RdptWire.encodePing(RdptWire.PING, 0, 1, System.nanoTime() / 1000)
                        val packet = crypto.seal(RdptCrypto.TO_CLIENT, counter++, plain)
                        other.send(DatagramPacket(packet, packet.size, InetSocketAddress(InetAddress.getByName("127.0.0.1"), link.port)))
                    }
                    repeat(10) { injectDirect(); Thread.sleep(10) }
                    assertNull(link.peer)
                    assertEquals(0, locks.get())
                    FakeHost(key, relayAddress, token).use {
                        assertTrue(waitFor(3000) { link.peer != null })
                        assertEquals(relayAddress, link.peer)
                    }
                    Thread.sleep(100)
                    val packetsBefore = link.packets
                    repeat(10) { injectDirect(); Thread.sleep(10) }
                    assertEquals(packetsBefore, link.packets)
                    assertEquals(relayAddress, link.peer)
                    assertEquals(1, locks.get())
                }
            } finally { link.close() }
        }
    }

    @Test fun bindingPingsAndStalePongsCannotLockBeforeAFreshPairedRoundTrip() {
        val key = ByteArray(32) { (it * 9).toByte() }
        val token = ByteArray(16) { (0x60 + it).toByte() }
        TestRelay("pw").use { relay ->
            relay.advertisePairing = false
            val address = InetSocketAddress(InetAddress.getByName("127.0.0.1"), relay.port)
            val locks = java.util.concurrent.atomic.AtomicInteger()
            val link = RdptLink(key, 31, object : RdptLink.Events {
                override fun locked(path: String) { locks.incrementAndGet() }
                override fun frame(frame: RdptReceiver.Frame) {}
                override fun silent() {}
            })
            try {
                link.setRelay(listOf(RdptControl.Candidate("127.0.0.1", relay.port)), token, "u:r:client", "pw")
                link.start()
                FakeHost(key, address, token).use { host ->
                    host.replyToProbes = false
                    link.negotiated()
                    assertTrue(waitFor(1000) { link.relayBound })
                    Thread.sleep(250)
                    assertFalse(link.relayPeerBound)
                    assertNull(link.peer)
                    assertEquals(0L, link.packets)
                    relay.advertisePairing = true
                    assertTrue(waitFor(1000) { link.relayPeerBound })
                    Thread.sleep(100)
                    assertNull("paired inbound pings do not prove a return path", link.peer)
                    host.pongAgeUs = 1_000_000
                    host.replyToProbes = true
                    Thread.sleep(200)
                    assertNull("a stale pong cannot select an endpoint", link.peer)
                    host.pongAgeUs = 0
                    assertTrue(waitFor(2000) { link.peer == address })
                    assertEquals(1, locks.get())
                }
            } finally { link.close() }
        }
    }

    private fun verifyIdleEpochAndSurface(link: RdptLink, host: FakeHost) {
        // Deliver IDLE between the client's probe and its authenticated echo.
        val requested = CountDownLatch(1)
        val resumed = java.util.concurrent.atomic.AtomicBoolean()
        host.beforePong = {
            host.beforePong = null
            host.replyToProbes = false
            resumed.set(link.idleControl("rdpt-idle 1 42"))
            requested.countDown()
        }
        assertTrue(requested.await(2, TimeUnit.SECONDS))
        assertTrue(resumed.get())
        assertFalse("a probe sent before IDLE cannot confirm the new epoch", waitFor(400) { link.idle })
        host.replyToProbes = true
        assertTrue(waitFor(2000) { link.idle })
        link.invalidatePresentation()
        assertFalse(link.idle)
        assertTrue(link.idleControl("rdpt-idle 1 42"))
        assertFalse("renewal cannot restore a destroyed surface", waitFor(1200) { link.idle })
        link.presented(42)
        assertTrue(waitFor(2000) { link.idle })
    }

    private fun firstShard(id: Long, size: Long, keyFrame: Boolean): ByteArray {
        val layout = checkNotNull(RdptWire.layout(size))
        val header = RdptWire.ShardHeader(7, id, id, size, 0, 0, layout.ks.size,
            layout.ks.first(), 0, if (keyFrame) RdptWire.SHARD_KEY else 0, layout.shardLen)
        return RdptWire.encodeShard(header, ByteArray(layout.shardLen))
    }

    @Test fun sparseFramesExhaustBothBudgetsAndForceAReplacementKey() {
        val maximum = 255L * RdptWire.MAX_SHARD_PAYLOAD * RdptWire.MAX_DATA_SHARDS_PER_BLOCK
        for (size in listOf(maximum, 2200L)) {
            val receiver = RdptReceiver(7).apply { rfiEnabled = true }
            assertEquals(0L, receiver.onPacket(0, firstShard(0, 1, true)).single().id)
            val limit = minOf(RdptReceiver.MAX_PENDING_FRAMES.toLong(), RdptReceiver.MAX_PENDING_BYTES / size)
            assertTrue(limit > 0)
            for (id in 1L..limit) assertTrue(receiver.onPacket(id, firstShard(id, size, false)).isEmpty())
            assertEquals(0L, receiver.droppedFrames)
            val nacks = receiver.feedback(50_000).nacks
            assertEquals(1, nacks.first().have)
            if (size == maximum) {
                assertEquals(RdptWire.MAX_NACKS, nacks.size)
                assertTrue(nacks.drop(1).all { it.have == 0 })
            }
            assertTrue(receiver.onPacket(51_000, firstShard(limit + 1, size, false)).isEmpty())
            val feedback = receiver.feedback(52_000)
            assertTrue(receiver.droppedFrames > 0)
            assertTrue(feedback.keyRequest)
            assertFalse(feedback.refInvalid)
            assertEquals(limit + 2, receiver.onPacket(53_000, firstShard(limit + 2, 1, true)).single().id)
            assertFalse(receiver.recoveryPending())
            assertFalse(receiver.feedback(54_000).keyRequest)
        }
    }

    @Test fun onlyFirstConfiguredRelayCanBindAndLock() {
        val key = ByteArray(32) { (it * 11).toByte() }
        val token = ByteArray(16) { (0x70 + it).toByte() }
        TestRelay("pw").use { first -> TestRelay("pw").use { second ->
            val firstAddress = InetSocketAddress(InetAddress.getByName("127.0.0.1"), first.port)
            val secondAddress = InetSocketAddress(InetAddress.getByName("127.0.0.1"), second.port)
            val locks = java.util.concurrent.atomic.AtomicInteger()
            val link = RdptLink(key, 32, object : RdptLink.Events {
                override fun locked(path: String) { locks.incrementAndGet() }
                override fun frame(frame: RdptReceiver.Frame) {}
                override fun silent() {}
            })
            try {
                link.setRelay(listOf(RdptControl.Candidate("127.0.0.1", first.port), RdptControl.Candidate("127.0.0.1", second.port)), token, "u:r:client", "pw")
                link.start()
                link.negotiated()
                assertTrue(waitFor(1000) { first.clientBinds > 0 && link.relayBound })
                assertEquals(0, second.clientBinds)
                assertNull(link.peer)
                FakeHost(key, secondAddress, token).use {
                    val firstBinds = first.clientBinds
                    assertTrue(waitFor(1500) { first.clientBinds >= firstBinds + 2 })
                    assertEquals(0, second.clientBinds)
                    assertNull(link.peer)
                    assertEquals(0, locks.get())
                    FakeHost(key, firstAddress, token).use {
                        assertTrue(waitFor(2000) { link.peer == firstAddress && locks.get() == 1 })
                        val bound = first.clientBinds
                        assertTrue("the selected relay must receive keepalive binds",
                            waitFor(6500) { first.clientBinds > bound })
                        assertEquals(firstAddress, link.peer)
                        assertEquals(1, locks.get())
                        assertEquals(0, second.clientBinds)
                    }
                }
            } finally { link.close() }
        } }
    }
}

/** Session boundaries exercised without a physical Android device. */
class RelaySessionLifecycleTest {
    @Test fun authorizationFailureStopsRetriesBeforeMessageFormatting() {
        val retry = AutoReconnect().apply { connected(0) }
        for (error in listOf(DeviceServiceException(403, ""), SignalHttpException(403))) {
            assertNull(retry.failed(1, "request failed", AutoReconnect.terminalFailure(error)))
        }
        assertEquals(0, retry.attempt)
        assertNotNull(retry.failed(2, "request failed", AutoReconnect.terminalFailure(SignalHttpException(503))))
    }

    @Test fun answerWaitFitsEvenTheLastShortRead() {
        for (timeout in 1..Pairing.REQUEST_TIMEOUT_MS) {
            val seconds = Pairing.answerWaitSeconds(timeout)
            assertTrue(seconds >= 0 && seconds * 1000 < timeout)
        }
        assertEquals(2, Pairing.answerWaitSeconds(3000))
        assertEquals(0, Pairing.answerWaitSeconds(1000))
    }

    @Test fun timedOutWaitDoesNotReleaseDependenciesOrCancelDisposal() {
        val worker = Executors.newSingleThreadExecutor()
        val allowDispose = CountDownLatch(1)
        val released = CountDownLatch(1)
        val order = java.util.Collections.synchronizedList(mutableListOf<String>())
        try {
            worker.execute { order.add("capture") }
            assertFalse(SessionTeardown.releasePeer(worker, { order.add("close") }, {
                allowDispose.await()
                order.add("dispose")
            }, timeoutMs = 50, afterDispose = {
                order.add("factory")
                released.countDown()
            }))
            assertEquals(1L, released.count)
            allowDispose.countDown()
            assertTrue(released.await(2, TimeUnit.SECONDS))
            assertEquals(listOf("capture", "close", "dispose", "factory"), order.toList())
        } finally {
            allowDispose.countDown()
            worker.shutdownNow()
        }
    }

    @get:org.junit.Rule val temporary = org.junit.rules.TemporaryFolder()

    @Test fun stalledManualUploadReservesOnlyItsOwnDestinationAndDoesNotBlockNewSessions() {
        val root = temporary.newFolder()
        val server = "https://one.example.test:8443"
        val pin = "a".repeat(64)
        val destination = DiagnosticDestination(server, pin)
        assertTrue(destination.matches("$server/", pin.uppercase()))
        val otherServer = "https://two.example.test:8443"
        assertFalse(destination.matches(otherServer, pin))
        assertFalse(destination.matches(server, "b".repeat(64)))
        val directory = destination.directory(root)
        val foreign = DiagnosticDestination(otherServer, pin).directory(root)
        val device = UUID.randomUUID().toString()
        fun queue(folder: java.io.File, line: String): java.io.File {
            val id = UUID.randomUUID().toString()
            val file = folder.resolve("$id.queue")
            DiagnosticUploadQueue(device, "Android", id, storage = file).offer(line, 0)
            return file
        }
        val local = queue(directory, "NET local=1")
        val other = queue(foreign, "NET foreign=1")
        val unscoped = queue(root.resolve("diagnostic-outbox"), "NET unscoped=1")
        DiagnosticUploadQueue.awaitPersistence()
        val entered = CountDownLatch(1)
        val resume = CountDownLatch(1)
        val worker = Executors.newFixedThreadPool(2)
        try {
            val upload = worker.submit<Boolean> {
                ManualDiagnosticUpload.uploadDirectory(directory, server, pin, null, null,
                    UUID.randomUUID().toString(), device, "Android", null) { json, _, _, _ ->
                    assertTrue(json.contains("local=1"))
                    assertFalse(json.contains("foreign=1") || json.contains("unscoped=1"))
                    entered.countDown()
                    assertTrue(resume.await(4, TimeUnit.SECONDS))
                    200 to """{"acceptedThrough":1}"""
                }.ok
            }
            assertTrue(entered.await(2, TimeUnit.SECONDS))
            val fresh = worker.submit<Boolean> {
                val current = DiagnosticSpool.current(directory, device, "Android") { fail(it) }
                try { DiagnosticSpool.restore(directory, current) { fail(it) } == listOf(current) }
                finally { DiagnosticSpool.release(current) }
            }
            assertTrue(fresh.get(1, TimeUnit.SECONDS))
            resume.countDown()
            assertTrue(upload.get(2, TimeUnit.SECONDS))
            assertFalse(local.exists())
            assertTrue(other.exists() && unscoped.exists())
        } finally {
            resume.countDown()
            worker.shutdownNow()
        }
    }
}
