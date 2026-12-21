package dev.rdpplus.client

import android.app.Activity
import android.content.res.Configuration
import android.view.Gravity
import android.view.View
import android.widget.*

/** Layout builders own geometry; DashboardActivity owns data, requests and actions. */
internal interface HomeLayout {
    fun shell(brand: View, account: View, tabs: List<Button>, status: View, banner: View, content: LinearLayout): View
    fun connect(devices: View, quickConnect: View): LinearLayout
    fun devices(list: View, detail: View): LinearLayout
    fun settings(groups: List<Pair<String, View>>): LinearLayout
}

private fun Activity.dp(n: Int) = UiTheme.dp(this, n)
private fun Activity.stack() = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
private fun Activity.scrolling(child: View) = ScrollView(this).apply {
    isFillViewport = false
    isVerticalScrollBarEnabled = false
    clipToPadding = false
    addView(child)
}
private fun Activity.hairline() = View(this).apply { setBackgroundColor(UiTheme.line) }

private fun Activity.bounded(child: View, max: Int) = FrameLayout(this).apply {
    addView(child, FrameLayout.LayoutParams(-1, -2, Gravity.TOP or Gravity.CENTER_HORIZONTAL))
    addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
        val target = minOf(width, dp(max))
        if (child.layoutParams.width != target) {
            child.layoutParams = (child.layoutParams as FrameLayout.LayoutParams).apply { width = target }
        }
    }
}

internal class PhoneHomeLayout(private val activity: Activity) : HomeLayout {
    override fun shell(brand: View, account: View, tabs: List<Button>, status: View, banner: View, content: LinearLayout): View = with(activity) {
        stack().apply {
            setBackgroundColor(UiTheme.bg)
            // App bar: wordmark on the left, account chip on the right.
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setBackgroundColor(UiTheme.railBg)
                setPadding(dp(18), dp(12), dp(14), dp(12))
                addView(brand, LinearLayout.LayoutParams(0, -2, 1f))
                addView(account, LinearLayout.LayoutParams(-2, dp(44)))
            }, LinearLayout.LayoutParams(-1, -2))
            addView(hairline(), LinearLayout.LayoutParams(-1, maxOf(1, dp(1))))
            addView(status, LinearLayout.LayoutParams(-2, -2).apply { setMargins(dp(18), dp(10), dp(18), dp(2)) })
            addView(scrolling(bounded(content, 560)), LinearLayout.LayoutParams(-1, 0, 1f))
            // Bottom navigation: two equal segments inside a quiet rail.
            addView(hairline(), LinearLayout.LayoutParams(-1, maxOf(1, dp(1))))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(12), dp(7), dp(12), dp(7))
                setBackgroundColor(UiTheme.railBg)
                tabs.forEachIndexed { index, tab ->
                    addView(tab, LinearLayout.LayoutParams(0, dp(52), 1f).apply {
                        setMargins(dp(3), 0, dp(3), 0)
                    })
                    if (index != tabs.lastIndex) {
                        addView(View(activity).apply { setBackgroundColor(UiTheme.line) },
                            LinearLayout.LayoutParams(maxOf(1, dp(1)), dp(24)))
                    }
                }
            }, LinearLayout.LayoutParams(-1, -2))
        }
    }

    override fun connect(devices: View, quickConnect: View) = with(activity) {
        stack().apply { addView(devices); addView(quickConnect) }
    }

    override fun devices(list: View, detail: View) = with(activity) {
        stack().apply { addView(list); detail.visibility = View.GONE; addView(detail) }
    }

    override fun settings(groups: List<Pair<String, View>>) = with(activity) {
        stack().apply { groups.forEach { addView(it.second) } }
    }
}

internal class TabletHomeLayout(private val activity: Activity) : HomeLayout {
    override fun shell(brand: View, account: View, tabs: List<Button>, status: View, banner: View, content: LinearLayout): View = with(activity) {
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        val railWidth = dp(if (isLandscape) 228 else 196)
        LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            setBackgroundColor(UiTheme.bg)
            // Left navigation rail: wordmark, page list, account pinned to the bottom.
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setBackgroundColor(UiTheme.railBg)
                addView(FrameLayout(activity).apply {
                    setPadding(dp(18), dp(20), dp(16), dp(16))
                    addView(brand)
                }, LinearLayout.LayoutParams(-1, -2))
                addView(hairline(), LinearLayout.LayoutParams(-1, maxOf(1, dp(1))).apply { setMargins(dp(16), 0, dp(16), dp(8)) })
                addView(LinearLayout(activity).apply {
                    orientation = LinearLayout.VERTICAL
                    setPadding(dp(10), dp(4), dp(10), dp(8))
                    tabs.forEach { tab ->
                        addView(tab, LinearLayout.LayoutParams(-1, dp(50)).apply { bottomMargin = dp(4) })
                    }
                }, LinearLayout.LayoutParams(-1, 0, 1f))
                addView(hairline(), LinearLayout.LayoutParams(-1, maxOf(1, dp(1))).apply { setMargins(dp(16), 0, dp(16), dp(10)) })
                addView(FrameLayout(activity).apply {
                    setPadding(dp(12), 0, dp(12), dp(14))
                    addView(account, FrameLayout.LayoutParams(-1, dp(46)))
                }, LinearLayout.LayoutParams(-1, -2))
            }, LinearLayout.LayoutParams(railWidth, -1))
            addView(hairline(), LinearLayout.LayoutParams(maxOf(1, dp(1)), -1))
            // Main canvas: status strip above the scrollable page.
            addView(stack().apply {
                addView(status, LinearLayout.LayoutParams(-2, -2).apply { setMargins(dp(18), dp(12), dp(24), dp(2)) })
                addView(scrolling(bounded(content, 1180)), LinearLayout.LayoutParams(-1, 0, 1f))
            }, LinearLayout.LayoutParams(0, -1, 1f))
        }
    }

    private fun columns(left: View, right: View, leftWeight: Float = 1f): LinearLayout = with(activity) {
        LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(left, LinearLayout.LayoutParams(0, -2, leftWeight).apply { rightMargin = dp(22) })
            addView(right, LinearLayout.LayoutParams(0, -2, 1f))
        }
    }

    override fun connect(devices: View, quickConnect: View): LinearLayout = with(activity) {
        if (resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE) {
            columns(devices, quickConnect, leftWeight = 1.45f)
        } else {
            stack().apply { addView(devices); addView(quickConnect) }
        }
    }

    override fun devices(list: View, detail: View) = columns(list, detail)

    override fun settings(groups: List<Pair<String, View>>): LinearLayout = with(activity) {
        if (resources.configuration.orientation != Configuration.ORIENTATION_LANDSCAPE) {
            return@with stack().apply { groups.forEach { addView(it.second) } }
        }
        val left = stack()
        val right = stack()
        groups.forEachIndexed { i, group -> (if (i % 2 == 0) left else right).addView(group.second) }
        columns(left, right)
    }
}
