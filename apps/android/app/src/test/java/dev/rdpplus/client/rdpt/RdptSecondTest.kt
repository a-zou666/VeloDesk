package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import java.util.concurrent.atomic.AtomicInteger

/** Second network (Wi-Fi + cellular): direction-3 envelopes, frames over either path, feedback failover. */
class RdptSecondTest {
    @Test fun secondLineMatchesCpp() {
        // Same text as tests/rdpt_tests.cpp control_messages().
        assertEquals("rdpt-second 1\ncand 2408:8000::9 40000\ncand 111.1.2.3 40001\n",
            RdptControl.encodeSecond(listOf(RdptControl.Candidate("2408:8000::9", 40000), RdptControl.Candidate("111.1.2.3", 40001))))
    }

    @Test fun pathLabelsAreChineseAndNeverAddresses() {
        assertEquals("抗丢包线路 · 经服务器中转", RdptControl.pathLabel("relay4"))
        assertEquals("抗丢包线路 · 经服务器中转", RdptControl.pathLabel("relay6"))
        assertEquals("抗丢包线路 · 直连 IPv6", RdptControl.pathLabel("ipv6"))
        assertEquals("抗丢包线路 · 直连 公网", RdptControl.pathLabel("cgnat4"))
        assertEquals("抗丢包线路 · 移动数据", RdptControl.pathLabel("cell_ipv6"))
        assertEquals("抗丢包线路 · 连接中", RdptControl.pathLabel("-"))
    }

    private fun waitFor(ms: Long, cond: () -> Boolean): Boolean {
        val until = System.currentTimeMillis() + ms
        while (System.currentTimeMillis() < until) { if (cond()) return true; Thread.sleep(5) }
        return cond()
    }

    @Test fun framesOverEitherPathAndFeedbackFailsOver() {
        val key = ByteArray(32) { (it * 9 + 2).toByte() }
        val session = 99L
        val frames = AtomicInteger()
        val link = RdptLink(key, session, object : RdptLink.Events {
            override fun locked(path: String) {}
            override fun frame(frame: RdptReceiver.Frame) { frames.incrementAndGet() }
            override fun silent() {}
        })
        val host = DatagramSocket(0, InetAddress.getByName("127.0.0.1")).apply { soTimeout = 5 }
        val crypto = RdptCrypto(key)
        var counter = 0L
        fun send(plain: ByteArray, to: InetSocketAddress) { val s = crypto.seal(RdptCrypto.TO_CLIENT, ++counter, plain); host.send(DatagramPacket(s, s.size, to)) }
        val mainOn = java.util.concurrent.atomic.AtomicBoolean(true)
        val mainRef = java.util.concurrent.atomic.AtomicReference<InetSocketAddress?>(null)
        val secondRef = java.util.concurrent.atomic.AtomicReference<InetSocketAddress?>(null)
        val feedbackMain = AtomicInteger(); val feedbackSecond = AtomicInteger()
        val running = java.util.concurrent.atomic.AtomicBoolean(true)
        val hostThread = Thread {
            val b = ByteArray(2048); var next = 0L
            while (running.get()) {
                val p = DatagramPacket(b, b.size)
                try {
                    host.receive(p)
                    val o = crypto.open(b, p.length)
                    if (o != null) {
                        val from = p.socketAddress as InetSocketAddress
                        val second = o.direction == RdptCrypto.TO_HOST_ALT
                        if (second) secondRef.set(from) else if (mainOn.get()) mainRef.set(from)
                        if (RdptWire.type(o.plain, o.plain.size) == RdptWire.FEEDBACK) (if (second) feedbackSecond else feedbackMain).incrementAndGet()
                    }
                } catch (_: java.net.SocketTimeoutException) {}
                val now = System.currentTimeMillis()
                if (now >= next) {
                    next = now + 20
                    val ping = RdptWire.encodePing(RdptWire.PING, 0, now, System.nanoTime() / 1000)
                    if (mainOn.get()) mainRef.get()?.let { send(ping, it) }
                    secondRef.get()?.let { send(ping, it) }
                }
            }
        }.apply { isDaemon = true; start() }
        link.start()
        link.setRemote(listOf(RdptControl.Candidate("127.0.0.1", host.localPort)))
        assertTrue(waitFor(3000) { link.peer != null })
        // The second network comes up.
        val cell = DatagramSocket(0, InetAddress.getByName("127.0.0.1"))
        link.attachSecond(cell)
        assertTrue(waitFor(3000) { secondRef.get() != null && link.secondAlive })
        assertEquals(cell.localPort, secondRef.get()!!.port)
        // A key frame sent over the second network only is delivered.
        val data = ByteArray(3000) { (it * 5).toByte() }.also { d -> d[0] = 0x00; d[1] = 0x05; d[2] = 0xD0.toByte(); d[3] = 0x02; d[4] = 1 }
        val lay = RdptWire.layout(data.size.toLong())!!
        val padded = data.copyOf(lay.shards * lay.shardLen)
        for (i in 0 until lay.ks[0]) {
            val h = RdptWire.ShardHeader(session, i.toLong(), 0, data.size.toLong(), 10, 0, 1, lay.ks[0], i, 1, lay.shardLen)
            val shard = RdptWire.encodeShard(h, padded.copyOfRange(i * lay.shardLen, (i + 1) * lay.shardLen))
            send(shard, secondRef.get()!!)
            send(shard, mainRef.get()!!)  // the same shard over both: still one frame
        }
        assertTrue(waitFor(2000) { frames.get() == 1 })
        Thread.sleep(200)
        assertEquals(1, frames.get())
        assertTrue(feedbackMain.get() > 0)
        // Main network dies: feedback moves to the second network within ~1 s.
        mainOn.set(false)
        val before = feedbackSecond.get()
        val cut = System.currentTimeMillis()
        assertTrue(waitFor(3000) { feedbackSecond.get() > before + 3 })
        val ms = System.currentTimeMillis() - cut
        assertTrue("feedback failover took $ms ms", ms < 2400)
        link.close(); running.set(false); hostThread.join(500); host.close()
    }

    @Test fun directJitterStaysLockedThenRelayTakesOverOnceAndStaysSticky() {
        val key = ByteArray(32) { (it * 11 + 1).toByte() }
        val token = ByteArray(16) { (it + 31).toByte() }
        val paths = java.util.concurrent.CopyOnWriteArrayList<String>()
        RdptRelayTest.TestRelay("pw").use { relay ->
            val relayAddress = InetSocketAddress(InetAddress.getByName("127.0.0.1"), relay.port)
            val link = RdptLink(key, 502, object : RdptLink.Events {
                override fun locked(path: String) {}
                override fun frame(frame: RdptReceiver.Frame) {}
                override fun silent() {}
                override fun pathChanged(path: String) { paths.add(path) }
            })
            link.setRelay(listOf(RdptControl.Candidate("127.0.0.1", relay.port)), token, "u:r:client", "pw")
            link.start()
            RdptRelayTest.FakeHost(key, relayAddress, token).use { host ->
                host.direct = InetSocketAddress(InetAddress.getByName("127.0.0.1"), link.port)
                link.setRemote(listOf(RdptControl.Candidate("127.0.0.1", host.socket.localPort)))
                assertTrue(waitFor(3000) { link.peer != null && !link.relayed && link.relayBound && link.relayPeerBound })

                // A 600 ms one-way gap is shorter than the takeover window and must not change paths.
                host.directOff = true
                Thread.sleep(600)
                assertFalse(link.relayed)
                assertEquals(0, link.pathChanges)
                host.directOff = false
                assertTrue(waitFor(1000) { link.heardAgoMs() < 100 })
                Thread.sleep(200)

                // Sustained one-way loss switches after the 1.5 s direct-path silence threshold.
                host.directOff = true
                val cutAt = System.currentTimeMillis()
                assertTrue(waitFor(2200) { link.relayed })
                val elapsed = System.currentTimeMillis() - cutAt
                assertTrue("relay takeover took $elapsed ms", elapsed in 1100..2000)
                assertEquals(1, link.pathChanges)
                assertEquals(listOf("relay4"), paths)

                // Direct traffic returning after takeover cannot reclaim the path.
                host.directOff = false
                Thread.sleep(500)
                assertTrue(link.relayed)
                assertEquals(1, link.pathChanges)
                assertEquals(listOf("relay4"), paths)
            }
            link.close()
        }
    }
}
