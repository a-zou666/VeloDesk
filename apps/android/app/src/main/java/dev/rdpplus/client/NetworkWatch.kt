package dev.rdpplus.client

import android.content.Context
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.net.NetworkCapabilities
import android.os.Build

/**
 * Records default-network changes in the connection diagnostics, so a sudden
 * drop can be told apart: phone network lost/changed versus relay or host side.
 * Logs transports, validation and Wi-Fi signal only; never addresses.
 */
class NetworkWatch(context: Context, private val log: (String) -> Unit) {
    private val manager = context.applicationContext.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
    private var lastSignal = Int.MIN_VALUE
    private var lastShape = ""
    private val callback = object : ConnectivityManager.NetworkCallback() {
        override fun onAvailable(network: Network) = log("NET available")
        override fun onLost(network: Network) = log("NET lost")
        override fun onUnavailable() = log("NET unavailable")
        override fun onLosing(network: Network, maxMsToLive: Int) = log("NET losing ${maxMsToLive}ms")
        override fun onLinkPropertiesChanged(network: Network, properties: LinkProperties) =
            log("NET link routes=${properties.routes.size} dns=${properties.dnsServers.size} addrs=${properties.linkAddresses.size}")
        override fun onCapabilitiesChanged(network: Network, caps: NetworkCapabilities) {
            val transport = when {
                caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) -> "vpn"
                caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> "wifi"
                caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> "cell"
                else -> "other"
            }
            val shape = "$transport validated=${caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)}" +
                " metered=${!caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)}" +
                " cellular=${caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)} up_kbps=${caps.linkUpstreamBandwidthKbps} down_kbps=${caps.linkDownstreamBandwidthKbps}"
            val signal = if (Build.VERSION.SDK_INT >= 29) caps.signalStrength else Int.MIN_VALUE
            if (shape != lastShape || (signal != Int.MIN_VALUE && lastSignal != Int.MIN_VALUE && Math.abs(signal - lastSignal) >= 8)) {
                log("NET caps $shape signal=${if (signal == Int.MIN_VALUE) "-" else signal}")
                lastShape = shape
            }
            if (signal != Int.MIN_VALUE) lastSignal = signal
        }
    }
    private var active = false
    fun start() {
        if (active) return
        manager.activeNetwork?.let { network -> manager.getNetworkCapabilities(network)?.let { callback.onCapabilitiesChanged(network,it) } }
        active = try { manager.registerDefaultNetworkCallback(callback); true } catch (_: Exception) { false }
    }
    fun stop() {
        if (!active) return
        active = false
        try { manager.unregisterNetworkCallback(callback) } catch (_: Exception) {}
    }
}
