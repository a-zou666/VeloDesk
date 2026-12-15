package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/** RdptLink over real loopback UDP against a minimal host written with the same wire code. */
class RdptLinkTest {
    @Test fun relayDoesNotDiscardPublicIpv4Candidates() {
        val lan = InetSocketAddress(InetAddress.getByName("192.168.1.25"), 4000)
        val wan = InetSocketAddress(InetAddress.getByName("203.0.113.25"), 4001)
        val v6 = InetSocketAddress(InetAddress.getByName("2001:db8::25"), 4002)
        val candidates = listOf(lan, wan, v6)

        assertEquals(listOf(lan, wan), rdptPreferIpv4Candidates(candidates, false, hasRelay = true))
        assertEquals(candidates, rdptPreferIpv4Candidates(candidates, true, hasRelay = true))
        assertEquals(listOf(v6), rdptPreferIpv4Candidates(listOf(v6), false, hasRelay = false))
    }

    @Test fun pathChangesUseShortNatRebindAndLongRelayFailoverWindows() {
        assertEquals(300L, RdptLink.PATH_SWITCH_MS)
        assertEquals(1500L, RdptLink.FAILOVER_MS)
    }

    @Test fun holdsHealthyPathAndRejectsIpv6WhenDirectIpv6IsDisabled() {
        val key = ByteArray(32) { (it * 7 + 3).toByte() }
        val changes = java.util.concurrent.CopyOnWriteArrayList<String>()
        val link = RdptLink(key, 41, object : RdptLink.Events {
            override fun locked(path: String) {}
            override fun frame(frame: RdptReceiver.Frame) {}
            override fun silent() {}
            override fun pathChanged(path: String) { changes.add(path) }
        })
        val ipv6Host = try {
            DatagramSocket(0, InetAddress.getByName("::1")).apply { soTimeout = 150 }
        } catch (e: Exception) {
            org.junit.Assume.assumeNoException("IPv6 loopback is unavailable", e)
            error("assumption should abort the test")
        }
        val host1 = DatagramSocket(0, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 1000 }
        val host2 = DatagramSocket(0, InetAddress.getByName("127.0.0.1"))
        val crypto = RdptCrypto(key)
        var counter = 0L
        fun send(host: DatagramSocket, plain: ByteArray, to: InetSocketAddress) {
            val sealed = crypto.seal(RdptCrypto.TO_CLIENT, ++counter, plain)
            host.send(DatagramPacket(sealed, sealed.size, to))
        }
        link.start()
        link.setRemote(listOf(RdptControl.Candidate("::1", ipv6Host.localPort),
            RdptControl.Candidate("127.0.0.1", host1.localPort)))
        try {
            ipv6Host.receive(DatagramPacket(ByteArray(2048), 2048))
            fail("IPv6 was probed despite a usable IPv4 candidate")
        } catch (_: SocketTimeoutException) {}
        assertNull("must wait for authenticated traffic", link.peer)

        link.setRemote(listOf(RdptControl.Candidate("127.0.0.1", host1.localPort)))
        val probe = DatagramPacket(ByteArray(2048), 2048).also { host1.receive(it) }
        val client = probe.socketAddress as InetSocketAddress
        val opened = crypto.open(probe.data, probe.length)!!
        send(host1, opened.plain.copyOf().also { it[3] = RdptWire.PONG.toByte() }, client)
        send(host1, RdptWire.encodePing(RdptWire.PING, 0, 1, System.nanoTime() / 1000), client)
        assertTrue(waitFor(1000) { link.peer?.port == host1.localPort })

        // Newer authenticated packets from another candidate do not displace a live path.
        send(host1, RdptWire.encodePing(RdptWire.PING, 0, 2, System.nanoTime() / 1000), client)
        send(host2, RdptWire.encodePing(RdptWire.PING, 0, 3, System.nanoTime() / 1000), client)
        assertTrue(waitFor(1000) { link.packets >= 4L })
        assertEquals(host1.localPort, link.peer?.port)
        assertEquals(0, link.pathChanges)

        // Once the active route has gone quiet, a newer packet confirms the NAT rebind.
        Thread.sleep(RdptLink.FAILOVER_MS + 100)
        send(host2, RdptWire.encodePing(RdptWire.PING, 0, 4, System.nanoTime() / 1000), client)
        assertTrue(waitFor(1000) { link.peer?.port == host2.localPort })
        assertEquals(1, link.pathChanges)
        assertEquals(listOf("loopback"), changes)
        link.close(); ipv6Host.close(); host1.close(); host2.close()
    }

    private fun waitFor(ms: Long, cond: () -> Boolean): Boolean {
        val until = System.currentTimeMillis() + ms
        while (System.currentTimeMillis() < until) { if (cond()) return true; Thread.sleep(5) }
        return cond()
    }

    @Test fun locksReceivesFramesAndReportsBack() {
        val key = ByteArray(32) { (it * 3 + 1).toByte() }
        val session = 31337L
        val locked = CountDownLatch(1)
        val got = CountDownLatch(1)
        var received: RdptReceiver.Frame? = null
        var path = ""
        val link = RdptLink(key, session, object : RdptLink.Events {
            override fun locked(path: String) { setPath(path); locked.countDown() }
            override fun frame(frame: RdptReceiver.Frame) { if (frame.id == 0L) { received = frame; got.countDown() } }
            override fun silent() {}
            fun setPath(p: String) { path = p }
        })
        val host = DatagramSocket(0, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 2000 }
        val crypto = RdptCrypto(key)
        var counter = 0L
        fun send(plain: ByteArray, to: InetSocketAddress) { val s = crypto.seal(RdptCrypto.TO_CLIENT, ++counter, plain); host.send(DatagramPacket(s, s.size, to)) }
        link.start()
        link.setRemote(listOf(RdptControl.Candidate("127.0.0.1", host.localPort)))
        val buffer = ByteArray(2048)
        // The link probes the candidate; answer its ping and send one of our own.
        val first = DatagramPacket(buffer, buffer.size).also { host.receive(it) }
        val client = first.socketAddress as InetSocketAddress
        val opened = crypto.open(buffer, first.length)!!
        assertEquals(RdptCrypto.TO_HOST, opened.direction)
        assertEquals(RdptWire.PING, RdptWire.type(opened.plain, opened.plain.size))
        send(opened.plain.copyOf().also { it[3] = RdptWire.PONG.toByte() }, client)
        send(RdptWire.encodePing(RdptWire.PING, 0, 0, System.nanoTime() / 1000), client)
        assertTrue(locked.await(2, TimeUnit.SECONDS))
        assertEquals("loopback", path)
        // A 5000-byte key frame: header + start code + payload, cut exactly as the host does.
        val data = ByteArray(5000) { (it * 7).toByte() }.also { d ->
            d[0] = 0x00; d[1] = 0x05; d[2] = 0xD0.toByte(); d[3] = 0x02; d[4] = 1
            d[8] = 0; d[9] = 0; d[10] = 0; d[11] = 1; d[12] = 0x67
        }
        val lay = RdptWire.layout(data.size.toLong())!!
        val padded = data.copyOf(lay.shards * lay.shardLen)
        var seq = 0L
        for (i in 0 until lay.ks[0]) {
            val h = RdptWire.ShardHeader(session, seq++, 0, data.size.toLong(), 1234, 0, 1, lay.ks[0], i, 1, lay.shardLen)
            send(RdptWire.encodeShard(h, padded.copyOfRange(i * lay.shardLen, (i + 1) * lay.shardLen)), client)
        }
        assertTrue(got.await(2, TimeUnit.SECONDS))
        assertArrayEquals(data, received!!.data)
        assertTrue(received!!.key)
        assertEquals(1280, RdptWire.decodeVideoHeader(received!!.data)!!.width)
        // Feedback and pongs come back sealed for the host.
        var feedback: RdptWire.Feedback? = null
        var pong = false
        val until = System.currentTimeMillis() + 2000
        while ((feedback == null || !pong) && System.currentTimeMillis() < until) {
            val p = DatagramPacket(buffer, buffer.size)
            try { host.receive(p) } catch (_: java.net.SocketTimeoutException) { break }
            val o = crypto.open(buffer, p.length) ?: continue
            when (RdptWire.type(o.plain, o.plain.size)) {
                RdptWire.FEEDBACK -> feedback = RdptWire.decodeFeedback(o.plain, o.plain.size)
                RdptWire.PONG -> pong = true
            }
        }
        assertNotNull(feedback); assertEquals(session, feedback!!.session); assertTrue(pong)
        // A replayed datagram is ignored.
        val before = link.packets
        val replay = crypto.seal(RdptCrypto.TO_CLIENT, 1, RdptWire.encodePing(RdptWire.PING, 0, 9, 0))
        host.send(DatagramPacket(replay, replay.size, client))
        Thread.sleep(100)
        assertEquals(before, link.packets)
        link.close(); host.close()
    }
}
