package dev.rdpplus.client

import android.Manifest
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.hardware.input.InputManager
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.*
import android.widget.*
import java.util.concurrent.atomic.AtomicBoolean
import org.webrtc.SurfaceViewRenderer

enum class ButtonSource { FLOATING, TOUCHPAD_TAP, DRAG_LOCK, DIRECT_FALLBACK, PHYSICAL }

/** Per-button ownership tracking for left (0), right (1), and middle (2) mouse buttons. */
internal class MouseButtonOwnership {
    private val owners = Array(3) { mutableSetOf<ButtonSource>() }

    /** Adds [source] to button [index]. Returns true only when the first owner is added (send wire DOWN). */
    fun press(index: Int, source: ButtonSource): Boolean {
        if (index !in owners.indices) return true
        val set = owners[index]
        val wasEmpty = set.isEmpty()
        set.add(source)
        return wasEmpty
    }

    /** Removes [source] from button [index]. Returns true only when the last owner is removed (send wire UP). */
    fun release(index: Int, source: ButtonSource): Boolean {
        if (index !in owners.indices) return true
        val set = owners[index]
        if (!set.remove(source)) return false
        return set.isEmpty()
    }

    /** Returns true when a tap from [source] does not conflict with an existing button hold. */
    fun canTap(index: Int, source: ButtonSource): Boolean {
        if (index !in owners.indices) return true
        return owners[index].isEmpty()
    }

    fun isHeld(index: Int): Boolean = index in owners.indices && owners[index].isNotEmpty()

    fun isHeldBy(index: Int, source: ButtonSource): Boolean = index in owners.indices && source in owners[index]

    fun clear() {
        owners.forEach { it.clear() }
    }
}

class MainActivity : Activity(), InputManager.InputDeviceListener {
    private val diagnosticUploadInProgress = AtomicBoolean(false)
    private val main = Handler(Looper.getMainLooper())
    private val autoReconnect = AutoReconnect()
    private val retryConnect = Runnable { if (!isDestroyed && session == null) connect() }
    private var reconnectGate: NetworkReconnectGate? = null
    private lateinit var ui: RemoteUi
    private var fullscreen = false
    private var quality = QualityTiers.DEFAULT
    private var previousQuality: String? = null
    private var autoCapture = true
    private var drawerSuspendedCapture = false
    private var landscape = true
    private var clipboardSync:SharedClipboard?=null
    private var audioEnabled=true
    private var micEnabled = false
    private var cameraEnabled = false
    private var cameraFront = true
    private var clipboardEnabled=true
    private var textSupported = false
    private var touchSupported = false
    private var phoneKeyboardOpen = false
    private var imeWasVisible = false
    private var keyboardAnchorY = 0f
    private var touchpadMode = false
    private val imeController = AutoImeController()
    private var hardwareKeyboard = false
    private var lastTapRemoteY = 0f
    private var directTapDownAt = 0L
    private var directTapDownX = 0f
    private var directTapDownY = 0f
    private var directTapEligible = false
    private var fallbackLongPressed = false
    private var fallbackDragging = false
    private val fallbackLongPress = Runnable {
        if (directTapEligible && !fallbackDragging && epoch != 0L) {
            fallbackLongPressed = true
            directTapEligible = false
            locate(directTapDownX, directTapDownY)
            if (buttonTap(1, ButtonSource.DIRECT_FALLBACK)) {
                inputSurface.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
            }
        }
    }
    private var touchDragging = false
    private var touchLastX = 0f
    private var touchLastY = 0f
    private var touchDownX = 0f
    private var touchDownY = 0f
    private var touchMoved = false
    private val touchContacts = TouchpadContacts()
    private val touchMulti get() = touchContacts.multi
    private val touchScroll = TouchpadScroll()
    private var scrollDiagnostics = ScrollDiagnostics()
    private var touchScrolled = false
    private var touchFling: Pair<Float,Float>? = null
    private var touchFlingAt = 0L
    private var scrollDragDx = 0f
    private var scrollDragDy = 0f
    private var scrollVelX = 0f
    private var scrollVelY = 0f
    private var lastScrollMoveAt = 0L
    private var touchScrollScheduled = false
    private val touchScrollTick = object : Runnable {
        override fun run() {
            touchScrollScheduled=false
            if(epoch==0L){touchScroll.newTouch();return}
            val delta=touchScroll.takeFrame(android.os.SystemClock.uptimeMillis())
            emitScroll(delta)
            if(touchScroll.hasWork)scheduleTouchScroll() else scrollDiagnostics.finish(android.os.SystemClock.uptimeMillis())
        }
    }
    private lateinit var gestures: GestureDetector
    private lateinit var status: TextView
    private var viewerVisible = false
    private var pairingLink = ""
    private var accessTicket = ""
    private var ownerDevice: String? = null
    private var grantId: String? = null
    private var guestDevice: String? = null
    private var needsAdmission = false
    private var renewingAdmission = false
    private var suppliedIce: Pairing.Ice? = null
    private lateinit var surface: SurfaceViewRenderer
    private lateinit var cursor: CursorView
    private lateinit var inputSurface: View
    private var directTouchActive = false
    private val directTouch = DirectTouchTracker()
    private var pendingTouchMove: ByteArray? = null
    private var lastTouchMoveSentAt = 0L
    private var touchMoveScheduled = false
    private val touchMoveTick = Runnable { touchMoveScheduled = false; flushTouchMove() }
    private val desktopTransform=DesktopTransform()
    private var zoomViewing=false
    private var viewingGesture=false
    private var viewLastX=0f;private var viewLastY=0f
    private lateinit var viewScale: ScaleGestureDetector
    private lateinit var viewTaps: GestureDetector
    private lateinit var viewport: FrameLayout
    private var session: RemoteSession? = null
    private var connectionDiagnostics: ConnectionDiagnostics? = null
    private var epoch = 0L
    private var sequence = 0L
    private var remoteW = 1920
    private var remoteH = 1080
    private var x = 0f
    private var y = 0f
    private var mouseButtons = 0
    private val buttonOwnership = MouseButtonOwnership()
    private var wheelX = 0f
    private var wheelY = 0f
    // Any message from the host proves the path is alive, not only pongs.
    private var lastHeard = 0L
    private var silenceReleased = false
    private var networkWatch: NetworkWatch? = null
    private var latestMove = 0L
    private var receivedSequence = 0L
    private var captureRequested = false
    private var immersive = false
    private val restoreFullscreen = Runnable { if (fullscreen && epoch != 0L) setFullscreen(true) }
    private var absoluteMouseOwnsPosition = false
    private var systemMouseVisible = false
    private val pointerMoves = PointerMoves({ android.os.SystemClock.uptimeMillis() },
        { session?.inputBufferedBytes() ?: 0 }, {session?.unreliablePointerActive() == true}) { px, py ->
        val sent=send(Wire.MOVE,Wire.payload(8).putInt(px).putInt(py).array())
        if(sent)latestMove=sequence
        sent
    }
    private val pointerMoveTick = object : Runnable {
        override fun run() { if(epoch!=0L && pointerMoves.flush()) schedulePointerMove() }
    }
    private var relativeMouseSupported = false
    private var relativeMode = false
    private var hostCursorLocked = false
    private var unlockResyncSeq: Long? = null
    private var capabilitiesKnown = false
    private var hostCapabilities = 0
    private var hostVersion: String? = null
    private var hostInfoRequested = false
    private var warnedAbsoluteMouse = false
    private var relativeNoticeShown = false
    private val appVersion by lazy {
        runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: "unknown"
    }
    private val relativeMoves = RelativeMoves({ android.os.SystemClock.uptimeMillis() },
        { session?.inputBufferedBytes() ?: 0 }) { dx, dy ->
        val sent=send(Wire.RELATIVE_MOVE,Wire.payload(8).putInt(dx).putInt(dy).array())
        if(sent)latestMove=sequence
        sent
    }
    private val relativeMoveTick = object : Runnable {
        override fun run() { if(epoch!=0L && relativeMoves.flush()) scheduleRelativeMove() }
    }
    private val lowLatency = LowLatencyMode(this)
    private val cursorImages = CursorImages()
    private var cursorSubscribed = false
    private var pointerIconKey = ""
    private var pointerIconCache: PointerIcon? = null
    private val mouseAxes = MouseAxes()
    private var pointerDiagnostics = PointerDiagnostics()
    private var keyDiagnostics = KeyDiagnostics()
    private val keyOnce = HardwareKeyOnce()
    private val winSubstitute = WinSubstitute()
    private lateinit var inputManager: InputManager
    private lateinit var winButton: Button
    private val heldKeys = HeldKeys()
    private var watchdog: MainWatchdog? = null
    private fun fullReport(diagnostics: ConnectionDiagnostics) = diagnostics.snapshot()+"\n"+inputSnapshot()+"\n"+pointerDiagnostics.snapshot()+"\n"+pointerMoves.snapshot()+"\n"+relativeMoves.snapshot()+"\n"+keyDiagnostics.snapshot()+"\n"+winSubstitute.snapshot()+"\n"+scrollDiagnostics.snapshot(android.os.SystemClock.uptimeMillis())+"\n"+SessionHistory.report(applicationContext)+"\n"+ExitRecords.tombstoneReport(applicationContext)
    /** One line that proves which build is on each side and which mouse path is live. */
    private fun inputSnapshot() = "MOUSE mode=${if(relativeMode) "relative" else "absolute"} supported=${if(relativeMouseSupported) 1 else 0} locked=${if(hostCursorLocked) 1 else 0} caps=0x${hostCapabilities.toString(16)} app=${appVersion} host=${hostVersion ?: "unknown"} capture=${if(surfaceCapture()) 1 else 0}"
    private val heartbeat = object : Runnable {
        override fun run() {
            if (session != null && epoch != 0L) {
                val silent = android.os.SystemClock.elapsedRealtime() - lastHeard
                if (silent > 20000) {
                    connectionFailed("连接无响应，控制已停止")
                } else {
                    // A short stall only releases held input; the session survives until 20 s.
                    if (silent > 4500 && !silenceReleased) {
                        silenceReleased = true
                        connectionDiagnostics?.event("HEARTBEAT_STALL release")
                        releaseAllInput(sendReleaseAll = true)
                    } else if (silent <= 4500) silenceReleased = false
                    send(Wire.PING, Wire.payload(8).putLong(android.os.SystemClock.elapsedRealtime()).array())
                    main.postDelayed(this, 1000)
                }
            }
        }
    }
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        inputManager = getSystemService(Context.INPUT_SERVICE) as InputManager
        inputManager.registerInputDeviceListener(this, main)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_HIDDEN or WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING)
        ui = RemoteUi(this)
        refreshHardware()
        winSubstitute.choose(getSharedPreferences("connection", MODE_PRIVATE).getInt("winSubstitute", 0))
        touchScroll.setMode(TouchpadScroll.Mode.values()[getSharedPreferences("connection",MODE_PRIVATE).getInt("scrollModeV2",TouchpadScroll.Mode.SMOOTH.ordinal).coerceIn(0, TouchpadScroll.Mode.values().lastIndex)])
        ui.scrollMode.text="滚动：${touchScroll.mode.label}"
        status = ui.status; viewport = ui.viewport; winButton = ui.win
        ui.connect.setOnClickListener { connect() }
        ui.cancel.setOnClickListener { leaveSession("已取消连接") }
        volumeControlStream=android.media.AudioManager.STREAM_MUSIC
        ui.audio.setOnClickListener{audioEnabled=!audioEnabled;session?.setAudioEnabled(audioEnabled);ui.audio.text=if(audioEnabled)"声音：开" else "声音：关";ui.selected(ui.audio,audioEnabled)}
        ui.selected(ui.audio,audioEnabled)
        ui.mic.setOnClickListener { toggleMic() }
        ui.camera.setOnClickListener { toggleCamera() }
        ui.switchCam.setOnClickListener { switchCameraFacing() }
        ui.clipboard.setOnClickListener {clipboardEnabled=!clipboardEnabled;session?.setClipboardEnabled(clipboardEnabled);if(clipboardEnabled)clipboardSync?.start() else clipboardSync?.stop();ui.clipboard.text=if(clipboardEnabled)"剪贴板：开" else "剪贴板：关"}
        ui.capture.setOnClickListener {
            if (captureActiveOrSuspended()) {
                autoCapture = false
                drawerSuspendedCapture = false
                releaseCapture()
                if (epoch != 0L) ui.message("鼠标已释放 · 可继续触摸操作，或重新捕获鼠标")
            } else {
                autoCapture = true
                drawerSuspendedCapture = false
                ui.showTools(false)
                capture()
            }
        }
        ui.fullscreen.setOnClickListener { setFullscreen(!fullscreen) }
        val displayPrefs=getSharedPreferences("connection",MODE_PRIVATE)
        desktopTransform.mode=DesktopDisplayMode.valueOf(displayPrefs.getString("desktopDisplayMode",DesktopDisplayMode.FIT.name)!!)
        ui.displayMode.text="显示：${desktopTransform.mode.label}"
        ui.displayMode.setOnClickListener {
            ThemedDialogs.showSingleChoice(
                this,
                ThemedDialogs.Style.INK_JADE,
                "画面显示方式",
                DesktopDisplayMode.values().map { it.label },
                desktopTransform.mode.ordinal
            ) { index ->
                desktopTransform.mode = DesktopDisplayMode.values()[index]
                desktopTransform.reset()
                displayPrefs.edit().putString("desktopDisplayMode", desktopTransform.mode.name).apply()
                ui.displayMode.text = "显示：${desktopTransform.mode.label}"
                layoutDesktop(); drawCursor(); ui.showTools(false)
            }
        }
        ui.zoomView.setOnClickListener {
            releaseCapture();stopTouchScroll();cancelTouchGesture();cancelDirectTouch();zoomViewing=!zoomViewing;ui.selected(ui.zoomView,zoomViewing)
            ui.hint(if(zoomViewing)"缩放查看：双指捏合，单指或双指平移，双击恢复；再点按钮恢复控制" else "已恢复远程控制")
            ui.showTools(false)
        }
        viewScale=ScaleGestureDetector(this,object:ScaleGestureDetector.SimpleOnScaleGestureListener() {
            override fun onScale(detector:ScaleGestureDetector):Boolean {
                desktopTransform.scale(detector.scaleFactor,detector.focusX,detector.focusY,
                    viewport.width,viewport.height+ui.keyboardOcclusion,remoteW,remoteH)
                layoutDesktop();drawCursor();return true
            }
        }).apply { isQuickScaleEnabled=false }
        viewTaps=GestureDetector(this,object:GestureDetector.SimpleOnGestureListener() {
            override fun onDown(e:MotionEvent)=true
            override fun onDoubleTap(e:MotionEvent):Boolean { desktopTransform.reset();layoutDesktop();drawCursor();return true }
            override fun onSingleTapConfirmed(e:MotionEvent):Boolean {
                if(epoch!=0L && !zoomViewing && !touchpadMode && geometry().contains(e.x,e.y)) {
                    locate(e.x,e.y);buttonTap(0, ButtonSource.DIRECT_FALLBACK)
                };return true
            }
        })
        ui.quality.setOnClickListener {
            val values = QualityTiers.values
            ThemedDialogs.showSingleChoice(
                this,
                ThemedDialogs.Style.INK_JADE,
                "画质选择",
                QualityTiers.sessionLabels.toList(),
                values.indexOf(quality),
                subtitle = "切换画质档位后将自动重新建立低延迟流"
            ) { index ->
                if (quality != values[index]) {
                    if (guestDevice != null) {
                        returnForAuthorization(values[index])
                        return@showSingleChoice
                    }
                    previousQuality = quality
                    quality = values[index]
                    ui.quality.isEnabled = false
                    ui.quality.tooltipText = "正在切换画质…"
                    disconnect("正在切换画质…")
                    main.postDelayed({ if (!isDestroyed) connect() }, 1500)
                }
            }
        }
        ui.rotate.setOnClickListener {
            closePhoneKeyboard(); releaseCapture(); landscape = !landscape
            requestedOrientation = if (landscape) ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE else ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT
            ui.setLandscape(landscape); ui.showTools(false)
        }
        ui.keyboard.setOnClickListener {
            closePhoneKeyboard(); releaseCapture(); keyboardAnchorY=y
            ui.showKeyboard(!ui.keyboardShown())
        }
        ui.keyboardPanel.onClose = { releaseCapture(); ui.showKeyboard(false) }
        ui.phoneKeyboard.setOnClickListener {
            if (!textSupported) Toast.makeText(this,"请先更新电脑端以使用手机键盘",Toast.LENGTH_SHORT).show()
            else if (phoneKeyboardOpen) closePhoneKeyboard() else openPhoneKeyboard(auto = false)
        }
        ui.ime.onText = { text ->
            if (epoch != 0L && textSupported) {
                try { Wire.textPayloads(text).forEach { payload -> send(Wire.TEXT,payload) } }
                catch (_: IllegalArgumentException) { Toast.makeText(this,"无法发送这段文字",Toast.LENGTH_SHORT).show() }
            }
        }
        ui.ime.onDelete = { before, after ->
            if (epoch != 0L) {
                repeat(before) { heldKeys.tap(intArrayOf(0x0e)).forEach { key(it.scan,it.down,it.repeat) } }
                repeat(after) { heldKeys.tap(intArrayOf(0x153)).forEach { key(it.scan,it.down,it.repeat) } }
            }
        }
        ui.ime.onHardwareKey = { event -> forwardHardwareKey(event,"ime-pre") }
        ui.ime.onKey = { event ->
            if (epoch != 0L) {
                var forwarded=false
                KeyMap.scan(event)?.let { code ->
                    heldKeys.physical(code,event.action==KeyEvent.ACTION_DOWN,event.repeatCount>0).forEach { if(key(it.scan,it.down,it.repeat))forwarded=true }
                }
                recordKey(event,"ime-key",forwarded,true)
            }
        }
        ui.ime.onEnter = { if (epoch != 0L) heldKeys.tap(intArrayOf(0x1c)).forEach { key(it.scan,it.down,it.repeat) } }
        ui.keyboardPanel.onKey = { scans ->
            if (epoch != 0L) { surface.requestFocus(); heldKeys.tap(scans).forEach { key(it.scan, it.down, it.repeat) }; updateWinButton() }
        }
        ui.mousePanel.setOnClickListener { closePhoneKeyboard(); releaseCapture(); ui.showMouse(!ui.mouseShown()) }
        ui.mouseClose.setOnClickListener { releaseCapture(); ui.showMouse(false) }
        ui.mousePad.setOnTouchListener { _, event -> if (epoch != 0L) touchpad(event) else false }
        ui.mouseLeft.setOnClickListener {
            if (epoch != 0L) {
                surface.requestFocus()
                if (touchDragging) {
                    touchDragging = false; ui.selected(ui.drag, false)
                    button(0, false, ButtonSource.DRAG_LOCK)
                } else {
                    buttonTap(0, ButtonSource.TOUCHPAD_TAP)
                }
            }
        }
        ui.onDrawerOpened = {
            if (surfaceCapture() || captureRequested || immersive) {
                drawerSuspendedCapture = true
                releaseCapture(preserveDrawerSuspension = true)
            } else {
                releaseAllInput(sendReleaseAll = true)
            }
            syncCaptureButton()
        }
        ui.onTouchpadLeftChanged = { down ->
            if (epoch != 0L) {
                surface.requestFocus()
                if (down) {
                    button(0, true, ButtonSource.FLOATING)
                    if (touchDragging) {
                        touchDragging = false; ui.selected(ui.drag, false)
                        button(0, false, ButtonSource.DRAG_LOCK)
                    }
                } else {
                    button(0, false, ButtonSource.FLOATING)
                }
            }
        }
        ui.onTouchpadRightChanged = { down ->
            if (epoch != 0L) {
                surface.requestFocus()
                button(1, down, ButtonSource.FLOATING)
            }
        }
        ui.onTouchpadMiddleChanged = { down ->
            if (epoch != 0L) {
                surface.requestFocus()
                button(2, down, ButtonSource.FLOATING)
            }
        }
        ui.onTouchpadMiddleClick = {
            if (epoch != 0L) {
                surface.requestFocus()
                buttonTap(2, ButtonSource.FLOATING)
            }
        }
        ui.onTouchpadWheelDelta = { delta ->
            if (epoch != 0L) {
                surface.requestFocus()
                emitScroll(TouchpadScroll.Delta(0, delta))
            }
        }
        ui.floatingMouseToggle.setOnClickListener {
            val next = !ui.isFloatingMouseEnabled()
            ui.setFloatingMouseEnabled(next)
            ui.message(if (next) "悬浮鼠标按钮已开启" else "悬浮鼠标按钮已隐藏")
            ui.showTools(false)
        }
        ui.mouseRight.setOnClickListener { ui.rightClick.performClick() }
        ui.mouseDrag.setOnClickListener { ui.drag.performClick() }
        ui.touchMode.setOnClickListener {
            exitRelativeMode("mode-switch")
            releaseAllInput(sendReleaseAll = true, cancelCapture = true)
            touchpadMode = !touchpadMode; ui.setTouchMode(touchpadMode)
            if (!touchpadMode && !ui.hasHardwareMouse() && ::cursor.isInitialized) { cursor.visible = false; drawCursor() }
            if (!touchpadMode && epoch != 0L) {
                ui.hint(if (touchSupported)
                    "直接触摸（Windows 原生触控）：点击、单指滑动滚动、长按右键、双指缩放；需缩放本地画面请点“缩放查看”"
                    else "直接触摸：点击或拖动；双指捏合缩放")
            }
        }
        ui.rightClick.setOnClickListener { if (epoch != 0L) { surface.requestFocus(); buttonTap(1, ButtonSource.TOUCHPAD_TAP) } }
        ui.drag.setOnClickListener {
            if (epoch != 0L) {
                surface.requestFocus(); touchDragging = !touchDragging; button(0, touchDragging, ButtonSource.DRAG_LOCK)
                ui.selected(ui.drag,touchDragging)
                ui.message(if (touchDragging) "拖动已开启 · 移动光标后，再点“拖动”松开" else "拖动已结束")
            }
        }
        ui.shortcuts.setOnClickListener { showShortcuts() }
        ui.scrollMode.setOnClickListener { showScrollSettings() }
        ui.more.setOnClickListener {
            val items = mutableListOf<ThemedDialogs.ListItem>()
            items += ThemedDialogs.ListItem(
                title = "电脑声音输出",
                subtitle = if (audioEnabled) "开启中，点按静音" else "已静音，点按恢复",
                badge = if (audioEnabled) "开" else "关",
                badgeActive = audioEnabled
            ) { ui.audio.performClick() }
            items += ThemedDialogs.ListItem(
                title = "剪贴板双向同步",
                subtitle = if (!ui.clipboard.isEnabled) "电脑端版本暂不支持" else "文本复制后自动同步",
                badge = if (!ui.clipboard.isEnabled) "不可用" else if (clipboardEnabled) "开" else "关",
                badgeActive = ui.clipboard.isEnabled && clipboardEnabled,
                enabled = ui.clipboard.isEnabled
            ) {
                if (ui.clipboard.isEnabled) ui.clipboard.performClick()
                else Toast.makeText(this, "请先更新电脑端以使用剪贴板同步", Toast.LENGTH_SHORT).show()
            }
            if (!ui.hasHardwareMouse()) {
                items += ThemedDialogs.ListItem(
                    title = "触控板滚动方式",
                    subtitle = "调整双指滑动远程桌面的阻尼与步距",
                    badge = touchScroll.mode.label,
                    badgeActive = true
                ) { showScrollSettings() }
            }
            items += ThemedDialogs.ListItem(
                title = "Win 键替代方案",
                subtitle = "避免平板系统拦截外接键盘的 Win 键",
                badge = WinSubstitute.labels[winSubstitute.value]
            ) { showWinSettings() }
            items += ThemedDialogs.ListItem(
                title = "屏幕显示方向",
                subtitle = "临时切换当前远程会话横屏或竖屏",
                badge = if (landscape) "横屏" else "竖屏",
                badgeActive = true
            ) { ui.rotate.performClick() }
            items += ThemedDialogs.ListItem(
                title = "会话显示设置",
                subtitle = "默认全屏与手机方向跟随策略"
            ) { SessionDisplaySettings.show(this, ThemedDialogs.Style.INK_JADE, ::applySessionDisplaySettings) }
            items += ThemedDialogs.ListItem(
                title = "实时连接诊断",
                subtitle = "查看传输链路、RTT、丢包与解码统计"
            ) { ui.liveDiagnostics.performClick() }
            items += ThemedDialogs.ListItem(
                title = "手势与操作帮助",
                subtitle = "触控、外接键鼠及通话外设说明"
            ) { showHelp() }
            ThemedDialogs.showList(this, ThemedDialogs.Style.INK_JADE, "更多设置", items, subtitle = "墨玉会话偏好与传输诊断")
        }
        winButton.setOnLongClickListener { showWinSettings();true }
        winButton.setOnClickListener {
            if (epoch != 0L) {
                surface.requestFocus(); heldKeys.toggleWin().forEach { key(it.scan,it.down,it.repeat) }; updateWinButton()
            }
        }
        ui.disconnect.setOnClickListener { leaveSession("已断开") }
        ui.diagnostics.setOnClickListener {
            connectionDiagnostics?.let { diagnostics ->
                val report = fullReport(diagnostics)
                val clipboard = getSystemService(Context.CLIPBOARD_SERVICE) as android.content.ClipboardManager
                clipboard.setPrimaryClip(android.content.ClipData.newPlainText("VeloDesk 连接诊断", report))
                val synced = clipboardSync?.push(report, force = true) == true
                Toast.makeText(
                    this,
                    if (synced) "诊断已复制并同步到电脑剪贴板" else "诊断已复制，可粘贴给协助排查的人",
                    Toast.LENGTH_SHORT
                ).show()
            }
        }
        ui.liveDiagnostics.setOnClickListener {
            ThemedDialogs.showMessage(
                this,
                ThemedDialogs.Style.INK_JADE,
                "实时连接诊断",
                connectionDiagnostics?.let { fullReport(it) } ?: "暂无诊断数据",
                positiveText = "复制诊断",
                onPositive = { ui.diagnostics.performClick() },
                neutralText = "上传日志",
                onNeutral = { uploadDiagnostics() },
                negativeText = "关闭",
                monospace = true
            )
        }
        gestures = GestureDetector(this, object : GestureDetector.SimpleOnGestureListener() {
            override fun onDown(e: MotionEvent) = true
            override fun onSingleTapUp(e: MotionEvent): Boolean {
                if (!touchMoved && !touchMulti && !touchDragging) { buttonTap(0, ButtonSource.TOUCHPAD_TAP) }
                return true
            }
            override fun onLongPress(e: MotionEvent) {
                if (epoch != 0L && !touchMoved && !touchMulti && !touchDragging) {
                    touchMoved = true
                    if (buttonTap(1, ButtonSource.TOUCHPAD_TAP)) {
                        surface.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                    }
                }
            }
        })
        setContentView(ui.root)
        ui.root.setOnApplyWindowInsetsListener { view, insets ->
            if (android.os.Build.VERSION.SDK_INT >= 30) {
                val bars = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                val imeVisible = insets.isVisible(WindowInsets.Type.ime())
                val imeClosed=phoneKeyboardOpen && imeWasVisible && !imeVisible
                if (imeClosed) {
                    imeController.onImeClosedExternally(android.os.SystemClock.uptimeMillis())
                    phoneKeyboardOpen=false; ui.phoneKeyboard.text="手机键盘"
                    if (::surface.isInitialized && epoch!=0L) surface.requestFocus()
                }
                imeWasVisible=imeVisible
                val imeHeight = if (phoneKeyboardOpen) (insets.getInsets(WindowInsets.Type.ime()).bottom-if(fullscreen)0 else bars.bottom).coerceAtLeast(0) else 0
                ui.setImeHeight(imeHeight)
                layoutDesktop(); drawCursor()
                if (fullscreen) {
                    view.setPadding(0, 0, 0, 0)
                    val cutout = insets.getInsets(WindowInsets.Type.displayCutout())
                    ui.safeInsets(cutout.left, cutout.top, cutout.right, cutout.bottom)
                    // Transient bars or a closed keyboard must not leave a resized picture.
                    if (imeClosed || bars.left+bars.top+bars.right+bars.bottom>0) {
                        view.removeCallbacks(restoreFullscreen)
                        view.postDelayed(restoreFullscreen, if (imeClosed) 150 else 2500)
                    }
                } else { view.setPadding(bars.left,bars.top,bars.right,bars.bottom); ui.safeInsets(0, 0, 0, 0) }
            } else {
                val imeHeight = if (phoneKeyboardOpen) {
                    val r = android.graphics.Rect()
                    view.getWindowVisibleDisplayFrame(r)
                    (view.rootView.height - r.bottom - insets.systemWindowInsetBottom).coerceAtLeast(0)
                } else 0
                ui.setImeHeight(imeHeight)
                if (fullscreen) {
                    view.setPadding(0, 0, 0, 0)
                    if (android.os.Build.VERSION.SDK_INT >= 28) {
                        val cutout = insets.displayCutout
                        ui.safeInsets(cutout?.safeInsetLeft ?: 0, cutout?.safeInsetTop ?: 0, cutout?.safeInsetRight ?: 0, cutout?.safeInsetBottom ?: 0)
                    } else ui.safeInsets(0, 0, 0, 0)
                } else { view.setPadding(insets.systemWindowInsetLeft,insets.systemWindowInsetTop,insets.systemWindowInsetRight,insets.systemWindowInsetBottom); ui.safeInsets(0, 0, 0, 0) }
                layoutDesktop(); drawCursor()
            }
            insets
        }
        viewport.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ -> layoutDesktop(); drawCursor() }
        setFullscreen(false)
        quality=QualityTiers.current(savedInstanceState?.getString("quality") ?: intent.getStringExtra("quality"))
        intent.getStringExtra("pairing")?.let {
            pairingLink=it
            ownerDevice = intent.getStringExtra("ownerDevice")
            grantId = intent.getStringExtra("grantId")
            guestDevice = intent.getStringExtra("guestDevice")
            if (guestDevice == null && ownerDevice == null && grantId == null &&
                !intent.getStringExtra("accessTicket").isNullOrBlank()) guestDevice = ""
            needsAdmission = savedInstanceState != null && hasAdmissionSource()
            if (!needsAdmission) {
                accessTicket = intent.getStringExtra("accessTicket").orEmpty()
                suppliedIce = intent.getStringExtra("ice")?.let { Pairing.Ice.fromJson(it) }
            }
            intent.removeExtra("accessTicket")
            intent.removeExtra("ice")
            main.post { if(!isDestroyed)connect() }
        }
        Thread { ExitRecords.unreported(applicationContext)?.let { report -> main.post { if (!isDestroyed) showExitReport(report) } } }.start()
    }
    private fun uploadDiagnostics(snapshotOverride: String? = null) {
        if (!diagnosticUploadInProgress.compareAndSet(false, true)) return
        val link = pairingLink
        val snapshot = snapshotOverride ?: connectionDiagnostics?.snapshot()
        Thread {
            val result = try {
                val pairing = Pairing(link)
                ManualDiagnosticUpload.uploadNow(applicationContext, pairing.serverUrl, pairing.certificatePin,
                    roomCapability = pairing.diagnosticCapability(), room = pairing.room, currentSnapshot = snapshot)
            } catch (e: Exception) {
                ManualUploadResult(false, 0, "日志上传失败（" + e.javaClass.simpleName + "）")
            }
            main.post { diagnosticUploadInProgress.set(false); if (!isDestroyed) Toast.makeText(this, result.message, Toast.LENGTH_LONG).show() }
        }.start()
    }
    /** The previous process froze or crashed; offer what it left behind, since its live report is gone. */
    private fun showExitReport(report: String) {
        ThemedDialogs.showMessage(
            this,
            ThemedDialogs.Style.INK_JADE,
            "上次运行未正常结束",
            report.lines().drop(1).take(3).joinToString("\n") + "\n\n已保留诊断，可复制给协助排查的人。",
            positiveText = "复制诊断",
            onPositive = {
                (getSystemService(Context.CLIPBOARD_SERVICE) as android.content.ClipboardManager).setPrimaryClip(android.content.ClipData.newPlainText("VeloDesk 异常诊断", report))
                clipboardSync?.push(report, force = true)
                Toast.makeText(this, "诊断已复制", Toast.LENGTH_SHORT).show()
            },
            neutralText = "分享诊断",
            onNeutral = {
                val share = android.content.Intent(android.content.Intent.ACTION_SEND).apply {
                    type = "text/plain"
                    putExtra(android.content.Intent.EXTRA_TEXT, report)
                }
                startActivity(android.content.Intent.createChooser(share, "分享异常诊断"))
            },
            negativeText = "关闭"
        )
    }
    private fun showHelp() {
        ThemedDialogs.showMessage(this, ThemedDialogs.Style.INK_JADE, "使用帮助", ExperienceMessages.HELP, positiveText = "知道了")
    }
    private fun leaveSession(reason:String) { disconnect(reason);finish() }
    private fun surfaceCapture() = ::surface.isInitialized && surface.hasPointerCapture()
    private fun captureActiveOrSuspended() = surfaceCapture() || captureRequested || immersive || drawerSuspendedCapture
    private fun syncCaptureButton() {
        if (::ui.isInitialized) ui.setCapture(captureActiveOrSuspended())
    }
    private fun openPhoneKeyboard(auto: Boolean) {
        if (!::ui.isInitialized || !textSupported || hardwareKeyboard) return
        if (!auto) imeController.onManualKeyboardToggle(true)
        releaseCapture(); keyboardAnchorY=if (auto) lastTapRemoteY else y
        ui.showKeyboard(false); ui.showMouse(false); ui.showTools(false)
        phoneKeyboardOpen=true; ui.phoneKeyboard.text="收起手机键盘"
        ui.ime.requestFocus()
        (getSystemService(Context.INPUT_METHOD_SERVICE) as android.view.inputmethod.InputMethodManager)
            .showSoftInput(ui.ime, android.view.inputmethod.InputMethodManager.SHOW_IMPLICIT)
        ui.root.requestApplyInsets(); layoutDesktop(); drawCursor()
    }
    private fun closePhoneKeyboard(manual: Boolean = true) {
        if (!::ui.isInitialized) return
        if (manual) imeController.onManualKeyboardToggle(false)
        phoneKeyboardOpen=false; imeWasVisible=false; ui.phoneKeyboard.text="手机键盘"
        (getSystemService(Context.INPUT_METHOD_SERVICE) as android.view.inputmethod.InputMethodManager).hideSoftInputFromWindow(ui.ime.windowToken,0)
        ui.ime.clearFocus(); ui.setImeHeight(0)
        if (epoch != 0L && ::surface.isInitialized) surface.requestFocus()
    }
    private fun showShortcuts() {
        releaseCapture()
        val names = arrayOf("Esc", "Tab", "Enter", "Backspace", "↑ 方向上", "↓ 方向下", "← 方向左", "→ 方向右", "Win + E · 文件管理", "Win + D · 显示桌面", "Alt + Tab · 切窗", "Ctrl + C · 复制", "Ctrl + V · 粘贴")
        val scans = arrayOf(intArrayOf(0x01),intArrayOf(0x0f),intArrayOf(0x1c),intArrayOf(0x0e),intArrayOf(0x148),intArrayOf(0x150),intArrayOf(0x14b),intArrayOf(0x14d),intArrayOf(0x15b,0x12),intArrayOf(0x15b,0x20),intArrayOf(0x38,0x0f),intArrayOf(0x1d,0x2e),intArrayOf(0x1d,0x2f))
        val items = names.mapIndexed { index, label ->
            ThemedDialogs.ListItem(label) {
                if (epoch != 0L) {
                    surface.requestFocus()
                    heldKeys.tap(scans[index]).forEach { key(it.scan, it.down, it.repeat) }
                    updateWinButton()
                }
            }
        }
        ThemedDialogs.showGrid(
            this,
            ThemedDialogs.Style.INK_JADE,
            "发送快捷键到电脑",
            items,
            columns = 2,
            actions = listOf(
                ThemedDialogs.DialogAction("Win 替代键") { showWinSettings() },
                ThemedDialogs.DialogAction("关闭")
            )
        )
    }
    private fun toggleMic() {
        val s = session ?: return
        if (micEnabled) {
            micEnabled = s.setMicEnabled(false)
            updateAvControls()
            return
        }
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.RECORD_AUDIO), 101)
            return
        }
        micEnabled = s.setMicEnabled(true)
        if (!micEnabled) ui.hint("无法开启平板麦克风")
        updateAvControls()
    }
    private fun toggleCamera() {
        val s = session ?: return
        if (cameraEnabled) {
            cameraEnabled = s.setCameraEnabled(false)
            updateAvControls()
            return
        }
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.CAMERA), 102)
            return
        }
        cameraEnabled = s.setCameraEnabled(true, cameraFront)
        if (cameraEnabled) cameraFront = s.cameraFrontFacing
        else ui.hint("无法开启平板摄像头")
        updateAvControls()
    }
    private fun switchCameraFacing() {
        val s = session ?: return
        if (cameraEnabled) {
            s.switchCamera { front ->
                if (!isDestroyed) {
                    cameraFront = front
                    updateAvControls()
                }
            }
        }
    }
    private fun updateAvControls() {
        if (!::ui.isInitialized) return
        ui.setMic(micEnabled)
        ui.setCamera(cameraEnabled, cameraFront)
    }
    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        val granted = grantResults.isNotEmpty() && grantResults[0] == PackageManager.PERMISSION_GRANTED
        if (requestCode == 101) {
            if (granted) { micEnabled = session?.setMicEnabled(true) == true; updateAvControls() }
            else ui.hint("需要麦克风权限才能把声音传到电脑")
        } else if (requestCode == 102) {
            if (granted) {
                cameraEnabled = session?.setCameraEnabled(true, cameraFront) == true
                if (cameraEnabled) cameraFront = session?.cameraFrontFacing ?: cameraFront
                updateAvControls()
            }
            else ui.hint("需要摄像头权限才能把画面传到电脑")
        }
    }
    private fun showWinSettings() {
        releaseCapture()
        ThemedDialogs.showSingleChoice(
            this,
            ThemedDialogs.Style.INK_JADE,
            "Win 替代键",
            WinSubstitute.labels.toList(),
            winSubstitute.value,
            neutralText = "说明",
            onNeutral = { ThemedDialogs.showMessage(this, ThemedDialogs.Style.INK_JADE, "Win 替代键说明", WinSubstitute.explanation, "知道了") }
        ) { index ->
            releaseKeys(); winSubstitute.choose(index); keyOnce.clear()
            getSharedPreferences("connection", MODE_PRIVATE).edit().putInt("winSubstitute", index).apply()
            connectionDiagnostics?.event("WIN_SUBSTITUTE_SET mode=${WinSubstitute.labels[index]}")
        }
    }
    private fun showScrollSettings() {
        ThemedDialogs.showSingleChoice(
            this,
            ThemedDialogs.Style.INK_JADE,
            "触控板滚动方式",
            TouchpadScroll.Mode.values().map { it.label },
            touchScroll.mode.ordinal
        ) { index ->
            stopTouchScroll(); touchScroll.setMode(TouchpadScroll.Mode.values()[index])
            getSharedPreferences("connection", MODE_PRIVATE).edit().putInt("scrollModeV2", index).apply()
            ui.scrollMode.text = "滚动：${touchScroll.mode.label}"
        }
    }
    private fun setFullscreen(enabled: Boolean) {
        fullscreen = enabled && epoch != 0L; ui.setFullscreen(fullscreen)
        if (android.os.Build.VERSION.SDK_INT >= 28) window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = if (fullscreen) WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES else WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_DEFAULT
        }
        window.statusBarColor = if (epoch != 0L) Color.BLACK else UiTheme.bg
        window.navigationBarColor = if (epoch != 0L || android.os.Build.VERSION.SDK_INT < 27) Color.BLACK else UiTheme.bg
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { controller ->
                controller.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                if (fullscreen) controller.hide(WindowInsets.Type.systemBars()) else controller.show(WindowInsets.Type.systemBars())
                val light = if (epoch == 0L) WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS or WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS else 0
                controller.setSystemBarsAppearance(light,WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS or WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS)
            }
        } else {
            window.decorView.systemUiVisibility = if (fullscreen) View.SYSTEM_UI_FLAG_LAYOUT_STABLE or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY else if (epoch == 0L) View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR or (if (android.os.Build.VERSION.SDK_INT >= 27) View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR else 0) else 0
        }
        ui.root.requestApplyInsets()
    }
    @Deprecated("Compatibility with Android 8+ back navigation")
    override fun onBackPressed() {
        when {
            phoneKeyboardOpen -> closePhoneKeyboard()
            ui.keyboardShown() -> { releaseCapture(); ui.showKeyboard(false) }
            ui.mouseShown() -> { releaseCapture(); ui.showMouse(false) }
            epoch != 0L && !ui.toolsShown() -> ui.showTools(true)
            epoch != 0L -> {
                releaseCapture()
                ThemedDialogs.showMessage(
                    this,
                    ThemedDialogs.Style.INK_JADE,
                    "断开远程连接？",
                    "电脑会继续运行，你可以稍后重新连接。",
                    positiveText = "断开连接",
                    onPositive = { leaveSession("已断开") },
                    negativeText = "继续操作",
                    dangerPositive = true
                )
            }
            session != null -> leaveSession("已取消连接")
            else -> super.onBackPressed()
        }
    }
    private fun beginDirectTap(event: MotionEvent) {
        if (event.actionMasked != MotionEvent.ACTION_DOWN) return
        directTapDownAt = event.eventTime
        directTapDownX = event.x; directTapDownY = event.y
        directTapEligible = true; fallbackLongPressed = false; fallbackDragging = false
    }

    private fun finishDirectTap(event: MotionEvent) {
        if (event.actionMasked == MotionEvent.ACTION_CANCEL || event.actionMasked == MotionEvent.ACTION_POINTER_DOWN) {
            directTapEligible = false
            main.removeCallbacks(fallbackLongPress)
            return
        }
        if (event.actionMasked != MotionEvent.ACTION_UP) return
        main.removeCallbacks(fallbackLongPress)
        val distance = kotlin.math.hypot((event.x - directTapDownX).toDouble(), (event.y - directTapDownY).toDouble())
        val duration = event.eventTime - directTapDownAt
        if (directTapEligible && event.pointerCount == 1 && distance < 24f * resources.displayMetrics.density && duration < 450L) {
            val rect = geometry()
            if (rect.contains(event.x, event.y)) {
                lastTapRemoteY = rect.remoteY(event.y)
                when (imeController.onDirectTap(event.eventTime, sequence)) {
                    AutoImeController.Action.SHOW_IME -> { keyboardAnchorY = lastTapRemoteY; openPhoneKeyboard(auto = true) }
                    AutoImeController.Action.HIDE_IME -> closePhoneKeyboard(manual = false)
                    AutoImeController.Action.NONE -> {}
                }
            }
        }
        directTapEligible = false
    }

    private fun touchpad(event: MotionEvent): Boolean {
        scrollDiagnostics.touch(event.pointerCount)
        useTouchPointer()
        if (!phoneKeyboardOpen) surface.requestFocus()
        if (event.actionMasked == MotionEvent.ACTION_CANCEL) {
            gestures.onTouchEvent(event); releaseKeys(); stopTouchScroll(); cancelTouchGesture(); return true
        }
        var cx = 0f; var cy = 0f
        val lifted=if(event.actionMasked==MotionEvent.ACTION_POINTER_UP)event.actionIndex else -1
        var count=0
        for (i in 0 until event.pointerCount) if(i!=lifted) { cx += event.getX(i); cy += event.getY(i);count++ }
        cx /= count; cy /= count
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                stopTouchScroll();resetScrollTracker()
                scrollDiagnostics.begin(event.eventTime,touchScroll.mode.label);scrollDiagnostics.touch(count)
                touchContacts.begin();touchScrolled=false
                touchLastX=cx;touchLastY=cy;touchDownX=cx;touchDownY=cy;touchMoved=false
            }
            MotionEvent.ACTION_POINTER_DOWN -> {
                touchContacts.changedPointers(count);cancelTouchGesture()
                scrollDiagnostics.begin(event.eventTime,touchScroll.mode.label);scrollDiagnostics.touch(count)
                if(touchDragging){touchDragging=false;ui.selected(ui.drag,false);button(0,false,ButtonSource.DRAG_LOCK)}
                resetScrollTracker()
                touchLastX=cx;touchLastY=cy
            }
            MotionEvent.ACTION_POINTER_UP -> {
                emitScroll(touchScroll.takeDrag(event.eventTime,true))
                touchContacts.changedPointers(count)
                if(count<2 && touchScrolled) {
                    val velocity=TouchpadScroll.sanitizeFling(scrollVelX,scrollVelY,scrollDragDx,scrollDragDy,
                        resources.displayMetrics.density,event.eventTime-lastScrollMoveAt)
                    touchFling=if(velocity.first==0f && velocity.second==0f)null else velocity
                    touchFlingAt=event.eventTime
                }
                touchLastX=cx;touchLastY=cy
            }
            MotionEvent.ACTION_MOVE -> {
                val dx=cx-touchLastX; val dy=cy-touchLastY
                val slop=ViewConfiguration.get(this).scaledTouchSlop
                if (kotlin.math.abs(cx-touchDownX)>slop || kotlin.math.abs(cy-touchDownY)>slop) touchMoved=true
                when(touchContacts.move(count)) {
                    TouchpadContacts.Motion.SCROLL -> {
                        scrollDiagnostics.hitScroll()
                        scrollDragDx+=dx;scrollDragDy+=dy
                        val dtMs=event.eventTime-lastScrollMoveAt
                        if(lastScrollMoveAt>0L && dtMs in 1L..80L) {
                            val instVx=dx*1000f/dtMs;val instVy=dy*1000f/dtMs
                            scrollVelX=0.45f*scrollVelX+0.55f*instVx
                            scrollVelY=0.45f*scrollVelY+0.55f*instVy
                        } else if(dtMs>80L) { scrollVelX=0f;scrollVelY=0f }
                        lastScrollMoveAt=event.eventTime
                        touchScroll.dragPixels(dx,dy,resources.displayMetrics.density);touchScrolled=touchScrolled||dx!=0f||dy!=0f
                        emitScroll(touchScroll.takeDrag(event.eventTime))
                        if(touchScroll.hasWork){scrollDiagnostics.pending();scheduleTouchScroll()}
                    }
                    TouchpadContacts.Motion.SINGLE -> if(touchMoved) {
                        val sensitivity=geometry().sensitivity
                        x=(x+dx*sensitivity).coerceIn(0f,(remoteW-1).toFloat());y=(y+dy*sensitivity).coerceIn(0f,(remoteH-1).toFloat());move()
                    }
                    TouchpadContacts.Motion.RESET -> { cancelTouchGesture();resetScrollTracker() }
                    TouchpadContacts.Motion.IGNORE -> {}
                }
                touchLastX=cx;touchLastY=cy
            }
            MotionEvent.ACTION_UP -> {
                emitScroll(touchScroll.takeDrag(event.eventTime,true))
                if(touchMulti)touchFling?.let { velocity ->
                    val liftGap=event.eventTime-touchFlingAt
                    if(liftGap<180L) {
                        val fade=TouchpadScroll.decay(liftGap).toFloat()
                        if(touchScroll.fling(velocity.first*fade,velocity.second*fade,resources.displayMetrics.density,android.os.SystemClock.uptimeMillis()))scheduleTouchScroll()
                    }
                }
                touchFling=null;resetScrollTracker()
                if(!touchScroll.hasWork)scrollDiagnostics.finish(event.eventTime)
            }
        }
        if(!touchMulti)gestures.onTouchEvent(event)
        return true
    }

    /** Viewing gestures consume the whole contact sequence, so no pinch becomes a remote drag/scroll. */
    private fun viewing(event:MotionEvent):Boolean {
        val active=zoomViewing || viewingGesture || (!touchpadMode && !touchSupported && (event.pointerCount>=2 ||
            desktopTransform.mode==DesktopDisplayMode.FILL || desktopTransform.zoom!=1f))
        if(!active)return false
        if (!touchSupported) {
            main.removeCallbacks(fallbackLongPress)
            directTapEligible = false
        }
        if(!viewingGesture) {
            if(directTouchActive){button(0,false,ButtonSource.DIRECT_FALLBACK);directTouchActive=false}
            cancelDirectTouch();cancelTouchGesture();stopTouchScroll();viewingGesture=true
        }
        viewTaps.onTouchEvent(event);viewScale.onTouchEvent(event)
        val lifted=if(event.actionMasked==MotionEvent.ACTION_POINTER_UP)event.actionIndex else -1
        var cx=0f;var cy=0f;var count=0
        for(i in 0 until event.pointerCount)if(i!=lifted){cx+=event.getX(i);cy+=event.getY(i);count++}
        if(count>0){cx/=count;cy/=count}
        if(event.actionMasked==MotionEvent.ACTION_MOVE) {
            desktopTransform.pan(cx-viewLastX,cy-viewLastY,viewport.width,viewport.height+ui.keyboardOcclusion,remoteW,remoteH)
            layoutDesktop();drawCursor()
        }
        viewLastX=cx;viewLastY=cy
        if(event.actionMasked==MotionEvent.ACTION_UP || event.actionMasked==MotionEvent.ACTION_CANCEL)viewingGesture=false
        return true
    }

    private fun applySessionDisplaySettings() {
        if(epoch==0L)return
        val phone=layoutMode(resources.configuration.smallestScreenWidthDp)==LayoutMode.PHONE
        val prefs=getSharedPreferences("connection",MODE_PRIVATE)
        requestedOrientation=SessionDisplaySettings.orientation(phone,prefs.getBoolean(SessionDisplaySettings.FOLLOW_ROTATION_KEY,false))
        // All devices start immersive: bars are transient and cannot shrink the picture.
        setFullscreen(SessionDisplaySettings.fullscreen(prefs))
    }

    private fun scheduleTouchScroll() {
        if(epoch!=0L && touchScroll.hasWork && !touchScrollScheduled){touchScrollScheduled=true;main.postDelayed(touchScrollTick,TouchpadScroll.FRAME_MS)}
    }
    private fun emitScroll(delta: TouchpadScroll.Delta) {
        if(delta.x==0 && delta.y==0)return
        if(send(Wire.WHEEL,Wire.payload(16).putInt(x.toInt()).putInt(y.toInt()).putInt(delta.x).putInt(delta.y).array())) {
            latestMove=sequence;scrollDiagnostics.wheel(android.os.SystemClock.uptimeMillis(),delta.x,delta.y)
        } else scrollDiagnostics.failed()
    }
    private fun stopTouchScroll() {
        scrollDiagnostics.finish(android.os.SystemClock.uptimeMillis())
        main.removeCallbacks(touchScrollTick);touchScrollScheduled=false;touchScroll.newTouch()
        touchFling=null;resetScrollTracker()
    }

    private fun resetScrollTracker() {
        scrollDragDx=0f;scrollDragDy=0f;scrollVelX=0f;scrollVelY=0f;lastScrollMoveAt=0L
    }

    private fun hasAdmissionSource() = ownerDevice != null || grantId != null || guestDevice != null

    private fun returnForAuthorization(requestedQuality: String = quality) {
        setResult(RESULT_FIRST_USER, Intent().putExtra("guestDevice", guestDevice).putExtra("quality", requestedQuality))
        leaveSession("请重新输入验证码连接")
    }

    private fun renewAdmission() {
        val owner = ownerDevice
        val grant = grantId
        renewingAdmission = true
        ui.setBusy(true)
        ui.cancel.setOnClickListener { leaveSession("已取消连接") }
        Thread({
            val fresh = try {
                val profile = DeviceAccount(applicationContext).read()
                if (owner != null) SessionAdmission.owner(profile, owner)
                else SessionAdmission.remembered(profile, checkNotNull(grant))
            } catch (e: Exception) {
                val terminal = AutoReconnect.terminalFailure(e)
                main.post {
                    renewingAdmission = false
                    if (!isFinishing && !isDestroyed) connectionFailed(ExperienceMessages.error(e), terminal)
                }
                return@Thread
            }
            main.post {
                renewingAdmission = false
                if (isFinishing || isDestroyed) return@post
                pairingLink = fresh.link
                accessTicket = fresh.ticket
                suppliedIce = fresh.ice
                needsAdmission = false
                connect()
            }
        }, "session-admission").start()
    }

    private fun connect() {
        if (session != null || renewingAdmission || isFinishing || isDestroyed) return
        if (needsAdmission) {
            if (guestDevice != null) returnForAuthorization() else renewAdmission()
            return
        }
        val connectionStartedAt = android.os.SystemClock.elapsedRealtime()
        val pairingLink = this.pairingLink.trim()
        val pairing = try { Pairing(pairingLink) } catch (_: Exception) {
            connectionFailed("连接凭证不完整，请在电脑端查看最新验证码后重试");return
        }
        disconnect("准备连接…"); ui.setBusy(true)
        ui.cancel.text = "取消连接"
        ui.cancel.setOnClickListener { leaveSession("已取消连接") }
        var cellular = false
        val network = try {
          val connectivity = getSystemService(Context.CONNECTIVITY_SERVICE) as android.net.ConnectivityManager
          val caps = connectivity.getNetworkCapabilities(connectivity.activeNetwork)
          // A VPN over cell also reports the cellular transport; Wi-Fi wins when both are present.
          // A phone hotspot is Wi-Fi to the tablet but a crowded 4G/5G cell behind it; Android marks
          // such Wi-Fi as metered, so it gets the cellular ceiling and the longer recovery window.
          val hotspot = caps != null && caps.hasTransport(android.net.NetworkCapabilities.TRANSPORT_WIFI) && !caps.hasCapability(android.net.NetworkCapabilities.NET_CAPABILITY_NOT_METERED)
          cellular = caps != null && ((caps.hasTransport(android.net.NetworkCapabilities.TRANSPORT_CELLULAR) && !caps.hasTransport(android.net.NetworkCapabilities.TRANSPORT_WIFI)) || hotspot)
          when {
            caps == null -> "无默认网络"
            caps.hasTransport(android.net.NetworkCapabilities.TRANSPORT_VPN) -> "VPN"
            hotspot -> "Wi-Fi（手机热点）"
            caps.hasTransport(android.net.NetworkCapabilities.TRANSPORT_WIFI) -> "Wi-Fi"
            caps.hasTransport(android.net.NetworkCapabilities.TRANSPORT_CELLULAR) -> "移动网络"
            else -> "其他"
          }
        } catch (_: SecurityException) { "无法读取网络类型" }
        val appVersion = packageManager.getPackageInfo(packageName, 0).versionName ?: "unknown"
        connectionDiagnostics = ConnectionDiagnostics("${android.os.Build.MANUFACTURER} ${android.os.Build.MODEL} / Android ${android.os.Build.VERSION.RELEASE} (API ${android.os.Build.VERSION.SDK_INT})", network, appVersion)
        networkWatch?.stop()
        networkWatch = connectionDiagnostics?.let { d -> NetworkWatch(this) { d.event(it) }.also { it.start() } }
        mouseAxes.reset();pointerDiagnostics=PointerDiagnostics();keyDiagnostics=KeyDiagnostics()
        ui.diagnostics.visibility = View.VISIBLE
        (getSystemService(Context.INPUT_METHOD_SERVICE) as android.view.inputmethod.InputMethodManager).hideSoftInputFromWindow(ui.root.windowToken,0)
        surface = object : SurfaceViewRenderer(this) {
            override fun dispatchKeyEventPreIme(event: KeyEvent): Boolean = forwardHardwareKey(event,"surface-pre") || super.dispatchKeyEventPreIme(event)
            override fun onPointerCaptureChange(hasCapture: Boolean) {
                super.onPointerCaptureChange(hasCapture)
                if (surface !== this) return
                mouseAxes.reset();pointerDiagnostics.captureChanged()
                systemMouseVisible=!hasCapture;absoluteMouseOwnsPosition=false
                immersive = hasCapture && epoch != 0L
                syncRelativeMode("capture=$hasCapture")
                if (hasCapture) {
                    drawerSuspendedCapture = false
                    warnAbsoluteMouse()
                }
                if (!hasCapture) { captureRequested = false; releaseKeys() }
                syncCaptureButton()
                drawCursor()
                if (epoch != 0L && !drawerSuspendedCapture) ui.message(if (immersive)
                    "鼠标已捕获 · 点击“释放鼠标”或 Ctrl+Alt+Backspace 退出"
                    else "鼠标已释放 · 可继续触摸操作，或重新捕获鼠标")
            }
        }.apply {
            isFocusableInTouchMode = true; isFocusable = true
            pointerIcon = PointerIcon.getSystemIcon(context, PointerIcon.TYPE_NULL)
            setOnFocusChangeListener { view, focused -> if (view === surface && !focused) releaseCapture() }
        }
        cursor = CursorView(this).apply { visible=false }
        inputSurface = object : View(this) {
            override fun onResolvePointerIcon(event: MotionEvent, pointerIndex: Int): PointerIcon = systemPointerIcon()
        }
        lowLatency.unbuffered(surface,true);lowLatency.unbuffered(inputSurface,true);lowLatency.unbuffered(ui.mousePad,true)
        connectionDiagnostics?.event("TOUCH_DISPATCH inputSurface=unbuffered mousePad=unbuffered")
        viewport.removeAllViews();viewport.addView(surface,FrameLayout.LayoutParams(1,1));viewport.addView(cursor,FrameLayout.LayoutParams(-1,-1));viewport.addView(inputSurface,FrameLayout.LayoutParams(-1,-1))
        layoutDesktop()
        inputSurface.setOnTouchListener { _, event ->
            if (event.actionMasked==MotionEvent.ACTION_DOWN && ui.consumeStatusTap()) return@setOnTouchListener true
            if (epoch == 0L) false else if (PointerRouting.isMouseSource(event.source)) mouse(event,false,"surface-touch") else if (!event.isFromSource(InputDevice.SOURCE_TOUCHSCREEN)) false else {
                if (!touchSupported && event.actionMasked == MotionEvent.ACTION_POINTER_DOWN) {
                    main.removeCallbacks(fallbackLongPress)
                    directTapEligible = false
                }
                if (viewing(event)) true else if (touchpadMode) { pointerDiagnostics.touch();touchpad(event) } else if (touchSupported) {
                pointerDiagnostics.touch();useTouchPointer()
                beginDirectTap(event)
                if (::cursor.isInitialized && cursor.visible) { cursor.visible = false; drawCursor() }
                if (!phoneKeyboardOpen) surface.requestFocus()
                val rect = geometry()
                if (event.actionMasked == MotionEvent.ACTION_DOWN) lastTouchMoveSentAt = 0L
                if (event.actionMasked == MotionEvent.ACTION_DOWN && rect.contains(event.x, event.y)) {
                    x = rect.remoteX(event.x); y = rect.remoteY(event.y)
                }
                directTouch.staleCancelOnDown(event.actionMasked)?.let { clearPendingTouchMove(); send(Wire.TOUCH, it) }
                val pointers = List(event.pointerCount) { i -> RawTouchPointer(event.getPointerId(i), event.getX(i), event.getY(i)) }
                directTouch.onEvent(event.actionMasked, event.actionIndex, pointers, rect, remoteW, remoteH)?.let { payload ->
                    if (event.actionMasked == MotionEvent.ACTION_MOVE) {
                        val now = android.os.SystemClock.uptimeMillis()
                        val elapsed = now - lastTouchMoveSentAt
                        if (elapsed >= 4L) {
                            clearPendingTouchMove()
                            lastTouchMoveSentAt = now
                            send(Wire.TOUCH, payload)
                        } else {
                            pendingTouchMove = payload
                            if (!touchMoveScheduled) {
                                touchMoveScheduled = true
                                main.postDelayed(touchMoveTick, 4L - elapsed)
                            }
                        }
                    } else {
                        clearPendingTouchMove()
                        lastTouchMoveSentAt = android.os.SystemClock.uptimeMillis()
                        send(Wire.TOUCH, payload)
                        if (event.actionMasked == MotionEvent.ACTION_UP && ui.keyboardOcclusion > 0) {
                            keyboardAnchorY = y; layoutDesktop(); drawCursor()
                        }
                    }
                }
                finishDirectTap(event)
                true
                } else {
                pointerDiagnostics.touch();useTouchPointer()
                if (!phoneKeyboardOpen) surface.requestFocus()
                beginDirectTap(event)
                if (event.actionMasked == MotionEvent.ACTION_CANCEL) {
                    main.removeCallbacks(fallbackLongPress); releaseKeys();directTouchActive=false;directTapEligible=false
                    return@setOnTouchListener true
                }
                if (event.actionMasked == MotionEvent.ACTION_POINTER_DOWN) finishDirectTap(event)
                if (event.actionMasked == MotionEvent.ACTION_DOWN) {
                    directTouchActive = geometry().contains(event.x, event.y)
                    if (directTouchActive) {
                        touchLastX = event.x; touchLastY = event.y
                        locate(event.x, event.y)
                        main.postDelayed(fallbackLongPress, ViewConfiguration.getLongPressTimeout().toLong())
                    }
                }
                if (!directTouchActive) return@setOnTouchListener true
                when (event.actionMasked) {
                    MotionEvent.ACTION_MOVE -> {
                        val dx = event.x - touchLastX
                        val dy = event.y - touchLastY
                        if (directTapEligible && kotlin.math.hypot((event.x-directTapDownX).toDouble(),(event.y-directTapDownY).toDouble()) >= ViewConfiguration.get(this).scaledTouchSlop) {
                            directTapEligible=false; fallbackDragging=true; main.removeCallbacks(fallbackLongPress)
                            locate(directTapDownX, directTapDownY)
                        }
                        if (fallbackDragging) {
                            // Natural touch scrolling instead of left-button text selection drag.
                            val wx = (-dx * 3f).toInt().coerceIn(-12000, 12000)
                            val wy = (dy * 3f).toInt().coerceIn(-12000, 12000)
                            if (wx != 0 || wy != 0) emitScroll(TouchpadScroll.Delta(wx, wy))
                        }
                        touchLastX = event.x; touchLastY = event.y
                    }
                    MotionEvent.ACTION_UP -> {
                        if (!fallbackDragging && !fallbackLongPressed && directTapEligible && event.eventTime-directTapDownAt < 450L) {
                            locate(event.x, event.y); buttonTap(0, ButtonSource.DIRECT_FALLBACK)
                        }
                        finishDirectTap(event);directTouchActive=false;fallbackDragging=false
                    }
                };true
                }
            }
        }
        surface.setOnCapturedPointerListener { _, event -> if (surface.hasPointerCapture()) mouse(event,true,"captured-pointer") else false }
        inputSurface.setOnGenericMotionListener { _, event -> mouse(event,false,"generic-motion") }
        val diagnostics=connectionDiagnostics!!
        watchdog=MainWatchdog({ ms, stack -> diagnostics.stall(ms,stack);ExitRecords.save(applicationContext,diagnostics.snapshot()) },
            { ms -> diagnostics.event("MAIN_STALL_END ${ms}ms") }, { ExitRecords.save(applicationContext,diagnostics.snapshot());SessionHistory.alive(applicationContext) }).also { it.start() }
        try {
            clipboardSync=SharedClipboard(this){session?.sendClipboard(it)==true}
            SessionHistory.begin(applicationContext,network)
            session = RemoteSession(this,surface,{ text -> ui.message(ExperienceMessages.session(text)) },::receive,::connectionFailed,connectionDiagnostics!!,{ text -> ui.updateMetrics(text) },{value->clipboardSync?.receive(value)},{if(clipboardEnabled)clipboardSync?.start()},{active,text->if(!isDestroyed)ui.setReconnecting(active,text)},{ mic, cam, hint ->
                if (!isDestroyed) {
                    micEnabled = mic; cameraEnabled = cam
                    if (cam) cameraFront = session?.cameraFrontFacing ?: cameraFront
                    updateAvControls()
                    if (hint != null) ui.hint(hint)
                }
            })
            session!!.setViewerVisible(viewerVisible)
            session!!.setAudioEnabled(audioEnabled);session!!.setClipboardEnabled(clipboardEnabled)
            val ticket = accessTicket
            val ice = suppliedIce
            accessTicket = ""
            suppliedIce = null
            needsAdmission = hasAdmissionSource()
            session!!.connect(pairingLink,quality,cellular,connectionStartedAt,reconnectAttempt=autoReconnect.attempt,
                accessTicket=ticket,suppliedIce=ice)
            surface.requestFocus()
        } catch (e: Exception) { diagnostics.event("CONNECT_CREATE_ERROR ${e.javaClass.simpleName}");connectionFailed("连接未完成，请检查网络后重试") }
    }
    private fun maybeCapture() {
        if(epoch==0L||!autoCapture||!hasWindowFocus()||!::surface.isInitialized||surface.hasPointerCapture()||captureRequested||phoneKeyboardOpen||ui.keyboardShown()||ui.mouseShown()||ui.toolsShown())return
        if(InputDevice.getDeviceIds().any { id ->
                InputDevice.getDevice(id)?.let { device ->
                    device.supportsSource(InputDevice.SOURCE_MOUSE) ||
                        device.supportsSource(InputDevice.SOURCE_MOUSE_RELATIVE) ||
                        device.supportsSource(InputDevice.SOURCE_TOUCHPAD)
                } == true
            }) capture()
    }
    private fun capture() {
        if (epoch == 0L) return
        drawerSuspendedCapture = false
        releaseKeys()
        captureRequested = true;surface.requestFocus();surface.requestPointerCapture()
        ui.message("正在捕获鼠标…")
        val requestedSurface = surface
        main.postDelayed({
            if (epoch != 0L && surface === requestedSurface && captureRequested && !surface.hasPointerCapture()) {
                captureRequested = false
                syncCaptureButton()
                ui.message("未检测到可捕获的鼠标，可使用触控板或直接触摸。")
            }
        }, 1000)
    }
    private fun releaseCapture(preserveDrawerSuspension: Boolean = false) {
        if (!preserveDrawerSuspension) drawerSuspendedCapture = false
        exitRelativeMode("release");releaseKeys();immersive=false;captureRequested=false;syncCaptureButton()
        if (::surface.isInitialized) surface.releasePointerCapture()
    }
    private fun syncRelativeMode(reason: String) {
        if ((surfaceCapture() || immersive) && relativeMouseSupported && hostCursorLocked)
            enterRelativeMode(reason)
        else exitRelativeMode(reason)
    }
    /** Only a host-locked captured pointer uses raw deltas; desktops keep pixel movement. */
    private fun enterRelativeMode(reason: String) {
        if (relativeMode || !(surfaceCapture() || immersive) || !relativeMouseSupported || !hostCursorLocked || epoch == 0L) return
        pointerMoves.reset(); main.removeCallbacks(pointerMoveTick)
        relativeMoves.reset(); main.removeCallbacks(relativeMoveTick)
        unlockResyncSeq = null
        if (send(Wire.MOUSE_MODE, Wire.payload(1).put(1).array())) {
            relativeMode = true
            if (::cursor.isInitialized) cursor.visible = false
            connectionDiagnostics?.event("MOUSE_MODE relative reason=$reason")
            if (!relativeNoticeShown) {
                relativeNoticeShown = true
                Toast.makeText(this, "鼠标相对模式已启用（游戏内转视角正常）", Toast.LENGTH_SHORT).show()
            }
        }
    }
    /** A host without capability 512 keeps the old absolute path, which games misread. */
    private fun warnAbsoluteMouse() {
        if (!capabilitiesKnown || relativeMouseSupported || warnedAbsoluteMouse) return
        warnedAbsoluteMouse = true
        Toast.makeText(this, "电脑端未更新：鼠标仍为绝对模式，请升级 PC 端 VeloDesk 后再进游戏", Toast.LENGTH_LONG).show()
    }
    private fun exitRelativeMode(reason: String = "unlock") {
        relativeMoves.reset()
        main.removeCallbacks(relativeMoveTick)
        if (!relativeMode) return
        relativeMode = false
        pointerMoves.reset(); main.removeCallbacks(pointerMoveTick)
        connectionDiagnostics?.event("MOUSE_MODE absolute reason=$reason")
        if (epoch != 0L) send(Wire.MOUSE_MODE, Wire.payload(1).put(0).array())
    }
    private fun send(type: Int, data: ByteArray = byteArrayOf()): Boolean {
        if (epoch == 0L) return false
        if(type!=Wire.MOVE) {
            main.removeCallbacks(pointerMoveTick)
            if(!pointerMoves.flush(force=true))return false
        }
        if(type!=Wire.MOVE && type!=Wire.RELATIVE_MOVE) {
            main.removeCallbacks(relativeMoveTick)
            if(!relativeMoves.flush(force=true))return false
        }
        if (session?.send(type,epoch,sequence+1,data) == true) { sequence++;return true }
        connectionFailed("输入发送失败，已停止控制");return false
    }
    private fun key(scan: Int, down: Boolean, repeat: Boolean): Boolean =
        send(Wire.KEY,Wire.payload(4).putShort(scan.toShort()).put(if(down) 1.toByte() else 0).put(if(repeat) 1.toByte() else 0).array())
    private fun releaseKeys() {
        releaseAllInput(sendReleaseAll = true)
    }
    private var releasingInput = false
    private fun releaseAllInput(sendReleaseAll: Boolean = true, cancelCapture: Boolean = false) {
        if (releasingInput) return
        releasingInput = true
        try {
            cancelTouchGesture()
            // Reset queued moves before RELEASE_ALL so send() does not flush stale deltas.
            pointerMoves.reset();main.removeCallbacks(pointerMoveTick)
            relativeMoves.reset();main.removeCallbacks(relativeMoveTick)
            main.removeCallbacks(fallbackLongPress); directTapEligible = false; fallbackDragging = false; fallbackLongPressed = false
            directTouchActive=false
            val cancelTouch = directTouch.cancelPayload()
            directTouch.clear()
            clearPendingTouchMove()
            if (cancelTouch != null && epoch != 0L) send(Wire.TOUCH, cancelTouch)
            if (sendReleaseAll && epoch != 0L) send(Wire.RELEASE_ALL)
            buttonOwnership.clear()
            mouseButtons=0;wheelX=0f;wheelY=0f;heldKeys.clear();touchDragging=false;updateWinButton()
            if (::ui.isInitialized) {
                ui.clearFloatingMouseButtons(sendReleases = false)
                ui.cancelActiveTouches()
                ui.selected(ui.drag,false)
                ui.keyboardPanel.clearModifiers()
            }
            if (cancelCapture) {
                drawerSuspendedCapture = false
                immersive = false; captureRequested = false
                syncCaptureButton()
                if (::surface.isInitialized) surface.releasePointerCapture()
            }
        } finally {
            releasingInput = false
        }
    }
    private fun flushTouchMove() {
        val p = pendingTouchMove ?: return
        pendingTouchMove = null
        if (epoch != 0L) {
            lastTouchMoveSentAt = android.os.SystemClock.uptimeMillis()
            send(Wire.TOUCH, p)
        }
    }
    private fun clearPendingTouchMove() {
        pendingTouchMove = null
        main.removeCallbacks(touchMoveTick)
        touchMoveScheduled = false
    }
    private fun cancelDirectTouch() {
        clearPendingTouchMove()
        directTouch.cancelPayload()?.let { if (epoch != 0L) send(Wire.TOUCH, it) }
    }
    private fun cancelTouchGesture() {
        stopTouchScroll()
        if (!::gestures.isInitialized) return
        val now=android.os.SystemClock.uptimeMillis()
        val event=MotionEvent.obtain(now,now,MotionEvent.ACTION_CANCEL,0f,0f,0)
        gestures.onTouchEvent(event);event.recycle()
    }
    private fun updateWinButton() {
        if (::winButton.isInitialized) { winButton.text = if (heldKeys.winLatched) "Win ✓" else "Win"; ui.selected(winButton,heldKeys.winLatched) }
    }
    private fun move() {
        if (relativeMode) return
        drawCursor()
        if(epoch!=0L && pointerMoves.offer(x.toInt(),y.toInt()))schedulePointerMove()
    }
    private fun schedulePointerMove() {
        main.removeCallbacks(pointerMoveTick)
        if(pointerMoves.hasPending)main.postDelayed(pointerMoveTick,pointerMoves.nextDelay)
    }
    private fun scheduleRelativeMove() {
        main.removeCallbacks(relativeMoveTick)
        if(relativeMoves.hasPending)main.postDelayed(relativeMoveTick,relativeMoves.nextDelay)
    }
    private fun useTouchPointer() {
        absoluteMouseOwnsPosition=false;systemMouseVisible=false
        if (!touchpadMode && !ui.hasHardwareMouse()) cursor.visible=false
        drawCursor()
    }
    private fun button(index: Int, down: Boolean, source: ButtonSource) {
        val shouldSend = if (down) buttonOwnership.press(index, source) else buttonOwnership.release(index, source)
        if (shouldSend) {
            if (send(Wire.BUTTON,Wire.payload(10).putInt(x.toInt()).putInt(y.toInt()).put(index.toByte()).put(if(down) 1.toByte() else 0).array())) latestMove=sequence
        }
        if (index==0 && !down && ui.keyboardOcclusion>0) { keyboardAnchorY=y; layoutDesktop(); drawCursor() }
    }
    private fun buttonTap(index: Int, source: ButtonSource): Boolean {
        if (!buttonOwnership.canTap(index, source)) return false
        button(index, true, source)
        button(index, false, source)
        return true
    }
    private fun mouse(event: MotionEvent, captured: Boolean, entry: String): Boolean {
        if (epoch == 0L) return false
        fun finish(handled:Boolean,forwarded:Boolean=false):Boolean {
            val sideForwarded=forwardMouseSideButtons(event)
            keyDiagnostics.buttons(event.source,event.deviceId,event.buttonState,event.flags,event.actionMasked,entry,forwarded||sideForwarded)
            return handled
        }
        val mouseSource=PointerRouting.isMouseSource(event.source)
        if (!mouseSource) return finish(false)
        if (event.actionMasked == MotionEvent.ACTION_CANCEL) { releaseKeys();return finish(true) }
        if (!captured && event.isFromSource(InputDevice.SOURCE_MOUSE)) maybeCapture()
        val mode=PointerRouting.mode(event.source,captured,surface.hasPointerCapture()||captureRequested,
            event.getToolType(0),captured && mouseAxes.explicit(event))
        if(mode==PointerRouting.Mode.IGNORE) {
            pointerDiagnostics.record(event.source,event.getToolType(0),captured,mode,false,event.historySize,false)
            return finish(true)
        }
        if(mode==PointerRouting.Mode.ABSOLUTE) {
            if(event.actionMasked==MotionEvent.ACTION_HOVER_EXIT) {
                systemMouseVisible=false;drawCursor();return finish(true)
            }
            // Ignore hover coordinates in letterbox/tool areas. During a drag,
            // keep clamping to the edge until the corresponding button is released.
            if(!event.x.isFinite()||!event.y.isFinite())return finish(true)
            if(!geometry().contains(event.x,event.y) && mouseButtons==0) {
                systemMouseVisible=false;drawCursor();return finish(true)
            }
            absoluteMouseOwnsPosition=true;systemMouseVisible=true
        } else systemMouseVisible=false
        val oldX=x;val oldY=y
        var axesDiffer=false
        val relativeModeLowLevel = mode==PointerRouting.Mode.RELATIVE_XY || mode==PointerRouting.Mode.RELATIVE_AXES
        var relativeDx=0f;var relativeDy=0f
        if (relativeModeLowLevel) {
            // A captured pointer reports deliberate device deltas, never screen
            // coordinates. Games lock the host cursor, so send counts instead
            // of warping it to a tracked pixel (which the game reads as a huge
            // raw delta and turns into a permanent camera spin).
            syncRelativeMode("mouse")
            val ax=if(mode==PointerRouting.Mode.RELATIVE_XY) MotionEvent.AXIS_X else MotionEvent.AXIS_RELATIVE_X
            val ay=if(mode==PointerRouting.Mode.RELATIVE_XY) MotionEvent.AXIS_Y else MotionEvent.AXIS_RELATIVE_Y
            if (event.actionMasked == MotionEvent.ACTION_MOVE || event.actionMasked == MotionEvent.ACTION_HOVER_MOVE) {
                val dx=MouseAxes.delta(event,ax);val dy=MouseAxes.delta(event,ay)
                if(mode==PointerRouting.Mode.RELATIVE_AXES) axesDiffer=
                    dx!=MouseAxes.delta(event,MotionEvent.AXIS_X)||dy!=MouseAxes.delta(event,MotionEvent.AXIS_Y)
                if(dx.isFinite()&&dy.isFinite()) {
                    x=(x+dx).coerceIn(0f,(remoteW-1).toFloat());y=(y+dy).coerceIn(0f,(remoteH-1).toFloat())
                    if(relativeMode){relativeDx=dx;relativeDy=dy}
                }
            }
        } else if (event.x.isFinite()&&event.y.isFinite()) locate(event.x,event.y)
        pointerDiagnostics.record(event.source,event.getToolType(0),captured,mode,x!=oldX||y!=oldY,event.historySize,axesDiffer)
        val moving=event.actionMasked == MotionEvent.ACTION_MOVE || event.actionMasked == MotionEvent.ACTION_HOVER_MOVE || event.actionMasked == MotionEvent.ACTION_HOVER_ENTER
        if (relativeModeLowLevel && relativeMode) {
            if(moving && (relativeDx!=0f||relativeDy!=0f) && relativeMoves.offer(relativeDx,relativeDy)) scheduleRelativeMove()
        } else if ((x.toInt()!=oldX.toInt() || y.toInt()!=oldY.toInt()) && moving) move()
        val changes=MouseButtons.changes(mouseButtons,event.buttonState)
        changes.forEach { button(it.index,it.down,ButtonSource.PHYSICAL) }
        mouseButtons=event.buttonState
        if (event.actionMasked==MotionEvent.ACTION_SCROLL) {
            wheelX+=event.getAxisValue(MotionEvent.AXIS_HSCROLL)*120f
            wheelY+=event.getAxisValue(MotionEvent.AXIS_VSCROLL)*120f
            val dx=wheelX.toInt();val dy=wheelY.toInt();wheelX-=dx;wheelY-=dy
            if (send(Wire.WHEEL,Wire.payload(16).putInt(x.toInt()).putInt(y.toInt()).putInt(dx).putInt(dy).array())) latestMove=sequence
        }
        drawCursor();return finish(true,changes.isNotEmpty()&&epoch!=0L)
    }
    private fun forwardMouseSideButtons(event: MotionEvent): Boolean {
        if(epoch==0L || !PointerRouting.isMouseSource(event.source))return false
        val state=if(event.actionMasked==MotionEvent.ACTION_CANCEL)0 else event.buttonState
        val changes=MouseButtons.sideChanges(mouseButtons,state)
        changes.forEach { button(it.index,it.down,ButtonSource.PHYSICAL) }
        if(epoch!=0L)mouseButtons=MouseButtons.withSideState(mouseButtons,state)
        return changes.isNotEmpty()&&epoch!=0L
    }
    private fun locate(vx: Float, vy: Float) {
        val rect = geometry()
        x=rect.remoteX(vx); y=rect.remoteY(vy)
        drawCursor()
    }
    private fun geometry(): DesktopGeometry {
        val base = desktopTransform.geometry(viewport.width, viewport.height + ui.keyboardOcclusion, remoteW, remoteH)
        return if (ui.keyboardOcclusion > 0) base.reveal(keyboardAnchorY,viewport.height) else base
    }
    private fun layoutDesktop() {
        if (!::surface.isInitialized || surface.parent !== viewport) return
        val rect = geometry()
        val p = surface.layoutParams as FrameLayout.LayoutParams
        if (p.width != rect.width || p.height != rect.height || p.leftMargin != rect.left || p.topMargin != rect.top) {
            surface.layoutParams = p.apply { width = rect.width; height = rect.height; leftMargin = rect.left; topMargin = rect.top }
        }
    }
    /** Release mode shows the host's real cursor as the Android system pointer when available. */
    private fun systemPointerIcon(): PointerIcon {
        val image = cursor.image
        if (image == null) return PointerIcon.getSystemIcon(this, when(cursor.shape) {
            1 -> PointerIcon.TYPE_TEXT
            2 -> PointerIcon.TYPE_HAND
            3 -> PointerIcon.TYPE_CROSSHAIR
            4 -> PointerIcon.TYPE_HORIZONTAL_DOUBLE_ARROW
            5 -> PointerIcon.TYPE_VERTICAL_DOUBLE_ARROW
            6 -> PointerIcon.TYPE_TOP_LEFT_DIAGONAL_DOUBLE_ARROW
            7 -> PointerIcon.TYPE_TOP_RIGHT_DIAGONAL_DOUBLE_ARROW
            8 -> PointerIcon.TYPE_ALL_SCROLL
            9, 10 -> PointerIcon.TYPE_WAIT
            11 -> PointerIcon.TYPE_NO_DROP
            12 -> PointerIcon.TYPE_HELP
            else -> PointerIcon.TYPE_DEFAULT
        })
        val scale = cursor.imageScale()
        val key = "${image.id}:${(scale * 100).toInt()}"
        if (key != pointerIconKey || pointerIconCache == null) {
            val w = (image.width * scale).toInt().coerceAtLeast(1); val h = (image.height * scale).toInt().coerceAtLeast(1)
            val bitmap = android.graphics.Bitmap.createScaledBitmap(cursor.bitmap!!, w, h, true)
            pointerIconCache = PointerIcon.create(bitmap, (image.hotX * scale).coerceIn(0f, w - 1f), (image.hotY * scale).coerceIn(0f, h - 1f))
            pointerIconKey = key
        }
        return pointerIconCache!!
    }
    private fun setCursorImage(image: CursorImages.Image?) {
        cursor.setImage(image)
        // Re-resolve now if the system pointer is hovering; otherwise on the next move.
        if (::inputSurface.isInitialized) inputSurface.pointerIcon = systemPointerIcon()
        drawCursor()
    }
    private fun drawCursor() {
        if (!::cursor.isInitialized) return
        val rect = geometry()
        cursor.px=rect.localX(x); cursor.py=rect.localY(y)
        cursor.viewScale=if(remoteW>0)rect.width.toFloat()/remoteW else 1f
        cursor.suppressed=systemMouseVisible
        cursor.postInvalidateOnAnimation()
    }
    private fun receive(message: Wire.Message) {
        if (message.type==Wire.WELCOME) {
            val w=message.payload.int;val h=message.payload.int
            if (epoch != 0L || message.seq != 1L || w !in 1..16384 || h !in 1..16384 || message.epoch==0L) { connectionFailed("无效的远端显示信息");return }
            epoch=message.epoch;sequence=0;latestMove=0;remoteW=w;remoteH=h;x=w/2f;y=h/2f
            relativeMouseSupported=false;relativeMode=false;hostCursorLocked=false;unlockResyncSeq=null;relativeMoves.reset()
            capabilitiesKnown=false;hostCapabilities=0;hostVersion=null;hostInfoRequested=false
            warnedAbsoluteMouse=false;relativeNoticeShown=false
            cursorSubscribed=false;cursorImages.clear();pointerIconCache=null;setCursorImage(null)
            connectionDiagnostics?.event("HOST_WELCOME ${w}x${h}")
            receivedSequence=message.seq
            lastHeard=android.os.SystemClock.elapsedRealtime();main.removeCallbacks(heartbeat);main.post(heartbeat)
            SessionHistory.connected(applicationContext)
            autoReconnect.connected(android.os.SystemClock.elapsedRealtime())
            ui.showRemote(true);ui.setBusy(false)
            landscape=resources.configuration.orientation==Configuration.ORIENTATION_LANDSCAPE;ui.setLandscape(landscape)
            applySessionDisplaySettings()
            lowLatency.enter(connectionDiagnostics)
            viewport.postDelayed({ if (epoch != 0L) connectionDiagnostics?.event("DISPLAY_ACTUAL ${lowLatency.actualRate() ?: "unknown"}") },1500)
            ui.message("已连接")
            ui.quality.text="画质：${QualityTiers.sessionLabels[QualityTiers.values.indexOf(quality)]}"
            previousQuality=null;ui.quality.isEnabled=true;ui.quality.tooltipText=""
            ui.showGestureHelp()
            viewport.post { surface.requestFocus();layoutDesktop();drawCursor();maybeCapture() }
            return
        }
        // Numbers may skip: the host leaves a stalled channel out while the other carries every message.
        if (epoch == 0L || message.epoch != epoch || message.seq <= receivedSequence) { connectionFailed("远端会话序号不一致");return }
        receivedSequence=message.seq;lastHeard=android.os.SystemClock.elapsedRealtime()
        when(message.type) {
            Wire.CURSOR -> {
                val ack=message.payload.long;val cx=message.payload.int;val cy=message.payload.int
                if (ack < 0 || ack > sequence) { connectionFailed("无效的输入确认");return }
                val cursorShape=message.payload.get().toInt();val hostCursorVisible=message.payload.get().toInt()!=0
                if (::cursor.isInitialized) {
                    val shapeChanged = cursor.shape != cursorShape
                    cursor.shape=cursorShape;cursor.visible=hostCursorVisible && (touchpadMode || ui.hasHardwareMouse())
                    if (shapeChanged && cursor.image == null && ::inputSurface.isInitialized) {
                        inputSurface.pointerIcon = systemPointerIcon()
                    }
                }
                val capabilities=message.payload.short.toInt()
                val cursorLocked = capabilities and Wire.CAPABILITY_CURSOR_LOCKED != 0
                if (cursorLocked != hostCursorLocked) {
                    hostCursorLocked = cursorLocked
                    connectionDiagnostics?.event("CURSOR_LOCK ${if (cursorLocked) "on" else "off"}")
                }
                textSupported = capabilities and 1 != 0
                touchSupported = capabilities and Wire.CAPABILITY_TOUCH != 0
                val textEditable = capabilities and Wire.CAPABILITY_TEXT_EDITABLE != 0
                when (imeController.onHostFocusUpdate(textSupported, textEditable, hardwareKeyboard, android.os.SystemClock.uptimeMillis(), ack)) {
                    AutoImeController.Action.SHOW_IME -> { keyboardAnchorY = lastTapRemoteY; openPhoneKeyboard(auto = true) }
                    AutoImeController.Action.HIDE_IME -> closePhoneKeyboard(manual = false)
                    AutoImeController.Action.NONE -> {}
                }
                ui.capabilities(textSupported,capabilities and 2 != 0)
                if(capabilities and 2 != 0)session?.enableClipboardCapability()
                if(capabilities and Wire.CAPABILITY_POINTER != 0)session?.enablePointerCapability(epoch)
                // Desktop video is RDPT-only: a host without capability 64 (old, or no NVIDIA NVENC) cannot show a picture.
                if(capabilities and Wire.CAPABILITY_RDPT != 0)session?.enableRdptCapability() else session?.rdptUnsupported()
                if(capabilities and Wire.CAPABILITY_CURSOR_IMAGES != 0 && !cursorSubscribed) {
                    cursorSubscribed=true
                    if(send(Wire.CURSOR_SUBSCRIBE))connectionDiagnostics?.event("CURSOR_SUBSCRIBE")
                    if(epoch==0L)return
                }
                capabilitiesKnown=true;hostCapabilities=capabilities and 0xffff
                if(!hostInfoRequested && capabilities and Wire.CAPABILITY_HOST_INFO != 0) {
                    hostInfoRequested=true
                    if(send(Wire.HOST_INFO_REQUEST))connectionDiagnostics?.event("HOST_INFO_REQUEST")
                    if(epoch==0L)return
                }
                val relativeSupported = capabilities and Wire.CAPABILITY_RELATIVE_MOUSE != 0
                relativeMouseSupported = relativeSupported
                val wasRelative = relativeMode
                syncRelativeMode("cursor")
                if(epoch==0L)return
                if (!cursorLocked && wasRelative) {
                    // Wait until the host acknowledges MOUSE_MODE(0) (and any prior in-flight
                    // relative deltas) before snapping local coordinates back to the desktop cursor.
                    unlockResyncSeq=sequence
                    latestMove=sequence
                }
                val pendingUnlock=unlockResyncSeq
                if (pendingUnlock!=null && !relativeMode && ack>=pendingUnlock) {
                    x=cx.toFloat().coerceIn(0f,(remoteW-1).toFloat())
                    y=cy.toFloat().coerceIn(0f,(remoteH-1).toFloat())
                    latestMove=sequence
                    unlockResyncSeq=null
                }
                if ((surfaceCapture() || immersive) && !relativeSupported) warnAbsoluteMouse()
                if (pendingUnlock==null && PointerRouting.acceptPosition(ack,latestMove,
                        surfaceCapture() || immersive,
                        absoluteMouseOwnsPosition,pointerMoves.hasPending || relativeMoves.hasPending)) {
                    if(cx!=x.toInt()||cy!=y.toInt())pointerDiagnostics.hostCorrection()
                    // Keep fractional movement across acknowledgements of integer pixels.
                    x=(cx+(x-x.toInt())).coerceIn(0f,(remoteW-1).toFloat())
                    y=(cy+(y-y.toInt())).coerceIn(0f,(remoteH-1).toFloat())
                }
                if (::cursor.isInitialized) {
                    if (relativeMode) cursor.visible=false
                    else if (!cursorLocked && wasRelative) cursor.visible=hostCursorVisible && (touchpadMode || ui.hasHardwareMouse())
                }
                drawCursor()
            }
            Wire.CURSOR_IMAGE -> when (val result=cursorImages.accept(message.payload)) {
                is CursorImages.Result.Selected -> setCursorImage(result.image)
                is CursorImages.Result.Invalid -> { connectionDiagnostics?.event("CURSOR_IMAGE_INVALID ${result.reason}"); setCursorImage(null) }
                CursorImages.Result.Pending -> {}
            }
            Wire.HOST_INFO -> {
                val bytes=ByteArray(message.payload.remaining());message.payload.get(bytes)
                val text=bytes.toString(Charsets.UTF_8).filter { it.code in 32..126 }.take(120)
                if(text.isNotBlank()){ hostVersion=text;connectionDiagnostics?.event("HOST_INFO $text") }
            }
        }
    }
    private fun recordKey(event:KeyEvent,entry:String,forwarded:Boolean,consumed:Boolean,restored:String="none") {
        keyDiagnostics.key(event.keyCode,event.scanCode,event.source,event.deviceId,event.flags,event.action,entry,forwarded,consumed,
            KeyEvent.keyCodeToString(event.keyCode),event.flags and KeyEvent.FLAG_FALLBACK != 0,restored)
    }
    private fun forwardHardwareKey(event: KeyEvent, entry: String): Boolean {
        val connected=epoch!=0L
        val captured=::surface.isInitialized && (surface.hasPointerCapture()||captureRequested||immersive)
        val physicalWhileIme=event.deviceId>=0 && event.flags and KeyEvent.FLAG_SOFT_KEYBOARD==0
        val canForward=::surface.isInitialized && hasWindowFocus() && (!phoneKeyboardOpen||physicalWhileIme) && currentFocus !is EditText
        val mouseDevice=event.device?.let { it.supportsSource(InputDevice.SOURCE_MOUSE)||it.supportsSource(InputDevice.SOURCE_MOUSE_RELATIVE)||it.supportsSource(InputDevice.SOURCE_TOUCHPAD) }==true
        val hardware = HardwareKeyRouting.Event(event.keyCode,event.source,event.deviceId,event.flags,mouseDevice,event.scanCode)
        val route=HardwareKeyRouting.decide(hardware,connected,captured,canForward)
        val scan = winSubstitute.scan(hardware)
        val restored = if(scan==1) "Esc" else if(scan==0x15b||scan==0x15c) "Win" else "none"
        var consumed=route==HardwareKeyRouting.Route.CONSUME
        var forwarded=false
        if (route==HardwareKeyRouting.Route.FORWARD) {
            if (event.keyCode==KeyEvent.KEYCODE_DEL && heldKeys.pressed(0x1d,0x11d) && heldKeys.pressed(0x38,0x138)) {
                if(event.action==KeyEvent.ACTION_DOWN && event.repeatCount==0){autoCapture=false;releaseCapture()};consumed=true
            } else scan?.let { code ->
                if (event.action==KeyEvent.ACTION_DOWN || event.action==KeyEvent.ACTION_UP) {
                    val edge=HardwareKeyOnce.Edge(event.deviceId,event.downTime,event.eventTime,event.action,event.repeatCount,code)
                    if(keyOnce.duplicate(edge,event.flags and KeyEvent.FLAG_FALLBACK != 0)) {
                        recordKey(event,entry,false,true,restored);return true
                    }
                    ui.keyboardPanel.clearModifiers()
                    heldKeys.hardware(code,event.action==KeyEvent.ACTION_DOWN,event.repeatCount>0).forEach { if(key(it.scan,it.down,it.repeat))forwarded=true }
                    updateWinButton();consumed=true
                    keyOnce.consumed(edge)
                }
            }
        }
        if(connected) {
            winSubstitute.observe(hardware,event.action==KeyEvent.ACTION_DOWN,forwarded)
            if(forwarded && event.action==KeyEvent.ACTION_DOWN && event.repeatCount==0 && winSubstitute.selected(hardware))ui.hint("已发送 Win")
            recordKey(event,entry,forwarded,consumed,restored)
        }
        return consumed
    }
    override fun dispatchKeyEvent(event: KeyEvent): Boolean = forwardHardwareKey(event,"dispatch") || super.dispatchKeyEvent(event)
    override fun dispatchKeyShortcutEvent(event: KeyEvent): Boolean = forwardHardwareKey(event,"shortcut") || super.dispatchKeyShortcutEvent(event)
    override fun dispatchTouchEvent(event: MotionEvent): Boolean {
        if (::ui.isInitialized && ui.consumeGestureHelp(event.actionMasked)) return true
        if(epoch!=0L && event.actionMasked==MotionEvent.ACTION_DOWN)stopTouchScroll()
        val connected=epoch!=0L;val handled=super.dispatchTouchEvent(event)
        if(connected){val forwarded=forwardMouseSideButtons(event);keyDiagnostics.buttons(event.source,event.deviceId,event.buttonState,event.flags,event.actionMasked,"activity-touch",forwarded)}
        return handled
    }
    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        val connected=epoch!=0L;val handled=super.dispatchGenericMotionEvent(event)
        if(connected){val forwarded=forwardMouseSideButtons(event);keyDiagnostics.buttons(event.source,event.deviceId,event.buttonState,event.flags,event.actionMasked,"activity-generic",forwarded)}
        return handled
    }
    override fun onWindowFocusChanged(hasFocus: Boolean) { super.onWindowFocusChanged(hasFocus);if (!hasFocus) releaseCapture() else if (::ui.isInitialized) {setFullscreen(fullscreen);clipboardSync?.publish();main.postDelayed({maybeCapture()},200)} }
    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        releaseCapture();ui.configureToolbar();setFullscreen(fullscreen)
        landscape=newConfig.orientation==Configuration.ORIENTATION_LANDSCAPE;ui.setLandscape(landscape)
        viewport.post { layoutDesktop(); drawCursor();maybeCapture() }
    }
    override fun onPause() { exitRelativeMode("release"); releaseAllInput(sendReleaseAll = true, cancelCapture = true); super.onPause() }
    override fun onInputDeviceAdded(deviceId: Int) { refreshHardware();main.postDelayed({maybeCapture()},200) }
    override fun onInputDeviceChanged(deviceId: Int) { refreshHardware();main.postDelayed({maybeCapture()},200) }
    override fun onInputDeviceRemoved(deviceId: Int) { releaseCapture();refreshHardware() }
    /** Shows only the controls that make sense for what is plugged in (see RemoteUi.configureToolbar). */
    private fun refreshHardware() {
        if (!::ui.isInitialized) return
        val (mouse, keyboard) = HardwareInput.scan()
        hardwareKeyboard = keyboard
        ui.setHardware(mouse, keyboard)
    }
    private fun connectionFailed(reason: String, terminalFailure: Boolean = false) {
        val qualityFailed=previousQuality!=null
        previousQuality?.let { quality=it };previousQuality=null
        ui.quality.isEnabled=true;ui.quality.tooltipText=""
        ui.quality.text="画质：${QualityTiers.sessionLabels[QualityTiers.values.indexOf(quality)]}"
        disconnect(reason)
        ui.diagnostics.visibility = if (connectionDiagnostics != null) View.VISIBLE else View.GONE
        ui.message((if(qualityFailed)"画质切换失败，已恢复原画质。" else "")+ExperienceMessages.session(reason),true)
        ui.showFailure()
        ui.connect.setOnClickListener { main.removeCallbacks(retryConnect);reconnectGate?.stop();reconnectGate=null;autoReconnect.reset();connect() }
        ui.cancel.setOnClickListener { main.removeCallbacks(retryConnect);reconnectGate?.stop();reconnectGate=null;finish() }
        main.removeCallbacks(retryConnect)
        reconnectGate?.stop()
        reconnectGate = null
        if (needsAdmission && guestDevice != null) {
            ui.connect.text = "重新验证"
            ui.connect.setOnClickListener { returnForAuthorization() }
            ui.message(ExperienceMessages.session(reason) + " 请获取新的验证码后重新连接。", true)
            return
        }
        val delay = if (qualityFailed) null else autoReconnect.failed(android.os.SystemClock.elapsedRealtime(), reason, terminalFailure)
        if (delay != null) {
            if (reconnectGate == null) reconnectGate = NetworkReconnectGate(this, main, { ui.message("等待网络恢复…") }, { retryConnect.run() })
            connectionDiagnostics?.event("AUTO_RECONNECT attempt=${autoReconnect.attempt} delay_ms=$delay")
            ui.message("连接中断，${(delay + 999) / 1000} 秒后自动重连（第 ${autoReconnect.attempt}/${autoReconnect.maxAttempts} 次）。" + ExperienceMessages.session(reason))
            reconnectGate?.schedule(delay)
        } else if (!terminalFailure && autoReconnect.exhausted()) {
            ui.message("已自动重连 ${autoReconnect.maxAttempts} 次仍未成功。" + ExperienceMessages.session(reason) + " 可点「重新连接」再试。", true)
        }
    }
    private fun disconnect(reason: String) {
        if (session != null) {
            val cause = when (reason) {
                "连接无响应，控制已停止" -> "HEARTBEAT_TIMEOUT"
                "输入发送失败，已停止控制" -> "INPUT_SEND_FAILED"
                "远端会话序号不一致" -> "SEQUENCE_MISMATCH"
                "无效的输入确认" -> "INVALID_ACK"
                "已关闭" -> "ACTIVITY_DESTROYED"
                "正在切换画质…" -> "QUALITY_SWITCH"
                "已取消连接", "已断开", "已断开，可以连接另一台电脑。" -> "USER_REQUEST"
                else -> "SESSION_CLOSED"
            }
            connectionDiagnostics?.event("CLOSE_CAUSE $cause")
            // Failure texts may carry library detail after the colon; keep only the kind.
            SessionHistory.end(applicationContext, if (cause == "SESSION_CLOSED") "$cause ${reason.substringBefore('：').take(20)}" else cause,
                connectionDiagnostics?.lastMedia() ?: "")
        }
        // The host also releases all held keys on channel loss and heartbeat timeout.
        networkWatch?.stop(); networkWatch = null
        cancelTouchGesture()
        main.removeCallbacks(pointerMoveTick);pointerMoves.reset()
        main.removeCallbacks(relativeMoveTick);relativeMoves.reset()
        relativeMouseSupported=false;relativeMode=false;hostCursorLocked=false;unlockResyncSeq=null
        absoluteMouseOwnsPosition=false;systemMouseVisible=false
        val old=session
        if (epoch != 0L) old?.send(Wire.RELEASE_ALL,epoch,sequence+1)
        session=null;epoch=0;sequence=0;immersive=false;captureRequested=false;drawerSuspendedCapture=false
        micEnabled=false;cameraEnabled=false;updateAvControls()
        viewingGesture=false;zoomViewing=false;desktopTransform.reset();ui.selected(ui.zoomView,false)
        keyOnce.clear()
        clipboardSync?.stop();clipboardSync=null
        textSupported=false; touchSupported=false; imeController.reset()
        releaseAllInput(sendReleaseAll = false)
        closePhoneKeyboard(manual = false)
        cursorSubscribed=false;cursorImages.clear();pointerIconCache=null
        if (::cursor.isInitialized) cursor.setImage(null)
        main.removeCallbacks(heartbeat)
        lowLatency.exit()
        if (::surface.isInitialized) surface.releasePointerCapture()
        old?.close()
        watchdog?.stop();watchdog=null
        if (old!=null) connectionDiagnostics?.let { ExitRecords.save(applicationContext,fullReport(it)) }
        if (::cursor.isInitialized) { cursor.visible=false;cursor.invalidate() }
        if (::ui.isInitialized) {
            ui.setReconnecting(false)
            viewport.removeAllViews();ui.showRemote(false);setFullscreen(false);ui.message(reason)
            ui.diagnostics.visibility = if (connectionDiagnostics != null) View.VISIBLE else View.GONE
        }
        requestedOrientation=ActivityInfo.SCREEN_ORIENTATION_FULL_USER
    }
    override fun onSaveInstanceState(outState: Bundle) {
        outState.putString("quality", quality)
        super.onSaveInstanceState(outState)
    }
    override fun onStart() {
        super.onStart()
        viewerVisible = true
        session?.setViewerVisible(true)
        if (session != null && (micEnabled || cameraEnabled)) {
            AvForegroundService.sync(applicationContext, micEnabled, cameraEnabled)
        }
    }
    override fun onStop() {
        viewerVisible = false
        session?.setViewerVisible(false)
        super.onStop()
    }
    override fun onDestroy() { main.removeCallbacks(retryConnect);reconnectGate?.stop();reconnectGate=null;inputManager.unregisterInputDeviceListener(this);disconnect("已关闭");super.onDestroy() }
}

class CursorView(context: Context) : View(context) {
    var px=0f;var py=0f;var shape=0;var visible=true
    var suppressed=false
    /** Local view pixels per remote video pixel. */
    var viewScale=1f
    var image: CursorImages.Image?=null; private set
    var bitmap: android.graphics.Bitmap?=null; private set
    private val paint=Paint(Paint.ANTI_ALIAS_FLAG)
    private val bitmapPaint=Paint(Paint.FILTER_BITMAP_FLAG)
    fun setImage(value: CursorImages.Image?) {
        if (value?.id == image?.id) return
        image=value
        bitmap=value?.let { android.graphics.Bitmap.createBitmap(it.width,it.height,android.graphics.Bitmap.Config.ARGB_8888).apply { copyPixelsFromBuffer(java.nio.ByteBuffer.wrap(it.rgba)) } }
        invalidate()
    }
    /** Image pixels to view pixels: host scale (image to video) times video to view. */
    fun imageScale() = (image?.scaleQ10 ?: 1024) / 1024f * viewScale
    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas);if(!visible||suppressed)return
        val current=image;val pixels=bitmap
        if(current!=null&&pixels!=null){
            val s=imageScale()
            canvas.save();canvas.translate(px,py);canvas.scale(s,s);canvas.drawBitmap(pixels,-current.hotX.toFloat(),-current.hotY.toFloat(),bitmapPaint);canvas.restore()
            return
        }
        canvas.save();canvas.translate(px,py)
        val path=Path().apply {
            when(shape) {
                1 -> { moveTo(-4f,-9f);lineTo(4f,-9f);moveTo(0f,-9f);lineTo(0f,9f);moveTo(-4f,9f);lineTo(4f,9f) }
                3 -> { moveTo(-10f,0f);lineTo(10f,0f);moveTo(0f,-10f);lineTo(0f,10f) }
                else -> { moveTo(0f,0f);lineTo(0f,22f);lineTo(6f,16f);lineTo(11f,25f);lineTo(15f,23f);lineTo(10f,14f);lineTo(19f,14f);close() }
            }
        }
        paint.style=Paint.Style.STROKE;paint.strokeWidth=4f;paint.color=Color.BLACK;canvas.drawPath(path,paint)
        paint.strokeWidth=1.5f;paint.color=Color.WHITE;canvas.drawPath(path,paint)
        if(shape!=1 && shape!=3){paint.style=Paint.Style.FILL;canvas.drawPath(path,paint)}
        canvas.restore()
    }
}
