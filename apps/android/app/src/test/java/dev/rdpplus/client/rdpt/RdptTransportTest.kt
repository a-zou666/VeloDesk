package dev.rdpplus.client.rdpt

import org.junit.Assert.*
import org.junit.Test

/** The same vectors as tests/rdpt_tests.cpp, so the Android client and the Windows host interoperate. */
class RdptTransportTest {
    private fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it.toInt() and 0xFF) }
    private fun unhex(s: String) = ByteArray(s.length / 2) { s.substring(it * 2, it * 2 + 2).toInt(16).toByte() }
    private val key = ByteArray(32) { it.toByte() }

    @Test fun envelopeMatchesTheHost() {
        val ping = RdptWire.encodePing(RdptWire.PING, 0x01020304, 7, 0x0A0B0C0D)
        assertEquals("5254010304030201070000000d0c0b0a", hex(ping))
        val crypto = RdptCrypto(key)
        assertEquals("d7010500000000000000d85a280cbfcb6dc9abdc45ae894be0a83f23faded715ff4fc9d5b2ae54ef5024", hex(crypto.seal(RdptCrypto.TO_CLIENT, 5, ping)))
        val sealed = crypto.seal(RdptCrypto.TO_HOST, 0x1122334455L, ping)
        assertEquals("d70255443322110000000f0693fa3c808f347bc9e7b0349079d6fde348db94bde55e4e9f76afc4728cd8", hex(sealed))
        val opened = crypto.open(sealed, sealed.size)!!
        assertEquals(RdptCrypto.TO_HOST, opened.direction); assertEquals(0x1122334455L, opened.counter)
        assertArrayEquals(ping, opened.plain)
        sealed[12] = (sealed[12].toInt() xor 1).toByte(); assertNull(crypto.open(sealed, sealed.size))
        sealed[12] = (sealed[12].toInt() xor 1).toByte(); sealed[1] = RdptCrypto.TO_CLIENT.toByte(); assertNull(crypto.open(sealed, sealed.size))
    }

    @Test fun replayWindowAcceptsOnce() {
        val w = ReplayWindow()
        assertTrue(w.check(5)); w.accept(5)
        assertFalse(w.check(5)); assertTrue(w.check(4)); assertTrue(w.check(6))
        w.accept(4); assertFalse(w.check(4))
        w.accept(2000); assertFalse(w.check(900)); assertTrue(w.check(1999)); assertFalse(w.check(2000))
        w.accept(1999); assertFalse(w.check(1999)); assertTrue(w.check(1500))
    }

    @Test fun controlTextRoundTrips() {
        val token = ByteArray(16) { it.toByte() }
        val relays = listOf(RdptControl.Candidate("203.0.113.10", 3478), RdptControl.Candidate("2001:db8::5", 50001))
        val offer = RdptControl.encodeOffer(key, 77, token, relays)
        assertEquals("rdpt-offer 1\nkey " + hex(key) + "\nsession 77\nrelay " + hex(token) +
            "\nrcand 203.0.113.10 3478\nrcand 2001:db8::5 50001\nrfi 1\nprio 1\nt1 1\ndeliv 1\nswfec 1\n", offer)
        assertEquals("rdpt-offer", RdptControl.kind(offer))
        assertTrue(RdptControl.decodeAnswer("rdpt-answer 1\nrelay 1\nrfi 1\n")!!.rfi)
        assertFalse(RdptControl.decodeAnswer("rdpt-answer 1\nrelay 1\n")!!.rfi)
        assertNull(RdptControl.decodeAnswer("rdpt-answer 1\n"))
        assertNull(RdptControl.decodeAnswer("rdpt-answer 1\nrelay 1\ncand 10.0.0.2 4000\n"))
        assertEquals(RdptControl.Candidate("10.0.0.2", 4000), RdptControl.parseCandidate("10.0.0.2 4000"))
        assertNull(RdptControl.parseCandidate("1.2.3.4 70000"))
    }

    @Test fun feedbackCarriesQueueDelayAndVideoHeaderParses() {
        val fb = RdptWire.Feedback(1, 0, 0, 0, 0, false, emptyList(), 0x1234)
        val bytes = RdptWire.encodeFeedback(fb)
        assertEquals(0x34, bytes[26].toInt() and 0xFF); assertEquals(0x12, bytes[27].toInt() and 0xFF)
        assertEquals(0x1234, RdptWire.decodeFeedback(bytes, bytes.size)!!.delayMs)
        val h = RdptWire.decodeVideoHeader(unhex("80073804010000000000000167"))!!
        assertEquals(1920, h.width); assertEquals(1080, h.height); assertTrue(h.key)
        assertNull(RdptWire.decodeVideoHeader(unhex("0000000001000000")))
    }

    @Test fun queueDelayFollowsTheHostDefinition() {
        val q = QueueDelay()
        var t = 0L
        while (t < 3000) { q.arrival(1_000_000 + t + t % 17, t); t += 5 }
        assertTrue(q.value() <= 2)
        while (t < 3600) { q.arrival(1_000_000 + t + 60, t); t += 5 }
        assertTrue(q.value() in 55..65)
    }
}
