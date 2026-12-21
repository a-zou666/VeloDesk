package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

class SessionTeardownTest {
    private val inline = Executor { command -> command.run() }

    @Test fun peerIsClosedBeforeItIsDisposed() {
        val order = mutableListOf<String>()
        assertTrue(SessionTeardown.releasePeer(inline, { order += "close" }, { order += "dispose" }))
        assertEquals(listOf("close", "dispose"), order)
    }

    @Test fun factoryIsReleasedOnlyAfterTeardownReturned() {
        val order = mutableListOf<String>()
        val native = Executors.newSingleThreadExecutor()
        try {
            SessionTeardown.releasePeer(native,
                { Thread.sleep(50); order += "close" },
                { order += "dispose" })
            order += "factory"
        } finally { native.shutdown() }
        assertEquals(listOf("close", "dispose", "factory"), order)
    }

    @Test fun closeFailureStillDisposes() {
        val order = mutableListOf<String>()
        assertTrue(SessionTeardown.releasePeer(inline, { throw IllegalStateException("close") }, { order += "dispose" }))
        assertEquals(listOf("dispose"), order)
    }

    @Test fun blockedTeardownReportsTimeout() {
        val occupied = CountDownLatch(1)
        val native = Executors.newFixedThreadPool(1)
        try {
            native.execute { occupied.await(5, TimeUnit.SECONDS) }
            assertFalse(SessionTeardown.releasePeer(native, { }, { }, timeoutMs = 50))
        } finally { native.shutdownNow() }
    }

    @Test fun rejectedTeardownReportsTimeout() {
        val native = Executors.newSingleThreadExecutor()
        native.shutdown()
        assertFalse(SessionTeardown.releasePeer(native, { }, { }, timeoutMs = 50))
    }
}
