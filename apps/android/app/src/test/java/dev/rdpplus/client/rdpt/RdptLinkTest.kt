package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/** RdptLink over real loopback UDP against a minimal host written with the same wire code. */
class RdptLinkTest {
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
