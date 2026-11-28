package dev.rdpplus.client

import android.app.Activity
import android.app.Dialog
import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.StateListDrawable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.Window
import android.widget.Button
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import kotlin.math.min

/**
 * Custom Neo-Chinese dialogs ("宣纸素笺" on dashboard/settings, "深墨玉磨砂" inside remote sessions).
 * Replaces stock Android AlertDialog windows with unified borderless rounded cards.
 */
object ThemedDialogs {
    enum class Style { XUAN_PAPER, INK_JADE }

    data class ListItem(
        val title: String,
        val subtitle: String? = null,
        val badge: String? = null,
        val badgeActive: Boolean = false,
        val enabled: Boolean = true,
        val onClick: () -> Unit
    )

    data class DialogAction(
        val text: String,
        val primary: Boolean = false,
        val danger: Boolean = false,
        val dismissAfter: Boolean = true,
        val onClick: () -> Unit = {}
    )

    private class Palette(style: Style) {
        val dark = style == Style.INK_JADE
        val bg = if (dark) Color.argb(244, 19, 27, 26) else UiTheme.surface
        val card = if (dark) UiTheme.hudCard else UiTheme.surfaceSoft
        val cardPressed = if (dark) UiTheme.hudCardPressed else UiTheme.disabled
        val border = if (dark) Color.rgb(53, 72, 68) else UiTheme.line
        val accent = if (dark) Color.rgb(68, 182, 155) else UiTheme.brand
        val accentSoft = if (dark) UiTheme.hudTileActive else UiTheme.soft
        val accentBorder = if (dark) UiTheme.hudTileActiveStroke else UiTheme.softBorder
        val ink = if (dark) UiTheme.hudInk else UiTheme.ink
        val muted = if (dark) UiTheme.hudMuted else UiTheme.muted
        val dangerBg = if (dark) UiTheme.hudDangerBg else UiTheme.dangerSoft
        val dangerPressed = if (dark) UiTheme.hudDangerBgPressed else UiTheme.dangerBorder
        val dangerBorder = if (dark) UiTheme.hudDangerStroke else UiTheme.dangerBorder
        val dangerText = if (dark) UiTheme.hudDangerText else UiTheme.danger
        val primaryBg = UiTheme.brand
        val primaryPressed = UiTheme.brandDeep
        val primaryBorder = if (dark) UiTheme.hudTileActiveStroke else UiTheme.brandDeep
        val primaryText = Color.rgb(252, 249, 242)
        val scrim = if (dark) UiTheme.hudScrim else Color.argb(120, 22, 28, 25)
    }

    private class MaxHeightScrollView(context: Context, private val maxPx: Int) : ScrollView(context) {
        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
            val capped = MeasureSpec.makeMeasureSpec(maxPx, MeasureSpec.AT_MOST)
            super.onMeasure(widthMeasureSpec, capped)
        }
    }

    private data class Shell(
        val dialog: Dialog,
        val body: LinearLayout,
        val footer: LinearLayout,
        val palette: Palette
    )

    private fun dp(c: Context, v: Int) = UiTheme.dp(c, v)

    private fun pressable(c: Context, normal: Int, pressed: Int, radiusDp: Int, stroke: Int) =
        StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_pressed), UiTheme.shape(c, pressed, radiusDp, stroke))
            addState(intArrayOf(), UiTheme.shape(c, normal, radiusDp, stroke))
        }

    private fun buildShell(
        activity: Activity,
        style: Style,
        title: String,
        subtitle: String? = null,
        cancelable: Boolean = true,
        wideDp: Int = 420
    ): Shell {
        val p = Palette(style)
        val dm = activity.resources.displayMetrics
        val dialog = Dialog(activity)
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE)
        dialog.setCancelable(cancelable)
        dialog.setCanceledOnTouchOutside(cancelable)

        val scrim = FrameLayout(activity).apply {
            setBackgroundColor(p.scrim)
            val padH = dp(activity, 16)
            val padV = dp(activity, 18)
            setPadding(padH, padV, padH, padV)
            setOnClickListener { if (cancelable) dialog.dismiss() }
        }

        val maxW = min(dp(activity, wideDp), (dm.widthPixels * 0.92f).toInt())
        val card = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            background = UiTheme.shape(activity, p.bg, 18, p.border)
            elevation = dp(activity, 12).toFloat()
            val pad = dp(activity, 18)
            setPadding(pad, dp(activity, 16), pad, dp(activity, 14))
            isClickable = true
            isFocusable = true
        }

        // Header with vertical Qinglü accent bar + close X pill
        val header = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val accentBar = View(activity).apply {
            background = UiTheme.shape(activity, p.accent, 2)
        }
        header.addView(accentBar, LinearLayout.LayoutParams(dp(activity, 4), dp(activity, 18)).apply {
            rightMargin = dp(activity, 10)
        })
        val titleCol = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        titleCol.addView(TextView(activity).apply {
            text = title
            textSize = 16.5f
            typeface = Typeface.DEFAULT_BOLD
            setTextColor(p.ink)
        })
        if (!subtitle.isNullOrBlank()) {
            titleCol.addView(TextView(activity).apply {
                text = subtitle
                textSize = 12f
                setTextColor(p.muted)
                setPadding(0, dp(activity, 2), 0, 0)
            })
        }
        header.addView(titleCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        val closeBtn = TextView(activity).apply {
            text = "✕"
            textSize = 13.5f
            gravity = Gravity.CENTER
            setTextColor(p.muted)
            background = pressable(activity, p.card, p.cardPressed, 15, p.border)
            setOnClickListener { if (cancelable) dialog.dismiss() }
        }
        header.addView(closeBtn, LinearLayout.LayoutParams(dp(activity, 30), dp(activity, 30)).apply {
            leftMargin = dp(activity, 8)
        })
        card.addView(header)

        val divider = View(activity).apply { setBackgroundColor(p.border) }
        card.addView(divider, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(activity, 1)).apply {
            topMargin = dp(activity, 12)
            bottomMargin = dp(activity, 10)
        })

        val body = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
        }
        val scroll = MaxHeightScrollView(activity, (dm.heightPixels * 0.62f).toInt()).apply {
            isVerticalScrollBarEnabled = true
            overScrollMode = View.OVER_SCROLL_IF_CONTENT_SCROLLS
            addView(body, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        }
        card.addView(scroll, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))

        val footer = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.END or Gravity.CENTER_VERTICAL
            setPadding(0, dp(activity, 12), 0, 0)
            visibility = View.GONE
        }
        card.addView(footer, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))

        scrim.addView(card, FrameLayout.LayoutParams(maxW, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER))
        dialog.setContentView(scrim)
        dialog.window?.apply {
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
            if (p.dark) {
                @Suppress("DEPRECATION")
                statusBarColor = Color.TRANSPARENT
                @Suppress("DEPRECATION")
                navigationBarColor = Color.TRANSPARENT
            }
        }
        return Shell(dialog, body, footer, p)
    }

    private fun actionButton(
        context: Context,
        p: Palette,
        text: String,
        primary: Boolean = false,
        danger: Boolean = false,
        onClick: () -> Unit
    ): Button = Button(context).apply {
        this.text = text
        isAllCaps = false
        textSize = 13.5f
        typeface = if (primary) Typeface.DEFAULT_BOLD else Typeface.DEFAULT
        val normalBg = when {
            danger -> p.dangerBg
            primary -> p.primaryBg
            else -> p.card
        }
        val pressedBg = when {
            danger -> p.dangerPressed
            primary -> p.primaryPressed
            else -> p.cardPressed
        }
        val stroke = when {
            danger -> p.dangerBorder
            primary -> p.primaryBorder
            else -> p.border
        }
        setTextColor(
            when {
                danger -> p.dangerText
                primary -> p.primaryText
                else -> p.ink
            }
        )
        background = pressable(context, normalBg, pressedBg, 11, stroke)
        minHeight = dp(context, 38)
        minimumHeight = dp(context, 38)
        setPadding(dp(context, 16), dp(context, 6), dp(context, 16), dp(context, 6))
        setOnClickListener { onClick() }
    }

    private fun populateFooter(shell: Shell, context: Context, actions: List<DialogAction>): List<Button> {
        if (actions.isEmpty()) return emptyList()
        shell.footer.visibility = View.VISIBLE
        val out = ArrayList<Button>(actions.size)
        actions.forEachIndexed { idx, act ->
            val btn = actionButton(context, shell.palette, act.text, act.primary, act.danger) {
                act.onClick()
                if (act.dismissAfter && shell.dialog.isShowing) shell.dialog.dismiss()
            }
            shell.footer.addView(btn, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                if (idx > 0) leftMargin = dp(context, 8)
            })
            out += btn
        }
        return out
    }

    fun showList(
        activity: Activity,
        style: Style,
        title: String,
        items: List<ListItem>,
        subtitle: String? = null,
        footerText: String? = "关闭",
        onFooter: (() -> Unit)? = null
    ): Dialog {
        val shell = buildShell(activity, style, title, subtitle)
        val p = shell.palette
        items.forEachIndexed { idx, item ->
            val row = LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                val radius = 12
                background = if (item.enabled) pressable(activity, p.card, p.cardPressed, radius, p.border)
                else UiTheme.shape(activity, p.card, radius, p.border)
                alpha = if (item.enabled) 1f else 0.55f
                setPadding(dp(activity, 13), dp(activity, 11), dp(activity, 13), dp(activity, 11))
                isEnabled = item.enabled
                setOnClickListener {
                    if (shell.dialog.isShowing) shell.dialog.dismiss()
                    item.onClick()
                }
            }
            val textCol = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
            textCol.addView(TextView(activity).apply {
                text = item.title
                textSize = 14f
                typeface = Typeface.DEFAULT_BOLD
                setTextColor(p.ink)
            })
            if (!item.subtitle.isNullOrBlank()) {
                textCol.addView(TextView(activity).apply {
                    text = item.subtitle
                    textSize = 11.5f
                    setTextColor(p.muted)
                    setPadding(0, dp(activity, 2), 0, 0)
                })
            }
            row.addView(textCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            if (!item.badge.isNullOrBlank()) {
                row.addView(TextView(activity).apply {
                    text = item.badge
                    textSize = 11.5f
                    typeface = Typeface.DEFAULT_BOLD
                    setTextColor(if (item.badgeActive) p.primaryText else p.muted)
                    background = UiTheme.shape(
                        activity,
                        if (item.badgeActive) p.accentSoft else p.bg,
                        10,
                        if (item.badgeActive) p.accentBorder else p.border
                    )
                    setPadding(dp(activity, 9), dp(activity, 4), dp(activity, 9), dp(activity, 4))
                }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    leftMargin = dp(activity, 8)
                })
            } else {
                row.addView(TextView(activity).apply {
                    text = "›"
                    textSize = 16f
                    setTextColor(p.muted)
                }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                    leftMargin = dp(activity, 8)
                })
            }
            shell.body.addView(row, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                if (idx > 0) topMargin = dp(activity, 7)
            })
        }
        if (!footerText.isNullOrBlank()) {
            populateFooter(shell, activity, listOf(DialogAction(footerText, onClick = { onFooter?.invoke() })))
        }
        shell.dialog.show()
        return shell.dialog
    }

    fun showGrid(
        activity: Activity,
        style: Style,
        title: String,
        items: List<ListItem>,
        columns: Int = 2,
        subtitle: String? = null,
        actions: List<DialogAction> = listOf(DialogAction("关闭"))
    ): Dialog {
        val shell = buildShell(activity, style, title, subtitle, wideDp = 440)
        val p = shell.palette
        val cols = columns.coerceAtLeast(1)
        items.chunked(cols).forEachIndexed { rIdx, rowItems ->
            val row = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
            rowItems.forEachIndexed { cIdx, item ->
                val chip = TextView(activity).apply {
                    text = item.title
                    textSize = 13f
                    gravity = Gravity.CENTER
                    setTextColor(p.ink)
                    background = pressable(activity, p.card, p.cardPressed, 11, p.border)
                    setPadding(dp(activity, 10), dp(activity, 10), dp(activity, 10), dp(activity, 10))
                    setOnClickListener {
                        if (shell.dialog.isShowing) shell.dialog.dismiss()
                        item.onClick()
                    }
                }
                row.addView(chip, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                    if (cIdx > 0) leftMargin = dp(activity, 7)
                })
            }
            if (rowItems.size < cols) {
                repeat(cols - rowItems.size) {
                    row.addView(View(activity), LinearLayout.LayoutParams(0, 1, 1f).apply { leftMargin = dp(activity, 7) })
                }
            }
            shell.body.addView(row, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                if (rIdx > 0) topMargin = dp(activity, 7)
            })
        }
        populateFooter(shell, activity, actions)
        shell.dialog.show()
        return shell.dialog
    }

    fun showSingleChoice(
        activity: Activity,
        style: Style,
        title: String,
        labels: List<String>,
        selectedIndex: Int,
        subtitle: String? = null,
        neutralText: String? = null,
        onNeutral: (() -> Unit)? = null,
        onSelect: (Int) -> Unit
    ): Dialog {
        val shell = buildShell(activity, style, title, subtitle)
        val p = shell.palette
        labels.forEachIndexed { idx, label ->
            val selected = idx == selectedIndex
            val row = LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                val bg = if (selected) p.accentSoft else p.card
                val stroke = if (selected) p.accentBorder else p.border
                background = pressable(activity, bg, p.cardPressed, 12, stroke)
                setPadding(dp(activity, 13), dp(activity, 11), dp(activity, 13), dp(activity, 11))
                setOnClickListener {
                    if (shell.dialog.isShowing) shell.dialog.dismiss()
                    onSelect(idx)
                }
            }
            val dot = View(activity).apply {
                background = if (selected) UiTheme.shape(activity, p.accent, 6, p.accentBorder)
                else UiTheme.shape(activity, p.bg, 6, p.border)
            }
            row.addView(dot, LinearLayout.LayoutParams(dp(activity, 12), dp(activity, 12)).apply {
                rightMargin = dp(activity, 10)
            })
            row.addView(TextView(activity).apply {
                text = label
                textSize = 14f
                typeface = if (selected) Typeface.DEFAULT_BOLD else Typeface.DEFAULT
                setTextColor(if (selected) p.primaryText else p.ink)
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            if (selected) {
                row.addView(TextView(activity).apply {
                    text = "✓"
                    textSize = 13.5f
                    typeface = Typeface.DEFAULT_BOLD
                    setTextColor(p.primaryText)
                })
            }
            shell.body.addView(row, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                if (idx > 0) topMargin = dp(activity, 7)
            })
        }
        val actions = ArrayList<DialogAction>()
        if (!neutralText.isNullOrBlank() && onNeutral != null) {
            actions += DialogAction(neutralText, dismissAfter = true) { onNeutral() }
        }
        actions += DialogAction("关闭")
        populateFooter(shell, activity, actions)
        shell.dialog.show()
        return shell.dialog
    }

    fun showMessage(
        activity: Activity,
        style: Style,
        title: String,
        message: String,
        positiveText: String = "知道了",
        onPositive: (() -> Unit)? = null,
        negativeText: String? = null,
        neutralText: String? = null,
        onNeutral: (() -> Unit)? = null,
        dangerPositive: Boolean = false,
        monospace: Boolean = false
    ): Dialog {
        val shell = buildShell(activity, style, title)
        val p = shell.palette
        val tv = TextView(activity).apply {
            text = message
            textSize = if (monospace) 11.5f else 13.5f
            if (monospace) typeface = Typeface.MONOSPACE
            setLineSpacing(dp(activity, 3).toFloat(), 1f)
            setTextColor(p.ink)
            setTextIsSelectable(true)
        }
        if (monospace) {
            val hScroll = HorizontalScrollView(activity).apply {
                addView(tv)
            }
            shell.body.addView(LinearLayout(activity).apply {
                background = UiTheme.shape(activity, p.card, 12, p.border)
                setPadding(dp(activity, 12), dp(activity, 10), dp(activity, 12), dp(activity, 10))
                addView(hScroll)
            })
        } else {
            shell.body.addView(tv)
        }
        val actions = ArrayList<DialogAction>()
        if (!neutralText.isNullOrBlank() && onNeutral != null) {
            actions += DialogAction(neutralText) { onNeutral() }
        }
        if (!negativeText.isNullOrBlank()) {
            actions += DialogAction(negativeText)
        }
        actions += DialogAction(positiveText, primary = !dangerPositive, danger = dangerPositive) { onPositive?.invoke() }
        populateFooter(shell, activity, actions)
        shell.dialog.show()
        return shell.dialog
    }

    fun showCustom(
        activity: Activity,
        style: Style,
        title: String,
        contentView: View,
        actions: List<DialogAction>,
        subtitle: String? = null,
        cancelable: Boolean = true
    ): Pair<Dialog, List<Button>> {
        val shell = buildShell(activity, style, title, subtitle, cancelable)
        shell.body.addView(contentView)
        val buttons = populateFooter(shell, activity, actions)
        shell.dialog.show()
        return shell.dialog to buttons
    }

    /** Clean pill toggle row replacing stock CheckBox in Neo-Chinese dialogs. */
    fun toggleRow(
        context: Context,
        style: Style,
        title: String,
        subtitle: String? = null,
        checked: Boolean,
        onChange: (Boolean) -> Unit
    ): View {
        val p = Palette(style)
        var state = checked
        lateinit var track: FrameLayout
        lateinit var knob: View
        val row = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = pressable(context, p.card, p.cardPressed, 12, p.border)
            setPadding(dp(context, 13), dp(context, 11), dp(context, 13), dp(context, 11))
        }
        val labels = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        labels.addView(TextView(context).apply {
            text = title
            textSize = 14f
            typeface = Typeface.DEFAULT_BOLD
            setTextColor(p.ink)
        })
        if (!subtitle.isNullOrBlank()) {
            labels.addView(TextView(context).apply {
                text = subtitle
                textSize = 11.5f
                setTextColor(p.muted)
                setPadding(0, dp(context, 2), 0, 0)
            })
        }
        row.addView(labels, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            rightMargin = dp(context, 10)
        })
        track = FrameLayout(context).apply { setPadding(dp(context, 3), dp(context, 3), dp(context, 3), dp(context, 3)) }
        knob = View(context)
        fun refresh() {
            track.background = UiTheme.shape(context, if (state) p.accentSoft else p.bg, 13, if (state) p.accentBorder else p.border)
            knob.background = UiTheme.shape(context, if (state) p.primaryText else p.muted, 10)
            val lp = knob.layoutParams as FrameLayout.LayoutParams
            lp.gravity = if (state) Gravity.END or Gravity.CENTER_VERTICAL else Gravity.START or Gravity.CENTER_VERTICAL
            knob.layoutParams = lp
        }
        track.addView(knob, FrameLayout.LayoutParams(dp(context, 20), dp(context, 20)))
        refresh()
        row.addView(track, LinearLayout.LayoutParams(dp(context, 46), dp(context, 26)))
        row.setOnClickListener {
            state = !state
            refresh()
            onChange(state)
        }
        return row
    }
}
