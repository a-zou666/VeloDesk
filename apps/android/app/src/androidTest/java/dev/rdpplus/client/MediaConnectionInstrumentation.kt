package dev.rdpplus.client

import android.app.Activity
import android.app.Instrumentation
import android.content.Intent
import android.os.Bundle
import android.os.SystemClock
import android.content.res.Configuration
import android.graphics.Bitmap
import android.view.MotionEvent
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.widget.Button
import org.webrtc.SurfaceViewRenderer
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicBoolean

/** Paired only with the synthetic Windows test host, never a user's desktop. */
class MediaConnectionInstrumentation : Instrumentation() {
    override fun onCreate(arguments: Bundle?) { super.onCreate(arguments); start() }
    override fun onStart() {
        var activity: MainActivity? = null
        var lastStatus = "not started"
        try {
            val keys=DeviceCrypto.accountKeys("test-password-123","00".repeat(32))
            check(keys.first=="769c6d4c789ca0d252608ee81fc15b4a271467fc41942fc2bed26258735410ff")
            check(keys.second=="Gw3wL5zWK0IDAM4yZnO1RWwJlNGDWAqrsUT9Q2Wu2fQ")
            val accountFixture=File(targetContext.filesDir,"account-test.json")
            if(accountFixture.exists()) {
                val sample=org.json.JSONObject(accountFixture.readText())
                check(DeviceCrypto.open(keys.second,sample.getString("box"))=="跨端加密🙂")
                val service=DeviceService(sample.getJSONObject("config"))
                val accountSalt=service.call("salt",org.json.JSONObject().put("username","browser-test")).getString("salt")
                val accountKeys=DeviceCrypto.accountKeys("test-password-123",accountSalt)
                val login=service.call("login",org.json.JSONObject().put("username","browser-test").put("password",accountKeys.first))
                val token=login.getString("token")
                check(service.call("devices",token=token).getJSONArray("devices").length()==1)
                val accountStore=DeviceAccount(targetContext);val previous=accountStore.read()
                try {
                    accountStore.save(org.json.JSONObject().put("config",sample.getJSONObject("config")).put("username","browser-test").put("token",token).put("vault",accountKeys.second))
                    check(accountStore.read().getString("token")==token)
                    check(!File(targetContext.filesDir,"devices.dat").readBytes().toString(Charsets.ISO_8859_1).contains(token))
                    val dashboard=startActivitySync(Intent(targetContext,DashboardActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as DashboardActivity
                    SystemClock.sleep(1800);screenshot("android-020-home.png");main{dashboard.finish()}
                }finally{accountStore.save(previous)}
                service.call("logout",token=token)
                var rejected=false;try{service.call("devices",token=token)}catch(_:Exception){rejected=true};check(rejected)
                sendStatus(1,Bundle().apply {putString("stream","PASS: Android account login, owned devices, Go/Android PBKDF2 + AES-GCM interop, Keystore persistence, logout invalidation.\n")})
            }
            val qrText="rdpplus://device?device=123456789&code=123456"
            val qr=com.google.zxing.qrcode.QRCodeWriter().encode(qrText,com.google.zxing.BarcodeFormat.QR_CODE,300,300)
            val pixels=IntArray(90000){index->if(qr[index%300,index/300])android.graphics.Color.BLACK else android.graphics.Color.WHITE}
            val qrImage=com.google.zxing.BinaryBitmap(com.google.zxing.common.HybridBinarizer(com.google.zxing.RGBLuminanceSource(300,300,pixels)))
            check(com.google.zxing.MultiFormatReader().decode(qrImage).text==qrText)
            val pairing = File(targetContext.filesDir, "media-test-link.txt").readText().trim()
            activity = startActivitySync(Intent(targetContext, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as MainActivity
            val app = activity
            val ui = field(app,"ui") as RemoteUi
            val frames = AtomicInteger()
            val framePending = AtomicBoolean(false)
            main {
                MainActivity::class.java.getDeclaredField("pairingLink").apply { isAccessible=true }.set(app,pairing); ui.connect.performClick()
            }
            val deadline = SystemClock.elapsedRealtime() + 70000
            var connectedAt = 0L
            while (SystemClock.elapsedRealtime() < deadline) {
                main {
                    val status = ui.status.text.toString()
                    if (status != lastStatus) {
                        lastStatus = status
                        sendStatus(1, Bundle().apply { putString("stream", "STATE: $status\n") })
                    }
                    if ((field(app,"epoch") as Long) != 0L) {
                        if (connectedAt == 0L) connectedAt = SystemClock.elapsedRealtime()
                        check(ui.viewport.isShown)
                        // EglRenderer listeners are one-shot; sample distinct
                        // rendered frames without accumulating pending listeners.
                        if (frames.get() < 8 && framePending.compareAndSet(false,true)) {
                            (field(app,"surface") as SurfaceViewRenderer).addFrameListener({ bitmap ->
                                if (bitmap != null) { frames.incrementAndGet(); bitmap.recycle() }
                                framePending.set(false)
                            }, 0.1f)
                        }
                    } else if (field(app,"session") == null) error("Connection ended: $status")
                }
                if (frames.get() >= 8 && connectedAt > 0 && SystemClock.elapsedRealtime() - connectedAt > 6500) break
                SystemClock.sleep(100)
            }
            check(frames.get() >= 8 && connectedAt > 0) { "No stable rendered video: frames=${frames.get()}, status=$lastStatus" }
            val originalSession = field(app,"session") as RemoteSession
            val iceState = RemoteSession::class.java.getDeclaredMethod("handleIceState",org.webrtc.PeerConnection.IceConnectionState::class.java).apply { isAccessible=true }
            fun events() = (field(app,"connectionDiagnostics") as ConnectionDiagnostics).snapshot()
            // The public host offers a TCP-relayed backup; a media path loss then moves media to TCP.
            await(20000) { events().contains("BACKUP_INPUT OPEN") }
            main { iceState.invoke(originalSession,org.webrtc.PeerConnection.IceConnectionState.DISCONNECTED) }
            SystemClock.sleep(300)
            main {
                check(field(app,"session") === originalSession) { "Transient ICE immediately closed the session" }
                iceState.invoke(originalSession,org.webrtc.PeerConnection.IceConnectionState.CONNECTED)
            }
            SystemClock.sleep(3200)
            main {
                check(field(app,"session") === originalSession) { "A stale ICE timeout closed the recovered session" }
                check(events().contains("ICE_RECOVERED"))
            }
            await(20000) { events().contains("MEDIA_SWITCHED tcp") }
            fun renderedAfterSwitch() {
                val before=frames.get();framePending.set(false)
                repeat(40) {
                    if (frames.get() > before) return
                    main { (field(app,"surface") as SurfaceViewRenderer).addFrameListener({ bitmap -> if (bitmap != null) { frames.incrementAndGet(); bitmap.recycle() } }, 0.1f) }
                    SystemClock.sleep(250)
                }
                error("No video after media path switch: ${events()}")
            }
            renderedAfterSwitch()
            await { ui.metrics.text.toString().contains("中继·TCP") }
            val switchMedia = RemoteSession::class.java.getDeclaredMethod("switchMedia",String::class.java,String::class.java).apply { isAccessible=true }
            main { switchMedia.invoke(originalSession,"udp","test") }
            await(20000) { events().contains("MEDIA_SWITCHED udp") }
            renderedAfterSwitch()
            check(!events().contains("MEDIA_SWITCH_FAILED")) { events() }
            await { (field(app,"connectionDiagnostics") as ConnectionDiagnostics).snapshot().contains("CLIPBOARD_OPEN") }
            // The synthetic host sends one 24x24 cursor image after the client subscribes.
            await { (field(app,"cursor") as CursorView).let { it.image?.width==24 && it.bitmap!=null } }
            main {
                val measured=ui.metrics.text.toString()
                check(Regex("[0-9]+ FPS").containsMatchIn(measured)&&measured.contains("640×360")){"Missing actual video statistics: $measured"}
                check(measured.contains("丢包 ")){"Missing packet loss statistic: $measured"}
                sendStatus(1,Bundle().apply{putString("stream","METRICS: $measured\n")})
                check((field(app,"connectionDiagnostics") as ConnectionDiagnostics).snapshot().contains("AUDIO_RECEIVED")) {"No decoded audio samples"}
                ui.audio.performClick();check(field(app,"audioEnabled")==false);ui.audio.performClick()
                val clipboard=app.getSystemService(android.content.Context.CLIPBOARD_SERVICE) as android.content.ClipboardManager
                clipboard.setPrimaryClip(android.content.ClipData.newPlainText("test","Android clipboard 测试"))
            }
            main {
                check((field(app,"epoch") as Long) != 0L)
                check(SystemClock.elapsedRealtime() - (field(app,"lastPong") as Long) < 3000)
                check(ui.metrics.text.contains("输入往返")&&ui.metrics.text.contains("缓冲")&&ui.metrics.text.contains("解码"))
                check(field(app,"fullscreen") == true)
            }
            await { app.resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE && ui.viewport.width > ui.viewport.height }
            main {
                check(!ui.toolsShown() && ui.menu.isShown)
                check(ui.viewport.height == ui.root.height && ui.viewport.width == ui.root.width) { "Full screen still has reserved chrome" }
                check(!ui.root.rootWindowInsets.isVisible(WindowInsets.Type.statusBars()))
                check(!ui.root.rootWindowInsets.isVisible(WindowInsets.Type.navigationBars()))
                checkGeometry(app, ui)
            }
            screenshot("android-013-fullscreen.png")
            // Touch at each video corner in absolute mode; the synthetic peer only records input.
            main {
                ui.touchMode.performClick()
                val input = field(app,"inputSurface") as View
                val rect = DesktopGeometry.fit(ui.viewport.width, ui.viewport.height, 640, 360)
                for ((x,y) in listOf(0f to 0f, 639f to 0f, 0f to 359f, 639f to 359f)) {
                    touch(input, MotionEvent.ACTION_DOWN, rect.localX(x), rect.localY(y))
                    touch(input, MotionEvent.ACTION_UP, rect.localX(x), rect.localY(y))
                    check(kotlin.math.abs((field(app,"x") as Float) - x) < .01f)
                    check(kotlin.math.abs((field(app,"y") as Float) - y) < .01f)
                }
                ui.touchMode.performClick()
                ui.mousePanel.performClick()
            }
            await { ui.mouseShown() && ui.mousePad.width > 0 }
            screenshot("android-013-mouse.png")
            main {
                // Repeated short swipes can traverse the whole remote desktop after finger lifts.
                repeat(14) {
                    touch(ui.mousePad, MotionEvent.ACTION_DOWN, 30f, 30f)
                    touch(ui.mousePad, MotionEvent.ACTION_MOVE, 180f, 110f)
                    touch(ui.mousePad, MotionEvent.ACTION_UP, 180f, 110f)
                }
                check(field(app,"x") == 639f && field(app,"y") == 359f)
                repeat(14) {
                    touch(ui.mousePad, MotionEvent.ACTION_DOWN, 180f, 110f)
                    touch(ui.mousePad, MotionEvent.ACTION_MOVE, 30f, 30f)
                    touch(ui.mousePad, MotionEvent.ACTION_UP, 30f, 30f)
                }
                check(field(app,"x") == 0f && field(app,"y") == 0f)
                ui.mouseDrag.performClick(); check(field(app,"touchDragging") == true)
                ui.mouseDrag.performClick(); check(field(app,"touchDragging") == false)
                ui.mouseRight.performClick()
                repeat(14) {
                    touch(ui.mousePad, MotionEvent.ACTION_DOWN, 30f, 30f)
                    touch(ui.mousePad, MotionEvent.ACTION_MOVE, 180f, 110f)
                    touch(ui.mousePad, MotionEvent.ACTION_UP, 180f, 110f)
                }
                ui.mouseClose.performClick(); check(!ui.mouseShown())
                ui.keyboard.performClick()
            }
            await { ui.keyboardShown() && ui.keyboardPanel.height > 0 && ui.viewport.height < ui.root.height }
            main {
                checkGeometry(app, ui)
                val desktop = field(app,"surface") as View
                val original = DesktopGeometry.fit(ui.root.width,ui.root.height,640,360)
                check(desktop.height == original.height && desktop.width == original.width) { "Keyboard shrank desktop" }
                check(desktop.top < original.top) { "Bottom input was not lifted above keyboard" }
                for (name in listOf("⌫", "P", "Enter", "↑", "→", "Ctrl")) {
                    val button = keyButton(ui.keyboardPanel,name)
                    val visible = android.graphics.Rect()
                    check(button.getGlobalVisibleRect(visible) && visible.width() == button.width && visible.height() == button.height) { "Keyboard key $name is clipped" }
                }
                keyButton(ui.keyboardPanel,"Ctrl").performClick()
                check(keyButton(ui.keyboardPanel,"Ctrl").isSelected)
                keyButton(ui.keyboardPanel,"C").performClick()
                check(!keyButton(ui.keyboardPanel,"Ctrl").isSelected)
                keyButton(ui.keyboardPanel,"Win").performClick(); keyButton(ui.keyboardPanel,"E").performClick()
                keyButton(ui.keyboardPanel,"Shift").performClick(); keyButton(ui.keyboardPanel,"A").performClick()
                keyButton(ui.keyboardPanel,"Enter").performClick()
            }
            screenshot("android-013-keyboard.png")
            main { app.onBackPressed(); check(!ui.keyboardShown()) }
            await { ui.viewport.height == ui.root.height }
            main { checkGeometry(app, ui); check(field(app,"textSupported") == true); ui.phoneKeyboard.performClick() }
            await { ui.root.rootWindowInsets.isVisible(WindowInsets.Type.ime()) && ui.keyboardOcclusion > 0 }
            main {
                checkGeometry(app, ui)
                val input = ui.ime.onCreateInputConnection(android.view.inputmethod.EditorInfo())
                input.setComposingText("ni",1)
                input.setComposingText("你好",1)
                input.commitText("你好🙂",1)
                input.finishComposingText()
                input.commitText("abc",1)
                input.deleteSurroundingText(1,0)
                input.performEditorAction(android.view.inputmethod.EditorInfo.IME_ACTION_DONE)
            }
            screenshot("android-013-phone-keyboard.png")
            main { app.onBackPressed() }
            await { !ui.root.rootWindowInsets.isVisible(WindowInsets.Type.ime()) && ui.viewport.height == ui.root.height }
            main { checkGeometry(app, ui); ui.rotate.performClick() }
            await { app.resources.configuration.orientation == Configuration.ORIENTATION_PORTRAIT && ui.viewport.height > ui.viewport.width }
            main { checkGeometry(app, ui); check(field(app,"epoch") != 0L) }
            screenshot("android-013-portrait.png")
            main { ui.rotate.performClick() }
            await { app.resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE && ui.viewport.width > ui.viewport.height }
            main {
                ui.menu.performClick(); check(ui.toolsShown())
            }
            screenshot("android-013-tools.png")
            SystemClock.sleep(6500)
            main {
                check(!ui.toolsShown() && ui.menu.isShown) { "Toolbar did not auto-hide" }
                check((field(app,"epoch") as Long) != 0L)
                check(SystemClock.elapsedRealtime() - (field(app,"lastPong") as Long) < 3000)
                ui.fullscreen.performClick(); check(ui.fullscreen.text == "全屏")
                ui.fullscreen.performClick(); check(ui.fullscreen.text == "退出全屏")
                // Captured deltas and stray absolute callbacks must not fight each other.
                val mouseMethod=MainActivity::class.java.getDeclaredMethod("mouse",MotionEvent::class.java,Boolean::class.javaPrimitiveType).apply{isAccessible=true}
                fun set(name:String,value:Any){MainActivity::class.java.getDeclaredField(name).apply{isAccessible=true}.set(app,value)}
                set("captureRequested",true);set("immersive",true);set("x",300f);set("y",180f)
                fun mouse(source:Int,captured:Boolean,dx:Float,dy:Float){
                    val now=SystemClock.uptimeMillis()
                    val props=arrayOf(MotionEvent.PointerProperties().apply{id=0;toolType=MotionEvent.TOOL_TYPE_MOUSE})
                    val coords=arrayOf(MotionEvent.PointerCoords().apply{x=dx;y=dy})
                    val event=MotionEvent.obtain(now,now,MotionEvent.ACTION_MOVE,1,props,coords,0,0,1f,1f,0,0,source,0)
                    mouseMethod.invoke(app,event,captured);event.recycle()
                }
                mouse(android.view.InputDevice.SOURCE_MOUSE_RELATIVE,true,20f,-10f)
                check(field(app,"x")==320f&&field(app,"y")==170f)
                val inputSequence=field(app,"sequence")
                repeat(25){
                    mouse(android.view.InputDevice.SOURCE_MOUSE,false,0f,0f)
                    mouse(android.view.InputDevice.SOURCE_MOUSE_RELATIVE,false,4f,6f)
                    mouse(android.view.InputDevice.SOURCE_MOUSE_RELATIVE,true,0f,0f)
                }
                check(field(app,"x")==320f&&field(app,"y")==170f&&field(app,"sequence")==inputSequence){"Idle/stray pointer callbacks caused drift"}
                // Some systems expose transformed X/Y alongside dedicated deltas.
                // Once the explicit delta axes are available, zero means stopped.
                fun deltaEvent(vx:Float,vy:Float,dx:Float,dy:Float,tool:Int=MotionEvent.TOOL_TYPE_MOUSE):MotionEvent {
                    val now=SystemClock.uptimeMillis()
                    val props=arrayOf(MotionEvent.PointerProperties().apply{id=0;toolType=tool})
                    val coords=arrayOf(MotionEvent.PointerCoords().apply{x=vx;y=vy;setAxisValue(MotionEvent.AXIS_RELATIVE_X,dx);setAxisValue(MotionEvent.AXIS_RELATIVE_Y,dy)})
                    return MotionEvent.obtain(now,now,MotionEvent.ACTION_MOVE,1,props,coords,0,0,1f,1f,55,0,android.view.InputDevice.SOURCE_MOUSE_RELATIVE,0)
                }
                deltaEvent(900f,500f,4f,-3f).also{mouseMethod.invoke(app,it,true);it.recycle()}
                check(field(app,"x")==324f&&field(app,"y")==167f){"Captured input used screen coordinates instead of dedicated deltas"}
                val stoppedSequence=field(app,"sequence")
                repeat(50){i->deltaEvent(400f+i,800f-i,0f,0f).also{mouseMethod.invoke(app,it,true);it.recycle()}}
                deltaEvent(200f,200f,100f,100f,MotionEvent.TOOL_TYPE_FINGER).also{mouseMethod.invoke(app,it,true);it.recycle()}
                check(field(app,"x")==324f&&field(app,"y")==167f&&field(app,"sequence")==stoppedSequence){"Stationary explicit axes or finger input caused mouse drift"}
                val batch=deltaEvent(700f,500f,-1f,1f)
                batch.addBatch(batch.eventTime+1,arrayOf(MotionEvent.PointerCoords().apply{x=750f;y=560f;setAxisValue(MotionEvent.AXIS_RELATIVE_X,-3f);setAxisValue(MotionEvent.AXIS_RELATIVE_Y,2f)}),0)
                check(batch.historySize==1)
                mouseMethod.invoke(app,batch,true);batch.recycle()
                check(field(app,"x")==320f&&field(app,"y")==170f){"Batched dedicated deltas were lost or counted twice"}
                // A relative mouse callback delivered on the touch view is consumed,
                // never passed into the finger trackpad's absolute coordinates.
                val touchView=field(app,"inputSurface") as View
                val beforeStray=field(app,"sequence")
                deltaEvent(800f,600f,10f,10f).also{touchView.dispatchTouchEvent(it);it.recycle()}
                check(field(app,"x")==320f&&field(app,"y")==170f&&field(app,"sequence")==beforeStray)
                set("captureRequested",false);set("immersive",false)
                // A released hardware mouse owns its local position even after
                // the host acknowledges it with an older OS cursor snapshot.
                set("autoCapture",false)
                val rect=DesktopGeometry.fit(ui.viewport.width,ui.viewport.height,640,360)
                val properties=arrayOf(MotionEvent.PointerProperties().apply{id=0;toolType=MotionEvent.TOOL_TYPE_MOUSE})
                val coordinates=arrayOf(MotionEvent.PointerCoords().apply{x=rect.localX(260f);y=rect.localY(140f)})
                val hover=MotionEvent.obtain(0,SystemClock.uptimeMillis(),MotionEvent.ACTION_HOVER_MOVE,1,properties,coordinates,0,0,1f,1f,0,0,android.view.InputDevice.SOURCE_MOUSE,0)
                mouseMethod.invoke(app,hover,false);hover.recycle()
                val pointerMoves=field(app,"pointerMoves") as PointerMoves
                check(pointerMoves.flush(force=true));check(!pointerMoves.hasPending)
                val ownedX=field(app,"x");val ownedY=field(app,"y")
                val receive=MainActivity::class.java.getDeclaredMethod("receive",Wire.Message::class.java).apply{isAccessible=true}
                val serverSequence=field(app,"receivedSequence") as Long
                val payload=Wire.payload(20).putLong(field(app,"sequence") as Long).putInt(1).putInt(1).put(0.toByte()).put(1.toByte()).putShort(3.toShort()).array()
                receive.invoke(app,Wire.decode(Wire.encode(Wire.CURSOR,field(app,"epoch") as Long,serverSequence+1,payload)))
                set("receivedSequence",serverSequence)
                check(field(app,"x")==ownedX&&field(app,"y")==ownedY){"Released mouse was pulled by host cursor feedback"}
                check((field(app,"cursor") as CursorView).suppressed){"Both local and system cursors were drawn"}
                val beforeExit=field(app,"sequence")
                val exit=MotionEvent.obtain(0,SystemClock.uptimeMillis(),MotionEvent.ACTION_HOVER_EXIT,1,properties,
                    arrayOf(MotionEvent.PointerCoords().apply{x=0f;y=0f}),0,0,1f,1f,0,0,android.view.InputDevice.SOURCE_MOUSE,0)
                mouseMethod.invoke(app,exit,false);exit.recycle()
                check(field(app,"x")==ownedX&&field(app,"y")==ownedY&&field(app,"sequence")==beforeExit){"Hover exit moved the remote pointer"}
                set("x",320f);set("y",170f)
                // Hardware dispatch, Android's separate shortcut path and pre-IME path.
                (field(app,"surface") as View).requestFocus()
                fun hardware(action:Int,code:Int,meta:Int=0):KeyEvent {
                    val now=SystemClock.uptimeMillis()
                    return KeyEvent(now,now,action,code,0,meta,-1,0,0,android.view.InputDevice.SOURCE_KEYBOARD)
                }
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_CTRL_LEFT)))
                check(app.dispatchKeyShortcutEvent(hardware(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_C,KeyEvent.META_CTRL_ON)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_C,KeyEvent.META_CTRL_ON)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_CTRL_LEFT)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_META_LEFT)))
                check(app.dispatchKeyShortcutEvent(hardware(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_E,KeyEvent.META_META_ON)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_E,KeyEvent.META_META_ON)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_META_LEFT)))
                val keyboardSurface=field(app,"surface") as View
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_ALT_LEFT)))
                check(keyboardSurface.dispatchKeyEventPreIme(hardware(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_TAB,KeyEvent.META_ALT_ON)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_TAB,KeyEvent.META_ALT_ON)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_ALT_LEFT)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_DOWN,KeyEvent.KEYCODE_F11)))
                check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,KeyEvent.KEYCODE_F11)))
                // Stale meta flags on ordinary events must not inject Ctrl/Alt/Win.
                for(code in listOf(KeyEvent.KEYCODE_E,KeyEvent.KEYCODE_D,KeyEvent.KEYCODE_A,KeyEvent.KEYCODE_ESCAPE)) {
                    check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_DOWN,code,KeyEvent.META_CTRL_ON or KeyEvent.META_ALT_ON or KeyEvent.META_META_ON)))
                    check(app.dispatchKeyEvent(hardware(KeyEvent.ACTION_UP,code,KeyEvent.META_CTRL_ON or KeyEvent.META_ALT_ON or KeyEvent.META_META_ON)))
                }
                // Pointer cancel during capture transition releases a held left button.
                fun click(action:Int,buttons:Int) {
                    val now=SystemClock.uptimeMillis()
                    val props=arrayOf(MotionEvent.PointerProperties().apply{id=0;toolType=MotionEvent.TOOL_TYPE_MOUSE})
                    val coords=arrayOf(MotionEvent.PointerCoords())
                    val event=MotionEvent.obtain(now,now,action,1,props,coords,0,buttons,1f,1f,0,0,android.view.InputDevice.SOURCE_MOUSE_RELATIVE,0)
                    mouseMethod.invoke(app,event,true);event.recycle()
                }
                set("captureRequested",true)
                repeat(3){click(MotionEvent.ACTION_BUTTON_PRESS,MotionEvent.BUTTON_PRIMARY);click(MotionEvent.ACTION_BUTTON_RELEASE,0)}
                click(MotionEvent.ACTION_BUTTON_PRESS,MotionEvent.BUTTON_PRIMARY)
                click(MotionEvent.ACTION_CANCEL,0)
                check(field(app,"mouseButtons")==0)
                set("captureRequested",false)
            }
            // Send plain typing through Android's actual input dispatcher, not
            // only direct calls to Activity or a virtual shortcut helper.
            for(code in listOf(KeyEvent.KEYCODE_A,KeyEvent.KEYCODE_B,KeyEvent.KEYCODE_C,KeyEvent.KEYCODE_1,KeyEvent.KEYCODE_2,KeyEvent.KEYCODE_3,KeyEvent.KEYCODE_SPACE,KeyEvent.KEYCODE_ENTER,KeyEvent.KEYCODE_DEL,KeyEvent.KEYCODE_ESCAPE)) sendKeyDownUpSync(code)
            SystemClock.sleep(350)
            // Without the backup, a lost media path still ends within the short grace period.
            main { RemoteSession::class.java.getDeclaredMethod("dropBackup").apply { isAccessible=true }.invoke(originalSession) }
            main { iceState.invoke(originalSession,org.webrtc.PeerConnection.IceConnectionState.DISCONNECTED) }
            SystemClock.sleep(2000)
            main { iceState.invoke(originalSession,org.webrtc.PeerConnection.IceConnectionState.DISCONNECTED) }
            SystemClock.sleep(1400)
            main {
                check(field(app,"session")==null) { "Repeated ICE disconnect extended the recovery deadline" }
                check((field(app,"connectionDiagnostics") as ConnectionDiagnostics).snapshot().contains("END_REASON ICE_RECOVERY_TIMEOUT"))
                ui.disconnect.performClick()
                check(!ui.viewport.isShown && field(app,"session")==null)
                val diagnostics = field(app,"connectionDiagnostics") as ConnectionDiagnostics
                sendStatus(1,Bundle().apply { putString("stream",diagnostics.snapshot() + "\n") })
            }
            finish(Activity.RESULT_OK, Bundle().apply { putString("stream", "PASS: rendered=${frames.get()}, transient ICE recovery and bounded timeout, landscape/fullscreen, four-corner input, touch gestures, virtual chords, native IME, hardware Ctrl+C/Win+E/Alt+Tab/F11 through shortcut/pre-IME dispatch, captured deltas stay stable through stray/idle events, heartbeat and clean disconnect. Synthetic Windows peer records input only; no OS injection.") })
        } catch (e: Throwable) {
            val report = activity?.let { field(it,"connectionDiagnostics") as? ConnectionDiagnostics }?.snapshot().orEmpty()
            finish(Activity.RESULT_CANCELED, Bundle().apply { putString("stream", "FAIL: ${e.stackTraceToString()}\nLast status: $lastStatus\n$report") })
        } finally { activity?.let { app -> main { app.finish() } } }
    }
    private fun field(app: MainActivity, name: String): Any? = MainActivity::class.java.getDeclaredField(name).apply { isAccessible = true }.get(app)
    private fun checkGeometry(app: MainActivity, ui: RemoteUi) {
        val surface = field(app,"surface") as View
        val base = DesktopGeometry.fit(ui.viewport.width, ui.viewport.height + ui.keyboardOcclusion, 640, 360)
        val fit = if (ui.keyboardOcclusion > 0) base.reveal(field(app,"keyboardAnchorY") as Float,ui.viewport.height) else base
        check(surface.left == fit.left && surface.top == fit.top && surface.width == fit.width && surface.height == fit.height) { "Video layout disagrees with input geometry: video=${surface.width}x${surface.height}, fit=$fit" }
    }
    private fun touch(view: View, action: Int, x: Float, y: Float) {
        val now = SystemClock.uptimeMillis()
        val event = MotionEvent.obtain(now, now, action, x, y, 0).apply{source=android.view.InputDevice.SOURCE_TOUCHSCREEN}
        view.dispatchTouchEvent(event); event.recycle()
    }
    private fun keyButton(view: View, label: String): Button {
        fun find(v: View): Button? {
            if (v is Button && v.text.toString() == label) return v
            if (v is ViewGroup) for (i in 0 until v.childCount) find(v.getChildAt(i))?.let { return it }
            return null
        }
        return find(view) ?: error("Missing key $label")
    }
    private fun await(timeoutMs: Long = 8000, condition: () -> Boolean) {
        val until = SystemClock.elapsedRealtime() + timeoutMs
        do {
            var ready = false; main { ready = condition() }
            if (ready) { waitForIdleSync(); SystemClock.sleep(300); return }
            SystemClock.sleep(100)
        } while (SystemClock.elapsedRealtime() < until)
        error("UI did not reach expected state")
    }
    private fun screenshot(name: String) {
        waitForIdleSync(); SystemClock.sleep(300)
        val bitmap = uiAutomation.takeScreenshot() ?: error("Screenshot unavailable")
        File(targetContext.cacheDir, name).outputStream().use { check(bitmap.compress(Bitmap.CompressFormat.PNG, 100, it)) }; bitmap.recycle()
    }
    private fun main(action: () -> Unit) {
        var failure: Throwable? = null
        runOnMainSync { try { action() } catch (e: Throwable) { failure = e } }
        failure?.let { throw it }
    }
}
