package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test

class MediaRequestsTest {
    private val sdp = "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
    @Test fun staleAndDuplicateAnswersCannotChangeTheNextPeer() {
        val requests = MediaRequests()
        val old = requests.begin(); val oldAnswer = requests.offer(sdp)
        requests.clear(); val next = requests.begin(); val answer = requests.offer(sdp)
        assertFalse(requests.isCurrent(old)); assertTrue(requests.isCurrent(next))
        assertFalse(requests.accept(oldAnswer)); assertTrue(requests.accept(answer)); assertFalse(requests.accept(answer))
        requests.clear(); assertFalse(requests.accept(answer))
    }
    @Test fun legacyHostsRemainUsableButOnlyOneAnswerIsAccepted() {
        val requests = MediaRequests(); requests.begin()
        assertTrue(requests.accept(sdp)); assertFalse(requests.accept(sdp))
    }
    @Test fun invalidTagsDoNotBecomeLegacyAnswers() {
        val requests = MediaRequests(); requests.begin()
        for (tag in listOf("0", "+1", "x", "999999999999999999999999")) {
            assertFalse(requests.accept("a=x-rdpplus-media-request:$tag\r\n$sdp"))
        }
        assertFalse(requests.accept("a=x-rdpplus-media-request:1\r\na=x-rdpplus-media-request:1\r\n$sdp"))
        assertTrue(requests.accept(requests.offer(sdp)))
    }
}
