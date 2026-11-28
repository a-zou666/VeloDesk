package dev.rdpplus.client

import android.content.Context
import android.graphics.*
import android.view.View

/** Cinnabar Chinese Seal Stamp ("远") with fine cream inner border. */
class CinnabarSealView @JvmOverloads constructor(
    context: Context,
    private val sizeDp: Int = 38
) : View(context) {
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = UiTheme.danger
        style = Paint.Style.FILL
    }
    private val innerStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.argb(190, 247, 230, 226)
        style = Paint.Style.STROKE
        strokeWidth = UiTheme.dp(context, 1).toFloat().coerceAtLeast(1.5f)
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = UiTheme.surface
        typeface = Typeface.SERIF
        isFakeBoldText = true
        textAlign = Paint.Align.CENTER
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val px = UiTheme.dp(context, sizeDp)
        setMeasuredDimension(px, px)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val w = width.toFloat()
        val h = height.toFloat()
        val r = w * 0.25f
        val rect = RectF(0f, 0f, w, h)
        canvas.drawRoundRect(rect, r, r, fillPaint)
        val inset = w * 0.09f
        val innerRect = RectF(inset, inset, w - inset, h - inset)
        canvas.drawRoundRect(innerRect, r * 0.72f, r * 0.72f, innerStroke)
        textPaint.textSize = h * 0.50f
        val fm = textPaint.fontMetrics
        val baseline = h / 2f - (fm.ascent + fm.descent) / 2f
        canvas.drawText("远", w / 2f, baseline, textPaint)
    }
}

/** Layered translucent mineral Qinglü mountain ridges + warm antique gold moon. */
class QingluLandscapeView @JvmOverloads constructor(
    context: Context,
    private val showMoon: Boolean = true,
    private val cornerRadiusDp: Int = 16
) : View(context) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val clipPath = Path()
    private val clipRect = RectF()
    private val ridge1 = Path()
    private val ridge2 = Path()
    private val ridge3 = Path()

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return

        val radius = UiTheme.dp(context, cornerRadiusDp).toFloat()
        clipRect.set(0f, 0f, w, h)
        clipPath.reset()
        clipPath.addRoundRect(clipRect, radius, radius, Path.Direction.CW)
        canvas.save()
        canvas.clipPath(clipPath)

        if (showMoon) {
            paint.color = Color.argb(190, 231, 206, 156)
            canvas.drawCircle(w * 0.86f, h * 0.28f, minOf(w, h) * 0.17f, paint)
        }

        // Far ridge
        ridge1.reset()
        ridge1.moveTo(0f, h)
        ridge1.lineTo(0f, h * 0.64f)
        ridge1.quadTo(w * 0.18f, h * 0.26f, w * 0.38f, h * 0.60f)
        ridge1.quadTo(w * 0.58f, h * 0.90f, w * 0.78f, h * 0.30f)
        ridge1.quadTo(w * 0.90f, h * 0.08f, w, h * 0.46f)
        ridge1.lineTo(w, h)
        ridge1.close()
        paint.color = Color.argb(210, 207, 227, 218)
        canvas.drawPath(ridge1, paint)

        // Mid ridge
        ridge2.reset()
        ridge2.moveTo(0f, h)
        ridge2.lineTo(0f, h * 0.74f)
        ridge2.quadTo(w * 0.28f, h * 0.42f, w * 0.52f, h * 0.68f)
        ridge2.quadTo(w * 0.76f, h * 0.92f, w, h * 0.50f)
        ridge2.lineTo(w, h)
        ridge2.close()
        paint.color = Color.argb(215, 178, 209, 196)
        canvas.drawPath(ridge2, paint)

        // Near mist ridge
        ridge3.reset()
        ridge3.moveTo(w * 0.18f, h)
        ridge3.quadTo(w * 0.45f, h * 0.54f, w * 0.72f, h * 0.76f)
        ridge3.quadTo(w * 0.88f, h * 0.88f, w, h * 0.68f)
        ridge3.lineTo(w, h)
        ridge3.close()
        paint.color = Color.argb(150, 141, 185, 170)
        canvas.drawPath(ridge3, paint)

        canvas.restore()
    }
}
