package dev.rdpplus.client

import android.content.Context

/** The screen size the viewer reports so the host encodes the picture pixel for pixel. */
internal object DisplayHint {
    /** Offer attribute for a physical screen size, landscape first; empty when the size is unusable. */
    fun line(width: Int, height: Int): String {
        val w = maxOf(width, height) and 1.inv(); val h = minOf(width, height) and 1.inv()
        return if (w in 640..7680 && h in 360..4320) "a=x-rdpplus-display:${w}x${h}\r\n" else ""
    }

    fun line(context: Context): String = try {
        val manager = context.getSystemService(Context.WINDOW_SERVICE) as android.view.WindowManager
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            val bounds = manager.maximumWindowMetrics.bounds
            line(bounds.width(), bounds.height())
        } else {
            @Suppress("DEPRECATION") val point = android.graphics.Point().also { manager.defaultDisplay.getRealSize(it) }
            line(point.x, point.y)
        }
    } catch (_: RuntimeException) { "" }
}
