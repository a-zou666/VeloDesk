package dev.rdpplus.client
import org.junit.Assert.*
import org.junit.Test
class DashboardLinksTest {
    private val endpoint="host=example.test&port=443&pin=${"b".repeat(64)}"
    @Test fun deviceQrKeepsDeviceAndVerificationCode() {
        val target=DashboardLinks.parse("rdpplus://device?$endpoint&device=123456789&code=123456")
        assertEquals("https://example.test:443",target.server);assertEquals("123456789",target.device);assertEquals("123456",target.code)
    }
    @Test fun pairingQrKeepsPinnedServerAndHasNoDeviceForm() {
        val target=DashboardLinks.parse("rdpplus://pair?$endpoint&key=${"a".repeat(43)}")
        assertNull(target.device);assertEquals("b".repeat(64),target.pin)
    }
    @Test(expected=IllegalArgumentException::class) fun removedExperimentLinksAreRejected() { DashboardLinks.parse("rdpplus://pair?$endpoint&view=1") }
}
