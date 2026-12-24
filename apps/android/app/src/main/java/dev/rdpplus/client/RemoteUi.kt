package dev.rdpplus.client

import android.app.Activity
import android.content.res.ColorStateList
import android.graphics.*
import android.graphics.drawable.StateListDrawable
import android.text.TextUtils
import android.view.*
import android.view.animation.DecelerateInterpolator
import android.widget.*

/** Pure per-pointer ownership state for unified multi-touch routing (unit-testable without Robolectric). */
internal class MultiTouchRouterState<T : Any>(
    private val singlePointerTargets: Set<T>
) {
    private val owners = LinkedHashMap<Int, T>()
    private val downTimes = HashMap<T, Long>()

    val isEmpty: Boolean get() = owners.isEmpty()

    fun ownerOf(pointerId: Int): T? = owners[pointerId]

    fun pointersFor(target: T): List<Int> = owners.entries.filter { it.value == target }.map { it.key }

    fun activeTargets(): List<T> = owners.values.distinct()

    fun hasOwner(target: T): Boolean = owners.values.any { it == target }

    fun isSinglePointerLocked(target: T): Boolean = target in singlePointerTargets && hasOwner(target)

    /**
     * Assigns [pointerId] to [target] (or null to consume/ignore if single-pointer target is locked).
     * Returns true if [target] transitioned from 0 -> 1 active pointer (emit ACTION_DOWN).
     */
    fun assign(pointerId: Int, target: T?, eventTimeMs: Long): Boolean {
        if (target == null) {
            owners.remove(pointerId)
            return false
        }
        val wasEmpty = !hasOwner(target)
        owners[pointerId] = target
        if (wasEmpty) downTimes[target] = eventTimeMs
        return wasEmpty
    }

    fun downTimeOf(target: T, fallbackMs: Long): Long = downTimes[target] ?: fallbackMs

    /**
     * Removes [pointerId] and returns pair of (target, becameEmpty).
     * If becameEmpty is true, emit ACTION_UP; otherwise emit ACTION_POINTER_UP.
     */
    fun remove(pointerId: Int): Pair<T, Boolean>? {
        val target = owners.remove(pointerId) ?: return null
        val becameEmpty = !hasOwner(target)
        if (becameEmpty) downTimes.remove(target)
        return target to becameEmpty
    }

    /** Returns any active pointerIds missing from [presentIds] and removes them. */
    fun removeMissing(presentIds: Set<Int>): Map<T, List<Int>> {
        val dropped = LinkedHashMap<T, MutableList<Int>>()
        val it = owners.entries.iterator()
        while (it.hasNext()) {
            val (pid, target) = it.next()
            if (pid !in presentIds) {
                dropped.getOrPut(target) { ArrayList() }.add(pid)
                it.remove()
            }
        }
        for (target in dropped.keys) {
            if (!hasOwner(target)) downTimes.remove(target)
        }
        return dropped
    }

    /** Removes all active pointers assigned to [target] and clears its downTime. */
    fun clearTarget(target: T) {
        val it = owners.entries.iterator()
        while (it.hasNext()) {
            if (it.next().value == target) it.remove()
        }
        downTimes.remove(target)
    }

    /** Clears all pointers and returns the distinct targets that had active touches (to receive ACTION_CANCEL). */
    fun clearAll(): List<T> {
        if (owners.isEmpty()) return emptyList()
        val targets = owners.values.distinct()
        owners.clear()
        downTimes.clear()
        return targets
    }
}

/**
 * Unified multi-touch routing container replacing sibling-overlay ViewGroup dispatch.
 * Each pointerId is assigned on DOWN/POINTER_DOWN to its exact target (floating Left/Right/Middle,
 * scroll wheel capsule, edgeHandle, toolbar/docks, or viewport) and receives isolated split
 * MotionEvents until UP/POINTER_UP/CANCEL. Holding a floating mouse button with finger 1 while
 * moving/dragging the remote desktop with finger 2 works reliably on every Android device.
 */
internal class RemoteTouchRouter(activity: Activity) : FrameLayout(activity) {
    enum class Target {
        STATUS_CARD,
        STAGE_BAR,
        KEYBOARD_DOCK,
        MOUSE_DOCK,
        EDGE_HANDLE,
        FLOAT_LEFT,
        FLOAT_RIGHT,
        FLOAT_MIDDLE,
        FLOAT_WHEEL,
        VIEWPORT
    }

    var routingEnabled: (() -> Boolean)? = null
    var targetResolver: ((Float, Float) -> Target)? = null
    var viewForTarget: ((Target) -> View?)? = null

    private val state = MultiTouchRouterState(
        setOf(
            Target.FLOAT_LEFT,
            Target.FLOAT_RIGHT,
            Target.FLOAT_MIDDLE,
            Target.FLOAT_WHEEL,
            Target.EDGE_HANDLE
        )
    )
    private val ignoredPointers = HashSet<Int>()
    private val rect = RectF()
    private var cancelling = false

    fun cancelActiveTouches() {
        if (cancelling) return
        cancelling = true
        try {
            ignoredPointers.clear()
            val targets = state.clearAll()
            if (targets.isEmpty()) return
            val now = android.os.SystemClock.uptimeMillis()
            val ev = MotionEvent.obtain(now, now, MotionEvent.ACTION_CANCEL, 0f, 0f, 0)
            ev.source = InputDevice.SOURCE_TOUCHSCREEN
            try {
                for (target in targets) {
                    viewForTarget?.invoke(target)?.dispatchTouchEvent(ev)
                }
            } finally {
                ev.recycle()
            }
        } finally {
            cancelling = false
        }
    }

    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        val enabled = routingEnabled?.invoke() == true
        val isTouch = ev.isFromSource(InputDevice.SOURCE_TOUCHSCREEN)
        if (!enabled || !isTouch) {
            if (!state.isEmpty || ignoredPointers.isNotEmpty()) cancelActiveTouches()
            return super.dispatchTouchEvent(ev)
        }
        val resolver = targetResolver ?: return super.dispatchTouchEvent(ev)
        val viewLookup = viewForTarget ?: return super.dispatchTouchEvent(ev)

        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                if (!state.isEmpty || ignoredPointers.isNotEmpty()) cancelActiveTouches()
                val pid = ev.getPointerId(0)
                val target = resolver(ev.getX(0), ev.getY(0))
                if (state.isSinglePointerLocked(target)) {
                    ignoredPointers.add(pid)
                    return true
                }
                state.assign(pid, target, ev.eventTime)
                dispatchSingle(viewLookup(target), ev, 0, MotionEvent.ACTION_DOWN, state.downTimeOf(target, ev.eventTime))
                return true
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                val actionIndex = ev.actionIndex
                val pid = ev.getPointerId(actionIndex)
                val target = resolver(ev.getX(actionIndex), ev.getY(actionIndex))
                if (state.isSinglePointerLocked(target)) {
                    ignoredPointers.add(pid)
                    return true
                }
                val isFirst = state.assign(pid, target, ev.eventTime)
                val targetView = viewLookup(target)
                val downTime = state.downTimeOf(target, ev.eventTime)
                if (isFirst) {
                    dispatchSingle(targetView, ev, actionIndex, MotionEvent.ACTION_DOWN, downTime)
                } else {
                    val indices = collectIndices(ev, state.pointersFor(target))
                    val localActionIndex = indices.indexOf(actionIndex)
                    if (localActionIndex >= 0) {
                        val action = MotionEvent.ACTION_POINTER_DOWN or (localActionIndex shl MotionEvent.ACTION_POINTER_INDEX_SHIFT)
                        dispatchSplit(targetView, ev, indices, action, downTime)
                    }
                }
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val present = HashSet<Int>(ev.pointerCount)
                for (i in 0 until ev.pointerCount) present.add(ev.getPointerId(i))
                ignoredPointers.retainAll(present)
                val dropped = state.removeMissing(present)
                for ((target, pids) in dropped) {
                    if (pids.isNotEmpty()) {
                        if (state.hasOwner(target)) {
                            state.clearTarget(target)
                        }
                        sendSyntheticCancel(viewLookup(target), ev.eventTime)
                    }
                }
                for (target in state.activeTargets()) {
                    val indices = collectIndices(ev, state.pointersFor(target))
                    if (indices.isNotEmpty()) {
                        dispatchSplit(viewLookup(target), ev, indices, MotionEvent.ACTION_MOVE, state.downTimeOf(target, ev.eventTime))
                    }
                }
                return true
            }
            MotionEvent.ACTION_POINTER_UP -> {
                val actionIndex = ev.actionIndex
                val pid = ev.getPointerId(actionIndex)
                if (ignoredPointers.remove(pid)) return true
                val target = state.ownerOf(pid) ?: return true
                val downTime = state.downTimeOf(target, ev.eventTime)
                val indicesBefore = collectIndices(ev, state.pointersFor(target))
                val removed = state.remove(pid) ?: return true
                val targetView = viewLookup(removed.first)
                if (removed.second) {
                    dispatchSingle(targetView, ev, actionIndex, MotionEvent.ACTION_UP, downTime)
                } else {
                    val localActionIndex = indicesBefore.indexOf(actionIndex)
                    if (localActionIndex >= 0) {
                        val action = MotionEvent.ACTION_POINTER_UP or (localActionIndex shl MotionEvent.ACTION_POINTER_INDEX_SHIFT)
                        dispatchSplit(targetView, ev, indicesBefore, action, downTime)
                    }
                }
                return true
            }
            MotionEvent.ACTION_UP -> {
                val pid = ev.getPointerId(0)
                if (ignoredPointers.remove(pid)) {
                    if (!state.isEmpty) cancelActiveTouches()
                    return true
                }
                val target = state.ownerOf(pid)
                if (target != null) {
                    val downTime = state.downTimeOf(target, ev.eventTime)
                    val removed = state.remove(pid)
                    if (removed != null) {
                        dispatchSingle(viewLookup(removed.first), ev, 0, MotionEvent.ACTION_UP, downTime)
                    }
                }
                if (!state.isEmpty || ignoredPointers.isNotEmpty()) cancelActiveTouches()
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                cancelActiveTouches()
                return true
            }
            else -> return super.dispatchTouchEvent(ev)
        }
    }

    private fun collectIndices(ev: MotionEvent, pointerIds: List<Int>): IntArray {
        val out = ArrayList<Int>(pointerIds.size)
        for (i in 0 until ev.pointerCount) {
            if (ev.getPointerId(i) in pointerIds) out.add(i)
        }
        return out.toIntArray()
    }

    private fun sendSyntheticCancel(view: View?, eventTime: Long) {
        if (view == null) return
        val cancel = MotionEvent.obtain(eventTime, eventTime, MotionEvent.ACTION_CANCEL, 0f, 0f, 0)
        cancel.source = InputDevice.SOURCE_TOUCHSCREEN
        try {
            view.dispatchTouchEvent(cancel)
        } finally {
            cancel.recycle()
        }
    }

    private fun dispatchSingle(view: View?, ev: MotionEvent, globalIndex: Int, action: Int, downTime: Long) {
        dispatchSplit(view, ev, intArrayOf(globalIndex), action, downTime)
    }

    private fun dispatchSplit(view: View?, ev: MotionEvent, globalIndices: IntArray, action: Int, downTime: Long) {
        if (view == null || globalIndices.isEmpty()) return
        rectInAncestor(view, this, rect)
        val count = globalIndices.size
        val props = Array(count) { MotionEvent.PointerProperties() }
        val coords = Array(count) { MotionEvent.PointerCoords() }
        for (i in 0 until count) {
            val g = globalIndices[i]
            ev.getPointerProperties(g, props[i])
            ev.getPointerCoords(g, coords[i])
            coords[i].x -= rect.left
            coords[i].y -= rect.top
        }
        val split = MotionEvent.obtain(
            downTime,
            ev.eventTime,
            action,
            count,
            props,
            coords,
            ev.metaState,
            ev.buttonState,
            ev.xPrecision,
            ev.yPrecision,
            ev.deviceId,
            ev.edgeFlags,
            ev.source,
            ev.flags
        )
        try {
            view.dispatchTouchEvent(split)
        } finally {
            split.recycle()
        }
    }

    companion object {
        fun rectInAncestor(view: View, ancestor: View, out: RectF): RectF {
            var l = 0f
            var t = 0f
            var curr: View? = view
            while (curr != null && curr !== ancestor) {
                l += curr.left + curr.translationX
                t += curr.top + curr.translationY
                val p = curr.parent as? View ?: break
                l -= p.scrollX
                t -= p.scrollY
                curr = p
            }
            out.set(l, t, l + view.width, t + view.height)
            return out
        }
    }
}

/** Native, dependency-free layouts shared by phone and tablet sizes.
 *  Light workspace connecting screen + Dark frosted glass edge-docked HUD in remote sessions. */
class RemoteUi(private val activity: Activity) {
    val root = FrameLayout(activity)
    val connect = button("连接电脑", true)
    val cancel = button("取消连接")
    val diagnostics = button("复制连接诊断")
    val liveDiagnostics = remoteButton("诊断")
    val statusButton = remoteButton("状态")
    val status = label("正在连接…", 13.5f, UiTheme.muted)
    val viewport = FrameLayout(activity)
    val win = remoteButton("Win")
    val capture = remoteButton("捕获鼠标")
    val disconnect = remoteButton("断开", true)
    val fullscreen = remoteButton("全屏")
    val displayMode = remoteButton("显示：适应")
    val zoomView = remoteButton("缩放查看")
    val audio = remoteButton("声音：开")
    val mic = remoteButton("麦克风：关")
    val camera = remoteButton("摄像头：关")
    val switchCam = remoteButton("切换后置摄像头").apply { visibility = View.GONE }
    val clipboard = remoteButton("剪贴板：开")
    val quality = remoteButton("画质")
    val metrics = label("RTT — · — FPS", 11.5f, UiTheme.hudMuted)
    val touchMode = remoteButton("直接触摸")
    val scrollMode = remoteButton("滚动：平滑跟手")
    var onTouchpadLeftChanged: ((Boolean) -> Unit)? = null
    var onTouchpadRightChanged: ((Boolean) -> Unit)? = null
    var onTouchpadMiddleChanged: ((Boolean) -> Unit)? = null
    var onTouchpadMiddleClick: (() -> Unit)? = null
    var onTouchpadWheelDelta: ((Int) -> Unit)? = null
    var onDrawerOpened: (() -> Unit)? = null
    val floatingMouseToggle = remoteButton("悬浮鼠标：开")
    val more = remoteButton("更多设置")
    val drag = remoteButton("拖动")
    val rightClick = remoteButton("右键")
    val shortcuts = remoteButton("快捷键")
    val rotate = remoteButton("切换竖屏")
    val keyboard = remoteButton("电脑键盘")
    val phoneKeyboard = remoteButton("手机键盘")
    val ime = RemoteImeView(activity)
    val mousePanel = remoteButton("虚拟鼠标")
    val menu = remoteButton("工具栏")
    val hideTools = remoteButton("✕")

    // kuku-style stage chrome: a light, auto-hiding toolbar pinned to the top edge.
    private val stageBar = LinearLayout(activity)
    private val stageActions = LinearLayout(activity)
    private val stageTouch = darkPill("触控", accent = false)
    private val stageKeyboard = darkPill("键盘")
    private val stageMouse = darkPill("鼠标按钮")
    private val stageQuality = darkPill("画质")
    private val stageFull = darkPill("全屏")
    private val stageCenter = darkPill("更多")
    private val stageHide = FrameLayout(activity)
    private val stageHideIcon = IconView(activity, Glyph.CHEVRON, Color.argb(215, 226, 232, 240), 15)
    private val panelTitle = label("更多控制", 15f, Color.WHITE, true)
    private var stageVisible = false
    private val hideStage = Runnable {
        if (connected && !drawerOpen && !keyboardShown() && !mouseShown() && !statusShown()) setStageVisible(false)
    }

    private val footerRow = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
    }
    private val drawerFooter = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
    }
    private var micActive = false
    private var camActive = false
    val keyboardPanel = RemoteKeyboard(activity)
    private val keyboardScroll = ScrollView(activity).apply {
        addView(keyboardPanel, FrameLayout.LayoutParams(-1, dp(384)))
    }
    private val keyboardDock = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    val mousePad = FrameLayout(activity)
    val mouseLeft = dockButton("左键")
    val mouseRight = dockButton("右键")
    val mouseDrag = dockButton("拖动")
    val mouseClose = dockButton("收起")
    val mouseDock = LinearLayout(activity)
    private val home = ScrollView(activity)
    private val remote = RemoteTouchRouter(activity)
    private val controls = FrameLayout(activity)
    private val floatingMouse = FloatingMousePad(activity)
    private var floatingMouseEnabled = true
    private val drawerScrim = View(activity)
    private val toolPanel = LinearLayout(activity)
    private val remoteHeader = LinearLayout(activity)
    private val headerDot = View(activity)
    private val headerStatus = label("正在连接…", 13f, UiTheme.hudInk, true).apply { maxLines = 1; ellipsize = TextUtils.TruncateAt.END }
    private val headerMetrics = label("RTT — · — FPS", 11.5f, UiTheme.hudMuted).apply { maxLines = 1; ellipsize = TextUtils.TruncateAt.END }
    private val headerButtons = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
    private var hardwareMouse = false
    private var isTouchpadMode = false
    private var hardwareKeyboard = false
    private val remoteStatus = label("正在连接…", 12f, UiTheme.hudInk)
    private val capabilityHint = label("", 11f, UiTheme.hudMuted).apply { visibility = View.GONE }
    private val statusCard = LinearLayout(activity)
    private val gestureHelp = label(ExperienceMessages.GESTURES + " · 点击任意处关闭", 12.5f, UiTheme.hudInk).apply { visibility = View.GONE }
    private val hintPreferences = activity.getSharedPreferences("connection", Activity.MODE_PRIVATE)
    private val overlays = SessionOverlays(hintPreferences.getBoolean("gestureHelpSeen", false))
    private var dismissingGesture = false

    // Edge-docked handle (auto-dims when idle, snaps to left/right edge, zero center clutter)
    private val edgeHandle = FrameLayout(activity)
    private val edgeTab = LinearLayout(activity)
    private val edgeGrip = View(activity)
    private val edgeMicDot = View(activity)
    private val edgeCamDot = View(activity)
    private var dockRight = hintPreferences.getBoolean("edgeDockRight", true)
    private var dockRatioY = hintPreferences.getFloat("edgeDockRatioY", 0.24f).coerceIn(0f, 1f)
    private var drawerOpen = false
    private val fadeHandle = Runnable {
        if (!drawerOpen && connected) {
            edgeHandle.animate().alpha(0.38f).setDuration(300).start()
        }
    }

    private val reconnectText = label("重连中", 11.5f, UiTheme.stageInk)
    private val reconnectSpin = ProgressBar(activity, null, android.R.attr.progressBarStyleSmall).apply {
        indeterminateTintList = ColorStateList.valueOf(UiTheme.brand)
    }
    private val reconnectIndicator = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        background = UiTheme.shape(activity, UiTheme.stageBar, 14, UiTheme.line)
        elevation = dp(4).toFloat()
        setPadding(dp(10), 0, dp(12), 0)
        addView(reconnectSpin, LinearLayout.LayoutParams(dp(16), dp(16)))
        addView(reconnectText, LinearLayout.LayoutParams(-2, -2).apply { leftMargin = dp(6) })
        visibility = View.GONE
    }
    private val progress = ProgressBar(activity)
    private val toolbarHost = FrameLayout(activity)
    private var safeLeft = 0; private var safeTop = 0; private var safeRight = 0; private var safeBottom = 0
    private val homeContent = LinearLayout(activity)
    private var connected = false
    private var connectedAt = 0L
    private var sessionMessage = "正在连接…"
    private var imeHeight = 0
    var keyboardOcclusion = 0
        private set
    private val autoHide = Runnable { showTools(false) }
    private var chrome: SessionChrome = when (layoutMode(activity.resources.configuration.smallestScreenWidthDp)) {
        LayoutMode.PHONE -> PhoneSessionChrome(activity)
        LayoutMode.TABLET -> TabletSessionChrome(activity)
    }

    init {
        mousePanel.visibility = View.GONE
        rightClick.visibility = View.GONE
        drag.visibility = View.GONE
        root.setBackgroundColor(UiTheme.bg)
        home.isFillViewport = true
        root.addView(home, FrameLayout.LayoutParams(-1, -1))
        val center = FrameLayout(activity)
        home.addView(center, FrameLayout.LayoutParams(-1, -1))
        homeContent.orientation = LinearLayout.VERTICAL
        homeContent.gravity = Gravity.CENTER_HORIZONTAL
        homeContent.background = UiTheme.card(activity)
        homeContent.elevation = dp(8).toFloat()
        homeContent.setPadding(dp(22), dp(20), dp(22), dp(22))
        center.addView(homeContent, FrameLayout.LayoutParams(-1, -2, Gravity.CENTER))
        center.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            val avail = (center.width - dp(32)).coerceAtLeast(dp(260))
            val width = minOf(avail, dp(420))
            if (homeContent.layoutParams.width != width) {
                homeContent.layoutParams = (homeContent.layoutParams as FrameLayout.LayoutParams).apply { this.width = width }
            }
        }
        homeContent.addView(QingluLandscapeView(activity, showMoon = true, cornerRadiusDp = 18),
            LinearLayout.LayoutParams(-1, dp(92)).apply { bottomMargin = dp(18) })
        homeContent.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(VeloDeskLogo(activity, 44), LinearLayout.LayoutParams(dp(44), dp(44)).apply { rightMargin = dp(12) })
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(TextView(activity).apply {
                    text = "VeloDesk"; textSize = 23f; setTextColor(UiTheme.ink)
                    typeface = UiTheme.serif()
                    includeFontPadding = false
                })
                addView(TextView(activity).apply {
                    text = "青绿远控 · 端到端加密"; textSize = 11f; setTextColor(UiTheme.muted)
                    includeFontPadding = false
                    letterSpacing = .08f
                    setPadding(0, dp(4), 0, 0)
                })
            }, LinearLayout.LayoutParams(0, -2, 1f))
        }, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(16) })
        // Route / security chips, the same language the session toolbar uses.
        homeContent.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_HORIZONTAL
            listOf("端到端加密" to UiTheme.brandDeep, "自动择优线路" to UiTheme.brandDeep, "断线重连" to UiTheme.brandDeep)
                .forEachIndexed { index, (chipText, ink) ->
                    addView(label(chipText, 10.5f, ink, true).apply {
                        setPadding(dp(10), dp(4), dp(10), dp(4))
                        background = UiTheme.stageChip(activity, if (index == 0) UiTheme.soft else UiTheme.surfaceSoft, UiTheme.softBorder)
                    }, LinearLayout.LayoutParams(-2, -2).apply { if (index > 0) leftMargin = dp(6) })
                }
        }, LinearLayout.LayoutParams(-1, -2).apply { bottomMargin = dp(14) })
        status.gravity = Gravity.CENTER
        status.background = UiTheme.shape(activity, UiTheme.softer, 12, UiTheme.line)
        status.setPadding(dp(14), dp(8), dp(14), dp(8))
        homeContent.addView(status, LinearLayout.LayoutParams(-1, -2))
        progress.indeterminateTintList = ColorStateList.valueOf(UiTheme.brand)
        homeContent.addView(progress, LinearLayout.LayoutParams(dp(32), dp(32)).apply {
            gravity = Gravity.CENTER_HORIZONTAL; topMargin = dp(20); bottomMargin = dp(2)
        })
        homeContent.addView(cancel, spaced(18, 50))
        homeContent.addView(connect, spaced(10, 52)); connect.visibility = View.GONE
        homeContent.addView(diagnostics, spaced(10, 46))
        diagnostics.visibility = View.GONE

        remote.setBackgroundColor(Color.BLACK)
        remote.visibility = View.GONE
        remote.routingEnabled = { connected && !drawerOpen }
        remote.targetResolver = ::resolveTouchTarget
        remote.viewForTarget = ::viewForTouchTarget
        root.addView(remote, FrameLayout.LayoutParams(-1, -1))
        viewport.setBackgroundColor(Color.BLACK)
        remote.addView(viewport, FrameLayout.LayoutParams(-1, -1))
        remote.addView(controls, FrameLayout.LayoutParams(-1, -1))

        // Status popover (only shown when explicitly opened)
        remoteStatus.setTextColor(UiTheme.stageInk)
        metrics.setTextColor(UiTheme.stageMuted)
        capabilityHint.setTextColor(UiTheme.stageMuted)
        controls.addView(statusCard.apply {
            orientation = LinearLayout.VERTICAL
            background = UiTheme.shape(activity, UiTheme.surface, 16, UiTheme.line)
            elevation = dp(10).toFloat()
            setPadding(dp(15), dp(10), dp(15), dp(10))
            addView(remoteStatus); addView(metrics); addView(capabilityHint)
        }, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.START).apply { setMargins(dp(12), dp(112), dp(56), 0) })
        statusCard.visibility = View.GONE

        // Scrim behind open drawer: elevated above all non-drawer controls so it cleanly isolates them.
        drawerScrim.setBackgroundColor(UiTheme.hudScrim)
        drawerScrim.elevation = dp(14).toFloat()
        drawerScrim.isClickable = true
        drawerScrim.isFocusable = true
        drawerScrim.visibility = View.GONE
        drawerScrim.setOnClickListener { showTools(false) }
        controls.addView(drawerScrim, FrameLayout.LayoutParams(-1, -1))

        controls.addView(
            floatingMouse,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )
        floatingMouse.visibility = View.GONE
        floatingMouse.onLeftButtonChanged = { down -> onTouchpadLeftChanged?.invoke(down) }
        floatingMouse.onRightButtonChanged = { down -> onTouchpadRightChanged?.invoke(down) }
        floatingMouse.onMiddleButtonChanged = { down -> onTouchpadMiddleChanged?.invoke(down) }
        floatingMouse.onMiddleClick = { onTouchpadMiddleClick?.invoke() }
        floatingMouse.onWheelDelta = { delta -> onTouchpadWheelDelta?.invoke(delta) }

        // Dark frosted secondary control drawer matching the floating mouse buttons.
        toolPanel.orientation = LinearLayout.VERTICAL
        toolPanel.background = darkCardBackground(20)
        toolPanel.elevation = dp(16).toFloat()
        toolPanel.isClickable = true
        toolPanel.isFocusable = false
        controls.addView(toolPanel, FrameLayout.LayoutParams(dp(340), -2, Gravity.TOP or Gravity.END).apply {
            setMargins(dp(10), dp(72), dp(10), dp(10))
        })

        remoteHeader.gravity = Gravity.CENTER_VERTICAL
        remoteHeader.setPadding(dp(16), dp(12), dp(10), dp(8))
        remoteHeader.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(panelTitle)
            addView(label("次要设置与影音开关", 10.5f, Color.argb(170, 178, 190, 208)).apply { setPadding(0, dp(2), 0, 0) })
        }, LinearLayout.LayoutParams(0, -2, 1f))
        hideTools.apply {
            textSize = 13f
            minWidth = dp(32); minimumWidth = dp(32)
            minHeight = dp(32); minimumHeight = dp(32)
            setPadding(0, 0, 0, 0)
        }
        headerButtons.addView(hideTools, LinearLayout.LayoutParams(dp(32), dp(32)))
        remoteHeader.addView(headerButtons, LinearLayout.LayoutParams(-2, -2))
        toolPanel.addView(remoteHeader)
        toolPanel.addView(View(activity).apply { setBackgroundColor(Color.argb(38, 255, 255, 255)) },
            LinearLayout.LayoutParams(-1, maxOf(1, dp(1))))

        remoteStatus.accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        toolPanel.addView(toolbarHost)

        // Low-emphasis footer: advanced settings + diagnostics.
        drawerFooter.addView(View(activity).apply { setBackgroundColor(Color.argb(34, 255, 255, 255)) },
            LinearLayout.LayoutParams(-1, maxOf(1, dp(1))))
        footerRow.setPadding(dp(14), dp(10), dp(14), dp(12))
        footerRow.addView(more, LinearLayout.LayoutParams(0, dp(38), 1f))
        footerRow.addView(liveDiagnostics, LinearLayout.LayoutParams(dp(72), dp(38)).apply { leftMargin = dp(8) })
        drawerFooter.addView(footerRow, LinearLayout.LayoutParams(-1, -2))
        toolPanel.addView(drawerFooter, LinearLayout.LayoutParams(-1, -2))

        configureToolbar()

        // Stage toolbar: connection chips on top, quick pills underneath (auto-hides when idle).
        // Single-row compact dark frosted top capsule: primary actions only.
        stageBar.orientation = LinearLayout.HORIZONTAL
        stageBar.gravity = Gravity.CENTER_VERTICAL
        stageBar.isClickable = true
        stageBar.isFocusable = false
        stageBar.background = darkCardBackground(16, alpha = 232)
        stageBar.elevation = dp(12).toFloat()
        stageBar.setPadding(dp(10), dp(6), dp(6), dp(6))
        stageBar.visibility = View.GONE
        controls.addView(stageBar, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.CENTER_HORIZONTAL).apply {
            setMargins(dp(10), dp(10), dp(10), 0)
        })
        headerDot.background = UiTheme.shape(activity, UiTheme.success, 4)
        headerStatus.setTextColor(Color.WHITE)
        headerMetrics.setTextColor(Color.rgb(206, 222, 248))
        headerMetrics.textSize = 10.5f
        headerMetrics.setPadding(dp(7), dp(3), dp(7), dp(3))
        headerMetrics.maxWidth = dp(112)
        headerMetrics.background = UiTheme.shape(activity, Color.argb(120, 47, 124, 246), 8)
        headerMetrics.setOnClickListener { statusButton.performClick() }
        stageBar.addView(headerDot, LinearLayout.LayoutParams(dp(8), dp(8)).apply { rightMargin = dp(6) })
        stageBar.addView(headerMetrics, LinearLayout.LayoutParams(-2, -2).apply { rightMargin = dp(8) })

        stageActions.orientation = LinearLayout.HORIZONTAL
        stageActions.gravity = Gravity.CENTER_VERTICAL
        listOf(stageTouch, stageMouse, stageKeyboard, stageQuality).forEachIndexed { index, pill ->
            stageActions.addView(pill, LinearLayout.LayoutParams(-2, dp(34)).apply {
                if (index > 0) leftMargin = dp(5)
            })
        }
        stageTouch.setOnClickListener { scheduleStageHide(); touchMode.performClick() }
        stageMouse.setOnClickListener { scheduleStageHide(); floatingMouseToggle.performClick() }
        stageKeyboard.setOnClickListener { scheduleStageHide(); keyboard.performClick() }
        stageQuality.setOnClickListener { scheduleStageHide(); if (quality.isEnabled) quality.performClick() }
        stageFull.setOnClickListener { scheduleStageHide(); fullscreen.performClick() }
        stageCenter.setOnClickListener { showTools(true) }
        stageHide.apply {
            background = darkRippleDrawable(Color.TRANSPARENT, Color.argb(56, 255, 255, 255), 15)
            isClickable = true
            isFocusable = true
            contentDescription = "收起工具栏"
            stageHideIcon.rotation = -90f
            addView(stageHideIcon, FrameLayout.LayoutParams(dp(15), dp(15), Gravity.CENTER))
            setOnClickListener { setStageVisible(false) }
        }
        stageBar.addView(HorizontalScrollView(activity).apply {
            isHorizontalScrollBarEnabled = false
            addView(stageActions)
        }, LinearLayout.LayoutParams(-2, dp(34)).apply { weight = 1f })
        stageBar.addView(View(activity).apply { setBackgroundColor(Color.argb(44, 255, 255, 255)) },
            LinearLayout.LayoutParams(maxOf(1, dp(1)), dp(18)).apply { leftMargin = dp(6); rightMargin = dp(6) })
        stageBar.addView(stageCenter, LinearLayout.LayoutParams(-2, dp(34)))
        stageBar.addView(disconnect, LinearLayout.LayoutParams(-2, dp(34)).apply { leftMargin = dp(5) })
        stageBar.addView(stageHide, LinearLayout.LayoutParams(dp(30), dp(30)).apply { leftMargin = dp(3) })

        // Edge pull-tab: taps reveal the toolbar, dragging re-docks it.
        edgeTab.orientation = LinearLayout.VERTICAL
        edgeTab.gravity = Gravity.CENTER
        edgeGrip.background = UiTheme.shape(activity, Color.argb(228, 255, 255, 255), 2)
        edgeMicDot.background = UiTheme.shape(activity, UiTheme.hudTileActiveStroke, 3)
        edgeMicDot.visibility = View.GONE
        edgeCamDot.background = UiTheme.shape(activity, UiTheme.success, 3)
        edgeCamDot.visibility = View.GONE
        edgeTab.addView(edgeMicDot, LinearLayout.LayoutParams(dp(5), dp(5)).apply { bottomMargin = dp(5) })
        edgeTab.addView(edgeGrip, LinearLayout.LayoutParams(dp(4), dp(22)))
        edgeTab.addView(edgeCamDot, LinearLayout.LayoutParams(dp(5), dp(5)).apply { topMargin = dp(5) })
        edgeHandle.addView(edgeTab, FrameLayout.LayoutParams(dp(24), dp(68), Gravity.CENTER_VERTICAL or Gravity.END))
        edgeHandle.contentDescription = "展开会话工具栏"
        controls.addView(edgeHandle, FrameLayout.LayoutParams(dp(34), dp(76), Gravity.TOP or Gravity.START))
        applyEdgeHandleAppearance()
        makeEdgeDraggable(edgeHandle)
        edgeHandle.setOnClickListener { setStageVisible(true) }
        edgeHandle.setOnLongClickListener { showTools(true); true }
        menu.setOnClickListener { showTools(true) }

        controls.addView(reconnectIndicator, FrameLayout.LayoutParams(-2, dp(32), Gravity.BOTTOM or Gravity.START).apply {
            setMargins(dp(12), 0, 0, dp(12))
        })
        statusButton.setOnClickListener { toggleStatus() }
        statusCard.setOnClickListener { hideStatus() }
        gestureHelp.setPadding(dp(16), dp(10), dp(16), dp(10))
        gestureHelp.background = UiTheme.shape(activity, UiTheme.hudBg, 14, UiTheme.hudLine)
        controls.addView(gestureHelp, FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL).apply {
            setMargins(dp(20), 0, dp(20), dp(16))
        })
        hideTools.setOnClickListener { showTools(false) }

        // Floating dark frosted virtual trackpad dock
        mouseDock.orientation = LinearLayout.VERTICAL
        mouseDock.setPadding(dp(12), dp(8), dp(12), dp(12))
        mouseDock.background = UiTheme.shape(activity, UiTheme.hudBg, 20, UiTheme.hudLine)
        mouseDock.elevation = dp(10).toFloat()
        val mouseHeading = LinearLayout(activity).apply {
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(2), 0, 0, dp(2))
        }
        val handle = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(IconView(activity, Glyph.MENU, UiTheme.hudMuted, 14),
                LinearLayout.LayoutParams(dp(14), dp(14)).apply { rightMargin = dp(8) })
            addView(label("触控板", 12.5f, UiTheme.hudMuted))
        }
        mouseHeading.addView(handle, LinearLayout.LayoutParams(0, dp(40), 1f))
        mouseClose.apply {
            minWidth = dp(52); minimumWidth = dp(52)
            minHeight = dp(38); minimumHeight = dp(38)
        }
        mouseHeading.addView(mouseClose, LinearLayout.LayoutParams(dp(56), dp(38)))
        mouseDock.addView(mouseHeading)
        mousePad.background = UiTheme.shape(activity, Color.argb(190, 9, 16, 14), 14, UiTheme.hudLine)
        mousePad.contentDescription = "虚拟触控板，滑动移动，轻点左键，长按右键，双指滚动"
        mousePad.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            addView(IconView(activity, Glyph.MOUSE, Color.argb(150, 235, 228, 214), 26))
            addView(label("滑动移动 · 轻点左键 · 长按右键", 10.5f, UiTheme.hudMuted).apply {
                gravity = Gravity.CENTER
                setPadding(0, dp(6), 0, 0)
            })
        }, FrameLayout.LayoutParams(-1, -1))
        mouseDock.addView(mousePad, LinearLayout.LayoutParams(-1, dp(100)).apply { topMargin = dp(6) })
        val mouseRow = LinearLayout(activity)
        listOf(mouseLeft, mouseRight, mouseDrag).also { buttons ->
            buttons.forEachIndexed { idx, btn ->
                mouseRow.addView(btn, LinearLayout.LayoutParams(0, dp(44), 1f).apply {
                    topMargin = dp(8)
                    if (idx > 0) leftMargin = dp(6)
                })
            }
        }
        mouseDock.addView(mouseRow)
        controls.addView(mouseDock, FrameLayout.LayoutParams(dp(288), -2, Gravity.BOTTOM or Gravity.END).apply {
            bottomMargin = dp(12); rightMargin = dp(12)
        })
        makeDraggable(handle, mouseDock)

        keyboardPanel.visibility = View.GONE
        keyboardScroll.visibility = View.GONE
        mouseDock.visibility = View.GONE
        val keyboardHeading = LinearLayout(activity).apply {
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(14), dp(6), dp(10), dp(4))
        }
        val keyboardHandle = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(IconView(activity, Glyph.KEYBOARD, UiTheme.hudMuted, 15),
                LinearLayout.LayoutParams(dp(15), dp(15)).apply { rightMargin = dp(8) })
            addView(label("电脑键盘", 12.5f, UiTheme.hudMuted))
        }
        val closeKbd = dockButton("收起").apply { setOnClickListener { showKeyboard(false) } }
        keyboardHeading.addView(keyboardHandle, LinearLayout.LayoutParams(0, dp(40), 1f))
        keyboardHeading.addView(closeKbd, LinearLayout.LayoutParams(dp(68), dp(38)))
        keyboardDock.background = UiTheme.shape(activity, UiTheme.hudBg, 18, UiTheme.hudLine)
        keyboardDock.elevation = dp(10).toFloat()
        keyboardDock.addView(keyboardHeading)
        keyboardDock.addView(keyboardScroll, LinearLayout.LayoutParams(-1, 0, 1f))
        keyboardDock.visibility = View.GONE
        controls.addView(keyboardDock, FrameLayout.LayoutParams(-1, dp(300), Gravity.BOTTOM))
        if (layoutMode(activity.resources.configuration.smallestScreenWidthDp) == LayoutMode.TABLET) {
            makeDraggable(keyboardHandle, keyboardDock)
        }
        remote.addView(ime, FrameLayout.LayoutParams(1, 1))
        controls.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            positionEdgeHandle()
            positionFloatingMouse()
        }
        remote.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            updateKeyboardSpace()
            mouseDock.translationX = 0f; mouseDock.translationY = 0f
        }
        setBusy(false)
    }

    fun setBusy(busy: Boolean) {
        connect.isEnabled = !busy
        connect.text = if (busy) "连接中…" else "连接电脑"
        progress.visibility = if (busy) View.VISIBLE else View.GONE
        cancel.visibility = if (busy) View.VISIBLE else View.GONE
        if (busy) connect.visibility = View.GONE
    }

    fun showFailure() {
        progress.visibility = View.GONE
        connect.text = "重新连接"
        connect.isEnabled = true
        connect.visibility = View.VISIBLE
        cancel.text = "返回首页"
        cancel.visibility = View.VISIBLE
    }

    fun setCapture(active: Boolean) {
        capture.text = if (active) "释放鼠标" else "捕获鼠标"
        selected(capture, active)
    }

    fun setMic(active: Boolean) {
        micActive = active
        mic.text = if (active) "麦克风：开" else "麦克风：关"
        selected(mic, active)
        edgeMicDot.visibility = if (active) View.VISIBLE else View.GONE
        wakeEdgeHandle()
    }

    fun setCamera(active: Boolean, front: Boolean) {
        camActive = active
        camera.text = if (active) "摄像头：开" else "摄像头：关"
        selected(camera, active)
        switchCam.visibility = if (active) View.VISIBLE else View.GONE
        switchCam.text = if (front) "切换后置摄像头" else "切换前置摄像头"
        edgeCamDot.visibility = if (active) View.VISIBLE else View.GONE
        wakeEdgeHandle()
    }

    fun configureToolbar() {
        val inputAndControl = (if (hardwareKeyboard) emptyList() else listOf(keyboard, phoneKeyboard, win)) +
            listOfNotNull(shortcuts, if (hardwareMouse) capture else zoomView) +
            (if (!hardwareMouse && isTouchpadMode) listOf(mousePanel, rightClick, drag) else emptyList())
        val displayAndMedia = listOf(audio, mic, camera, switchCam, fullscreen, displayMode)
        val all = listOf(
            statusButton, quality, displayMode, zoomView, audio, mic, camera, switchCam,
            clipboard, phoneKeyboard, keyboard, mousePanel, fullscreen, touchMode, floatingMouseToggle,
            rightClick, drag, win, capture, rotate, scrollMode, shortcuts
        )
        for (control in all) (control.parent as? ViewGroup)?.removeView(control)
        toolbarHost.removeAllViews()
        chrome = when (layoutMode(activity.resources.configuration.smallestScreenWidthDp)) {
            LayoutMode.PHONE -> PhoneSessionChrome(activity)
            LayoutMode.TABLET -> TabletSessionChrome(activity)
        }
        val sections = listOf(
            "输入与控制" to inputAndControl,
            "画面与影音" to displayAndMedia
        ).filter { pair -> pair.second.isNotEmpty() }

        val fullExtras = setOf(switchCam)
        (inputAndControl + displayAndMedia + more + liveDiagnostics + disconnect).forEach {
            it.setOnTouchListener { _, _ -> postponeTools(); false }
        }
        chrome.tools(controls, toolPanel, remoteHeader, dockRight, panelTopInset())
        chrome.toolbar(toolbarHost, sections, fullExtras)
        applyDrawerCorners()
        stageTouch.visibility = if (hardwareMouse) View.GONE else View.VISIBLE
        stageTouch.text = if (isTouchpadMode) "触控板" else "直接触摸"
        selected(stageTouch, isTouchpadMode)
        stageMouse.visibility = if (hardwareMouse) View.GONE else View.VISIBLE
        selected(stageMouse, floatingMouseEnabled && !hardwareMouse)
        stageKeyboard.visibility = if (hardwareKeyboard) View.GONE else View.VISIBLE
    }

    private fun panelTopInset(): Int {
        val barHeight = if (stageBar.height > 0) stageBar.height else dp(48)
        return dp(10) + barHeight + dp(8)
    }

    private fun applyDrawerCorners() {
        toolPanel.background = darkCardBackground(20, alpha = 240)
    }

    /** Physical mouse / keyboard attached or removed: rebuild only when the answer changes. */
    fun setHardware(mouse: Boolean, keyboard: Boolean) {
        if (mouse == hardwareMouse && keyboard == hardwareKeyboard) { updateFloatingMouseVisibility(); return }
        hardwareMouse = mouse; hardwareKeyboard = keyboard
        configureToolbar()
        updateFloatingMouseVisibility()
    }

    fun hasHardwareMouse() = hardwareMouse

    /** Passive events update the card content only; nothing is shown over the picture. */
    fun message(text: String, error: Boolean = false) {
        status.text = text
        status.setTextColor(if (error) UiTheme.danger else UiTheme.muted)
        status.background = UiTheme.shape(
            activity,
            if (error) UiTheme.dangerSoft else UiTheme.softer,
            12,
            if (error) UiTheme.dangerBorder else UiTheme.line
        )
        sessionMessage = text
        updateSessionStatus()
    }

    fun updateMetrics(text: String) {
        val line = text.lineSequence().first()
        if (metrics.text.toString() != line) metrics.text = line
        if (headerMetrics.text.toString() != line) headerMetrics.text = line
        updateSessionStatus()
    }

    fun showStatus() {
        if (!connected) return
        overlays.show(SessionOverlays.Kind.STATUS, android.os.SystemClock.elapsedRealtime())
        statusCard.visibility = View.VISIBLE
        statusCard.alpha = 1f
        updateSessionStatus()
    }

    fun hideStatus() {
        overlays.close(SessionOverlays.Kind.STATUS)
        statusCard.visibility = View.GONE
    }

    fun toggleStatus() { if (statusShown()) hideStatus() else showStatus() }
    fun statusShown() = statusCard.visibility == View.VISIBLE

    /** A tap on the picture dismisses the manually opened status card. */
    fun consumeStatusTap(): Boolean = if (statusShown()) { hideStatus(); true } else false

    fun setReconnecting(active: Boolean, text: String = "重连中") {
        if (reconnectText.text.toString() != text) reconnectText.text = text
        reconnectIndicator.visibility = if (connected && active) View.VISIBLE else View.GONE
        if (connected && active) setStageVisible(true)
    }

    fun showGestureHelp() {
        overlays.show(SessionOverlays.Kind.GESTURE, android.os.SystemClock.elapsedRealtime())
        gestureHelp.visibility = if (overlays.gestureDismissed) View.GONE else View.VISIBLE
    }

    fun consumeGestureHelp(action: Int): Boolean {
        if (gestureHelp.visibility == View.VISIBLE && action == MotionEvent.ACTION_DOWN) {
            overlays.close(SessionOverlays.Kind.GESTURE)
            hintPreferences.edit().putBoolean("gestureHelpSeen", true).apply()
            gestureHelp.visibility = View.GONE
            dismissingGesture = true
        }
        val consumed = dismissingGesture
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) dismissingGesture = false
        return consumed
    }

    private fun updateSessionStatus() {
        if (!connected) {
            remoteStatus.text = sessionMessage
            headerStatus.text = sessionMessage
            return
        }
        val seconds = (android.os.SystemClock.elapsedRealtime() - connectedAt) / 1000
        val clock = "%02d:%02d".format(seconds / 60, seconds % 60)
        remoteStatus.text = "$sessionMessage · 已加密 · ${quality.text} · $clock"
        val summary = "$sessionMessage · $clock"
        if (headerStatus.text.toString() != summary) headerStatus.text = summary
    }

    fun capabilities(textSupported: Boolean, clipboardSupported: Boolean) {
        phoneKeyboard.isEnabled = textSupported
        phoneKeyboard.tooltipText = if (textSupported) "" else "电脑端暂不支持文字输入，请更新电脑端"
        clipboard.isEnabled = clipboardSupported
        clipboard.tooltipText = if (clipboardSupported) "" else "电脑端暂不支持剪贴板同步，请更新电脑端"
        capabilityHint.text = listOfNotNull(
            if (!textSupported) "电脑端暂不支持文字输入" else null,
            if (!clipboardSupported) "电脑端暂不支持剪贴板同步" else null
        ).joinToString("；")
        capabilityHint.visibility = if (capabilityHint.text.isEmpty() || clipboard.visibility == View.GONE) View.GONE else View.VISIBLE
    }

    fun hint(text: String) {
        sessionMessage = text
        updateSessionStatus()
    }

    fun showRemote(connected: Boolean) {
        this.connected = connected
        updateFloatingMouseVisibility()
        if (connected) connectedAt = android.os.SystemClock.elapsedRealtime()
        statusCard.visibility = View.GONE
        reconnectIndicator.visibility = View.GONE
        if (!connected) gestureHelp.visibility = View.GONE
        liveDiagnostics.isEnabled = connected
        liveDiagnostics.tooltipText = if (connected) "" else "尚无会话诊断"
        if (connected) capabilities(false, false)
        root.setBackgroundColor(if (connected) Color.BLACK else UiTheme.bg)
        home.visibility = if (connected) View.GONE else View.VISIBLE
        remote.visibility = if (connected) View.VISIBLE else View.GONE
        showTools(false); showKeyboard(false); showMouse(false)
        if (connected) {
            positionEdgeHandle()
            wakeEdgeHandle()
            setStageVisible(true)
        } else {
            root.removeCallbacks(fadeHandle)
            root.removeCallbacks(hideStage)
            stageVisible = false
            stageBar.visibility = View.GONE
            setBusy(false)
            keyboardPanel.clearModifiers()
        }
    }

    fun setFullscreen(full: Boolean) {
        fullscreen.text = if (full) "退出全屏" else "全屏"
        stageFull.text = if (full) "退出全屏" else "全屏"
        selected(stageFull, full)
    }

    fun setLandscape(landscape: Boolean) { rotate.text = if (landscape) "切换竖屏" else "切换横屏" }

    /** Reveals or folds the top toolbar; it auto-folds again when the session is left untouched. */
    fun setStageVisible(show: Boolean) {
        if (!connected) {
            stageVisible = false
            stageBar.visibility = View.GONE
            return
        }
        if (stageVisible == show) return
        stageVisible = show
        stageBar.animate().cancel()
        root.removeCallbacks(hideStage)
        if (show) {
            stageBar.visibility = View.VISIBLE
            stageBar.alpha = 0f
            stageBar.translationY = -dp(16).toFloat()
            stageBar.animate().alpha(1f).translationY(0f).setDuration(180)
                .setInterpolator(DecelerateInterpolator()).start()
            edgeHandle.visibility = if (drawerOpen) View.GONE else View.VISIBLE
            scheduleStageHide()
        } else {
            stageBar.animate().alpha(0f).translationY(-dp(16).toFloat()).setDuration(150).withEndAction {
                if (!stageVisible) stageBar.visibility = View.GONE
            }.start()
            if (connected && !drawerOpen) {
                edgeHandle.visibility = View.VISIBLE
                wakeEdgeHandle()
            }
        }
        if (drawerOpen) chrome.tools(controls, toolPanel, remoteHeader, dockRight, panelTopInset())
    }

    fun stageBarShown() = stageVisible

    private fun scheduleStageHide() {
        root.removeCallbacks(hideStage)
        if (connected && stageVisible && !drawerOpen) root.postDelayed(hideStage, 8000)
    }

    fun showTools(show: Boolean) {
        drawerOpen = show
        if (show) {
            remote.cancelActiveTouches()
            onDrawerOpened?.invoke()
        }
        updateFloatingMouseVisibility()
        toolPanel.animate().cancel()
        drawerScrim.animate().cancel()
        root.removeCallbacks(autoHide)
        if (show) {
            showKeyboard(false)
            showMouse(false)
            updateSessionStatus()
            setStageVisible(true)
            root.removeCallbacks(hideStage)
            chrome.tools(controls, toolPanel, remoteHeader, dockRight, panelTopInset())
            applyDrawerCorners()
            overlays.show(SessionOverlays.Kind.TOOLS, android.os.SystemClock.elapsedRealtime())
            edgeHandle.visibility = View.GONE
            root.removeCallbacks(fadeHandle)
            drawerScrim.visibility = View.VISIBLE
            drawerScrim.alpha = 0f
            drawerScrim.animate().alpha(1f).setDuration(180).start()
            toolPanel.visibility = View.VISIBLE
            toolPanel.alpha = 1f
            if (chrome.isSideDrawer()) {
                val shift = (toolPanel.layoutParams.width.takeIf { it > 0 } ?: dp(340)).toFloat()
                toolPanel.translationY = 0f
                toolPanel.translationX = if (dockRight) shift else -shift
                toolPanel.animate().translationX(0f).setDuration(180).setInterpolator(DecelerateInterpolator()).start()
            } else {
                toolPanel.translationX = 0f
                toolPanel.translationY = dp(40).toFloat()
                toolPanel.alpha = 0f
                toolPanel.animate().translationY(0f).alpha(1f).setDuration(180).setInterpolator(DecelerateInterpolator()).start()
            }
            if (connected) postponeTools()
        } else {
            overlays.close(SessionOverlays.Kind.TOOLS)
            drawerScrim.visibility = View.GONE
            toolPanel.visibility = View.GONE
            toolPanel.translationX = 0f
            toolPanel.translationY = 0f
            edgeHandle.visibility = if (connected) View.VISIBLE else View.GONE
            if (connected) {
                positionEdgeHandle()
                wakeEdgeHandle()
                scheduleStageHide()
            }
        }
    }

    fun toolsShown() = drawerOpen
    private fun postponeTools() {
        root.removeCallbacks(autoHide)
        if (connected && drawerOpen) root.postDelayed(autoHide, 20000)
    }

    fun showKeyboard(show: Boolean) {
        if (show) overlays.show(SessionOverlays.Kind.KEYBOARD, android.os.SystemClock.elapsedRealtime())
        else overlays.close(SessionOverlays.Kind.KEYBOARD)
        keyboardPanel.visibility = if (show) View.VISIBLE else View.GONE
        keyboardScroll.visibility = keyboardPanel.visibility
        keyboardDock.visibility = keyboardPanel.visibility
        selected(stageKeyboard, show)
        if (show) { showMouse(false); showTools(false); setStageVisible(true) } else keyboardPanel.clearModifiers()
        if (!show) scheduleStageHide()
        updateKeyboardSpace()
    }

    fun showMouse(show: Boolean) {
        if (show) overlays.show(SessionOverlays.Kind.MOUSE, android.os.SystemClock.elapsedRealtime())
        else overlays.close(SessionOverlays.Kind.MOUSE)
        mouseDock.visibility = if (show) View.VISIBLE else View.GONE
        if (show) { showKeyboard(false); showTools(false) }
        if (!show) scheduleStageHide()
    }

    fun keyboardShown() = keyboardPanel.visibility == View.VISIBLE
    fun mouseShown() = mouseDock.visibility == View.VISIBLE
    fun setImeHeight(height: Int) { imeHeight = height; updateKeyboardSpace() }

    fun safeInsets(left: Int, top: Int, right: Int, bottom: Int) {
        safeLeft = left; safeTop = top; safeRight = right; safeBottom = bottom
        controls.setPadding(left, top, right, bottom)
        positionEdgeHandle()
        positionFloatingMouse()
        updateKeyboardSpace()
    }

    private fun updateKeyboardSpace() {
        if (controls.width <= 0 || controls.height <= 0) return
        val bottom = maxOf(safeBottom, chrome.keyboard(controls, keyboardDock, keyboardShown(), imeHeight))
        keyboardOcclusion = bottom - safeBottom
        val p = viewport.layoutParams as FrameLayout.LayoutParams
        if (p.leftMargin != safeLeft || p.topMargin != safeTop || p.rightMargin != safeRight || p.bottomMargin != bottom) {
            p.setMargins(safeLeft, safeTop, safeRight, bottom)
            viewport.layoutParams = p
        }
        positionFloatingMouse()
    }

    private fun wakeEdgeHandle() {
        root.removeCallbacks(fadeHandle)
        edgeHandle.animate().cancel()
        edgeHandle.alpha = 0.96f
        if (connected && !drawerOpen) root.postDelayed(fadeHandle, 3500)
    }

    private fun applyEdgeHandleAppearance() {
        edgeTab.background = if (dockRight) {
            UiTheme.shapeCorners(activity, UiTheme.stageBar, 12, 0, 0, 12, UiTheme.lineStrong)
        } else {
            UiTheme.shapeCorners(activity, UiTheme.stageBar, 0, 12, 12, 0, UiTheme.lineStrong)
        }
        edgeGrip.setBackgroundColor(UiTheme.stageMuted)
        val lp = edgeTab.layoutParams as FrameLayout.LayoutParams
        lp.gravity = Gravity.CENTER_VERTICAL or (if (dockRight) Gravity.END else Gravity.START)
        edgeTab.layoutParams = lp
    }

    private fun positionEdgeHandle() {
        val availW = controls.width - controls.paddingLeft - controls.paddingRight
        val availH = controls.height - controls.paddingTop - controls.paddingBottom
        if (availW <= 0 || availH <= 0) return
        val lp = edgeHandle.layoutParams as FrameLayout.LayoutParams
        val handleW = lp.width.takeIf { it > 0 } ?: dp(34)
        val handleH = lp.height.takeIf { it > 0 } ?: dp(76)
        val topMin = dp(72)
        val bottomMax = (availH - dp(44)).coerceAtLeast(topMin + handleH)
        val span = (bottomMax - handleH - topMin).coerceAtLeast(0)
        var targetTop = EdgeDockMath.clampY(topMin + dockRatioY * span, topMin, bottomMax, handleH).toInt()
        // Keep the edge pull-tab clear of the right-edge scroll wheel capsule.
        if (dockRight && floatingMouse.visibility == View.VISIBLE) {
            val bandTop = floatingMouse.rightBandTopPx()
            val bandBottom = floatingMouse.rightBandBottomPx()
            val gap = dp(8)
            if (bandBottom > bandTop && targetTop + handleH > bandTop - gap && targetTop < bandBottom + gap) {
                val above = bandTop - gap - handleH
                val below = bandBottom + gap
                targetTop = when {
                    above >= topMin -> above
                    below + handleH <= bottomMax -> below
                    else -> targetTop
                }
            }
        }
        val targetLeft = if (dockRight) (availW - handleW).coerceAtLeast(0) else 0
        if (lp.leftMargin != targetLeft || lp.topMargin != targetTop) {
            lp.leftMargin = targetLeft
            lp.topMargin = targetTop
            edgeHandle.layoutParams = lp
        }
        edgeHandle.translationX = 0f
        edgeHandle.translationY = 0f
    }

    fun cancelActiveTouches() {
        remote.cancelActiveTouches()
    }

    private val hitRect = RectF()

    private fun hitView(view: View, x: Float, y: Float): Boolean {
        if (view.visibility != View.VISIBLE || view.width <= 0 || view.height <= 0) return false
        RemoteTouchRouter.rectInAncestor(view, remote, hitRect)
        return hitRect.contains(x, y)
    }

    private fun resolveTouchTarget(x: Float, y: Float): RemoteTouchRouter.Target {
        if (hitView(statusCard, x, y)) return RemoteTouchRouter.Target.STATUS_CARD
        if (hitView(stageBar, x, y)) return RemoteTouchRouter.Target.STAGE_BAR
        if (hitView(keyboardDock, x, y)) return RemoteTouchRouter.Target.KEYBOARD_DOCK
        if (hitView(mouseDock, x, y)) return RemoteTouchRouter.Target.MOUSE_DOCK
        if (hitView(edgeHandle, x, y)) return RemoteTouchRouter.Target.EDGE_HANDLE
        if (floatingMouse.visibility == View.VISIBLE) {
            RemoteTouchRouter.rectInAncestor(floatingMouse, remote, hitRect)
            when (floatingMouse.hitTestControl(x - hitRect.left, y - hitRect.top)) {
                FloatingMousePad.Control.LEFT -> return RemoteTouchRouter.Target.FLOAT_LEFT
                FloatingMousePad.Control.RIGHT -> return RemoteTouchRouter.Target.FLOAT_RIGHT
                FloatingMousePad.Control.MIDDLE -> return RemoteTouchRouter.Target.FLOAT_MIDDLE
                FloatingMousePad.Control.WHEEL -> return RemoteTouchRouter.Target.FLOAT_WHEEL
                null -> {}
            }
        }
        return RemoteTouchRouter.Target.VIEWPORT
    }

    private fun viewForTouchTarget(target: RemoteTouchRouter.Target): View? = when (target) {
        RemoteTouchRouter.Target.STATUS_CARD -> statusCard
        RemoteTouchRouter.Target.STAGE_BAR -> stageBar
        RemoteTouchRouter.Target.KEYBOARD_DOCK -> keyboardDock
        RemoteTouchRouter.Target.MOUSE_DOCK -> mouseDock
        RemoteTouchRouter.Target.EDGE_HANDLE -> edgeHandle
        RemoteTouchRouter.Target.FLOAT_LEFT -> floatingMouse.controlView(FloatingMousePad.Control.LEFT)
        RemoteTouchRouter.Target.FLOAT_RIGHT -> floatingMouse.controlView(FloatingMousePad.Control.RIGHT)
        RemoteTouchRouter.Target.FLOAT_MIDDLE -> floatingMouse.controlView(FloatingMousePad.Control.MIDDLE)
        RemoteTouchRouter.Target.FLOAT_WHEEL -> floatingMouse.controlView(FloatingMousePad.Control.WHEEL)
        RemoteTouchRouter.Target.VIEWPORT -> viewport
    }

    private fun makeEdgeDraggable(handle: View) {
        var startX = 0f; var startY = 0f
        var baseX = 0f; var baseY = 0f
        var moved = false
        var longPressed = false
        val slop = ViewConfiguration.get(activity).scaledTouchSlop
        val longPressTimeout = ViewConfiguration.getLongPressTimeout().toLong()
        val longPressTask = Runnable {
            if (!moved && !drawerOpen && handle.isAttachedToWindow && handle.visibility == View.VISIBLE) {
                longPressed = true
                handle.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                handle.performLongClick()
            }
        }
        handle.setOnTouchListener { v, event ->
            val availW = controls.width - controls.paddingLeft - controls.paddingRight
            val availH = controls.height - controls.paddingTop - controls.paddingBottom
            // Use parent-space coords rather than rawX/rawY so split MotionEvents drag smoothly.
            val px = event.x + handle.left + handle.translationX
            val py = event.y + handle.top + handle.translationY
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    startX = px; startY = py
                    baseX = handle.translationX; baseY = handle.translationY
                    moved = false
                    longPressed = false
                    root.removeCallbacks(longPressTask)
                    root.postDelayed(longPressTask, longPressTimeout)
                    wakeEdgeHandle()
                }
                MotionEvent.ACTION_POINTER_DOWN -> {
                    root.removeCallbacks(longPressTask)
                }
                MotionEvent.ACTION_MOVE -> {
                    val dx = px - startX; val dy = py - startY
                    if (!moved && (kotlin.math.abs(dx) > slop || kotlin.math.abs(dy) > slop)) {
                        moved = true
                        root.removeCallbacks(longPressTask)
                    }
                    if (moved) {
                        val lp = handle.layoutParams as FrameLayout.LayoutParams
                        val minX = -lp.leftMargin.toFloat()
                        val maxX = (availW - handle.width - lp.leftMargin).toFloat().coerceAtLeast(minX)
                        val minY = (dp(72) - lp.topMargin).toFloat()
                        val maxY = (availH - handle.height - dp(44) - lp.topMargin).toFloat().coerceAtLeast(minY)
                        handle.translationX = (baseX + dx).coerceIn(minX, maxX)
                        handle.translationY = (baseY + dy).coerceIn(minY, maxY)
                    }
                }
                MotionEvent.ACTION_CANCEL -> {
                    root.removeCallbacks(longPressTask)
                    positionEdgeHandle()
                    applyEdgeHandleAppearance()
                }
                MotionEvent.ACTION_UP -> {
                    root.removeCallbacks(longPressTask)
                    if (longPressed) {
                        return@setOnTouchListener true
                    }
                    if (moved) {
                        val lp = handle.layoutParams as FrameLayout.LayoutParams
                        val centerX = lp.leftMargin + handle.translationX + handle.width / 2f
                        dockRight = EdgeDockMath.snapRight(centerX, availW)
                        val rawTop = lp.topMargin + handle.translationY
                        val topMin = dp(72)
                        val bottomMax = (availH - dp(44)).coerceAtLeast(topMin + handle.height)
                        val clamped = EdgeDockMath.clampY(rawTop, topMin, bottomMax, handle.height)
                        val span = (bottomMax - handle.height - topMin).coerceAtLeast(1)
                        dockRatioY = ((clamped - topMin) / span).coerceIn(0f, 1f)
                        hintPreferences.edit()
                            .putBoolean("edgeDockRight", dockRight)
                            .putFloat("edgeDockRatioY", dockRatioY)
                            .apply()
                        applyEdgeHandleAppearance()
                        positionEdgeHandle()
                        chrome.tools(controls, toolPanel, remoteHeader, dockRight, panelTopInset())
                        wakeEdgeHandle()
                    } else {
                        v.performClick()
                    }
                }
            }
            true
        }
    }

    private fun makeDraggable(handle: View, dock: View) {
        var startX = 0f; var startY = 0f; var baseX = 0f; var baseY = 0f
        var ownerPointerId = MotionEvent.INVALID_POINTER_ID
        handle.setOnTouchListener { _, event ->
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    ownerPointerId = event.getPointerId(0)
                    startX = event.getX(0) + handle.left + dock.left + dock.translationX
                    startY = event.getY(0) + handle.top + dock.top + dock.translationY
                    baseX = dock.translationX; baseY = dock.translationY
                }
                MotionEvent.ACTION_MOVE -> {
                    val idx = event.findPointerIndex(ownerPointerId)
                    if (idx < 0) return@setOnTouchListener true
                    val px = event.getX(idx) + handle.left + dock.left + dock.translationX
                    val py = event.getY(idx) + handle.top + dock.top + dock.translationY
                    val minX = (controls.paddingLeft - dock.left).toFloat()
                    val maxX = (controls.width - controls.paddingRight - dock.right).toFloat().coerceAtLeast(minX)
                    val minY = (controls.paddingTop - dock.top).toFloat()
                    val maxY = (controls.height - controls.paddingBottom - dock.bottom).toFloat().coerceAtLeast(minY)
                    dock.translationX = (baseX + px - startX).coerceIn(minX, maxX)
                    dock.translationY = (baseY + py - startY).coerceIn(minY, maxY)
                }
                MotionEvent.ACTION_POINTER_UP -> {
                    if (event.getPointerId(event.actionIndex) == ownerPointerId) {
                        ownerPointerId = MotionEvent.INVALID_POINTER_ID
                    }
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    ownerPointerId = MotionEvent.INVALID_POINTER_ID
                }
            }
            true
        }
    }

    fun setTouchMode(touchpad: Boolean) {
        isTouchpadMode = touchpad
        val modeLabel = if (touchpad) "触控板" else "直接触摸"
        touchMode.text = modeLabel
        stageTouch.text = modeLabel
        selected(stageTouch, touchpad)
        val mouseControlsVisible = touchpad && !hardwareMouse
        floatingMouseToggle.visibility = if (!hardwareMouse) View.VISIBLE else View.GONE
        floatingMouseToggle.text = if (floatingMouseEnabled) "悬浮鼠标：开" else "悬浮鼠标：关"
        selected(floatingMouseToggle, floatingMouseEnabled)
        selected(stageMouse, floatingMouseEnabled && !hardwareMouse)
        mousePanel.visibility = if (mouseControlsVisible) View.VISIBLE else View.GONE
        rightClick.visibility = if (mouseControlsVisible) View.VISIBLE else View.GONE
        drag.visibility = if (mouseControlsVisible) View.VISIBLE else View.GONE
        if (!touchpad) showMouse(false)
        configureToolbar()
        updateFloatingMouseVisibility()
    }

    fun setFloatingMouseEnabled(enabled: Boolean) {
        floatingMouseEnabled = enabled
        floatingMouseToggle.text = if (enabled) "悬浮鼠标：开" else "悬浮鼠标：关"
        selected(floatingMouseToggle, enabled)
        selected(stageMouse, enabled && !hardwareMouse)
        if (!enabled) floatingMouse.clearHeldButtons()
        updateFloatingMouseVisibility()
    }

    fun isFloatingMouseEnabled(): Boolean = floatingMouseEnabled

    fun clearFloatingMouseButtons(sendReleases: Boolean = true) {
        floatingMouse.clearHeldButtons(sendReleases)
    }

    private fun updateFloatingMouseVisibility() {
        val show = connected && floatingMouseEnabled && !hardwareMouse && !drawerOpen
        val visibility = if (show) View.VISIBLE else View.GONE
        if (floatingMouse.visibility != visibility) {
            if (!show) floatingMouse.clearHeldButtons(sendReleases = true)
            floatingMouse.visibility = visibility
            positionEdgeHandle()
        }
        if (show) {
            positionFloatingMouse()
            floatingMouse.wake()
        }
    }

    private fun positionFloatingMouse() {
        floatingMouse.setKeyboardOcclusion(keyboardOcclusion)
        positionEdgeHandle()
    }

    fun selected(button: Button, selected: Boolean) {
        button.isSelected = selected
        button.setTextColor(darkPillText(danger = button === disconnect))
        button.contentDescription = "${button.text}，${if (selected) "已开启" else "未开启"}"
        if (button === drag) {
            mouseDrag.isSelected = selected
            mouseDrag.text = if (selected) "松开拖动" else "拖动"
        }
    }

    private fun dp(value: Int) = UiTheme.dp(activity, value)
    private fun spaced(top: Int, height: Int = -2) = LinearLayout.LayoutParams(-1, if (height < 0) height else dp(height)).apply { topMargin = dp(top) }
    private fun label(text: String, size: Float, color: Int, bold: Boolean = false) = TextView(activity).apply {
        this.text = text; textSize = size; setTextColor(color)
        typeface = Typeface.create("sans-serif", if (bold) Typeface.BOLD else Typeface.NORMAL)
        includeFontPadding = false
    }

    private fun button(text: String, primary: Boolean = false): Button = Button(activity).apply {
        this.text = text; textSize = 15f; isAllCaps = false
        typeface = UiTheme.sans(bold = true)
        letterSpacing = .02f
        minWidth = dp(48); minimumWidth = dp(48); minHeight = dp(48); minimumHeight = dp(48)
        setPadding(dp(14), 0, dp(14), 0); stateListAnimator = null; elevation = 0f
        background = UiTheme.buttonBackground(activity, primary)
        setTextColor(UiTheme.buttonText(primary))
        contentDescription = text
    }

    private fun darkCardBackground(radiusDp: Int, alpha: Int = 236) =
        UiTheme.shape(activity, Color.argb(alpha, 21, 25, 32), radiusDp, Color.argb(56, 255, 255, 255), 1)

    private fun darkRippleDrawable(normal: Int, pressed: Int, radiusDp: Int): android.graphics.drawable.Drawable {
        val states = StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_pressed), UiTheme.shape(activity, pressed, radiusDp))
            addState(intArrayOf(), UiTheme.shape(activity, normal, radiusDp))
        }
        return UiTheme.ripple(activity, states, radiusDp, Color.argb(46, 255, 255, 255))
    }

    private fun darkPillBackground(accent: Boolean = false, danger: Boolean = false): android.graphics.drawable.Drawable {
        val r = 10
        val idle = when {
            danger -> Color.argb(220, 217, 56, 58)
            accent -> Color.rgb(47, 124, 246)
            else -> Color.argb(215, 36, 42, 52)
        }
        val idleStroke = when {
            danger -> Color.argb(120, 255, 130, 130)
            accent -> Color.argb(160, 120, 175, 255)
            else -> Color.argb(44, 255, 255, 255)
        }
        val active = if (danger) Color.rgb(185, 40, 44) else Color.rgb(47, 124, 246)
        val pressed = when {
            danger -> Color.rgb(176, 36, 40)
            else -> Color.rgb(58, 136, 255)
        }
        val states = StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_pressed), UiTheme.shape(activity, pressed, r, Color.argb(150, 255, 255, 255), 1))
            addState(intArrayOf(android.R.attr.state_selected), UiTheme.shape(activity, active, r, Color.argb(165, 140, 190, 255), 1))
            addState(intArrayOf(), UiTheme.shape(activity, idle, r, idleStroke, 1))
        }
        return UiTheme.ripple(activity, states, r, Color.argb(48, 255, 255, 255))
    }

    private fun darkPillText(danger: Boolean = false) = ColorStateList(
        arrayOf(intArrayOf(android.R.attr.state_selected), intArrayOf(-android.R.attr.state_enabled), intArrayOf()),
        intArrayOf(
            Color.WHITE,
            Color.argb(110, 226, 232, 240),
            if (danger) Color.WHITE else Color.rgb(232, 236, 244)
        )
    )

    private fun darkPill(text: String, accent: Boolean = false, danger: Boolean = false) = Button(activity).apply {
        this.text = text
        textSize = 12f
        isAllCaps = false
        setSingleLine()
        ellipsize = TextUtils.TruncateAt.END
        minWidth = 0; minimumWidth = 0; minHeight = 0; minimumHeight = 0
        setPadding(dp(11), 0, dp(11), 0)
        stateListAnimator = null
        elevation = 0f
        background = darkPillBackground(accent, danger)
        setTextColor(darkPillText(danger))
        contentDescription = text
        isFocusable = false
    }

    private fun remoteButton(text: String, danger: Boolean = false) = darkPill(text, danger = danger)

    /** Dark pill used by the floating trackpad and keyboard docks over the picture. */
    private fun dockButton(text: String, danger: Boolean = false) = Button(activity).apply {
        this.text = text
        textSize = 12.5f
        isAllCaps = false
        setSingleLine()
        ellipsize = TextUtils.TruncateAt.END
        minWidth = 0; minimumWidth = 0; minHeight = 0; minimumHeight = 0
        setPadding(dp(10), 0, dp(10), 0)
        stateListAnimator = null
        elevation = 0f
        background = UiTheme.hudButtonBackground(activity, danger)
        setTextColor(UiTheme.hudButtonText(danger))
        contentDescription = text
        isFocusable = false
    }
}

class ConnectionArt @JvmOverloads constructor(context: android.content.Context, private val compact: Boolean = false) : View(context) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val scale = if (compact) minOf(width, height) / 44f else minOf(width / 300f, height / 138f)
        canvas.save(); canvas.translate(width / 2f, height / 2f); canvas.scale(scale, scale)
        paint.style = Paint.Style.FILL
        if (compact) {
            paint.color = UiTheme.brand; canvas.drawRoundRect(-22f, -22f, 22f, 22f, 12f, 12f, paint)
            paint.color = Color.WHITE; paint.style = Paint.Style.STROKE; paint.strokeWidth = 2f
            canvas.drawRoundRect(-12f, -10f, 12f, 7f, 2f, 2f, paint); canvas.drawLine(0f, 8f, 0f, 13f, paint); canvas.drawLine(-7f, 14f, 7f, 14f, paint)
        } else {
            paint.color = Color.rgb(222, 240, 235); canvas.drawOval(-115f, -62f, 115f, 62f, paint)
            paint.color = UiTheme.brand; paint.style = Paint.Style.STROKE; paint.strokeWidth = 2f
            canvas.drawRoundRect(-94f, -45f, 62f, 38f, 8f, 8f, paint); canvas.drawLine(-16f, 39f, -16f, 50f, paint); canvas.drawLine(-44f, 51f, 12f, 51f, paint)
            paint.style = Paint.Style.FILL; paint.color = Color.WHITE; canvas.drawRoundRect(42f, -12f, 89f, 55f, 7f, 7f, paint)
            paint.style = Paint.Style.STROKE; paint.color = UiTheme.brand; canvas.drawRoundRect(42f, -12f, 89f, 55f, 7f, 7f, paint); canvas.drawLine(58f, 47f, 73f, 47f, paint)
            paint.style = Paint.Style.FILL; paint.color = Color.rgb(210, 232, 229)
            canvas.drawRoundRect(-78f, -28f, -10f, -22f, 3f, 3f, paint); canvas.drawRoundRect(-78f, -14f, 42f, -10f, 2f, 2f, paint); canvas.drawRoundRect(-78f, -2f, 17f, 2f, 2f, 2f, paint)
            paint.color = UiTheme.brandBright; canvas.drawCircle(66f, 21f, 5f, paint); canvas.drawCircle(-20f, 21f, 5f, paint)
        }
        canvas.restore()
    }
}
