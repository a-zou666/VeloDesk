package dev.rdpplus.client

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable

/** Shared RDPPlus Neo-Chinese Xuan-Paper & Qinglü design tokens + Ink-Jade Lacquer remote HUD. */
object UiTheme {
    // Xuan Paper & Mineral Qinglü Workspace Palette
    val bg = Color.rgb(246, 241, 231)          // #F6F1E7 温润宣纸
    val railBg = Color.rgb(250, 246, 237)      // #FAF6ED 素绢导航栏
    val surface = Color.rgb(252, 249, 242)     // #FCF9F2 素笺卡片
    val surfaceSoft = Color.rgb(243, 237, 224) // #F3EDE0 仿古羊皮卷行底
    val ink = Color.rgb(30, 38, 35)            // #1E2623 松烟墨
    val inkSoft = Color.rgb(71, 84, 79)        // #47544F 淡墨
    val muted = Color.rgb(122, 133, 126)       // #7A857E 青灰墨
    val line = Color.rgb(223, 213, 195)        // #DFD5C3 暖绢分隔线
    val lineGold = Color.rgb(216, 199, 168)    // #D8C7A8 鎏金边线
    val brand = Color.rgb(29, 107, 98)         // #1D6B62 石青青绿
    val brandDeep = Color.rgb(20, 79, 73)      // #144F49 深黛青
    val brandBright = Color.rgb(44, 139, 126)  // #2C8B7E 亮石青
    val soft = Color.rgb(228, 240, 235)        // #E4F0EB 淡青绿洗底
    val softBorder = Color.rgb(200, 221, 212)  // #C8DDD4 玉雾描边
    val softer = Color.rgb(244, 240, 228)      // #F4F0E4 暖宣提示底
    val success = Color.rgb(31, 138, 101)      // #1F8A65 翠玉在线绿
    val successSoft = Color.rgb(228, 240, 235) // #E4F0EB
    val danger = Color.rgb(184, 66, 49)        // #B84231 朱砂印红
    val dangerSoft = Color.rgb(247, 230, 226)  // #F7E6E2 淡朱砂
    val dangerBorder = Color.rgb(230, 184, 174)// #E6B8AE
    val gold = Color.rgb(176, 139, 79)         // #B08B4F 古铜鎏金
    val moonGold = Color.rgb(231, 206, 156)    // #E7CE9C 暖金月晕
    val disabled = Color.rgb(236, 230, 218)    // #ECE6DA

    // Light viewer aliases kept for compatibility
    val viewerBg = surfaceSoft
    val viewerBar = surface
    val viewerButton = bg
    val viewerLine = line
    val viewerInk = ink
    val viewerMuted = muted

    // Ink-Jade Lacquer HUD tokens for Remote Session overlays
    val hudBg = Color.argb(240, 19, 27, 26)              // #F0131B1A
    val hudCard = Color.argb(226, 29, 41, 39)            // #E21D2927
    val hudCardPressed = Color.argb(240, 38, 54, 52)     // #F0263634
    val hudTileActive = Color.argb(240, 29, 107, 98)     // #F01D6B62
    val hudTileActiveStroke = Color.argb(255, 86, 184, 168) // #56B8A8
    val hudLine = Color.argb(48, 235, 228, 214)          // #30EBE4D6 暖宣发丝线
    val hudInk = Color.rgb(244, 239, 228)                // #F4EFE4 暖象牙白
    val hudMuted = Color.rgb(158, 173, 170)              // #9EADAA 青灰玉
    val hudScrim = Color.argb(112, 8, 13, 12)            // #70080D0C
    val hudHandleBg = Color.argb(202, 19, 27, 26)
    val hudHandleStroke = Color.argb(88, 235, 228, 214)
    val hudDangerBg = Color.argb(74, 184, 66, 49)
    val hudDangerBgPressed = Color.argb(112, 184, 66, 49)
    val hudDangerStroke = Color.argb(148, 230, 184, 174)
    val hudDangerText = Color.rgb(246, 184, 174)

    fun dp(context: Context, value: Int): Int =
        (value * context.resources.displayMetrics.density + .5f).toInt()

    fun shape(context: Context, color: Int, radiusDp: Int, strokeColor: Int? = null, strokeDp: Int = 1) =
        GradientDrawable().apply {
            setColor(color)
            cornerRadius = dp(context, radiusDp).toFloat()
            if (strokeColor != null) setStroke(dp(context, strokeDp), strokeColor)
        }

    fun shapeCorners(
        context: Context,
        color: Int,
        tlDp: Int,
        trDp: Int,
        brDp: Int,
        blDp: Int,
        strokeColor: Int? = null,
        strokeDp: Int = 1
    ) = GradientDrawable().apply {
        setColor(color)
        val tl = dp(context, tlDp).toFloat()
        val tr = dp(context, trDp).toFloat()
        val br = dp(context, brDp).toFloat()
        val bl = dp(context, blDp).toFloat()
        cornerRadii = floatArrayOf(tl, tl, tr, tr, br, br, bl, bl)
        if (strokeColor != null) setStroke(dp(context, strokeDp), strokeColor)
    }

    fun gradient(context: Context, from: Int, to: Int, radiusDp: Int) =
        GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(from, to)).apply {
            cornerRadius = dp(context, radiusDp).toFloat()
        }

    fun bannerGradient(context: Context, radiusDp: Int) =
        GradientDrawable(
            GradientDrawable.Orientation.LEFT_RIGHT,
            intArrayOf(surface, Color.rgb(233, 242, 237), Color.rgb(221, 235, 228))
        ).apply {
            cornerRadius = dp(context, radiusDp).toFloat()
            setStroke(dp(context, 1), Color.rgb(211, 225, 217))
        }

    fun card(context: Context) = shape(context, surface, 18, line)

    fun chip(context: Context, active: Boolean) =
        if (active) shape(context, brand, 10) else shape(context, surface, 10, line)

    fun navItemBackground(context: Context, active: Boolean) =
        if (active) shape(context, soft, 12, softBorder)
        else shape(context, Color.TRANSPARENT, 12)

    fun hudButtonBackground(context: Context, danger: Boolean = false) =
        StateListDrawable().apply {
            addState(intArrayOf(-android.R.attr.state_enabled), shape(context, Color.argb(120, 29, 41, 39), 12, Color.argb(24, 235, 228, 214)))
            addState(intArrayOf(android.R.attr.state_selected), shape(context, hudTileActive, 12, hudTileActiveStroke))
            addState(
                intArrayOf(android.R.attr.state_pressed),
                if (danger) shape(context, hudDangerBgPressed, 12, hudDangerStroke)
                else shape(context, hudCardPressed, 12, Color.argb(96, 235, 228, 214))
            )
            addState(
                intArrayOf(),
                if (danger) shape(context, hudDangerBg, 12, hudDangerStroke)
                else shape(context, hudCard, 12, hudLine)
            )
        }

    fun hudButtonText(danger: Boolean = false) = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf(android.R.attr.state_selected), intArrayOf()),
        intArrayOf(Color.argb(115, 158, 173, 170), Color.rgb(252, 249, 242), if (danger) hudDangerText else hudInk)
    )

    fun buttonBackground(context: Context, primary: Boolean, danger: Boolean = false) =
        StateListDrawable().apply {
            addState(intArrayOf(-android.R.attr.state_enabled), shape(context, disabled, 12, line))
            addState(
                intArrayOf(android.R.attr.state_pressed),
                shape(context, if (primary) brandDeep else if (danger) Color.rgb(242, 217, 212) else surfaceSoft, 12)
            )
            addState(
                intArrayOf(),
                when {
                    primary -> gradient(context, Color.rgb(33, 120, 110), brandDeep, 12)
                    danger -> shape(context, dangerSoft, 12, dangerBorder)
                    else -> shape(context, surface, 12, line)
                }
            )
        }

    fun buttonText(primary: Boolean, danger: Boolean = false) = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf()),
        intArrayOf(muted, if (primary) Color.rgb(252, 249, 242) else if (danger) UiTheme.danger else ink)
    )
}
