package dev.rdpplus.client

import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.TimeUnit

/**
 * Releases a native peer before its factory.
 *
 * The `AudioTrackJavaT` playout thread is owned by the AudioDeviceModule that the
 * PeerConnectionFactory holds, so the factory may only be released after the peer's
 * native close/dispose has returned. Releasing it earlier leaves the playout thread
 * calling `nativeGetPlayoutData` on native state that is already gone, which shows up
 * as a SIGSEGV on the audio thread instead of inside our own code.
 */
internal object SessionTeardown {
    /** Bounded wait: a stuck WebRTC worker thread must not turn teardown into an ANR. */
    const val PEER_TIMEOUT_MS = 1500L

    /** Runs [close] then [dispose] on [native] and waits for both; false means the wait expired. */
    fun releasePeer(native: Executor, close: () -> Unit, dispose: () -> Unit, timeoutMs: Long = PEER_TIMEOUT_MS): Boolean {
        val finished = CountDownLatch(1)
        try {
            native.execute {
                try { close() } catch (_: Exception) {}
                try { dispose() } catch (_: Exception) {}
                finished.countDown()
            }
        } catch (_: Exception) {
            return false
        }
        return try { finished.await(timeoutMs, TimeUnit.MILLISECONDS) } catch (_: InterruptedException) {
            Thread.currentThread().interrupt(); false
        }
    }
}
