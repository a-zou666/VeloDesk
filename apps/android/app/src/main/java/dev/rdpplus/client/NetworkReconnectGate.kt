package dev.rdpplus.client

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.os.Handler

/** Pure thread-safe scheduling state for network-aware automatic reconnect. */
internal class ReconnectGateState(
    private val postDelayed: (Long) -> Unit,
    private val removeCallbacks: () -> Unit,
    private val onWaiting: () -> Unit,
    private val onReconnect: () -> Unit
) {
    private var stopped = false
    private var pending = false
    private var scheduled = false

    @Synchronized fun schedule(delayMs: Long, hasNetwork: Boolean) {
        if (stopped) return
        pending = true
        if (!hasNetwork) {
            removeCallbacks()
            scheduled = false
            onWaiting()
            return
        }
        if (!scheduled) {
            scheduled = true
            postDelayed(delayMs)
        }
    }

    @Synchronized fun onNetworkMayBeReady(hasNetwork: Boolean) {
        if (stopped || !pending || scheduled || !hasNetwork) return
        scheduled = true
        postDelayed(200L)
    }

    @Synchronized fun fire(hasNetwork: Boolean) {
        if (stopped || !pending) { scheduled = false; return }
        if (!hasNetwork) { scheduled = false; onWaiting(); return }
        pending = false
        scheduled = false
        onReconnect()
    }

    @Synchronized fun stop() {
        if (stopped) return
        stopped = true
        pending = false
        scheduled = false
        removeCallbacks()
    }
}

/** Holds a pending automatic reconnect while Android has no validated default Internet path. */
internal class NetworkReconnectGate(
    context: Context,
    private val handler: Handler,
    private val waiting: () -> Unit,
    private val reconnect: () -> Unit
) {
    private val manager = context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
    private val fire: Runnable = Runnable { state.fire(hasNetwork()) }
    private val state: ReconnectGateState = ReconnectGateState(
        postDelayed = { delay -> handler.postDelayed(fire, delay) },
        removeCallbacks = { handler.removeCallbacks(fire) },
        onWaiting = { handler.post { waiting() } },
        onReconnect = { handler.post { reconnect() } }
    )
    private val callback = object : ConnectivityManager.NetworkCallback() {
        override fun onAvailable(network: Network) = state.onNetworkMayBeReady(hasNetwork())
        override fun onCapabilitiesChanged(network: Network, caps: NetworkCapabilities) {
            if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) state.onNetworkMayBeReady(hasNetwork())
        }
    }
    init { try { manager.registerDefaultNetworkCallback(callback) } catch (_: Exception) {} }
    private fun hasNetwork(): Boolean = try {
        manager.getNetworkCapabilities(manager.activeNetwork)?.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) == true
    } catch (_: Exception) { false }
    fun schedule(delayMs: Long) = state.schedule(delayMs, hasNetwork())
    fun stop() {
        state.stop()
        try { manager.unregisterNetworkCallback(callback) } catch (_: Exception) {}
    }
}
