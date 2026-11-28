package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test
import java.net.SocketTimeoutException
import java.io.IOException
import javax.net.ssl.SSLHandshakeException

class ConnectionErrorsTest {
    @Test fun busyMessageExplainsHowToDisconnect() {
        assertEquals("电脑正被另一台设备使用（如平板），请先在那台设备上断开", ConnectionErrors.http(409))
        assertEquals(ConnectionErrors.http(409), ConnectionErrors.exception(SignalHttpException(409), ConnectionWatchdog.Stage.OFFER))
    }
    @Test fun allStagesHaveSpecificTimeoutMessages() {
        ConnectionWatchdog.Stage.values().forEach { stage ->
            assertTrue(ConnectionErrors.timeout(stage).contains("超时"))
            assertEquals(ConnectionErrors.timeout(stage), ConnectionErrors.exception(SocketTimeoutException("secret address"), stage))
        }
    }
    @Test fun exceptionTextNeverLeaksIntoUserMessages() {
        listOf(IOException("https://secret/key"), SSLHandshakeException("https://secret/key"), IllegalStateException("https://secret/key")).forEach {
            assertFalse(ConnectionErrors.exception(it, ConnectionWatchdog.Stage.ANSWER).contains("secret"))
        }
        listOf(401, 403, 404, 410, 429, 500, 503).forEach { assertFalse(ConnectionErrors.http(it).contains("HTTP"));assertTrue(ConnectionErrors.http(it).contains("请")) }
    }
}
