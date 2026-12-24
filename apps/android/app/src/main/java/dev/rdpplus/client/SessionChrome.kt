package dev.rdpplus.client

import android.app.Activity
import android.content.res.Configuration
import android.view.Gravity
import android.view.View
import android.widget.*

/** Pure geometry helpers for the edge-docked handle and the floating control center. */
object EdgeDockMath {
    fun snapRight(centerX: Float, containerWidth: Int): Boolean =
        centerX >= containerWidth / 2f

    fun clampY(y: Float, topBound: Int, bottomBound: Int, handleHeight: Int): Float {
        val maxTop = maxOf(topBound, bottomBound - handleHeight)
        return y.coerceIn(topBound.toFloat(), maxTop.toFloat())
    }

    fun drawerWidthDp(screenWidthDp: Int, isTablet: Boolean, isLandscape: Boolean): Int = when {
        isTablet -> minOf(324, (screenWidthDp - 48).coerceAtLeast(260))
        isLandscape -> minOf(300, (screenWidthDp * 0.62f).toInt().coerceAtLeast(240))
        else -> (screenWidthDp - 16).coerceAtLeast(260)
    }
}

/** Geometry only: key/mouse/media state stays in RemoteUi and MainActivity. */
internal interface SessionChrome {
    fun isSideDrawer(): Boolean
    fun statusInset(panel: LinearLayout, bottom: Int)
    /** Places the control center: a floating card on tablets, a sheet on phones. */
    fun tools(controls: FrameLayout, panel: LinearLayout, header: LinearLayout, dockRight: Boolean, topInset: Int)
    /** Structured 2-column sections inside the panel, followed by a pinned footer container. */
    fun toolbar(
        host: FrameLayout,
        sections: List<Pair<String, List<Button>>>,
        fullWidthExtras: Set<Button>
    )
    fun keyboard(controls: FrameLayout, dock: LinearLayout, shown: Boolean, imeHeight: Int): Int
}

private fun Activity.chromeDp(n: Int) = UiTheme.dp(this, n)

private fun Activity.drawerSectionTitle(text: String): LinearLayout {
    val host = this
    return LinearLayout(host).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(chromeDp(2), chromeDp(12), 0, chromeDp(7))
        addView(View(host).apply {
            background = UiTheme.shape(host, android.graphics.Color.rgb(47, 124, 246), 2)
        }, LinearLayout.LayoutParams(chromeDp(3), chromeDp(11)).apply { rightMargin = chromeDp(7) })
        addView(TextView(host).apply {
            this.text = text
            textSize = 11f
            setTextColor(android.graphics.Color.argb(190, 184, 196, 214))
            includeFontPadding = false
            letterSpacing = .06f
        })
    }
}

private fun Activity.buildDrawerSections(
    sections: List<Pair<String, List<Button>>>,
    fullWidthExtras: Set<Button>
): LinearLayout {
    val column = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(chromeDp(14), 0, chromeDp(14), chromeDp(12))
    }
    val gap = chromeDp(7)
    val screenWidthDp = (resources.displayMetrics.widthPixels / resources.displayMetrics.density).toInt()
    val cols = if (screenWidthDp < 380 || resources.configuration.fontScale > 1.2f) 2 else 3
    sections.forEachIndexed { sectionIndex, (title, buttons) ->
        val visible = buttons.filter { it.visibility != View.GONE || it in fullWidthExtras }
        if (visible.isEmpty()) return@forEachIndexed
        if (sectionIndex > 0) {
            column.addView(View(this).apply { setBackgroundColor(android.graphics.Color.argb(34, 255, 255, 255)) },
                LinearLayout.LayoutParams(-1, maxOf(1, chromeDp(1))).apply { topMargin = chromeDp(11) })
        }
        column.addView(drawerSectionTitle(title))

        val normal = visible.filter { it !in fullWidthExtras }
        val extras = visible.filter { it in fullWidthExtras }

        var i = 0
        while (i < normal.size) {
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }
            for (c in 0 until cols) {
                val btn = normal.getOrNull(i + c)
                if (btn != null) {
                    row.addView(btn, LinearLayout.LayoutParams(0, chromeDp(42), 1f).apply {
                        if (c < cols - 1) rightMargin = gap
                    })
                } else {
                    row.addView(View(this), LinearLayout.LayoutParams(0, chromeDp(42), 1f).apply {
                        if (c < cols - 1) rightMargin = gap
                    })
                }
            }
            column.addView(row, LinearLayout.LayoutParams(-1, -2).apply {
                if (i > 0) topMargin = gap
            })
            i += cols
        }

        for (extra in extras) {
            column.addView(extra, LinearLayout.LayoutParams(-1, chromeDp(40)).apply {
                topMargin = gap
            })
        }
    }
    return column
}

private fun Activity.sectionScroll(maxHeight: Int): ScrollView {
    val scroll = object : ScrollView(this) {
        override fun onMeasure(w: Int, h: Int) =
            super.onMeasure(w, View.MeasureSpec.makeMeasureSpec(maxHeight, View.MeasureSpec.AT_MOST))
    }
    scroll.isVerticalScrollBarEnabled = false
    return scroll
}

internal class PhoneSessionChrome(private val activity: Activity) : SessionChrome {
    override fun isSideDrawer(): Boolean = false

    override fun statusInset(panel: LinearLayout, bottom: Int) { }

    override fun tools(controls: FrameLayout, panel: LinearLayout, header: LinearLayout, dockRight: Boolean, topInset: Int) = with(activity) {
        header.orientation = LinearLayout.HORIZONTAL
        panel.layoutParams = FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM).apply {
            setMargins(chromeDp(10), 0, chromeDp(10), chromeDp(10))
        }
    }

    override fun toolbar(
        host: FrameLayout,
        sections: List<Pair<String, List<Button>>>,
        fullWidthExtras: Set<Button>
    ) = with(activity) {
        host.layoutParams = LinearLayout.LayoutParams(-1, -2)
        val maxHeight = (resources.displayMetrics.heightPixels * 0.52f).toInt()
        val scroll = sectionScroll(maxHeight)
        scroll.addView(buildDrawerSections(sections, fullWidthExtras))
        host.addView(scroll, FrameLayout.LayoutParams(-1, -2))
    }

    override fun keyboard(controls: FrameLayout, dock: LinearLayout, shown: Boolean, imeHeight: Int): Int = with(activity) {
        val height = minOf(chromeDp(330), ((controls.height - controls.paddingTop - controls.paddingBottom) * 0.6f).toInt())
        dock.layoutParams = FrameLayout.LayoutParams(-1, height, Gravity.BOTTOM)
        if (shown) height + controls.paddingBottom else imeHeight
    }
}

internal class TabletSessionChrome(private val activity: Activity) : SessionChrome {
    override fun isSideDrawer(): Boolean = true

    override fun statusInset(panel: LinearLayout, bottom: Int) { }

    override fun tools(controls: FrameLayout, panel: LinearLayout, header: LinearLayout, dockRight: Boolean, topInset: Int) = with(activity) {
        header.orientation = LinearLayout.HORIZONTAL
        val screenWidthDp = (resources.displayMetrics.widthPixels / resources.displayMetrics.density).toInt()
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        val width = chromeDp(EdgeDockMath.drawerWidthDp(screenWidthDp, isTablet = true, isLandscape = isLandscape))
        val gravity = Gravity.TOP or (if (dockRight) Gravity.END else Gravity.START)
        panel.layoutParams = FrameLayout.LayoutParams(width, -2, gravity).apply {
            setMargins(chromeDp(12), maxOf(topInset, chromeDp(12)), chromeDp(12), chromeDp(12))
        }
    }

    override fun toolbar(
        host: FrameLayout,
        sections: List<Pair<String, List<Button>>>,
        fullWidthExtras: Set<Button>
    ) = with(activity) {
        host.layoutParams = LinearLayout.LayoutParams(-1, -2)
        val maxHeight = (resources.displayMetrics.heightPixels * 0.56f).toInt()
        val scroll = sectionScroll(maxHeight)
        scroll.addView(buildDrawerSections(sections, fullWidthExtras))
        host.addView(scroll, FrameLayout.LayoutParams(-1, -2))
    }

    override fun keyboard(controls: FrameLayout, dock: LinearLayout, shown: Boolean, imeHeight: Int): Int = with(activity) {
        val available = controls.width - controls.paddingLeft - controls.paddingRight
        dock.layoutParams = FrameLayout.LayoutParams(
            minOf(chromeDp(640), available),
            minOf(chromeDp(360), controls.height - controls.paddingTop - controls.paddingBottom),
            Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
        )
        if (shown) dock.layoutParams.height + controls.paddingBottom else imeHeight
    }
}
