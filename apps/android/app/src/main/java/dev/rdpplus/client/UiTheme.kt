package dev.rdpplus.client

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.graphics.drawable.StateListDrawable

/** Design tokens and drawable factories shared by the dashboard, dialogs and session HUD.
 *  Palette: 青绿岩墨 (jade + ink) light workspace, 墨玉 (ink-jade) dark session chrome. */
object UiTheme {
    // ---------- Light workspace ----------
    val bg = Color.rgb(243, 247, 245)
    val railBg = Color.rgb(252, 253, 252)
    val surface = Color.rgb(255, 255, 255)
    val surfaceSoft = Color.rgb(240, 245, 242)
    val surfaceMuted = Color.rgb(232, 239, 235)
    val ink = Color.rgb(20, 32, 28)
    val inkSoft = Color.rgb(61, 79, 71)
    val muted = Color.rgb(110, 128, 121)
    val line = Color.rgb(226, 235, 230)
    val lineStrong = Color.rgb(208, 220, 214)
    val lineGold = Color.rgb(205, 220, 211)
    val brand = Color.rgb(17, 120, 105)
    val brandDeep = Color.rgb(9, 81, 70)
    val brandBright = Color.rgb(64, 173, 148)
    val brandWash = Color.rgb(226, 242, 236)
    val soft = Color.rgb(226, 242, 236)
    val softBorder = Color.rgb(188, 219, 207)
    val softer = Color.rgb(240, 247, 243)
    val success = Color.rgb(30, 155, 110)
    val successSoft = Color.rgb(226, 245, 236)
    val danger = Color.rgb(180, 68, 47)
    val dangerSoft = Color.rgb(251, 233, 228)
    val dangerBorder = Color.rgb(235, 195, 185)
    val gold = Color.rgb(176, 138, 80)
    val moonGold = Color.rgb(231, 206, 156)
    val disabled = Color.rgb(238, 243, 240)

    // Light viewer aliases kept for compatibility
    val viewerBg = surfaceSoft
    val viewerBar = surface
    val viewerButton = bg
    val viewerLine = line
    val viewerInk = ink
    val viewerMuted = muted

    // ---------- Ink-Jade session HUD ----------
    val hudBg = Color.argb(242, 18, 26, 24)              // #F2121A18
    val hudCard = Color.argb(228, 27, 38, 35)            // #E41B2623
    val hudCardPressed = Color.argb(242, 37, 52, 48)     // #F2253430
    val hudTileActive = Color.argb(242, 26, 98, 89)      // #F21A6259
    val hudTileActiveStroke = Color.argb(255, 92, 190, 172) // #5CBEAC
    val hudLine = Color.argb(46, 235, 228, 214)          // #2EEBE4D6 暖宣发丝线
    val hudInk = Color.rgb(246, 241, 230)                // #F6F1E6 暖象牙白
    val hudMuted = Color.rgb(157, 176, 170)              // #9DB0AA 青灰玉
    val hudScrim = Color.argb(120, 7, 12, 11)            // #78070C0B
    val hudHandleBg = Color.argb(216, 20, 30, 27)
    val hudHandleStroke = Color.argb(92, 235, 228, 214)
    val hudDangerBg = Color.argb(76, 186, 70, 52)
    val hudDangerBgPressed = Color.argb(118, 186, 70, 52)
    val hudDangerStroke = Color.argb(150, 230, 184, 174)
    val hudDangerText = Color.rgb(246, 184, 174)

    // ---------- Geometry ----------
    const val RADIUS_CARD = 22
    const val RADIUS_FIELD = 14
    const val RADIUS_TILE = 16
    const val RADIUS_BUTTON = 14
    const val RADIUS_CHIP = 12

    fun dp(context: Context, value: Int): Int =
        (value * context.resources.displayMetrics.density + .5f).toInt()

    fun serif(): Typeface = Typeface.create(Typeface.SERIF, Typeface.BOLD)

    fun sans(bold: Boolean = false, medium: Boolean = false): Typeface = Typeface.create(
        Typeface.SANS_SERIF,
        when {
            bold -> Typeface.BOLD
            medium -> Typeface.BOLD
            else -> Typeface.NORMAL
        }
    )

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
            intArrayOf(surface, Color.rgb(232, 242, 237), Color.rgb(219, 234, 227))
        ).apply {
            cornerRadius = dp(context, radiusDp).toFloat()
            setStroke(dp(context, 1), Color.rgb(210, 225, 217))
        }

    fun card(context: Context) = shape(context, surface, RADIUS_CARD, line)

    fun chip(context: Context, active: Boolean) =
        if (active) shape(context, brand, RADIUS_CHIP) else shape(context, surface, RADIUS_CHIP, line)

    fun navItemBackground(context: Context, active: Boolean) =
        if (active) ripple(
            context,
            shape(context, soft, RADIUS_CHIP, softBorder),
            RADIUS_CHIP,
            Color.argb(20, 17, 120, 105)
        )
        else ripple(context, shape(context, Color.TRANSPARENT, RADIUS_CHIP), RADIUS_CHIP, Color.argb(26, 20, 40, 34))

    /** Soft ripple over any static shape: the modern press feedback for every tappable surface. */
    fun ripple(context: Context, content: android.graphics.drawable.Drawable, radiusDp: Int, rippleColor: Int) =
        RippleDrawable(
            ColorStateList.valueOf(rippleColor),
            content,
            shape(context, Color.WHITE, radiusDp)
        )

    fun pressable(
        context: Context,
        normal: Int,
        pressed: Int,
        radiusDp: Int,
        strokeColor: Int? = null,
        rippleColor: Int = Color.argb(30, 20, 40, 34)
    ): android.graphics.drawable.Drawable =
        ripple(
            context,
            StateListDrawable().apply {
                addState(intArrayOf(android.R.attr.state_pressed), shape(context, pressed, radiusDp, strokeColor))
                addState(intArrayOf(), shape(context, normal, radiusDp, strokeColor))
            },
            radiusDp,
            rippleColor
        )

    fun dot(context: Context, color: Int, sizeDp: Int = 8, ringColor: Int? = null): GradientDrawable =
        shape(context, color, sizeDp / 2, ringColor, 2)

    fun hudButtonBackground(context: Context, danger: Boolean = false) =
        ripple(
            context,
            StateListDrawable().apply {
                addState(
                    intArrayOf(-android.R.attr.state_enabled),
                    shape(context, Color.argb(120, 29, 41, 39), 12, Color.argb(24, 235, 228, 214))
                )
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
            },
            12,
            Color.argb(46, 235, 228, 214)
        )

    fun hudButtonText(danger: Boolean = false) = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf(android.R.attr.state_selected), intArrayOf()),
        intArrayOf(Color.argb(115, 157, 176, 170), Color.rgb(252, 249, 242), if (danger) hudDangerText else hudInk)
    )

    // ---------- Stage chrome: light floating toolbar over the remote picture ----------
    val stageBar = Color.argb(247, 252, 253, 252)
    val stageBarSoft = Color.argb(238, 241, 246, 243)
    val stageInk = Color.rgb(22, 34, 30)
    val stageMuted = Color.rgb(101, 119, 111)
    val stageLine = Color.argb(40, 22, 42, 36)

    fun stageBarBackground(context: Context) = shape(context, stageBar, 18, line)

    fun stageChip(context: Context, bg: Int, border: Int? = null) = shape(context, bg, 10, border)

    /** Pill used by the session toolbar and the control center (kuku-style). */
    fun stagePillBackground(context: Context, primary: Boolean = false, danger: Boolean = false) =
        ripple(
            context,
            StateListDrawable().apply {
                addState(intArrayOf(-android.R.attr.state_enabled), shape(context, surfaceSoft, 17, line))
                addState(
                    intArrayOf(android.R.attr.state_pressed),
                    when {
                        primary -> shape(context, brandDeep, 17)
                        danger -> shape(context, Color.rgb(246, 219, 213), 17, dangerBorder)
                        else -> shape(context, brandWash, 17, softBorder)
                    }
                )
                addState(
                    intArrayOf(android.R.attr.state_selected),
                    shape(context, brand, 17, brandDeep)
                )
                addState(
                    intArrayOf(),
                    when {
                        primary -> shape(context, brand, 17)
                        danger -> shape(context, dangerSoft, 17, dangerBorder)
                        else -> shape(context, surface, 17, lineStrong)
                    }
                )
            },
            17,
            Color.argb(28, 20, 40, 34)
        )

    fun stagePillText(primary: Boolean = false, danger: Boolean = false) = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf(android.R.attr.state_selected), intArrayOf()),
        intArrayOf(
            Color.rgb(168, 182, 176),
            Color.WHITE,
            when {
                primary -> Color.WHITE
                danger -> UiTheme.danger
                else -> ink
            }
        )
    )

    fun buttonBackground(context: Context, primary: Boolean, danger: Boolean = false) =
        ripple(
            context,
            StateListDrawable().apply {
                addState(intArrayOf(-android.R.attr.state_enabled), shape(context, disabled, RADIUS_BUTTON, line))
                addState(
                    intArrayOf(android.R.attr.state_pressed),
                    shape(context, if (primary) brandDeep else if (danger) Color.rgb(243, 219, 213) else surfaceMuted, RADIUS_BUTTON)
                )
                addState(
                    intArrayOf(),
                    when {
                        primary -> gradient(context, Color.rgb(28, 134, 116), brandDeep, RADIUS_BUTTON)
                        danger -> shape(context, dangerSoft, RADIUS_BUTTON, dangerBorder)
                        else -> shape(context, surface, RADIUS_BUTTON, line)
                    }
                )
            },
            RADIUS_BUTTON,
            if (primary) Color.argb(64, 255, 255, 255) else Color.argb(30, 20, 40, 34)
        )

    fun buttonText(primary: Boolean, danger: Boolean = false) = ColorStateList(
        arrayOf(intArrayOf(-android.R.attr.state_enabled), intArrayOf()),
        intArrayOf(muted, if (primary) Color.rgb(253, 252, 248) else if (danger) UiTheme.danger else ink)
    )
}
