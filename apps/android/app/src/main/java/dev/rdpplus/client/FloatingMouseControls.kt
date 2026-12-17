package dev.rdpplus.client

import android.app.Activity
import android.graphics.*
import android.view.*
import android.widget.FrameLayout
import android.widget.LinearLayout
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

/** Pure math & positioning helpers for the floating virtual mouse dock (UU-remote style). */
object FloatingMouseMath {
    const val BASE_WIDTH_DP = 154
    const val BASE_HEIGHT_DP = 100
    const val HANDLE_HEIGHT_DP = 24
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
 * UU-Remote style compact floating virtual mouse:
 * [ Left Button ] [ Tactile Scroll Wheel / Middle ] [ Right Button ]
 * [                     Draggable Grip Bar                        ]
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

    private val leftZone = MouseButtonZone("左", isRight = false)
    private val wheelZone = MouseWheelZone()
    private val rightZone = MouseButtonZone("右", isRight = true)
    private val gripZone = MouseGripZone()

    private val fadeRunnable = Runnable {
        if (!leftPressed && !rightPressed && !wheelPressed && visibility == VISIBLE) {
            animate().alpha(0.56f).setDuration(280).start()
        }
    }

    init {
        val bgRadius = dpF(16f)
        background = UiTheme.shape(activity, UiTheme.hudBg, 16, UiTheme.hudLine, 1)
        elevation = dp(10).toFloat()
        clipToOutline = true
        outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(view: View, outline: Outline) {
                outline.setRoundRect(0, 0, view.width, view.height, bgRadius)
            }
        }
        alpha = 0.94f

        val container = android.widget.LinearLayout(activity).apply {
            orientation = android.widget.LinearLayout.VERTICAL
        }

        val topRow = android.widget.LinearLayout(activity).apply {
            orientation = android.widget.LinearLayout.HORIZONTAL
            setPadding(dp(5), dp(5), dp(5), dp(3))
        }
        val wheelGap = dp(4)
        topRow.addView(leftZone, android.widget.LinearLayout.LayoutParams(0, LayoutParams.MATCH_PARENT, 1f).apply {
            rightMargin = wheelGap
        })
        topRow.addView(wheelZone, android.widget.LinearLayout.LayoutParams(dp(34), LayoutParams.MATCH_PARENT).apply {
            rightMargin = wheelGap
        })
        topRow.addView(rightZone, android.widget.LinearLayout.LayoutParams(0, LayoutParams.MATCH_PARENT, 1f))

        container.addView(topRow, android.widget.LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, 0, 1f))
        container.addView(gripZone, android.widget.LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, dp(FloatingMouseMath.HANDLE_HEIGHT_DP)))

        addView(container, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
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

    private inner class MouseButtonZone(
        private val labelText: String,
        private val isRight: Boolean
    ) : View(activity) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val rect = RectF()
        private val corner = dpF(11f)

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
            rect.set(0.5f, 0.5f, w - 0.5f, h - 0.5f)

            paint.style = Paint.Style.FILL
            paint.color = if (pressed) UiTheme.hudTileActive else UiTheme.hudCard
            canvas.drawRoundRect(rect, corner, corner, paint)

            paint.style = Paint.Style.STROKE
            paint.strokeWidth = dpF(1f)
            paint.color = if (pressed) UiTheme.hudTileActiveStroke else UiTheme.hudLine
            canvas.drawRoundRect(rect, corner, corner, paint)

            // Draw subtle L/R mouse silhouette accent + clear Chinese label
            paint.style = Paint.Style.FILL
            paint.color = if (pressed) Color.WHITE else UiTheme.hudInk
            paint.textSize = dpF(14f)
            paint.typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            paint.textAlign = Paint.Align.CENTER
            val fm = paint.fontMetrics
            val textY = h * 0.48f - (fm.ascent + fm.descent) * 0.5f
            canvas.drawText(labelText, w * 0.5f, textY, paint)

            paint.color = if (pressed) Color.argb(215, 255, 255, 255) else UiTheme.hudMuted
            paint.textSize = dpF(9.5f)
            paint.typeface = Typeface.DEFAULT
            canvas.drawText(if (isRight) "R" else "L", w * 0.5f, h * 0.80f, paint)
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
            paint.color = if (active) Color.argb(60, 86, 184, 168) else Color.argb(18, 255, 255, 255)
            canvas.drawRect(0f, 0f, w, h, paint)

            val pillW = dpF(36f)
            val pillH = dpF(3.5f)
            val cx = w * 0.5f
            val cy = h * 0.5f
            pillRect.set(cx - pillW * 0.5f, cy - pillH * 0.5f, cx + pillW * 0.5f, cy + pillH * 0.5f)
            paint.color = if (active) UiTheme.hudTileActiveStroke else UiTheme.hudMuted
            canvas.drawRoundRect(pillRect, pillH * 0.5f, pillH * 0.5f, paint)
        }
    }

    private fun dp(value: Int) = UiTheme.dp(activity, value)
    private fun dpF(value: Float) = value * activity.resources.displayMetrics.density
}
