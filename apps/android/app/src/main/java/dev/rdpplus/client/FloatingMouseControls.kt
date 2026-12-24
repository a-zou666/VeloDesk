package dev.rdpplus.client

import android.app.Activity
import android.graphics.*
import android.graphics.drawable.GradientDrawable
import android.view.*
import android.view.animation.DecelerateInterpolator
import android.widget.FrameLayout
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

/** Pure math & positioning helpers kept for tests and wheel delta conversion. */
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
 * Full-parent transparent overlay hosting the exact 4 floating mouse controls:
 * - Bottom-center pair: Left mouse button circle + Right mouse button circle.
 * - Right-edge pair: Middle mouse button circle + Vertical scroll wheel slider capsule.
 * Each control tracks its own pointerId owner and respects keyboard/viewport occlusion.
 */
class FloatingMousePad(private val activity: Activity) : FrameLayout(activity) {
    var onLeftButtonChanged: ((Boolean) -> Unit)? = null
    var onRightButtonChanged: ((Boolean) -> Unit)? = null
    var onMiddleButtonChanged: ((Boolean) -> Unit)? = null
    var onMiddleClick: (() -> Unit)? = null
    var onWheelDelta: ((Int) -> Unit)? = null
    var onDragPositionChanged: ((Float, Float) -> Unit)? = null

    private var leftPressed = false
    private var rightPressed = false
    private var middlePressed = false
    private var leftOwnerId = MotionEvent.INVALID_POINTER_ID
    private var rightOwnerId = MotionEvent.INVALID_POINTER_ID
    private var middleOwnerId = MotionEvent.INVALID_POINTER_ID

    private var wheelActive = false
    private var wheelOwnerId = MotionEvent.INVALID_POINTER_ID
    private var wheelGeneration = 0
    private var wheelRepeating = false
    private var wheelFraction = 0f // -1f = top (scroll up), +1f = bottom (scroll down)
    private var wheelRemainderForHaptic = 0f
    private var wheelStartY = 0f
    private var wheelLastY = 0f
    private var wheelDragged = false

    private var keyboardOcclusion = 0

    private val wheelAcc = WheelAccumulator(dpF(FloatingMouseMath.DEFAULT_PX_PER_NOTCH_DP))
    private val touchSlop = ViewConfiguration.get(activity).scaledTouchSlop
    private val springBack = DecelerateInterpolator()

    private val bottomPair = FrameLayout(activity)
    private val leftBtn = MouseCircleButton(MouseButtonKind.LEFT)
    private val rightBtn = MouseCircleButton(MouseButtonKind.RIGHT)

    private val rightPair = FrameLayout(activity)
    private val middleBtn = MouseCircleButton(MouseButtonKind.MIDDLE)
    private val wheelSlider = WheelSliderView()

    private val fadeRunnable = Runnable {
        if (!leftPressed && !rightPressed && !middlePressed && !wheelActive && visibility == VISIBLE) {
            animate().alpha(0.78f).setDuration(260).start()
        }
    }

    private val repeatScrollRunnable = object : Runnable {
        override fun run() {
            val gen = wheelGeneration
            if (!wheelActive || !wheelRepeating || !isAttachedToWindow || !isShown) return
            val dir = if (wheelFraction < 0f) 1f else -1f // top = scroll up (+), bottom = scroll down (-)
            val strength = ((abs(wheelFraction) - 0.50f) / 0.50f).coerceIn(0.25f, 1f)
            val delta = (dir * (24f + 40f * strength)).roundToInt()
            if (delta != 0) onWheelDelta?.invoke(delta)
            if (wheelActive && wheelRepeating && isAttachedToWindow && isShown && gen == wheelGeneration) {
                postDelayed(this, 16L)
            }
        }
    }

    init {
        isClickable = false
        isFocusable = false
        clipChildren = false
        clipToPadding = false
        alpha = 1f

        val btnSize = dp(56)
        val bottomGap = dp(22)
        val rightGap = dp(12)

        bottomPair.isClickable = false
        bottomPair.isFocusable = false
        bottomPair.addView(leftBtn, LayoutParams(btnSize, btnSize, Gravity.START or Gravity.CENTER_VERTICAL))
        bottomPair.addView(rightBtn, LayoutParams(btnSize, btnSize, Gravity.END or Gravity.CENTER_VERTICAL))
        addView(
            bottomPair,
            LayoutParams(btnSize * 2 + bottomGap, btnSize, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL).apply {
                bottomMargin = dp(28)
            }
        )

        val sliderW = dp(38)
        val sliderH = dp(140)
        rightPair.isClickable = false
        rightPair.isFocusable = false
        rightPair.addView(middleBtn, LayoutParams(btnSize, btnSize, Gravity.START or Gravity.CENTER_VERTICAL))
        rightPair.addView(wheelSlider, LayoutParams(sliderW, sliderH, Gravity.END or Gravity.CENTER_VERTICAL))
        addView(
            rightPair,
            LayoutParams(btnSize + rightGap + sliderW, sliderH, Gravity.END or Gravity.TOP).apply {
                marginEnd = dp(12)
            }
        )

        setupTouchHandlers()
    }

    internal enum class Control { LEFT, RIGHT, MIDDLE, WHEEL }

    internal fun controlView(control: Control): View = when (control) {
        Control.LEFT -> leftBtn
        Control.RIGHT -> rightBtn
        Control.MIDDLE -> middleBtn
        Control.WHEEL -> wheelSlider
    }

    /** Hit-tests the exact 4 floating controls in this overlay's coordinate space (circular hit-test for buttons). */
    internal fun hitTestControl(xInPad: Float, yInPad: Float): Control? {
        if (visibility != VISIBLE) return null
        fun insideBtn(btn: View): Boolean {
            if (btn.visibility != VISIBLE || btn.width <= 0 || btn.height <= 0) return false
            val parent = btn.parent as? View ?: return false
            val bx = xInPad - (parent.left + parent.translationX + btn.left + btn.translationX)
            val by = yInPad - (parent.top + parent.translationY + btn.top + btn.translationY)
            return insideCircle(btn, bx, by)
        }
        if (insideBtn(leftBtn)) return Control.LEFT
        if (insideBtn(rightBtn)) return Control.RIGHT
        if (insideBtn(middleBtn)) return Control.MIDDLE
        if (wheelSlider.visibility == VISIBLE && wheelSlider.width > 0 && wheelSlider.height > 0) {
            val wx = xInPad - (rightPair.left + rightPair.translationX + wheelSlider.left + wheelSlider.translationX)
            val wy = yInPad - (rightPair.top + rightPair.translationY + wheelSlider.top + wheelSlider.translationY)
            if (wx in 0f..wheelSlider.width.toFloat() && wy in 0f..wheelSlider.height.toFloat()) {
                return Control.WHEEL
            }
        }
        return null
    }

    /** Vertical pixel band currently occupied by the right-edge wheel capsule (used to avoid edgeHandle overlap). */
    fun rightBandTopPx(): Int {
        val lp = rightPair.layoutParams as? LayoutParams ?: return 0
        return lp.topMargin
    }

    fun rightBandBottomPx(): Int {
        val lp = rightPair.layoutParams as? LayoutParams ?: return 0
        return lp.topMargin + lp.height
    }

    fun wake() {
        removeCallbacks(fadeRunnable)
        animate().cancel()
        alpha = 1f
        postDelayed(fadeRunnable, 3000)
    }

    fun setKeyboardOcclusion(occlusionPx: Int) {
        val next = occlusionPx.coerceAtLeast(0)
        keyboardOcclusion = next
        layoutControlsForAvailableSpace()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        if (h > 0 && h != oldh) layoutControlsForAvailableSpace()
    }

    private fun layoutControlsForAvailableSpace() {
        val bottomLp = bottomPair.layoutParams as? LayoutParams
        if (bottomLp != null) {
            val margin = dp(28) + keyboardOcclusion
            if (bottomLp.bottomMargin != margin) {
                bottomLp.bottomMargin = margin
                bottomPair.layoutParams = bottomLp
            }
        }
        val rightLp = rightPair.layoutParams as? LayoutParams ?: return
        val totalH = height
        if (totalH <= 0) return
        val topMin = dp(56)
        val availBottom = (totalH - keyboardOcclusion - dp(12)).coerceAtLeast(topMin + dp(96))
        val availH = (availBottom - topMin).coerceAtLeast(dp(96))
        val targetH = minOf(dp(140), availH)
        val targetTop = (topMin + (availH - targetH) / 2).coerceAtLeast(topMin)
        if (rightLp.height != targetH || rightLp.topMargin != targetTop) {
            rightLp.height = targetH
            rightLp.topMargin = targetTop
            rightPair.layoutParams = rightLp
            val wlp = wheelSlider.layoutParams as? LayoutParams
            if (wlp != null && wlp.height != targetH) {
                wlp.height = targetH
                wheelSlider.layoutParams = wlp
            }
        }
    }

    fun clearHeldButtons(sendReleases: Boolean = true) {
        wheelGeneration++
        wheelRepeating = false
        removeCallbacks(repeatScrollRunnable)
        if (leftPressed) {
            leftPressed = false
            leftOwnerId = MotionEvent.INVALID_POINTER_ID
            leftBtn.invalidate()
            if (sendReleases) onLeftButtonChanged?.invoke(false)
        } else {
            leftOwnerId = MotionEvent.INVALID_POINTER_ID
        }
        if (rightPressed) {
            rightPressed = false
            rightOwnerId = MotionEvent.INVALID_POINTER_ID
            rightBtn.invalidate()
            if (sendReleases) onRightButtonChanged?.invoke(false)
        } else {
            rightOwnerId = MotionEvent.INVALID_POINTER_ID
        }
        if (middlePressed) {
            middlePressed = false
            middleOwnerId = MotionEvent.INVALID_POINTER_ID
            middleBtn.invalidate()
            if (sendReleases) onMiddleButtonChanged?.invoke(false)
        } else {
            middleOwnerId = MotionEvent.INVALID_POINTER_ID
        }
        wheelActive = false
        wheelOwnerId = MotionEvent.INVALID_POINTER_ID
        wheelDragged = false
        wheelFraction = 0f
        wheelStartY = 0f
        wheelLastY = 0f
        wheelSlider.animateThumbBack()
        wheelSlider.invalidate()
        wheelAcc.reset()
        wheelRemainderForHaptic = 0f
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(fadeRunnable)
        clearHeldButtons(sendReleases = false)
        super.onDetachedFromWindow()
    }

    private fun setupTouchHandlers() {
        leftBtn.setOnTouchListener { view, event -> handleButtonTouch(view, event, MouseButtonKind.LEFT) }
        rightBtn.setOnTouchListener { view, event -> handleButtonTouch(view, event, MouseButtonKind.RIGHT) }
        middleBtn.setOnTouchListener { view, event -> handleButtonTouch(view, event, MouseButtonKind.MIDDLE) }
        wheelSlider.setOnTouchListener { view, event -> handleWheelTouch(view, event) }
    }

    private fun ownerOf(kind: MouseButtonKind): Int = when (kind) {
        MouseButtonKind.LEFT -> leftOwnerId
        MouseButtonKind.RIGHT -> rightOwnerId
        MouseButtonKind.MIDDLE -> middleOwnerId
    }

    private fun setOwner(kind: MouseButtonKind, id: Int) {
        when (kind) {
            MouseButtonKind.LEFT -> leftOwnerId = id
            MouseButtonKind.RIGHT -> rightOwnerId = id
            MouseButtonKind.MIDDLE -> middleOwnerId = id
        }
    }

    private fun insideCircle(view: View, x: Float, y: Float): Boolean {
        val cx = view.width * 0.5f
        val cy = view.height * 0.5f
        val r = minOf(view.width, view.height) * 0.5f
        return hypot((x - cx).toDouble(), (y - cy).toDouble()) <= r
    }

    private fun handleButtonTouch(view: View, event: MotionEvent, kind: MouseButtonKind): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                if (!insideCircle(view, event.x, event.y)) return false
                wake()
                setOwner(kind, event.getPointerId(0))
                setButtonPressed(kind, true, view)
                return true
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                return ownerOf(kind) != MotionEvent.INVALID_POINTER_ID
            }
            MotionEvent.ACTION_MOVE -> {
                val owner = ownerOf(kind)
                if (owner == MotionEvent.INVALID_POINTER_ID) return false
                if (event.findPointerIndex(owner) < 0) {
                    setOwner(kind, MotionEvent.INVALID_POINTER_ID)
                    setButtonPressed(kind, false, view)
                }
                return true
            }
            MotionEvent.ACTION_POINTER_UP -> {
                val owner = ownerOf(kind)
                if (owner == MotionEvent.INVALID_POINTER_ID) return false
                val upId = event.getPointerId(event.actionIndex)
                if (upId == owner) {
                    wake()
                    setOwner(kind, MotionEvent.INVALID_POINTER_ID)
                    setButtonPressed(kind, false, view)
                }
                return true
            }
            MotionEvent.ACTION_UP -> {
                val owner = ownerOf(kind)
                if (owner == MotionEvent.INVALID_POINTER_ID) return false
                wake()
                setOwner(kind, MotionEvent.INVALID_POINTER_ID)
                setButtonPressed(kind, false, view)
                view.performClick()
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                if (ownerOf(kind) == MotionEvent.INVALID_POINTER_ID) return false
                wake()
                setOwner(kind, MotionEvent.INVALID_POINTER_ID)
                setButtonPressed(kind, false, view)
                return true
            }
        }
        return false
    }

    private fun setButtonPressed(kind: MouseButtonKind, down: Boolean, view: View) {
        when (kind) {
            MouseButtonKind.LEFT -> {
                if (leftPressed == down) return
                leftPressed = down
                leftBtn.invalidate()
                if (down) view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                onLeftButtonChanged?.invoke(down)
            }
            MouseButtonKind.RIGHT -> {
                if (rightPressed == down) return
                rightPressed = down
                rightBtn.invalidate()
                if (down) view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                onRightButtonChanged?.invoke(down)
            }
            MouseButtonKind.MIDDLE -> {
                if (middlePressed == down) return
                middlePressed = down
                middleBtn.invalidate()
                if (down) view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                val cb = onMiddleButtonChanged
                if (cb != null) {
                    cb.invoke(down)
                } else if (down) {
                    onMiddleClick?.invoke()
                }
            }
        }
    }

    private fun resetWheelGesture() {
        wheelGeneration++
        wheelRepeating = false
        removeCallbacks(repeatScrollRunnable)
        wheelActive = false
        wheelOwnerId = MotionEvent.INVALID_POINTER_ID
        wheelDragged = false
        wheelFraction = 0f
        wheelStartY = 0f
        wheelLastY = 0f
        wheelRemainderForHaptic = 0f
        wheelAcc.reset()
        wheelSlider.animateThumbBack()
        wheelSlider.invalidate()
    }

    private fun handleWheelTouch(view: View, event: MotionEvent): Boolean {
        val maxTravel = wheelSlider.maxThumbTravel().coerceAtLeast(1f)
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                wake()
                wheelSlider.cancelThumbAnim()
                wheelGeneration++
                wheelRepeating = false
                removeCallbacks(repeatScrollRunnable)
                wheelOwnerId = event.getPointerId(0)
                wheelActive = true
                wheelDragged = false
                wheelFraction = 0f
                wheelStartY = event.y
                wheelLastY = event.y
                wheelRemainderForHaptic = 0f
                wheelAcc.reset()
                wheelSlider.invalidate()
                return true
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                return wheelActive && wheelOwnerId != MotionEvent.INVALID_POINTER_ID
            }
            MotionEvent.ACTION_MOVE -> {
                if (!wheelActive || wheelOwnerId == MotionEvent.INVALID_POINTER_ID) return false
                val idx = event.findPointerIndex(wheelOwnerId)
                if (idx < 0) {
                    resetWheelGesture()
                    return true
                }
                val y = event.getY(idx)
                wake()
                val dy = y - wheelLastY
                val totalDy = y - wheelStartY
                if (!wheelDragged && abs(totalDy) > touchSlop * 0.45f) {
                    wheelDragged = true
                }
                if (wheelDragged) {
                    val clampedOffset = totalDy.coerceIn(-maxTravel, maxTravel)
                    wheelSlider.setThumbOffset(clampedOffset)
                    wheelFraction = clampedOffset / maxTravel
                    val absFrac = abs(wheelFraction)
                    if (!wheelRepeating && absFrac > 0.70f) {
                        // Enter continuous-scroll zone with hysteresis.
                        wheelRepeating = true
                        wheelAcc.reset()
                        removeCallbacks(repeatScrollRunnable)
                        postDelayed(repeatScrollRunnable, 16L)
                    } else if (wheelRepeating && absFrac < 0.50f) {
                        // Exit continuous-scroll zone; consume this frame's jump so pulling back won't reverse-scroll.
                        wheelRepeating = false
                        removeCallbacks(repeatScrollRunnable)
                        wheelAcc.reset()
                        wheelLastY = y
                        return true
                    } else if (!wheelRepeating && dy != 0f) {
                        val delta = wheelAcc.drag(dy)
                        if (delta != 0) onWheelDelta?.invoke(delta)
                        wheelRemainderForHaptic += abs(dy)
                        val notchStep = dpF(FloatingMouseMath.DEFAULT_PX_PER_NOTCH_DP)
                        if (wheelRemainderForHaptic >= notchStep) {
                            wheelRemainderForHaptic %= notchStep
                            view.performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK)
                        }
                    }
                }
                wheelLastY = y
                return true
            }
            MotionEvent.ACTION_POINTER_UP -> {
                if (!wheelActive || wheelOwnerId == MotionEvent.INVALID_POINTER_ID) return false
                val upId = event.getPointerId(event.actionIndex)
                if (upId == wheelOwnerId) {
                    val wasDragged = wheelDragged
                    val y = event.getY(event.actionIndex)
                    wake()
                    resetWheelGesture()
                    if (!wasDragged) {
                        val mid = view.height * 0.5f
                        val notch = if (y < mid) FloatingMouseMath.WINDOWS_WHEEL_DELTA else -FloatingMouseMath.WINDOWS_WHEEL_DELTA
                        view.performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK)
                        onWheelDelta?.invoke(notch)
                    }
                }
                return true
            }
            MotionEvent.ACTION_UP -> {
                if (!wheelActive || wheelOwnerId == MotionEvent.INVALID_POINTER_ID) return false
                val idx = event.findPointerIndex(wheelOwnerId)
                val y = if (idx >= 0) event.getY(idx) else event.y
                val wasDragged = wheelDragged
                wake()
                resetWheelGesture()
                if (!wasDragged) {
                    val mid = view.height * 0.5f
                    val notch = if (y < mid) FloatingMouseMath.WINDOWS_WHEEL_DELTA else -FloatingMouseMath.WINDOWS_WHEEL_DELTA
                    view.performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK)
                    onWheelDelta?.invoke(notch)
                }
                view.performClick()
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                if (!wheelActive) return false
                wake()
                resetWheelGesture()
                return true
            }
        }
        return false
    }

    private enum class MouseButtonKind { LEFT, RIGHT, MIDDLE }

    private inner class MouseCircleButton(private val kind: MouseButtonKind) : View(activity) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val shell = Path()
        private val buttonClip = Path()
        private val wheelRect = RectF()
        private val blue = Color.rgb(47, 124, 246) // #2F7CF6
        private val outline = Color.rgb(34, 38, 44) // #22262C

        init {
            isClickable = true
            elevation = dpF(6f)
            contentDescription = when (kind) {
                MouseButtonKind.LEFT -> "鼠标左键（点击或按住拖动）"
                MouseButtonKind.RIGHT -> "鼠标右键（点击或按住）"
                MouseButtonKind.MIDDLE -> "鼠标中键（点击或按住）"
            }
        }

        private fun isDown() = when (kind) {
            MouseButtonKind.LEFT -> leftPressed
            MouseButtonKind.RIGHT -> rightPressed
            MouseButtonKind.MIDDLE -> middlePressed
        }

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return
            val cx = w * 0.5f
            val cy = h * 0.5f
            val r = minOf(w, h) * 0.5f - dpF(1f)
            val down = isDown()

            paint.style = Paint.Style.FILL
            paint.color = if (down) Color.argb(220, 62, 68, 76) else Color.argb(184, 82, 87, 94)
            canvas.drawCircle(cx, cy, r, paint)

            paint.style = Paint.Style.STROKE
            paint.strokeWidth = dpF(if (down) 2f else 1f)
            paint.color = if (down) blue else Color.argb(68, 255, 255, 255)
            canvas.drawCircle(cx, cy, r - paint.strokeWidth * 0.5f, paint)

            val mw = dpF(21f)
            val mh = dpF(30f)
            val ml = cx - mw * 0.5f
            val mt = cy - mh * 0.5f
            val mr = ml + mw
            val mb = mt + mh
            val topR = mw * 0.48f
            val botR = mw * 0.48f
            val splitY = mt + mh * 0.46f

            shell.reset()
            shell.addRoundRect(
                RectF(ml, mt, mr, mb),
                floatArrayOf(topR, topR, topR, topR, botR, botR, botR, botR),
                Path.Direction.CW
            )

            paint.style = Paint.Style.FILL
            paint.color = Color.WHITE
            canvas.drawPath(shell, paint)

            canvas.save()
            canvas.clipPath(shell)
            when (kind) {
                MouseButtonKind.LEFT -> {
                    paint.color = blue
                    buttonClip.reset()
                    buttonClip.addRect(ml, mt, cx, splitY, Path.Direction.CW)
                    canvas.drawPath(buttonClip, paint)
                }
                MouseButtonKind.RIGHT -> {
                    paint.color = blue
                    buttonClip.reset()
                    buttonClip.addRect(cx, mt, mr, splitY, Path.Direction.CW)
                    canvas.drawPath(buttonClip, paint)
                }
                MouseButtonKind.MIDDLE -> {
                    val pillW = dpF(4.4f)
                    val pillH = dpF(8.4f)
                    val pillTop = mt + dpF(3.8f)
                    wheelRect.set(cx - pillW * 0.5f, pillTop, cx + pillW * 0.5f, pillTop + pillH)
                    paint.color = if (down) blue else outline
                    canvas.drawRoundRect(wheelRect, pillW * 0.5f, pillW * 0.5f, paint)
                }
            }
            canvas.restore()

            paint.style = Paint.Style.STROKE
            paint.strokeWidth = dpF(1.6f)
            paint.color = outline
            canvas.drawPath(shell, paint)
            canvas.drawLine(ml, splitY, mr, splitY, paint)
            canvas.drawLine(cx, mt, cx, splitY, paint)

            if (kind == MouseButtonKind.MIDDLE) {
                val pillW = dpF(4.4f)
                val pillH = dpF(8.4f)
                val pillTop = mt + dpF(3.8f)
                wheelRect.set(cx - pillW * 0.5f, pillTop, cx + pillW * 0.5f, pillTop + pillH)
                paint.style = Paint.Style.FILL
                paint.color = if (down) blue else outline
                canvas.drawRoundRect(wheelRect, pillW * 0.5f, pillW * 0.5f, paint)
            }
        }
    }

    private inner class WheelSliderView : FrameLayout(activity) {
        private val thumb = WheelThumbView()
        private val thumbW = dp(28)
        private val thumbH = dp(48)
        private val padV = dp(6)

        init {
            isClickable = true
            elevation = dpF(6f)
            contentDescription = "竖向滚轮滑块（拖动滚动，停在顶部或底部连续滚动，轻点上下翻页）"
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dpF(12f)
                setColor(Color.argb(200, 20, 23, 28))
                setStroke(dp(1), Color.argb(56, 255, 255, 255))
            }
            addView(thumb, LayoutParams(thumbW, thumbH, Gravity.CENTER))
        }

        fun maxThumbTravel(): Float = ((height - thumbH - padV * 2) * 0.5f).coerceAtLeast(0f)

        fun setThumbOffset(offsetPx: Float) {
            thumb.translationY = offsetPx
        }

        fun cancelThumbAnim() {
            thumb.animate().cancel()
        }

        fun animateThumbBack() {
            thumb.animate()
                .translationY(0f)
                .setDuration(150L)
                .setInterpolator(springBack)
                .start()
        }

        override fun invalidate() {
            super.invalidate()
            thumb.invalidate()
        }
    }

    private inner class WheelThumbView : View(activity) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val tri = Path()
        private val blue = Color.rgb(47, 124, 246)

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return

            paint.style = Paint.Style.FILL
            paint.color = if (wheelActive) Color.WHITE else Color.rgb(221, 225, 231)
            canvas.drawRoundRect(0f, 0f, w, h, dpF(9f), dpF(9f), paint)

            val cx = w * 0.5f
            val cy = h * 0.5f
            val halfW = dpF(4.2f)
            val triH = dpF(4.5f)
            val gap = dpF(11.5f)

            paint.color = blue
            tri.reset()
            tri.moveTo(cx, cy - gap - triH * 0.5f)
            tri.lineTo(cx - halfW, cy - gap + triH * 0.5f)
            tri.lineTo(cx + halfW, cy - gap + triH * 0.5f)
            tri.close()
            canvas.drawPath(tri, paint)

            canvas.drawCircle(cx, cy, dpF(2.7f), paint)

            tri.reset()
            tri.moveTo(cx, cy + gap + triH * 0.5f)
            tri.lineTo(cx - halfW, cy + gap - triH * 0.5f)
            tri.lineTo(cx + halfW, cy + gap - triH * 0.5f)
            tri.close()
            canvas.drawPath(tri, paint)
        }
    }

    private fun dp(value: Int) = UiTheme.dp(activity, value)
    private fun dpF(value: Float) = value * activity.resources.displayMetrics.density
}
