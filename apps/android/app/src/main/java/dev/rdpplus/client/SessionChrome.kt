package dev.rdpplus.client

import android.app.Activity
import android.content.res.Configuration
import android.view.Gravity
import android.view.View
import android.widget.*

/** Pure geometry helpers for the edge-docked handle and side control drawer. */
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
    fun tools(controls: FrameLayout, panel: LinearLayout, header: LinearLayout, dockRight: Boolean)
    /** Structured 2-column sections inside the drawer, followed by a pinned footer container. */
    fun toolbar(
        host: FrameLayout,
        sections: List<Pair<String, List<Button>>>,
        fullWidthExtras: Set<Button>
    )
    fun keyboard(controls: FrameLayout, dock: LinearLayout, shown: Boolean, imeHeight: Int): Int
}

private fun Activity.chromeDp(n: Int) = UiTheme.dp(this, n)

private fun Activity.drawerSectionTitle(text: String) = TextView(this).apply {
    this.text = text
    textSize = 11f
    setTextColor(UiTheme.hudMuted)
    includeFontPadding = false
    setPadding(chromeDp(2), chromeDp(12), 0, chromeDp(6))
}

private fun Activity.buildDrawerSections(
    sections: List<Pair<String, List<Button>>>,
    fullWidthExtras: Set<Button>
): LinearLayout {
    val column = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(chromeDp(14), 0, chromeDp(14), chromeDp(10))
    }
    val gap = chromeDp(8)
    sections.forEachIndexed { sectionIndex, (title, buttons) ->
        val visible = buttons.filter { it.visibility != View.GONE }
        if (visible.isEmpty()) return@forEachIndexed
        if (sectionIndex > 0) {
            column.addView(View(this).apply { setBackgroundColor(UiTheme.hudLine) },
                LinearLayout.LayoutParams(-1, maxOf(1, chromeDp(1))).apply { topMargin = chromeDp(10) })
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
            val first = normal[i]
            val second = normal.getOrNull(i + 1)
            row.addView(first, LinearLayout.LayoutParams(0, chromeDp(44), 1f).apply {
                if (second != null) rightMargin = gap
            })
            if (second != null) {
                row.addView(second, LinearLayout.LayoutParams(0, chromeDp(44), 1f))
            }
            column.addView(row, LinearLayout.LayoutParams(-1, -2).apply {
                if (i > 0) topMargin = gap
            })
            i += 2
        }

        for (extra in extras) {
            column.addView(extra, LinearLayout.LayoutParams(-1, chromeDp(40)).apply {
                topMargin = gap
            })
        }
    }
    return column
}

internal class PhoneSessionChrome(private val activity: Activity) : SessionChrome {
    private fun isLandscape(): Boolean =
        activity.resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE

    override fun isSideDrawer(): Boolean = isLandscape()

    override fun statusInset(panel: LinearLayout, bottom: Int) { }

    override fun tools(controls: FrameLayout, panel: LinearLayout, header: LinearLayout, dockRight: Boolean) = with(activity) {
        header.orientation = LinearLayout.HORIZONTAL
        if (isLandscape()) {
            val screenWidthDp = (resources.displayMetrics.widthPixels / resources.displayMetrics.density).toInt()
            val width = chromeDp(EdgeDockMath.drawerWidthDp(screenWidthDp, isTablet = false, isLandscape = true))
            val gravity = Gravity.TOP or (if (dockRight) Gravity.END else Gravity.START)
            panel.layoutParams = FrameLayout.LayoutParams(width, FrameLayout.LayoutParams.MATCH_PARENT, gravity).apply {
                setMargins(chromeDp(8), chromeDp(8), chromeDp(8), chromeDp(8))
            }
        } else {
            panel.layoutParams = FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM).apply {
                setMargins(chromeDp(8), 0, chromeDp(8), chromeDp(8))
            }
        }
    }

    override fun toolbar(
        host: FrameLayout,
        sections: List<Pair<String, List<Button>>>,
        fullWidthExtras: Set<Button>
    ) = with(activity) {
        host.layoutParams = if (isLandscape()) {
            LinearLayout.LayoutParams(-1, 0, 1f)
        } else {
            LinearLayout.LayoutParams(-1, -2)
        }
        val scroll = if (isLandscape()) {
            ScrollView(activity)
        } else {
            val maxHeight = (resources.displayMetrics.heightPixels * 0.56f).toInt()
            object : ScrollView(activity) {
                override fun onMeasure(w: Int, h: Int) =
                    super.onMeasure(w, View.MeasureSpec.makeMeasureSpec(maxHeight, View.MeasureSpec.AT_MOST))
            }
        }
        scroll.isVerticalScrollBarEnabled = false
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

    override fun tools(controls: FrameLayout, panel: LinearLayout, header: LinearLayout, dockRight: Boolean) = with(activity) {
        header.orientation = LinearLayout.HORIZONTAL
        val screenWidthDp = (resources.displayMetrics.widthPixels / resources.displayMetrics.density).toInt()
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        val width = chromeDp(EdgeDockMath.drawerWidthDp(screenWidthDp, isTablet = true, isLandscape = isLandscape))
        val gravity = Gravity.TOP or (if (dockRight) Gravity.END else Gravity.START)
        panel.layoutParams = FrameLayout.LayoutParams(width, FrameLayout.LayoutParams.MATCH_PARENT, gravity).apply {
            setMargins(chromeDp(10), chromeDp(10), chromeDp(10), chromeDp(10))
        }
    }

    override fun toolbar(
        host: FrameLayout,
        sections: List<Pair<String, List<Button>>>,
        fullWidthExtras: Set<Button>
    ) = with(activity) {
        host.layoutParams = LinearLayout.LayoutParams(-1, 0, 1f)
        val scroll = ScrollView(activity).apply { isVerticalScrollBarEnabled = false }
        scroll.addView(buildDrawerSections(sections, fullWidthExtras))
        host.addView(scroll, FrameLayout.LayoutParams(-1, -1))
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
