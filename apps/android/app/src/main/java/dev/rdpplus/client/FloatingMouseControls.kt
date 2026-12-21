package dev.rdpplus.client

import android.app.Activity
import android.graphics.*
import android.view.*
import android.widget.FrameLayout
import android.widget.LinearLayout
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

/** Pure math & positioning helpers for the floating virtual mouse dock (kuku-style mouse shell). */
object FloatingMouseMath {
    const val BASE_WIDTH_DP = 112
    const val BASE_HEIGHT_DP = 128
    const val BODY_WIDTH_DP = 104
    const val BODY_HEIGHT_DP = 120
    const val BODY_INSET_DP = 4
    const val HANDLE_HEIGHT_DP = 60
    const val WINDOWS_WHEEL_DELTA = 120
    const val DEFAULT_PX_PER_NOTCH_DP = 18f

    data class Bounds(val minX: Int, val maxX: Int, val minY: Int, val maxY: Int)

    fun safeBounds(
        availW: Int,
        availH: Int,
        widthPx: Int,
        heightPx: Int,
        marginPx: Int,
        keyboardOcclusionPx: Int
    ): Bounds {
        val minX = marginPx.coerceAtMost((availW - widthPx).coerceAtLeast(0))
        val maxX = (availW - widthPx - marginPx).coerceAtLeast(minX)
        val minY = marginPx.coerceAtMost((availH - heightPx).coerceAtLeast(0))
        val maxY = (availH - keyboardOcclusionPx - heightPx - marginPx).coerceAtLeast(minY)
        return Bounds(minX, maxX, minY, maxY)
    }

    fun positionFromRatio(
        ratioX: Float,
        ratioY: Float,
        bounds: Bounds
    ): Pair<Int, Int> {
        val rx = ratioX.coerceIn(0f, 1f)
        val ry = ratioY.coerceIn(0f, 1f)
        val x = (bounds.minX + rx * (bounds.maxX - bounds.minX)).roundToInt()
            .coerceIn(bounds.minX, bounds.maxX)
        val y = (bounds.minY + ry * (bounds.maxY - bounds.minY)).roundToInt()
            .coerceIn(bounds.minY, bounds.maxY)
        return x to y
    }

    fun ratioFromPosition(left: Int, top: Int, bounds: Bounds): Pair<Float, Float> {
        val spanX = (bounds.maxX - bounds.minX).coerceAtLeast(1)
        val spanY = (bounds.maxY - bounds.minY).coerceAtLeast(1)
        val rx = ((left - bounds.minX).toFloat() / spanX).coerceIn(0f, 1f)
        val ry = ((top - bounds.minY).toFloat() / spanY).coerceIn(0f, 1f)
        return rx to ry
    }
}

/** Accumulates vertical finger drag on the virtual wheel into Windows MOUSEEVENTF_WHEEL units. */
class WheelAccumulator(private val pxPerNotch: Float) {
    private var remainder = 0f

    fun drag(dyPx: Float): Int {
        if (pxPerNotch <= 0f || dyPx == 0f) return 0
        // Swiping down (dy > 0) scrolls content down -> negative Windows wheel delta.
        val raw = (-dyPx / pxPerNotch) * FloatingMouseMath.WINDOWS_WHEEL_DELTA + remainder
        val emit = raw.toInt()
        remainder = raw - emit
        return emit
    }

    fun reset() {
        remainder = 0f
    }
}

/**
 * kuku-style floating virtual mouse: one light ergonomic mouse shell where the top halves are the
 * left/right buttons, the top-centre pill keeps VeloDesk's tactile scroll wheel, and the palm area
 * drags the widget. Pointer movement stays on the remote picture itself.
 */
class FloatingMousePad(private val activity: Activity) : FrameLayout(activity) {
    var onLeftButtonChanged: ((Boolean) -> Unit)? = null
    var onRightButtonChanged: ((Boolean) -> Unit)? = null
    var onMiddleClick: (() -> Unit)? = null
    var onWheelDelta: ((Int) -> Unit)? = null
    var onDragPositionChanged: ((Float, Float) -> Unit)? = null

    private var leftPressed = false
    private var rightPressed = false
    private var wheelPressed = false
    private var wheelOffsetPx = 0f
    private var wheelRemainderForHaptic = 0f
    private var keyboardOcclusion = 0

    private val wheelAcc = WheelAccumulator(dpF(FloatingMouseMath.DEFAULT_PX_PER_NOTCH_DP))
    private val touchSlop = ViewConfiguration.get(activity).scaledTouchSlop

    private val body = MouseBodyView()
    private val leftZone = MouseButtonZone("左", isRight = false)
    private val wheelZone = MouseWheelZone()
    private val rightZone = MouseButtonZone("右", isRight = true)
    private val gripZone = MouseGripZone()

    private val fadeRunnable = Runnable {
        if (!leftPressed && !rightPressed && !wheelPressed && visibility == VISIBLE) {
            animate().alpha(0.68f).setDuration(280).start()
        }
    }

    init {
        alpha = 0.96f

        addView(body, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))

        val pad = dp(FloatingMouseMath.BODY_INSET_DP)
        val bodyW = dp(FloatingMouseMath.BODY_WIDTH_DP)
        val bodyH = dp(FloatingMouseMath.BODY_HEIGHT_DP)
        addView(leftZone, LayoutParams(bodyW / 2, bodyH / 2).apply {
            leftMargin = pad; topMargin = pad
        })
        addView(rightZone, LayoutParams(bodyW - bodyW / 2, bodyH / 2).apply {
            leftMargin = pad + bodyW / 2; topMargin = pad
        })
        addView(gripZone, LayoutParams(bodyW, bodyH - bodyH / 2).apply {
            leftMargin = pad; topMargin = pad + bodyH / 2
        })
        // The wheel keeps VeloDesk's own tactile roller design, floating on the shell's top centre.
        addView(wheelZone, LayoutParams(dp(30), dp(40)).apply {
            leftMargin = pad + (bodyW - dp(30)) / 2; topMargin = pad + dp(4)
        })
        setupTouchHandlers()
    }

    fun wake() {
        removeCallbacks(fadeRunnable)
        animate().cancel()
        alpha = 0.96f
        postDelayed(fadeRunnable, 3000)
    }

    fun setKeyboardOcclusion(occlusionPx: Int) {
        keyboardOcclusion = occlusionPx.coerceAtLeast(0)
    }

    fun clearHeldButtons() {
        if (leftPressed) {
            leftPressed = false
            leftZone.invalidate()
            onLeftButtonChanged?.invoke(false)
        }
        if (rightPressed) {
            rightPressed = false
            rightZone.invalidate()
            onRightButtonChanged?.invoke(false)
        }
        wheelPressed = false
        wheelZone.invalidate()
        wheelAcc.reset()
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(fadeRunnable)
        super.onDetachedFromWindow()
    }

    private fun setupTouchHandlers() {
        leftZone.setOnTouchListener { view, event ->
            handleButtonTouch(view, event, isRight = false)
        }
        rightZone.setOnTouchListener { view, event ->
            handleButtonTouch(view, event, isRight = true)
        }
        wheelZone.setOnTouchListener { view, event ->
            handleWheelTouch(view, event)
        }
        gripZone.setOnTouchListener { view, event ->
            handleGripDrag(view, event)
        }
    }

    private fun handleButtonTouch(view: View, event: MotionEvent, isRight: Boolean): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                wake()
                if (isRight) {
                    if (!rightPressed) {
                        rightPressed = true
                        rightZone.invalidate()
                        view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        onRightButtonChanged?.invoke(true)
                    }
                } else {
                    if (!leftPressed) {
                        leftPressed = true
                        leftZone.invalidate()
                        view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        onLeftButtonChanged?.invoke(true)
                    }
                }
                return true
            }
            MotionEvent.ACTION_UP -> {
                wake()
                if (isRight) {
                    if (rightPressed) {
                        rightPressed = false
                        rightZone.invalidate()
                        onRightButtonChanged?.invoke(false)
                    }
                } else {
                    if (leftPressed) {
                        leftPressed = false
                        leftZone.invalidate()
                        onLeftButtonChanged?.invoke(false)
                    }
                }
                view.performClick()
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                wake()
                if (isRight && rightPressed) {
                    rightPressed = false
                    rightZone.invalidate()
                    onRightButtonChanged?.invoke(false)
                } else if (!isRight && leftPressed) {
                    leftPressed = false
                    leftZone.invalidate()
                    onLeftButtonChanged?.invoke(false)
                }
                return true
            }
        }
        return true
    }

    private var wheelStartY = 0f
    private var wheelLastY = 0f
    private var wheelDragged = false

    private fun handleWheelTouch(view: View, event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                wake()
                wheelPressed = true
                wheelDragged = false
                wheelStartY = event.y
                wheelLastY = event.y
                wheelRemainderForHaptic = 0f
                wheelAcc.reset()
                wheelZone.invalidate()
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                wake()
                val dy = event.y - wheelLastY
                if (!wheelDragged && abs(event.y - wheelStartY) > touchSlop * 0.55f) {
                    wheelDragged = true
                }
                if (wheelDragged && dy != 0f) {
                    wheelOffsetPx += dy
                    wheelZone.invalidate()
                    val delta = wheelAcc.drag(dy)
                    if (delta != 0) {
                        onWheelDelta?.invoke(delta)
                    }
                    wheelRemainderForHaptic += abs(dy)
                    val notchStep = dpF(FloatingMouseMath.DEFAULT_PX_PER_NOTCH_DP)
                    if (wheelRemainderForHaptic >= notchStep) {
                        wheelRemainderForHaptic %= notchStep
                        view.performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK)
                    }
                }
                wheelLastY = event.y
                return true
            }
            MotionEvent.ACTION_UP -> {
                wake()
                wheelPressed = false
                wheelZone.invalidate()
                wheelAcc.reset()
                if (!wheelDragged) {
                    view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                    onMiddleClick?.invoke()
                }
                view.performClick()
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                wake()
                wheelPressed = false
                wheelZone.invalidate()
                wheelAcc.reset()
                return true
            }
        }
        return true
    }

    private var dragStartX = 0f
    private var dragStartY = 0f
    private var dragBaseLeft = 0f
    private var dragBaseTop = 0f
    private var gripMoved = false

    private fun handleGripDrag(view: View, event: MotionEvent): Boolean {
        val parentView = parent as? View ?: return false
        val availW = (parentView.width - parentView.paddingLeft - parentView.paddingRight).coerceAtLeast(0)
        val availH = (parentView.height - parentView.paddingTop - parentView.paddingBottom).coerceAtLeast(0)
        val bounds = FloatingMouseMath.safeBounds(
            availW = availW,
            availH = availH,
            widthPx = width,
            heightPx = height,
            marginPx = dp(8),
            keyboardOcclusionPx = keyboardOcclusion
        )
        val lp = layoutParams as? LayoutParams ?: return false

        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                wake()
                gripMoved = false
                dragStartX = event.rawX
                dragStartY = event.rawY
                dragBaseLeft = lp.leftMargin + translationX
                dragBaseTop = lp.topMargin + translationY
                gripZone.active = true
                gripZone.invalidate()
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                wake()
                val dx = event.rawX - dragStartX
                val dy = event.rawY - dragStartY
                if (!gripMoved && hypot(dx.toDouble(), dy.toDouble()) > touchSlop * 0.5f) {
                    gripMoved = true
                }
                if (gripMoved) {
                    val targetX = (dragBaseLeft + dx).coerceIn(bounds.minX.toFloat(), bounds.maxX.toFloat())
                    val targetY = (dragBaseTop + dy).coerceIn(bounds.minY.toFloat(), bounds.maxY.toFloat())
                    translationX = targetX - lp.leftMargin
                    translationY = targetY - lp.topMargin
                }
                return true
            }
            MotionEvent.ACTION_UP -> {
                wake()
                gripZone.active = false
                gripZone.invalidate()
                if (gripMoved) {
                    val finalLeft = (lp.leftMargin + translationX).roundToInt().coerceIn(bounds.minX, bounds.maxX)
                    val finalTop = (lp.topMargin + translationY).roundToInt().coerceIn(bounds.minY, bounds.maxY)
                    lp.leftMargin = finalLeft
                    lp.topMargin = finalTop
                    translationX = 0f
                    translationY = 0f
                    layoutParams = lp
                    val (rx, ry) = FloatingMouseMath.ratioFromPosition(finalLeft, finalTop, bounds)
                    onDragPositionChanged?.invoke(rx, ry)
                }
                view.performClick()
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                wake()
                gripZone.active = false
                gripZone.invalidate()
                translationX = 0f
                translationY = 0f
                return true
            }
        }
        return true
    }

    private inner class MouseBodyView : View(activity) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val shell = Path()
        private val gray = Color.rgb(163, 163, 163)
        private val outline = Color.rgb(115, 115, 115)

        init {
            setLayerType(LAYER_TYPE_SOFTWARE, null)
            isClickable = false
            importantForAccessibility = IMPORTANT_FOR_ACCESSIBILITY_NO
        }

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val pad = dpF(FloatingMouseMath.BODY_INSET_DP.toFloat())
            val sx = (width - pad * 2f) / 104f
            val sy = (height - pad * 2f) / 120f
            if (sx <= 0f || sy <= 0f) return
            canvas.save()
            canvas.translate(pad, pad)
            canvas.scale(sx, sy)

            shell.reset()
            shell.moveTo(46f, 1f)
            shell.lineTo(58f, 1f)
            shell.cubicTo(82.8f, 1f, 103f, 21.2f, 103f, 46f)
            shell.lineTo(103f, 88f)
            shell.cubicTo(103f, 105.1f, 89.1f, 119f, 72f, 119f)
            shell.lineTo(32f, 119f)
            shell.cubicTo(14.9f, 119f, 1f, 105.1f, 1f, 88f)
            shell.lineTo(1f, 46f)
            shell.cubicTo(1f, 21.2f, 21.2f, 1f, 46f, 1f)
            shell.close()

            // Light glass shell with a soft drop shadow so it reads on any remote desktop.
            paint.style = Paint.Style.FILL
            paint.color = Color.argb(246, 245, 247, 246)
            paint.setShadowLayer(dpF(10f) / minOf(sx, sy), 0f, dpF(2.5f) / sy, Color.argb(86, 0, 0, 0))
            canvas.drawPath(shell, paint)
            paint.clearShadowLayer()

            // The pressed button halves tint like kuku's mouse shell.
            canvas.save()
            canvas.clipPath(shell)
            paint.style = Paint.Style.FILL
            paint.color = gray
            if (leftPressed) canvas.drawRect(0f, 0f, 52f, 60f, paint)
            if (rightPressed) canvas.drawRect(52f, 0f, 104f, 60f, paint)
            canvas.restore()

            paint.style = Paint.Style.STROKE
            paint.strokeWidth = 1.4f / minOf(sx, sy)
            paint.color = Color.argb(190, 115, 115, 115)
            canvas.drawLine(52f, 1.5f, 52f, 60f, paint)
            canvas.drawLine(1.5f, 60f, 102.5f, 60f, paint)

            paint.strokeWidth = 1.9f / minOf(sx, sy)
            paint.color = outline
            canvas.drawPath(shell, paint)
            canvas.restore()
        }
    }

    private inner class MouseButtonZone(
        private val labelText: String,
        private val isRight: Boolean
    ) : View(activity) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)

        init {
            contentDescription = if (isRight) "鼠标右键（支持按住不放或点击）" else "鼠标左键（支持按住拖动或点击）"
            isClickable = true
        }

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val pressed = if (isRight) rightPressed else leftPressed
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return

            paint.style = Paint.Style.FILL
            paint.color = if (pressed) Color.rgb(38, 38, 38) else Color.argb(210, 115, 115, 115)
            paint.textSize = dpF(12.5f)
            paint.typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            paint.textAlign = Paint.Align.CENTER
            val fm = paint.fontMetrics
            val textY = h * 0.66f - (fm.ascent + fm.descent) * 0.5f
            canvas.drawText(labelText, w * 0.5f, textY, paint)

            paint.color = if (pressed) Color.argb(220, 38, 38, 38) else Color.argb(170, 115, 115, 115)
            paint.textSize = dpF(8.5f)
            paint.typeface = Typeface.DEFAULT
            canvas.drawText(if (isRight) "R" else "L", w * 0.5f, h * 0.88f, paint)
        }
    }

    private inner class MouseWheelZone : View(activity) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val rect = RectF()
        private val innerRect = RectF()
        private val path = Path()

        init {
            contentDescription = "鼠标滚轮（上下滑动滚动页面，轻点为中键）"
            isClickable = true
        }

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return

            // Outer recessed slot
            rect.set(0.5f, 0.5f, w - 0.5f, h - 0.5f)
            paint.style = Paint.Style.FILL
            paint.color = Color.argb(230, 12, 18, 17)
            val outerR = dpF(11f)
            canvas.drawRoundRect(rect, outerR, outerR, paint)

            paint.style = Paint.Style.STROKE
            paint.strokeWidth = dpF(1f)
            paint.color = if (wheelPressed) UiTheme.hudTileActiveStroke else UiTheme.hudLine
            canvas.drawRoundRect(rect, outerR, outerR, paint)

            // Tactile roller cylinder
            val padX = dpF(5f)
            val padY = dpF(8f)
            innerRect.set(padX, padY, w - padX, h - padY)
            val wheelR = dpF(7f)
            paint.style = Paint.Style.FILL
            paint.shader = LinearGradient(
                0f, innerRect.top, 0f, innerRect.bottom,
                intArrayOf(
                    Color.rgb(24, 34, 32),
                    if (wheelPressed) Color.rgb(42, 92, 83) else Color.rgb(52, 68, 64),
                    Color.rgb(22, 31, 30)
                ),
                floatArrayOf(0f, 0.5f, 1f),
                Shader.TileMode.CLAMP
            )
            canvas.drawRoundRect(innerRect, wheelR, wheelR, paint)
            paint.shader = null

            // Rolling horizontal ridges clipped inside wheel cylinder
            canvas.save()
            path.reset()
            path.addRoundRect(innerRect, wheelR, wheelR, Path.Direction.CW)
            canvas.clipPath(path)

            val step = dpF(6.5f)
            val phase = ((wheelOffsetPx % step) + step) % step
            paint.style = Paint.Style.STROKE
            paint.strokeWidth = dpF(1.3f)
            var y = innerRect.top - step + phase
            val x1 = innerRect.left + dpF(3.5f)
            val x2 = innerRect.right - dpF(3.5f)
            while (y <= innerRect.bottom + step) {
                val midDist = abs(y - innerRect.centerY()) / (innerRect.height() * 0.5f).coerceAtLeast(1f)
                val alpha = (1f - midDist * 0.72f).coerceIn(0.2f, 1f)
                paint.color = if (wheelPressed) {
                    Color.argb((alpha * 240).toInt(), 138, 224, 208)
                } else {
                    Color.argb((alpha * 210).toInt(), 196, 214, 208)
                }
                canvas.drawLine(x1, y, x2, y, paint)
                y += step
            }
            canvas.restore()

            // Subtle up/down micro chevrons on outer bezel
            paint.style = Paint.Style.STROKE
            paint.strokeWidth = dpF(1.1f)
            paint.strokeCap = Paint.Cap.ROUND
            paint.color = if (wheelPressed) UiTheme.hudTileActiveStroke else UiTheme.hudMuted
            val cx = w * 0.5f
            val arrowHalfW = dpF(3f)
            val topY = dpF(4.8f)
            canvas.drawLine(cx - arrowHalfW, topY + dpF(1.6f), cx, topY, paint)
            canvas.drawLine(cx, topY, cx + arrowHalfW, topY + dpF(1.6f), paint)
            val botY = h - dpF(4.8f)
            canvas.drawLine(cx - arrowHalfW, botY - dpF(1.6f), cx, botY, paint)
            canvas.drawLine(cx, botY, cx + arrowHalfW, botY - dpF(1.6f), paint)
        }
    }

    private inner class MouseGripZone : View(activity) {
        var active = false
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val pillRect = RectF()

        init {
            contentDescription = "按住拖动悬浮鼠标位置"
            isClickable = true
        }

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return

            paint.style = Paint.Style.FILL
            paint.color = if (active) Color.argb(34, 17, 120, 105) else Color.TRANSPARENT
            canvas.drawRect(0f, 0f, w, h, paint)

            val pillW = dpF(36f)
            val pillH = dpF(4f)
            val cx = w * 0.5f
            val cy = h * 0.5f
            pillRect.set(cx - pillW * 0.5f, cy - pillH * 0.5f, cx + pillW * 0.5f, cy + pillH * 0.5f)
            paint.color = if (active) UiTheme.brand else Color.argb(150, 115, 115, 115)
            canvas.drawRoundRect(pillRect, pillH * 0.5f, pillH * 0.5f, paint)
        }
    }

    private fun dp(value: Int) = UiTheme.dp(activity, value)
    private fun dpF(value: Float) = value * activity.resources.displayMetrics.density
}
