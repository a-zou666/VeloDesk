package dev.rdpplus.client

import android.content.Context
import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PixelFormat
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.drawable.Drawable
import android.view.View

/** Hand-drawn 24-unit glyphs: no bitmap assets, crisp at every density, tintable. */
enum class Glyph {
    DEVICE, BOLT, REFRESH, USER, CHEVRON, PLUS, SHIELD, KEYBOARD, MOUSE,
    INFO, UPLOAD, SLIDERS, POWER, CLOCK, COPY, LOCK, QR, MORE, CHECK, EXPAND, MENU
}

private val arcRect = RectF()

/** Draws [glyph] centred on (cx, cy) inside a square of [size] px. */
fun drawGlyph(canvas: Canvas, glyph: Glyph, cx: Float, cy: Float, size: Float, paint: Paint, strokePx: Float) {
    if (size <= 0f) return
    val scale = size / 24f
    canvas.save()
    canvas.translate(cx - size / 2f, cy - size / 2f)
    canvas.scale(scale, scale)
    paint.style = Paint.Style.STROKE
    paint.strokeCap = Paint.Cap.ROUND
    paint.strokeJoin = Paint.Join.ROUND
    paint.strokeWidth = (strokePx / scale).coerceAtLeast(.2f)
    when (glyph) {
        Glyph.DEVICE -> {
            canvas.drawRoundRect(3f, 4.5f, 21f, 16.5f, 2.6f, 2.6f, paint)
            canvas.drawLine(12f, 16.5f, 12f, 19.6f, paint)
            canvas.drawLine(8.4f, 20.2f, 15.6f, 20.2f, paint)
        }
        Glyph.BOLT -> {
            val path = Path().apply {
                moveTo(13.4f, 2.4f); lineTo(4.8f, 13.6f); lineTo(10.3f, 13.6f)
                lineTo(9.2f, 21.6f); lineTo(19.2f, 10.2f); lineTo(12.6f, 10.2f); close()
            }
            canvas.drawPath(path, paint)
        }
        Glyph.REFRESH -> {
            arcRect.set(4f, 4f, 20f, 20f)
            canvas.drawArc(arcRect, -62f, 292f, false, paint)
            canvas.drawLine(16.6f, 1.9f, 17.1f, 6.1f, paint)
            canvas.drawLine(16.6f, 1.9f, 12.5f, 2.7f, paint)
        }
        Glyph.USER -> {
            canvas.drawCircle(12f, 8.1f, 3.7f, paint)
            val body = Path().apply {
                moveTo(4.6f, 20.6f)
                cubicTo(4.9f, 15.9f, 8.1f, 13.4f, 12f, 13.4f)
                cubicTo(15.9f, 13.4f, 19.1f, 15.9f, 19.4f, 20.6f)
            }
            canvas.drawPath(body, paint)
        }
        Glyph.CHEVRON -> {
            canvas.drawLine(9.5f, 5.5f, 16f, 12f, paint)
            canvas.drawLine(16f, 12f, 9.5f, 18.5f, paint)
        }
        Glyph.PLUS -> {
            canvas.drawLine(12f, 5f, 12f, 19f, paint)
            canvas.drawLine(5f, 12f, 19f, 12f, paint)
        }
        Glyph.SHIELD -> {
            val path = Path().apply {
                moveTo(12f, 2.8f); lineTo(19.8f, 6f); lineTo(19.8f, 12f)
                cubicTo(19.8f, 16.9f, 16.6f, 20.2f, 12f, 21.4f)
                cubicTo(7.4f, 20.2f, 4.2f, 16.9f, 4.2f, 12f)
                lineTo(4.2f, 6f); close()
            }
            canvas.drawPath(path, paint)
        }
        Glyph.KEYBOARD -> {
            canvas.drawRoundRect(2.4f, 6f, 21.6f, 18f, 2.6f, 2.6f, paint)
            paint.style = Paint.Style.FILL
            for (row in 0..1) for (col in 0..3) {
                canvas.drawCircle(6f + col * 4f, 10f + row * 3.2f, .85f, paint)
            }
            paint.style = Paint.Style.STROKE
            canvas.drawLine(8f, 15f, 16f, 15f, paint)
        }
        Glyph.MOUSE -> {
            canvas.drawRoundRect(6.6f, 2.6f, 17.4f, 21.4f, 5.4f, 5.4f, paint)
            canvas.drawLine(12f, 6.4f, 12f, 10.4f, paint)
        }
        Glyph.INFO -> {
            canvas.drawCircle(12f, 12f, 8.6f, paint)
            canvas.drawLine(12f, 11.2f, 12f, 16.4f, paint)
            paint.style = Paint.Style.FILL
            canvas.drawCircle(12f, 7.9f, 1f, paint)
        }
        Glyph.UPLOAD -> {
            canvas.drawLine(12f, 15.6f, 12f, 3.6f, paint)
            canvas.drawLine(7.6f, 8f, 12f, 3.6f, paint)
            canvas.drawLine(16.4f, 8f, 12f, 3.6f, paint)
            val tray = Path().apply {
                moveTo(4.4f, 14.4f); lineTo(4.4f, 19.2f)
                cubicTo(4.4f, 20.3f, 5.2f, 20.8f, 6.2f, 20.8f)
                lineTo(17.8f, 20.8f)
                cubicTo(18.8f, 20.8f, 19.6f, 20.3f, 19.6f, 19.2f)
                lineTo(19.6f, 14.4f)
            }
            canvas.drawPath(tray, paint)
        }
        Glyph.SLIDERS -> {
            canvas.drawLine(3.4f, 8f, 20.6f, 8f, paint)
            canvas.drawLine(3.4f, 16f, 20.6f, 16f, paint)
            paint.style = Paint.Style.FILL
            canvas.drawCircle(9f, 8f, 2.3f, paint)
            canvas.drawCircle(15.4f, 16f, 2.3f, paint)
        }
        Glyph.POWER -> {
            arcRect.set(4.2f, 4.2f, 19.8f, 19.8f)
            canvas.drawArc(arcRect, -58f, 296f, false, paint)
            canvas.drawLine(12f, 2.6f, 12f, 11.4f, paint)
        }
        Glyph.CLOCK -> {
            canvas.drawCircle(12f, 12f, 8.6f, paint)
            canvas.drawLine(12f, 7f, 12f, 12.4f, paint)
            canvas.drawLine(12f, 12.4f, 15.6f, 14.4f, paint)
        }
        Glyph.COPY -> {
            canvas.drawRoundRect(3.6f, 3.6f, 14.4f, 14.4f, 2.6f, 2.6f, paint)
            val back = Path().apply {
                moveTo(9.2f, 17.4f); lineTo(18.2f, 17.4f)
                cubicTo(19.4f, 17.4f, 20.4f, 16.4f, 20.4f, 15.2f)
                lineTo(20.4f, 8.6f)
            }
            canvas.drawPath(back, paint)
        }
        Glyph.LOCK -> {
            canvas.drawRoundRect(4.6f, 10.4f, 19.4f, 21.2f, 3f, 3f, paint)
            val shackle = Path().apply {
                moveTo(7.8f, 10.4f); lineTo(7.8f, 7.6f)
                cubicTo(7.8f, 4.4f, 16.2f, 4.4f, 16.2f, 7.6f)
                lineTo(16.2f, 10.4f)
            }
            canvas.drawPath(shackle, paint)
        }
        Glyph.QR -> {
            canvas.drawRoundRect(2.8f, 2.8f, 9.2f, 9.2f, 1.6f, 1.6f, paint)
            canvas.drawRoundRect(14.8f, 2.8f, 21.2f, 9.2f, 1.6f, 1.6f, paint)
            canvas.drawRoundRect(2.8f, 14.8f, 9.2f, 21.2f, 1.6f, 1.6f, paint)
            canvas.drawLine(14.8f, 14.8f, 21.2f, 14.8f, paint)
            canvas.drawLine(21.2f, 14.8f, 21.2f, 21.2f, paint)
            canvas.drawLine(14.8f, 21.2f, 21.2f, 21.2f, paint)
            canvas.drawLine(14.8f, 17.8f, 18f, 17.8f, paint)
        }
        Glyph.MORE -> {
            paint.style = Paint.Style.FILL
            canvas.drawCircle(5.4f, 12f, 1.7f, paint)
            canvas.drawCircle(12f, 12f, 1.7f, paint)
            canvas.drawCircle(18.6f, 12f, 1.7f, paint)
        }
        Glyph.CHECK -> {
            canvas.drawLine(5f, 12.6f, 10f, 17.4f, paint)
            canvas.drawLine(10f, 17.4f, 19.2f, 6.8f, paint)
        }
        Glyph.EXPAND -> {
            canvas.drawLine(3.6f, 9.4f, 3.6f, 3.6f, paint)
            canvas.drawLine(3.6f, 3.6f, 9.4f, 3.6f, paint)
            canvas.drawLine(14.6f, 3.6f, 20.4f, 3.6f, paint)
            canvas.drawLine(20.4f, 3.6f, 20.4f, 9.4f, paint)
            canvas.drawLine(20.4f, 14.6f, 20.4f, 20.4f, paint)
            canvas.drawLine(20.4f, 20.4f, 14.6f, 20.4f, paint)
            canvas.drawLine(9.4f, 20.4f, 3.6f, 20.4f, paint)
            canvas.drawLine(3.6f, 20.4f, 3.6f, 14.6f, paint)
        }
        Glyph.MENU -> {
            canvas.drawLine(3.6f, 7f, 20.4f, 7f, paint)
            canvas.drawLine(3.6f, 12f, 20.4f, 12f, paint)
            canvas.drawLine(3.6f, 17f, 14.4f, 17f, paint)
        }
    }
    canvas.restore()
}

/** A tinted glyph that can be used as a compound drawable on text buttons. */
class GlyphDrawable(
    context: Context,
    val glyph: Glyph,
    tintColor: Int,
    sizeDp: Int = 20,
    private val strokeRatio: Float = .085f
) : Drawable() {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = tintColor }
    private val px = UiTheme.dp(context, sizeDp)

    var tintColor: Int = tintColor
        set(value) {
            field = value
            paint.color = value
            invalidateSelf()
        }

    override fun draw(canvas: Canvas) {
        val bounds: Rect = bounds
        val size = minOf(bounds.width(), bounds.height()).toFloat()
        if (size <= 0f) return
        drawGlyph(
            canvas, glyph,
            bounds.exactCenterX(), bounds.exactCenterY(),
            size, paint, size * strokeRatio
        )
    }

    override fun setAlpha(alpha: Int) { paint.alpha = alpha }
    override fun setColorFilter(colorFilter: ColorFilter?) { paint.colorFilter = colorFilter }
    @Deprecated("Deprecated in Java")
    override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
    override fun getIntrinsicWidth(): Int = px
    override fun getIntrinsicHeight(): Int = px
}

/** Standalone glyph view; tint and glyph are mutable for state changes. */
class IconView(
    context: Context,
    glyph: Glyph,
    tintColor: Int,
    private val sizeDp: Int = 20,
    private val strokeRatio: Float = .085f
) : View(context) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = tintColor }
    var glyph: Glyph = glyph
        set(value) { field = value; invalidate() }
    var tintColor: Int = tintColor
        set(value) { field = value; paint.color = value; invalidate() }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val px = UiTheme.dp(context, sizeDp)
        setMeasuredDimension(px, px)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val size = minOf(width, height).toFloat()
        drawGlyph(canvas, glyph, width / 2f, height / 2f, size, paint, size * strokeRatio)
    }
}

/** Rounded glyph tile used by device rows and setting lists. */
fun glyphTile(
    context: Context,
    glyph: Glyph,
    tintColor: Int,
    fill: Int,
    sizeDp: Int = 40,
    iconDp: Int = 20,
    strokeColor: Int? = null
): android.widget.FrameLayout = android.widget.FrameLayout(context).apply {
    background = UiTheme.shape(context, fill, UiTheme.RADIUS_CHIP + 2, strokeColor)
    minimumWidth = UiTheme.dp(context, sizeDp)
    minimumHeight = UiTheme.dp(context, sizeDp)
    addView(
        IconView(context, glyph, tintColor, iconDp),
        android.widget.FrameLayout.LayoutParams(
            UiTheme.dp(context, iconDp),
            UiTheme.dp(context, iconDp),
            android.view.Gravity.CENTER
        )
    )
}
