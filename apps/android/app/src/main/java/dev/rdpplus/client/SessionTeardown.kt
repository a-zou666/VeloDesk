package dev.rdpplus.client

import java.util.concurrent.CompletableFuture
import java.util.concurrent.ExecutionException
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.TimeoutException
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

    /** The worker owns the entire chain. A timeout or interruption cannot race its tail. */
    fun enqueue(native: Executor, close: () -> Unit, dispose: () -> Unit,
                afterDispose: () -> Unit, closeFailure: (Exception) -> Unit): CompletableFuture<Void> =
        CompletableFuture.runAsync({
            try { close() } catch (error: Exception) { closeFailure(error) }
            dispose()
            afterDispose()
        }, native)

    /** Bounded synchronous observer for callers that need to wait. Never cancel the worker. */
    fun releasePeer(native: Executor, close: () -> Unit, dispose: () -> Unit, timeoutMs: Long = PEER_TIMEOUT_MS,
                    afterDispose: () -> Unit = {}): Boolean = try {
        enqueue(native, close, dispose, afterDispose) { error ->
            java.util.logging.Logger.getLogger("SessionTeardown").warning("Peer close failed: " + error.javaClass.simpleName)
        }.get(timeoutMs, TimeUnit.MILLISECONDS)
        true
    } catch (_: InterruptedException) {
        Thread.currentThread().interrupt()
        false
    } catch (_: TimeoutException) {
        false
    } catch (_: RejectedExecutionException) {
        false
    } catch (error: ExecutionException) {
        throw IllegalStateException("Peer disposal failed", error.cause)
    }
}
