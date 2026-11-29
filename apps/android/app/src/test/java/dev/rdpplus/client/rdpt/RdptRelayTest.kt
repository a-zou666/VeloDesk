package dev.rdpplus.client.rdpt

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
        val text = RdptControl.encodeOffer(ByteArray(32), 5, listOf(RdptControl.Candidate("10.0.0.2", 4000)), token, relays)
        assertTrue(text.contains("relay a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\nrcand 203.0.113.10 3478\nrcand 2001:db8::7 3478\n"))
        assertFalse(text.contains("9.9.9.9"))
        assertFalse(RdptControl.encodeOffer(ByteArray(32), 5, emptyList()).contains("relay"))
        assertEquals(emptyList<RdptControl.Candidate>(), RdptControl.decodeAnswer("rdpt-answer 1\nrelay 1\n"))
        assertNull(RdptControl.decodeAnswer("rdpt-answer 1\n"))
        assertTrue(RdptControl.answerRelay("rdpt-answer 1\ncand 1.2.3.4 5\nrelay 1\n"))
        assertEquals(RdptControl.Candidate("203.0.113.10", 3478), RdptRelay.parseEntry("203.0.113.10:3478"))
        assertEquals(RdptControl.Candidate("2001:db8::7", 3478), RdptRelay.parseEntry("[2001:db8::7]:3478"))
        assertNull(RdptRelay.parseEntry("2001:db8::7:3478"))
        assertNull(RdptRelay.parseEntry("evil host:1"))
        assertNull(RdptRelay.parseEntry("1.2.3.4:99999"))
    }

    /** Minimal relay with the rules of services/signal/rdpt_relay.go. */
    private class TestRelay(val password: String) : AutoCloseable {
        val socket = DatagramSocket(0, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 20 }
        val ends = arrayOfNulls<InetSocketAddress>(2)
        @Volatile var running = true
        @Volatile var forwarded = 0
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
                    val reply = b.copyOf(21); reply[2] = 2; reply[20] = if (ends[1 - role] != null) 1 else 0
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
    private class FakeHost(val key: ByteArray, val relay: InetSocketAddress, val token: ByteArray) : AutoCloseable {
        val socket = DatagramSocket(0, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 5 }
        val crypto = RdptCrypto(key)
        var counter = 0L
        @Volatile var direct: InetSocketAddress? = null
        @Volatile var running = true
        @Volatile var directOff = false
        @Volatile var sendShardOnce = false
        val thread = Thread {
            var nonce = 0L; var next = 0L
            val b = ByteArray(2048)
            while (running) {
                val now = System.currentTimeMillis()
                if (now >= next) {
                    val bind = RdptRelay.bind(RdptRelay.HOST, token, ++nonce, "u:r:host", "pw")
                    socket.send(DatagramPacket(bind, bind.size, relay))
                    val ping = RdptWire.encodePing(RdptWire.PING, 0, nonce, System.nanoTime() / 1000)
                    val s1 = crypto.seal(RdptCrypto.TO_CLIENT, ++counter, ping)
                    socket.send(DatagramPacket(s1, s1.size, relay))
                    val d = direct
                    if (d != null && !directOff) {
                        val s2 = crypto.seal(RdptCrypto.TO_CLIENT, ++counter, ping)
                        socket.send(DatagramPacket(s2, s2.size, d))
                        if (sendShardOnce) {
                            sendShardOnce = false
                            val sh = RdptWire.ShardHeader(9, 1, 0, 10, 100, 0, 1, 1, 0, 1, 10)
                            val pkt = RdptWire.encodeShard(sh, ByteArray(10))
                            val s3 = crypto.seal(RdptCrypto.TO_CLIENT, ++counter, pkt)
                            socket.send(DatagramPacket(s3, s3.size, d))
                        }
                    }
                    next = now + 20
                }
                try { socket.receive(DatagramPacket(b, b.size)) } catch (_: Exception) {}
            }
        }.apply { isDaemon = true; start() }
        override fun close() { running = false; thread.join(500); socket.close() }
    }

    private fun waitFor(ms: Long, cond: () -> Boolean): Boolean {
        val until = System.currentTimeMillis() + ms
        while (System.currentTimeMillis() < until) { if (cond()) return true; Thread.sleep(10) }
        return cond()
    }

    @Test fun locksThroughRelayAndFailsOver() {
        val key = ByteArray(32) { (it * 5).toByte() }
        val token = ByteArray(16) { (0x40 + it).toByte() }
        TestRelay("pw").use { relay ->
            val relayAddr = InetSocketAddress(InetAddress.getByName("127.0.0.1"), relay.port)
            // 1) Relay only.
            var lockedPath = ""
            val link = RdptLink(key, 7, object : RdptLink.Events {
                override fun locked(path: String) { lockedPath = path }
                override fun frame(frame: RdptReceiver.Frame) {}
                override fun silent() {}
            })
            link.setRelay(listOf(RdptControl.Candidate("127.0.0.1", relay.port)), token, "u:r:client", "pw")
            link.start()
            link.setRemote(emptyList())
            FakeHost(key, relayAddr, token).use { _ ->
                assertTrue(waitFor(3000) { link.peer != null })
                assertEquals("relay4", lockedPath)
                assertTrue(link.relayed && link.relayBound)
            }
            link.close()

            // 2) Direct first, then the direct path dies: the link fails over to the relay.
            val token2 = token.copyOf().also { it[0] = 0 }
            val changes = ArrayList<String>()
            val link2 = RdptLink(key, 8, object : RdptLink.Events {
                override fun locked(path: String) {}
                override fun frame(frame: RdptReceiver.Frame) {}
                override fun silent() {}
                override fun pathChanged(path: String) { synchronized(changes) { changes.add(path) } }
            })
            link2.setFailbackTimingMs(800, 800)
            link2.setRelay(listOf(RdptControl.Candidate("127.0.0.1", relay.port)), token2, "u:r:client", "pw")
            link2.start()
            FakeHost(key, relayAddr, token2).use { host ->
                link2.setRemote(listOf(RdptControl.Candidate("127.0.0.1", host.socket.localPort)), 300)
                host.direct = InetSocketAddress(InetAddress.getByName("127.0.0.1"), link2.port)
                assertTrue(waitFor(3000) { link2.peer != null && !link2.relayed && link2.relayPeerBound })
                Thread.sleep(400)
                assertEquals("loopback", link2.pathKind())
                host.directOff = true
                val cut = System.currentTimeMillis()
                assertTrue(waitFor(3500) { link2.relayed })
                val ms = System.currentTimeMillis() - cut
                assertTrue("failover took $ms ms", ms in 1400..2400)
                assertEquals("relay4", link2.pathKind())
                // Direct back: stays on relay during cooldown, then returns after steady answers.
                host.directOff = false
                Thread.sleep(500)
                assertTrue(link2.relayed)
                assertTrue(waitFor(3000) { !link2.relayed })
                synchronized(changes) { assertEquals(listOf("relay4", "loopback"), changes) }
                // Relay dies under a long failback cooldown: link escapes back to direct promptly.
                link2.setFailbackTimingMs(600_000, 600_000)
                host.directOff = true
                assertTrue(waitFor(3500) { link2.relayed })
                link2.blockRelay = true
                host.directOff = false
                assertTrue(waitFor(3500) { !link2.relayed })
                // Degraded relay under a long failback cooldown: escapes back to direct even while relay packets flow.
                link2.blockRelay = false
                host.directOff = true
                assertTrue(waitFor(3500) { link2.relayed })
                link2.setRelayDegraded(true)
                host.directOff = false
                assertTrue(waitFor(3500) { !link2.relayed })
            }
            link2.close()
            assertTrue(relay.forwarded > 0)

            // 3) Guard probeUntil after failover + shard blackhole failover while active.
            val token3 = token.copyOf().also { it[0] = 0x7F }
            val link3 = RdptLink(key, 9, object : RdptLink.Events {
                override fun locked(path: String) {}
                override fun frame(frame: RdptReceiver.Frame) {}
                override fun silent() {}
            })
            link3.setFailbackTimingMs(10_000, 10_000)
            link3.setRelay(listOf(RdptControl.Candidate("127.0.0.1", relay.port)), token3, "u:r:client", "pw")
            link3.start()
            FakeHost(key, relayAddr, token3).use { host ->
                link3.setRemote(listOf(RdptControl.Candidate("127.0.0.1", host.socket.localPort)), 5000)
                host.direct = InetSocketAddress(InetAddress.getByName("127.0.0.1"), link3.port)
                assertTrue(waitFor(3000) { link3.peer != null && !link3.relayed && link3.relayPeerBound })
                link3.active = true
                // Shard blackhole: direct receives one shard, then only PINGs arrive -> fails over to relay4.
                host.sendShardOnce = true
                assertTrue(waitFor(1000) { !host.sendShardOnce })
                assertTrue(waitFor(3500) { link3.relayed })
                // Even while probeUntil (5s) is still active, failoverCount > 0 prevents immediate bounce-back.
                Thread.sleep(500)
                assertTrue(link3.relayed)
            }
            link3.close()
        }
    }
}
