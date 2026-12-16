package dev.rdpplus.client

import android.app.Activity
import android.content.res.ColorStateList
import android.graphics.*
import android.graphics.drawable.StateListDrawable
import android.text.TextUtils
import android.view.*
import android.view.animation.DecelerateInterpolator
import android.widget.*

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
    var onTouchpadLeftClick: (() -> Unit)? = null
    var onTouchpadRightClick: (() -> Unit)? = null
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
    val mouseLeft = remoteButton("左键")
    val mouseRight = remoteButton("右键")
    val mouseDrag = remoteButton("拖动")
    val mouseClose = remoteButton("收起")
    val mouseDock = LinearLayout(activity)
    private val home = ScrollView(activity)
    private val remote = FrameLayout(activity)
    private val controls = FrameLayout(activity)
    private val touchpadLeftDot = createMouseDot("左", "触控板快捷左键（可拖动位置）")
    private val touchpadRightDot = createMouseDot("右", "触控板快捷右键（可拖动位置）")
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

    private val reconnectText = label("重连中", 11.5f, UiTheme.hudInk)
    private val reconnectSpin = ProgressBar(activity, null, android.R.attr.progressBarStyleSmall).apply {
        indeterminateTintList = ColorStateList.valueOf(UiTheme.hudTileActiveStroke)
    }
    private val reconnectIndicator = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        background = UiTheme.shape(activity, UiTheme.hudBg, 16, UiTheme.hudLine)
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
        homeContent.background = UiTheme.shape(activity, UiTheme.surface, 20, UiTheme.line)
        homeContent.elevation = dp(4).toFloat()
        homeContent.setPadding(dp(24), dp(22), dp(24), dp(24))
        center.addView(homeContent, FrameLayout.LayoutParams(-1, -2, Gravity.CENTER))
        center.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            val avail = (center.width - dp(32)).coerceAtLeast(dp(260))
            val width = minOf(avail, dp(420))
            if (homeContent.layoutParams.width != width) {
                homeContent.layoutParams = (homeContent.layoutParams as FrameLayout.LayoutParams).apply { this.width = width }
            }
        }
        homeContent.addView(QingluLandscapeView(activity, showMoon = true, cornerRadiusDp = 14),
            LinearLayout.LayoutParams(-1, dp(74)).apply { bottomMargin = dp(16) })
        homeContent.addView(VeloDeskLogo(activity, 48),
            LinearLayout.LayoutParams(dp(48), dp(48)).apply { gravity = Gravity.CENTER_HORIZONTAL; bottomMargin = dp(12) })
        homeContent.addView(TextView(activity).apply {
            text = "VeloDesk · 青绿远控"; textSize = 22f; setTextColor(UiTheme.ink)
            typeface = Typeface.create(Typeface.SERIF, Typeface.BOLD)
            gravity = Gravity.CENTER
            includeFontPadding = false
        }, spaced(2))
        homeContent.addView(status.apply { gravity = Gravity.CENTER }, spaced(10))
        progress.indeterminateTintList = ColorStateList.valueOf(UiTheme.brand)
        homeContent.addView(progress, LinearLayout.LayoutParams(dp(34), dp(34)).apply {
            gravity = Gravity.CENTER_HORIZONTAL; topMargin = dp(20); bottomMargin = dp(4)
        })
        homeContent.addView(cancel, spaced(18, 48))
        homeContent.addView(connect, spaced(10, 48)); connect.visibility = View.GONE
        homeContent.addView(diagnostics, spaced(10, 48))
        diagnostics.visibility = View.GONE

        remote.setBackgroundColor(Color.BLACK)
        remote.visibility = View.GONE
        root.addView(remote, FrameLayout.LayoutParams(-1, -1))
        viewport.setBackgroundColor(Color.BLACK)
        remote.addView(viewport, FrameLayout.LayoutParams(-1, -1))
        remote.addView(controls, FrameLayout.LayoutParams(-1, -1))

        // Status pill (only shown when explicitly opened)
        controls.addView(statusCard.apply {
            orientation = LinearLayout.VERTICAL
            background = UiTheme.shape(activity, UiTheme.hudBg, 14, UiTheme.hudLine)
            elevation = dp(6).toFloat()
            setPadding(dp(14), dp(8), dp(14), dp(8))
            addView(remoteStatus); addView(metrics); addView(capabilityHint)
        }, FrameLayout.LayoutParams(-2, -2, Gravity.TOP or Gravity.START).apply { setMargins(dp(12), dp(12), dp(56), 0) })
        statusCard.visibility = View.GONE

        // Scrim behind open drawer: tapping anywhere outside closes drawer
        drawerScrim.setBackgroundColor(UiTheme.hudScrim)
        drawerScrim.visibility = View.GONE
        drawerScrim.setOnClickListener { showTools(false) }
        controls.addView(drawerScrim, FrameLayout.LayoutParams(-1, -1))

        controls.addView(touchpadLeftDot, FrameLayout.LayoutParams(dp(44), dp(44), Gravity.TOP or Gravity.START))
        controls.addView(touchpadRightDot, FrameLayout.LayoutParams(dp(44), dp(44), Gravity.TOP or Gravity.START))
        makeMouseDotInteractive(touchpadLeftDot, false)
        makeMouseDotInteractive(touchpadRightDot, true)

        // Dark frosted control drawer
        toolPanel.orientation = LinearLayout.VERTICAL
        toolPanel.background = UiTheme.shape(activity, UiTheme.hudBg, 18, UiTheme.hudLine)
        toolPanel.elevation = dp(12).toFloat()
        toolPanel.isClickable = true
        controls.addView(toolPanel, FrameLayout.LayoutParams(dp(324), -1, Gravity.TOP or Gravity.END).apply {
            setMargins(dp(10), dp(10), dp(10), dp(10))
        })

        remoteHeader.gravity = Gravity.CENTER_VERTICAL
        remoteHeader.setPadding(dp(14), dp(12), dp(12), dp(10))
        headerDot.background = UiTheme.shape(activity, UiTheme.success, 4)
        val statusTitleRow = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(headerDot, LinearLayout.LayoutParams(dp(8), dp(8)).apply { rightMargin = dp(8) })
            addView(headerStatus, LinearLayout.LayoutParams(0, -2, 1f))
        }
        val headerMeta = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(statusTitleRow)
            addView(headerMetrics, LinearLayout.LayoutParams(-1, -2).apply { topMargin = dp(2); leftMargin = dp(16) })
        }
        remoteHeader.addView(headerMeta, LinearLayout.LayoutParams(0, -2, 1f))
        hideTools.apply {
            textSize = 15f
            minWidth = dp(36); minimumWidth = dp(36)
            minHeight = dp(36); minimumHeight = dp(36)
            setPadding(0, 0, 0, 0)
        }
        headerButtons.addView(hideTools, LinearLayout.LayoutParams(dp(36), dp(36)))
        remoteHeader.addView(headerButtons, LinearLayout.LayoutParams(-2, -2))
        toolPanel.addView(remoteHeader)
        toolPanel.addView(View(activity).apply { setBackgroundColor(UiTheme.hudLine) },
            LinearLayout.LayoutParams(-1, maxOf(1, dp(1))))

        remoteStatus.accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        toolPanel.addView(toolbarHost)

        // Pinned drawer footer
        drawerFooter.addView(View(activity).apply { setBackgroundColor(UiTheme.hudLine) },
            LinearLayout.LayoutParams(-1, maxOf(1, dp(1))))
        footerRow.setPadding(dp(14), dp(10), dp(14), dp(12))
        footerRow.addView(more, LinearLayout.LayoutParams(0, dp(42), 1f))
        footerRow.addView(liveDiagnostics, LinearLayout.LayoutParams(dp(64), dp(42)).apply { leftMargin = dp(8) })
        footerRow.addView(disconnect, LinearLayout.LayoutParams(dp(78), dp(42)).apply { leftMargin = dp(8) })
        drawerFooter.addView(footerRow, LinearLayout.LayoutParams(-1, -2))
        toolPanel.addView(drawerFooter, LinearLayout.LayoutParams(-1, -2))

        configureToolbar()

        // Slim edge-docked handle replacing the old top-center floating pill
        edgeTab.orientation = LinearLayout.VERTICAL
        edgeTab.gravity = Gravity.CENTER
        edgeGrip.background = UiTheme.shape(activity, Color.argb(215, 255, 255, 255), 2)
        edgeMicDot.background = UiTheme.shape(activity, UiTheme.hudTileActiveStroke, 3)
        edgeMicDot.visibility = View.GONE
        edgeCamDot.background = UiTheme.shape(activity, UiTheme.success, 3)
        edgeCamDot.visibility = View.GONE
        edgeTab.addView(edgeMicDot, LinearLayout.LayoutParams(dp(5), dp(5)).apply { bottomMargin = dp(5) })
        edgeTab.addView(edgeGrip, LinearLayout.LayoutParams(dp(3), dp(26)))
        edgeTab.addView(edgeCamDot, LinearLayout.LayoutParams(dp(5), dp(5)).apply { topMargin = dp(5) })
        edgeHandle.addView(edgeTab, FrameLayout.LayoutParams(dp(20), dp(74), Gravity.CENTER_VERTICAL or Gravity.END))
        edgeHandle.contentDescription = "展开远程控制抽屉"
        controls.addView(edgeHandle, FrameLayout.LayoutParams(dp(34), dp(88), Gravity.TOP or Gravity.START))
        applyEdgeHandleAppearance()
        makeEdgeDraggable(edgeHandle)
        edgeHandle.setOnClickListener { showTools(true) }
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
        mouseDock.setPadding(dp(10), dp(8), dp(10), dp(10))
        mouseDock.background = UiTheme.shape(activity, UiTheme.hudBg, 18, UiTheme.hudLine)
        mouseDock.elevation = dp(10).toFloat()
        val mouseHeading = LinearLayout(activity).apply { gravity = Gravity.CENTER_VERTICAL }
        val handle = label("⠿  触控板", 12.5f, UiTheme.hudMuted)
        mouseHeading.addView(handle, LinearLayout.LayoutParams(0, dp(40), 1f))
        mouseClose.apply {
            minWidth = dp(52); minimumWidth = dp(52)
            minHeight = dp(38); minimumHeight = dp(38)
        }
        mouseHeading.addView(mouseClose, LinearLayout.LayoutParams(dp(56), dp(38)))
        mouseDock.addView(mouseHeading)
        mousePad.background = UiTheme.shape(activity, Color.argb(190, 10, 17, 25), 12, UiTheme.hudLine)
        mousePad.contentDescription = "虚拟触控板，滑动移动，轻点左键，长按右键，双指滚动"
        mousePad.addView(label("⠿", 22f, UiTheme.hudMuted).apply { gravity = Gravity.CENTER }, FrameLayout.LayoutParams(-1, -1))
        mouseDock.addView(mousePad, LinearLayout.LayoutParams(-1, dp(92)).apply { topMargin = dp(4) })
        val mouseRow = LinearLayout(activity)
        listOf(mouseLeft, mouseRight, mouseDrag).also { buttons ->
            buttons.forEachIndexed { idx, btn ->
                mouseRow.addView(btn, LinearLayout.LayoutParams(0, dp(42), 1f).apply {
                    topMargin = dp(8)
                    if (idx > 0) leftMargin = dp(6)
                })
            }
        }
        mouseDock.addView(mouseRow)
        controls.addView(mouseDock, FrameLayout.LayoutParams(dp(280), -2, Gravity.BOTTOM or Gravity.END).apply {
            bottomMargin = dp(12); rightMargin = dp(12)
        })
        makeDraggable(handle, mouseDock)

        keyboardPanel.visibility = View.GONE
        keyboardScroll.visibility = View.GONE
        mouseDock.visibility = View.GONE
        val keyboardHeading = LinearLayout(activity).apply {
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(12), dp(4), dp(8), dp(4))
        }
        val keyboardHandle = label("⠿  电脑键盘", 12.5f, UiTheme.hudMuted)
        val closeKbd = remoteButton("收起").apply { setOnClickListener { showKeyboard(false) } }
        keyboardHeading.addView(keyboardHandle, LinearLayout.LayoutParams(0, dp(40), 1f))
        keyboardHeading.addView(closeKbd, LinearLayout.LayoutParams(dp(68), dp(38)))
        keyboardDock.background = UiTheme.shape(activity, UiTheme.hudBg, 16, UiTheme.hudLine)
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
            positionTouchpadDots()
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
        val quickToggles = listOf(audio, mic, camera, fullscreen, switchCam)
        val screenAndControl = listOfNotNull(quality, displayMode, shortcuts, if (hardwareMouse) capture else zoomView)
        val touchAndKeys = (if (hardwareMouse) emptyList() else listOf(touchMode, mousePanel, rightClick, drag)) +
            (if (hardwareKeyboard) emptyList() else listOf(phoneKeyboard, keyboard, win))
        val all = listOf(
            statusButton, quality, displayMode, zoomView, audio, mic, camera, switchCam,
            clipboard, phoneKeyboard, keyboard, mousePanel, fullscreen, touchMode,
            rightClick, drag, win, capture, rotate, scrollMode, shortcuts
        )
        for (control in all) (control.parent as? ViewGroup)?.removeView(control)
        toolbarHost.removeAllViews()
        chrome = when (layoutMode(activity.resources.configuration.smallestScreenWidthDp)) {
            LayoutMode.PHONE -> PhoneSessionChrome(activity)
            LayoutMode.TABLET -> TabletSessionChrome(activity)
        }
        val sections = listOf(
            "快捷开关" to quickToggles,
            "画面与控制" to screenAndControl,
            "触控与屏幕键盘" to touchAndKeys
        ).filter { pair -> pair.second.any { it.visibility != View.GONE } }

        val fullExtras = setOf(switchCam, win)
        (quickToggles + screenAndControl + touchAndKeys + more + liveDiagnostics + disconnect).forEach {
            it.setOnTouchListener { _, _ -> postponeTools(); false }
        }
        chrome.tools(controls, toolPanel, remoteHeader, dockRight)
        chrome.toolbar(toolbarHost, sections, fullExtras)
        applyDrawerCorners()
    }

    private fun applyDrawerCorners() {
        if (!chrome.isSideDrawer()) {
            toolPanel.background = UiTheme.shapeCorners(activity, UiTheme.hudBg, 20, 20, 14, 14, UiTheme.hudLine)
        } else {
            toolPanel.background = UiTheme.shape(activity, UiTheme.hudBg, 18, UiTheme.hudLine)
        }
    }

    /** Physical mouse / keyboard attached or removed: rebuild only when the answer changes. */
    fun setHardware(mouse: Boolean, keyboard: Boolean) {
        if (mouse == hardwareMouse && keyboard == hardwareKeyboard) { updateTouchpadDotsVisibility(); return }
        hardwareMouse = mouse; hardwareKeyboard = keyboard
        configureToolbar()
        updateTouchpadDotsVisibility()
    }

    fun hasHardwareMouse() = hardwareMouse

    /** Passive events update the card content only; nothing is shown over the picture. */
    fun message(text: String, error: Boolean = false) {
        status.text = text
        status.setTextColor(if (error) UiTheme.danger else UiTheme.muted)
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
        updateTouchpadDotsVisibility()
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
        } else {
            root.removeCallbacks(fadeHandle)
            setBusy(false)
            keyboardPanel.clearModifiers()
        }
    }

    fun setFullscreen(full: Boolean) { fullscreen.text = if (full) "退出全屏" else "全屏" }
    fun setLandscape(landscape: Boolean) { rotate.text = if (landscape) "切换竖屏" else "切换横屏" }

    fun showTools(show: Boolean) {
        drawerOpen = show
        updateTouchpadDotsVisibility()
        toolPanel.animate().cancel()
        drawerScrim.animate().cancel()
        root.removeCallbacks(autoHide)
        if (show) {
            updateSessionStatus()
            chrome.tools(controls, toolPanel, remoteHeader, dockRight)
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
                val shift = (toolPanel.layoutParams.width.takeIf { it > 0 } ?: dp(324)).toFloat()
                toolPanel.translationY = 0f
                toolPanel.translationX = if (dockRight) shift else -shift
                toolPanel.animate().translationX(0f).setDuration(180).setInterpolator(DecelerateInterpolator()).start()
            } else {
                toolPanel.translationX = 0f
                toolPanel.translationY = dp(48).toFloat()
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
        if (show) { showMouse(false); showTools(false) } else keyboardPanel.clearModifiers()
        updateKeyboardSpace()
    }

    fun showMouse(show: Boolean) {
        if (show) overlays.show(SessionOverlays.Kind.MOUSE, android.os.SystemClock.elapsedRealtime())
        else overlays.close(SessionOverlays.Kind.MOUSE)
        mouseDock.visibility = if (show) View.VISIBLE else View.GONE
        if (show) { showKeyboard(false); showTools(false) }
    }

    fun keyboardShown() = keyboardPanel.visibility == View.VISIBLE
    fun mouseShown() = mouseDock.visibility == View.VISIBLE
    fun setImeHeight(height: Int) { imeHeight = height; updateKeyboardSpace() }

    fun safeInsets(left: Int, top: Int, right: Int, bottom: Int) {
        safeLeft = left; safeTop = top; safeRight = right; safeBottom = bottom
        controls.setPadding(left, top, right, bottom)
        positionEdgeHandle()
        positionTouchpadDots()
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
        positionTouchpadDots()
    }

    private fun wakeEdgeHandle() {
        root.removeCallbacks(fadeHandle)
        edgeHandle.animate().cancel()
        edgeHandle.alpha = 0.96f
        if (connected && !drawerOpen) root.postDelayed(fadeHandle, 3500)
    }

    private fun applyEdgeHandleAppearance() {
        edgeTab.background = if (dockRight) {
            UiTheme.shapeCorners(activity, UiTheme.hudHandleBg, 13, 0, 0, 13, UiTheme.hudHandleStroke)
        } else {
            UiTheme.shapeCorners(activity, UiTheme.hudHandleBg, 0, 13, 13, 0, UiTheme.hudHandleStroke)
        }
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
        val handleH = lp.height.takeIf { it > 0 } ?: dp(88)
        val topMin = dp(44)
        val bottomMax = (availH - dp(44)).coerceAtLeast(topMin + handleH)
        val span = (bottomMax - handleH - topMin).coerceAtLeast(0)
        val targetTop = EdgeDockMath.clampY(topMin + dockRatioY * span, topMin, bottomMax, handleH).toInt()
        val targetLeft = if (dockRight) (availW - handleW).coerceAtLeast(0) else 0
        if (lp.leftMargin != targetLeft || lp.topMargin != targetTop) {
            lp.leftMargin = targetLeft
            lp.topMargin = targetTop
            edgeHandle.layoutParams = lp
        }
        edgeHandle.translationX = 0f
        edgeHandle.translationY = 0f
    }

    private fun makeEdgeDraggable(handle: View) {
        var startX = 0f; var startY = 0f
        var baseX = 0f; var baseY = 0f
        var moved = false
        val slop = ViewConfiguration.get(activity).scaledTouchSlop
        handle.setOnTouchListener { v, event ->
            val availW = controls.width - controls.paddingLeft - controls.paddingRight
            val availH = controls.height - controls.paddingTop - controls.paddingBottom
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    startX = event.rawX; startY = event.rawY
                    baseX = handle.translationX; baseY = handle.translationY
                    moved = false
                    wakeEdgeHandle()
                }
                MotionEvent.ACTION_MOVE -> {
                    val dx = event.rawX - startX; val dy = event.rawY - startY
                    if (kotlin.math.abs(dx) > slop || kotlin.math.abs(dy) > slop) moved = true
                    if (moved) {
                        val lp = handle.layoutParams as FrameLayout.LayoutParams
                        val minX = -lp.leftMargin.toFloat()
                        val maxX = (availW - handle.width - lp.leftMargin).toFloat().coerceAtLeast(minX)
                        val minY = (dp(12) - lp.topMargin).toFloat()
                        val maxY = (availH - handle.height - dp(12) - lp.topMargin).toFloat().coerceAtLeast(minY)
                        handle.translationX = (baseX + dx).coerceIn(
                            minX, maxX
                        )
                        handle.translationY = (baseY + dy).coerceIn(
                            minY, maxY
                        )
                    }
                }
                MotionEvent.ACTION_CANCEL -> {
                    positionEdgeHandle()
                    applyEdgeHandleAppearance()
                }
                MotionEvent.ACTION_UP -> {
                    if (moved) {
                        val lp = handle.layoutParams as FrameLayout.LayoutParams
                        val centerX = lp.leftMargin + handle.translationX + handle.width / 2f
                        dockRight = EdgeDockMath.snapRight(centerX, availW)
                        val rawTop = lp.topMargin + handle.translationY
                        val topMin = dp(44)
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
                        chrome.tools(controls, toolPanel, remoteHeader, dockRight)
                        wakeEdgeHandle()
                    } else if (event.actionMasked == MotionEvent.ACTION_UP) {
                        v.performClick()
                    }
                }
            }
            true
        }
    }

    private fun makeDraggable(handle: View, dock: View) {
        var startX = 0f; var startY = 0f; var baseX = 0f; var baseY = 0f
        handle.setOnTouchListener { _, event ->
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    startX = event.rawX; startY = event.rawY
                    baseX = dock.translationX; baseY = dock.translationY
                }
                MotionEvent.ACTION_MOVE -> {
                    dock.translationX = (baseX + event.rawX - startX).coerceIn(
                        (controls.paddingLeft - dock.left).toFloat(),
                        (controls.width - controls.paddingRight - dock.right).toFloat()
                    )
                    dock.translationY = (baseY + event.rawY - startY).coerceIn(
                        (controls.paddingTop - dock.top).toFloat(),
                        (controls.height - controls.paddingBottom - dock.bottom).toFloat()
                    )
                }
            }
            true
        }
    }

    fun setTouchMode(touchpad: Boolean) {
        isTouchpadMode = touchpad
        touchMode.text = if (touchpad) "触控板" else "直接触摸"
        val mouseControlsVisible = touchpad && !hardwareMouse
        mousePanel.visibility = if (mouseControlsVisible) View.VISIBLE else View.GONE
        rightClick.visibility = if (mouseControlsVisible) View.VISIBLE else View.GONE
        drag.visibility = if (mouseControlsVisible) View.VISIBLE else View.GONE
        if (!touchpad) showMouse(false)
        configureToolbar()
        updateTouchpadDotsVisibility()
    }

    private fun createMouseDot(text: String, description: String) = TextView(activity).apply {
        this.text = text
        textSize = 12.5f
        setTextColor(UiTheme.hudInk)
        typeface = Typeface.DEFAULT_BOLD
        gravity = Gravity.CENTER
        contentDescription = description
        background = UiTheme.shape(activity, UiTheme.hudBg, 22, UiTheme.hudLine)
        elevation = dp(8).toFloat()
        alpha = 0.78f
        visibility = View.GONE
    }

    private fun updateTouchpadDotsVisibility() {
        val visibility = if (connected && isTouchpadMode && !hardwareMouse && !drawerOpen) View.VISIBLE else View.GONE
        touchpadLeftDot.visibility = visibility
        touchpadRightDot.visibility = visibility
        if (visibility == View.VISIBLE) positionTouchpadDots()
    }

    private fun positionTouchpadDots() {
        val availW = controls.width - controls.paddingLeft - controls.paddingRight
        val availH = controls.height - controls.paddingTop - controls.paddingBottom
        if (availW <= 0 || availH <= 0) return
        val size = dp(44)
        fun position(dot: View, keyX: String, keyY: String, defaultX: Float, defaultY: Float) {
            val maxX = (availW - size).coerceAtLeast(0)
            val minY = dp(12).coerceAtMost((availH - size).coerceAtLeast(0))
            val maxY = (availH - keyboardOcclusion - size - dp(12)).coerceAtLeast(minY)
            val xRatio = hintPreferences.getFloat(keyX, defaultX).coerceIn(0f, 1f)
            val yRatio = hintPreferences.getFloat(keyY, defaultY).coerceIn(0f, 1f)
            val lp = (dot.layoutParams as? FrameLayout.LayoutParams) ?: FrameLayout.LayoutParams(size, size)
            lp.width = size; lp.height = size
            lp.leftMargin = (xRatio * maxX).toInt().coerceIn(0, maxX)
            lp.topMargin = (minY + yRatio * (maxY - minY)).toInt().coerceIn(minY, maxY)
            dot.layoutParams = lp
            dot.translationX = 0f; dot.translationY = 0f
        }
        position(touchpadLeftDot, "touchpadLeftDotX", "touchpadLeftDotY", 0.04f, 0.56f)
        position(touchpadRightDot, "touchpadRightDotX", "touchpadRightDotY", 0.96f, 0.56f)
    }

    private fun makeMouseDotInteractive(dot: View, isRight: Boolean) {
        val slop = ViewConfiguration.get(activity).scaledTouchSlop
        var startX = 0f; var startY = 0f; var baseLeft = 0f; var baseTop = 0f; var moved = false
        dot.setOnTouchListener { view, event ->
            val availW = (controls.width - controls.paddingLeft - controls.paddingRight - view.width).coerceAtLeast(0)
            val availH = (controls.height - controls.paddingTop - controls.paddingBottom - view.height).coerceAtLeast(0)
            val minY = dp(12).coerceAtMost(availH)
            val maxY = (controls.height - controls.paddingTop - controls.paddingBottom - keyboardOcclusion - view.height - dp(12)).coerceAtLeast(minY)
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    view.alpha = 1f; moved = false
                    startX = event.rawX; startY = event.rawY
                    val lp = view.layoutParams as FrameLayout.LayoutParams
                    baseLeft = lp.leftMargin + view.translationX; baseTop = lp.topMargin + view.translationY
                }
                MotionEvent.ACTION_MOVE -> {
                    val dx = event.rawX - startX; val dy = event.rawY - startY
                    if (kotlin.math.hypot(dx.toDouble(), dy.toDouble()) > slop) moved = true
                    if (moved) {
                        view.translationX = (baseLeft + dx).coerceIn(0f, availW.toFloat()) - (view.layoutParams as FrameLayout.LayoutParams).leftMargin
                        view.translationY = (baseTop + dy).coerceIn(minY.toFloat(), maxY.toFloat()) - (view.layoutParams as FrameLayout.LayoutParams).topMargin
                    }
                }
                MotionEvent.ACTION_UP -> {
                    view.alpha = 0.78f
                    if (moved) {
                        val lp = view.layoutParams as FrameLayout.LayoutParams
                        val left = (lp.leftMargin + view.translationX).toInt().coerceIn(0, availW)
                        val top = (lp.topMargin + view.translationY).toInt().coerceIn(minY, maxY)
                        val ratioX = if (availW == 0) 0f else left.toFloat() / availW
                        val spanY = maxY - minY
                        val ratioY = if (spanY == 0) 0f else (top - minY).toFloat() / spanY
                        val prefix = if (isRight) "touchpadRightDot" else "touchpadLeftDot"
                        hintPreferences.edit().putFloat("${prefix}X", ratioX).putFloat("${prefix}Y", ratioY).apply()
                        positionTouchpadDots()
                    } else {
                        view.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        if (isRight) onTouchpadRightClick?.invoke() else onTouchpadLeftClick?.invoke()
                    }
                    view.performClick()
                }
                MotionEvent.ACTION_CANCEL -> { view.alpha = 0.78f; positionTouchpadDots() }
            }
            true
        }
    }

    fun selected(button: Button, selected: Boolean) {
        button.isSelected = selected
        button.setTextColor(UiTheme.hudButtonText(button === disconnect))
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
        this.text = text; textSize = 14f; isAllCaps = false
        minWidth = dp(48); minimumWidth = dp(48); minHeight = dp(48); minimumHeight = dp(48)
        setPadding(dp(12), 0, dp(12), 0); stateListAnimator = null
        background = UiTheme.buttonBackground(activity, primary)
        setTextColor(UiTheme.buttonText(primary))
        contentDescription = text
    }

    private fun remoteButton(text: String, danger: Boolean = false) = Button(activity).apply {
        this.text = text
        textSize = 12.5f
        isAllCaps = false
        setSingleLine()
        ellipsize = TextUtils.TruncateAt.END
        minWidth = 0; minimumWidth = 0; minHeight = 0; minimumHeight = 0
        setPadding(dp(10), 0, dp(10), 0)
        stateListAnimator = null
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
