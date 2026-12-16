package dev.rdpplus.client

import android.content.Context

/** The viewer's screen-size target, used to choose the host's initial encoding dimensions. */
internal object DisplayHint {
    data class Measurement(
        val width: Int,
        val height: Int,
        val line: String,
        val reason: String?
    ) {
        val available: Boolean get() = line.isNotEmpty()
    }

    /** Offer attribute for a physical screen size, landscape first; empty when the size is unusable. */
    fun line(width: Int, height: Int): String {
        return measurement(width, height).line
    }

    /** Normalize and validate dimensions without needing an Android Context. */
    fun measurement(width: Int, height: Int): Measurement {
        val w = maxOf(width, height) and 1.inv(); val h = minOf(width, height) and 1.inv()
        if (w in 640..7680 && h in 360..4320)
            return Measurement(w, h, "a=x-rdpplus-display:${w}x${h}\r\n", null)
        return Measurement(w, h, "", "unsupported_dimensions")
    }

    /** Resolve the physical screen offer and preserve a diagnostic when Android cannot provide it. */
    fun measurement(context: Context): Measurement = try {
        val manager = context.getSystemService(Context.WINDOW_SERVICE) as android.view.WindowManager
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            val bounds = manager.maximumWindowMetrics.bounds
            measurement(bounds.width(), bounds.height())
        } else {
            @Suppress("DEPRECATION") val point = android.graphics.Point().also { manager.defaultDisplay.getRealSize(it) }
            measurement(point.x, point.y)
        }
    } catch (error: RuntimeException) {
        Measurement(0, 0, "", "window_metrics_${error.javaClass.simpleName}")
    }

    fun line(context: Context): String {
        val result = measurement(context)
        if (result.available) {
            android.util.Log.i(TAG, "DISPLAY_HINT sent=${result.width}x${result.height}")
        } else {
            android.util.Log.e(TAG, "DISPLAY_HINT unavailable reason=${result.reason}")
        }
        return result.line
    }

    private const val TAG = "VeloDeskDisplay"
}
