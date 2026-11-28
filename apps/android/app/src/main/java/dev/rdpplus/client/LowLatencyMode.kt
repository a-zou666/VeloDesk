package dev.rdpplus.client

import android.app.Activity
import android.content.Context
import android.net.wifi.WifiManager
import android.os.Build
import android.view.Display
import android.view.InputDevice
import android.view.View

/** Picks the fastest refresh rate at the current panel resolution; never changes resolution. */
object DisplayRefresh {
    data class Mode(val id: Int, val width: Int, val height: Int, val rate: Float)
    fun pick(current: Mode, modes: List<Mode>): Mode? =
        modes.filter { it.width == current.width && it.height == current.height && it.rate.isFinite() && it.rate > 0f }
            .maxByOrNull { it.rate }?.takeIf { it.rate > current.rate + 0.5f }
}

/**
 * Session-scoped latency settings: Wi-Fi low-latency lock, highest panel refresh
 * rate and unbuffered pointer dispatch. Everything is undone by [exit].
 */
class LowLatencyMode(private val activity: Activity) {
    private var wifiLock: WifiManager.WifiLock? = null
    private var active = false

    fun enter(diagnostics: ConnectionDiagnostics?) {
        if (active) return
        active = true
        diagnostics?.event("WIFI_LOW_LATENCY ${acquireWifi()}")
        diagnostics?.event("DISPLAY_REFRESH ${requestRefresh()}")
    }

    fun exit() {
        if (!active) return
        active = false
        try { wifiLock?.takeIf { it.isHeld }?.release() } catch (_: RuntimeException) {}
        wifiLock = null
        activity.window.attributes = activity.window.attributes.apply { preferredDisplayModeId = 0; preferredRefreshRate = 0f }
    }

    /** Pointer events are otherwise batched until the next vsync before reaching the app. */
    fun unbuffered(view: View, focused: Boolean) {
        if (Build.VERSION.SDK_INT < 30) return
        view.requestUnbufferedDispatch(if (focused) InputDevice.SOURCE_CLASS_POINTER or InputDevice.SOURCE_CLASS_TRACKBALL else InputDevice.SOURCE_CLASS_POINTER)
    }

    private fun acquireWifi(): String {
        val manager = activity.applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager ?: return "unavailable"
        @Suppress("DEPRECATION")
        val mode = if (Build.VERSION.SDK_INT >= 29) WifiManager.WIFI_MODE_FULL_LOW_LATENCY else WifiManager.WIFI_MODE_FULL_HIGH_PERF
        return try {
            wifiLock = manager.createWifiLock(mode, "RDPPlus:session").apply { setReferenceCounted(false); acquire() }
            if (Build.VERSION.SDK_INT >= 29) "low_latency" else "high_perf"
        } catch (e: RuntimeException) { wifiLock = null; "failed_${e.javaClass.simpleName}" }
    }

    /** The system may decline the request (for example, a vendor refresh-rate policy). */
    fun actualRate(): Int? = display()?.refreshRate?.toInt()

    @Suppress("DEPRECATION")
    private fun display(): Display? = if (Build.VERSION.SDK_INT >= 30) activity.display else activity.windowManager.defaultDisplay

    private fun requestRefresh(): String {
        val display = display() ?: return "unavailable"
        fun mode(m: Display.Mode) = DisplayRefresh.Mode(m.modeId, m.physicalWidth, m.physicalHeight, m.refreshRate)
        val current = mode(display.mode)
        val best = DisplayRefresh.pick(current, display.supportedModes.map { mode(it) })
            ?: return "current=${current.rate.toInt()} max=${current.rate.toInt()}"
        activity.window.attributes = activity.window.attributes.apply { preferredDisplayModeId = best.id; preferredRefreshRate = best.rate }
        return "current=${current.rate.toInt()} requested=${best.rate.toInt()}"
    }
}
