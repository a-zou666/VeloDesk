package dev.rdpplus.client

import android.content.Context
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.widget.Button
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.TextView

/** PC scan-code keyboard. Windows' selected input method handles composition. */
class RemoteKeyboard(context: Context) : LinearLayout(context) {
    var onKey: (IntArray) -> Unit = {}
    var onClose: () -> Unit = {}
    private val modifiers = linkedSetOf<Int>()
    private val modifierButtons = mutableMapOf<Int, Button>()
    private var contentWidth = 1
    // HorizontalScrollView otherwise measures even a fixed-width child with an
    // UNSPECIFIED width; the function-key strip would widen every letter row.
    private val rows = object : LinearLayout(context) {
        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
            super.onMeasure(MeasureSpec.makeMeasureSpec(contentWidth, MeasureSpec.EXACTLY), heightMeasureSpec)
        }
    }.apply { orientation = VERTICAL }
    private val keyScroll = HorizontalScrollView(context).apply { isHorizontalScrollBarEnabled = false; addView(rows) }

    init {
        orientation = VERTICAL
        setPadding(dp(6), dp(4), dp(6), dp(6))
        setBackgroundColor(UiTheme.viewerBar)
        val heading = LinearLayout(context).apply { gravity = Gravity.CENTER_VERTICAL }
        heading.addView(TextView(context).apply {
            text = "电脑键盘"; textSize = 12f; setTextColor(UiTheme.viewerMuted)
            setPadding(dp(6), 0, 0, 0)
        }, LayoutParams(0, -1, 1f))
        heading.addView(makeButton("收起键盘") { onClose() }, LayoutParams(dp(86), -1))
        addView(heading)
        val functions = LinearLayout(context)
        listOf("Esc" to 0x01, *(1..12).map { "F$it" to if (it <= 10) 0x3a + it else 0x57 + it - 11 }.toTypedArray(),
            "Home" to 0x147, "End" to 0x14f, "PgUp" to 0x149, "PgDn" to 0x151, "Del" to 0x153).forEach { (label, scan) ->
            functions.addView(makeButton(label) { tap(scan) }, LayoutParams(dp(49), dp(38)).apply { setMargins(dp(2), dp(2), dp(2), dp(2)) })
        }
        rows.addView(HorizontalScrollView(context).apply { isHorizontalScrollBarEnabled = false; addView(functions) })
        addView(keyScroll, LayoutParams(-1, 0, 1f))
        row(listOf("`" to 0x29, "1" to 2, "2" to 3, "3" to 4, "4" to 5, "5" to 6, "6" to 7, "7" to 8, "8" to 9, "9" to 10, "0" to 11, "-" to 12, "=" to 13, "⌫" to 14))
        row(listOf("Tab" to 15, "Q" to 16, "W" to 17, "E" to 18, "R" to 19, "T" to 20, "Y" to 21, "U" to 22, "I" to 23, "O" to 24, "P" to 25, "[" to 26, "]" to 27, "\\" to 43))
        row(listOf("Caps" to 58, "A" to 30, "S" to 31, "D" to 32, "F" to 33, "G" to 34, "H" to 35, "J" to 36, "K" to 37, "L" to 38, ";" to 39, "'" to 40, "Enter" to 28))
        row(listOf("Shift" to 42, "Z" to 44, "X" to 45, "C" to 46, "V" to 47, "B" to 48, "N" to 49, "M" to 50, "," to 51, "." to 52, "/" to 53, "↑" to 0x148))
        row(listOf("Ctrl" to 29, "Win" to 0x15b, "Alt" to 56, "空格" to 57, "←" to 0x14b, "↓" to 0x150, "→" to 0x14d))
    }

    private fun row(keys: List<Pair<String, Int>>) {
        val row = LinearLayout(context)
        for ((label, scan) in keys) {
            val button = makeButton(label) {
                if (scan in MODIFIERS) {
                    if (!modifiers.add(scan)) modifiers.remove(scan)
                    updateModifiers()
                } else tap(scan)
            }
            if (scan in MODIFIERS) modifierButtons[scan] = button
            val weight = when (label) { "空格" -> 4f; "Enter", "Shift", "Caps", "Tab" -> 1.4f; else -> 1f }
            row.addView(button, LayoutParams(0, dp(40), weight).apply { setMargins(dp(2), dp(2), dp(2), dp(2)) })
        }
        rows.addView(row, LayoutParams(-1, -2))
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val availableWidth = (MeasureSpec.getSize(widthMeasureSpec) - paddingLeft - paddingRight).coerceAtLeast(1)
        contentWidth = maxOf(availableWidth, dp(600))
        val height = (MeasureSpec.getSize(heightMeasureSpec) - paddingTop - paddingBottom).coerceAtLeast(1)
        val headingHeight = dp(48)
        if (getChildAt(0).layoutParams.height != headingHeight) getChildAt(0).layoutParams = getChildAt(0).layoutParams.apply { this.height = headingHeight }
        val rowHeight = ((height - headingHeight) / 6).coerceAtLeast(1)
        for (i in 0 until rows.childCount) {
            val row = rows.getChildAt(i)
            if (row.layoutParams.height != rowHeight) row.layoutParams = row.layoutParams.apply { this.height = rowHeight }
            val buttons = if (row is HorizontalScrollView) row.getChildAt(0) as LinearLayout else row as LinearLayout
            for (j in 0 until buttons.childCount) {
                val button = buttons.getChildAt(j)
                val buttonHeight = (rowHeight - dp(4)).coerceAtLeast(dp(48))
                if (button.layoutParams.height != buttonHeight) button.layoutParams = button.layoutParams.apply { this.height = buttonHeight }
            }
        }
        super.onMeasure(widthMeasureSpec, heightMeasureSpec)
    }

    private fun tap(scan: Int) {
        val chord = (modifiers + scan).toIntArray()
        clearModifiers()
        onKey(chord)
    }

    fun clearModifiers() { modifiers.clear(); updateModifiers() }
    private fun updateModifiers() {
        modifierButtons.forEach { (scan, button) ->
            button.isSelected = scan in modifiers
            button.setTextColor(if (button.isSelected) Color.WHITE else UiTheme.viewerInk)
            button.contentDescription = "${button.text}，${if (button.isSelected) "已选中，下一个按键后释放" else "未选中"}"
        }
    }
    private fun makeButton(label: String, action: () -> Unit) = Button(context).apply {
        text = label; isAllCaps = false; textSize = 12f; setTextColor(UiTheme.viewerInk)
        minWidth = 0; minimumWidth = 0; minHeight = 0; minimumHeight = 0
        setPadding(0, 0, 0, 0); isFocusable = false; stateListAnimator = null
        background = android.graphics.drawable.StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_selected), keyShape(UiTheme.brand))
            addState(intArrayOf(android.R.attr.state_pressed), keyShape(UiTheme.soft))
            addState(intArrayOf(), keyShape(UiTheme.viewerButton))
        }
        contentDescription = "电脑按键 $label"
        setOnClickListener { action() }
    }
    private fun keyShape(color: Int) = GradientDrawable().apply { setColor(color); cornerRadius = dp(6).toFloat() }
    private fun dp(value: Int) = (value * resources.displayMetrics.density + .5f).toInt()
    companion object { private val MODIFIERS = setOf(29, 42, 56, 0x15b) }
}
