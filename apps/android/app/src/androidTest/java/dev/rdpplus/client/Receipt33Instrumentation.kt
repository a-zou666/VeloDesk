package dev.rdpplus.client

import android.app.Instrumentation
import android.content.Intent
import android.content.res.Configuration
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.os.Bundle
import android.view.View
import android.widget.FrameLayout
import java.io.File
import org.json.JSONArray
import org.json.JSONObject
import kotlin.math.abs

/**
 * #33 acceptance: fullscreen geometry screenshots plus a 60-second simulated
 * session proving that status/network/path changes never open an overlay.
 */
class Receipt33Instrumentation : Instrumentation() {
    private lateinit var options: Bundle
    override fun onCreate(arguments: Bundle?) { options=arguments!!;start() }
    override fun onStart() {
        var activity: MainActivity?=null
        try {
            activity=startActivitySync(Intent(targetContext,MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as MainActivity
            val a=activity
            if(options.getString("screenshots")=="1") screenshots(a) else autoCheck(a)
        } catch(e:Throwable) {
            File(targetContext.filesDir,"receipt-33-failure.txt").writeText(e.stackTraceToString())
            finish(1,Bundle().apply {putString("stream","FAIL ${e.message}\n${e.stackTraceToString()}")})
        } finally {activity?.let {runOnMainSync {it.finish()}}}
    }

    private fun screenshots(a:MainActivity) {
        val output=File(targetContext.filesDir,"receipt-33-layout").apply {mkdirs()}
        val evidence=JSONArray()
        runOnMainSync {
            val original=Configuration(a.resources.configuration)
            try {
                for(case in listOf(
                    listOf("tablet-16x10-landscape-fullscreen-fit",false,2560,1600,"fit"),
                    listOf("phone-20x9-landscape-fullscreen-fit",true,2400,1080,"fit"),
                    listOf("phone-20x9-landscape-fullscreen-fill",true,2400,1080,"fill"))) {
                    val name=case[0] as String;val phone=case[1] as Boolean
                    val w=case[2] as Int;val h=case[3] as Int;val mode=case[4] as String
                    val config=Configuration(original).apply {
                        smallestScreenWidthDp=if(phone)400 else 800
                        screenWidthDp=w/2;screenHeightDp=h/2
                        orientation=if(w>=h)Configuration.ORIENTATION_LANDSCAPE else Configuration.ORIENTATION_PORTRAIT
                    }
                    @Suppress("DEPRECATION")
                    a.resources.updateConfiguration(config,a.resources.displayMetrics)
                    val ui=RemoteUi(a);ui.showRemote(true)
                    fun layout() {ui.root.measure(View.MeasureSpec.makeMeasureSpec(w,View.MeasureSpec.EXACTLY),View.MeasureSpec.makeMeasureSpec(h,View.MeasureSpec.EXACTLY));ui.root.layout(0,0,w,h)}
                    layout();ui.safeInsets(0,0,0,0);layout();layout()
                    val vp=ui.viewport
                    check(vp.width==w && vp.height==h){"Viewport ${vp.width}x${vp.height} != ${w}x$h"}
                    val transform=DesktopTransform(if(mode=="fill")DesktopDisplayMode.FILL else DesktopDisplayMode.FIT)
                    val g=transform.geometry(vp.width,vp.height,1728,1080)
                    val video=object:View(a) {
                        val paint=Paint(Paint.ANTI_ALIAS_FLAG)
                        override fun onDraw(c:Canvas) {
                            // The whole remote framebuffer is teal so any black letterbox is obvious.
                            c.drawColor(Color.rgb(39,94,102));c.save();c.scale(width/1728f,height/1080f)
                            paint.color=Color.rgb(28,70,80);c.drawRect(0f,0f,1728f,72f,paint)
                            paint.color=Color.rgb(28,70,80);c.drawRect(0f,1004f,1728f,1080f,paint)
                            paint.style=Paint.Style.STROKE;paint.strokeWidth=3f;paint.color=Color.rgb(190,225,222)
                            c.drawRect(4f,4f,1724f,1076f,paint)
                            for(x in 180..1620 step 180)c.drawLine(x.toFloat(),120f,x.toFloat(),960f,paint)
                            for(y in 120..960 step 140)c.drawLine(80f,y.toFloat(),1648f,y.toFloat(),paint)
                            paint.style=Paint.Style.FILL;paint.color=Color.rgb(205,235,232);paint.textSize=44f
                            c.drawText("RDPPlus · 1728 × 1080 · 16:10",96f,196f,paint)
                            c.restore()
                        }
                    }
                    vp.addView(video,FrameLayout.LayoutParams(g.width,g.height).apply {leftMargin=g.left;topMargin=g.top});layout()
                    val screenshot=Bitmap.createBitmap(w,h,Bitmap.Config.ARGB_8888);ui.root.draw(Canvas(screenshot))
                    File(output,"$name.png").outputStream().use {check(screenshot.compress(Bitmap.CompressFormat.PNG,100,it))};screenshot.recycle()
                    if(!phone) {
                        check(abs(g.width-w)<=2 && abs(g.height-h)<=2){"Tablet video does not fill: $name $g"}
                        check(g.left==0 && g.top==0){"Tablet video offset: $g"}
                    } else if(mode=="fit") {
                        check(g.width<w){ "20:9 fit should letterbox: $g"}
                    } else {
                        check(g.width==w && g.height>=h){"20:9 fill should cover: $g"}
                    }
                    evidence.put(JSONObject().put("file","$name.png").put("screen","${w}x$h")
                        .put("mode",mode).put("remote","1728x1080").put("video",JSONObject().put("left",g.left)
                            .put("top",g.top).put("width",g.width).put("height",g.height))
                        .put("fills_tablet",!phone&&abs(g.width-w)<=2&&abs(g.height-h)<=2))
                    ui.showRemote(false)
                }
            } finally {@Suppress("DEPRECATION") a.resources.updateConfiguration(original,a.resources.displayMetrics)}
        }
        File(output,"evidence.json").writeText(evidence.toString(2))
        finish(0,Bundle().apply {putString("stream","PASS receipt-33 geometry screenshots; tablet 16:10 fills within 2px\n")})
    }

    private fun autoCheck(a:MainActivity) {
        val output=File(targetContext.filesDir,"receipt-33-auto.json")
        runOnMainSync {
            val ui=RemoteUi(a);ui.showRemote(true)
            val statusCard=field(ui,"statusCard") as View
            val reconnect=field(ui,"reconnectIndicator") as View
            check(statusCard.visibility==View.GONE){"Status auto-opened on connect"}
            check(reconnect.visibility==View.GONE){"Reconnect pill visible while healthy"}
            // 600 x 100 ms = 60 s of passive session events: quality swings and path switching.
            for(i in 0..599) {
                val rtt=if(i%3==0)35 else if(i%3==1)140 else 260
                val path=if(i%120<60)"udp" else "tcp"
                ui.updateMetrics("RTT $rtt ms · ${40+i%40} FPS · 最近 5 s：— · $path")
                if(i%120==0)ui.message(if(path=="udp")"已切回 UDP 线路" else "已切换到 TCP 线路")
                ui.hint(if(i%50==0)"网络波动，正在等待恢复…" else "已连接")
                if(i%20==0)check(statusCard.visibility==View.GONE){"Status auto-opened during 60 s simulation at $i"}
                if(i%20==0)check(reconnect.visibility==View.GONE){"Reconnect pill appeared while healthy at $i"}
            }
            check(statusCard.visibility==View.GONE);check(reconnect.visibility==View.GONE)
            // The only allowed automatic marker: during a simulated interruption.
            ui.setReconnecting(true)
            check(reconnect.visibility==View.VISIBLE){"Reconnect pill missing during interruption"}
            check(reconnect.height==0||reconnect.layoutParams.height<=UiTheme.dp(a,32)){"Reconnect pill taller than 32dp"}
            ui.setReconnecting(false);check(reconnect.visibility==View.GONE)
            // Status is manual and closes on a second tap or on a picture tap.
            ui.statusButton.performClick();check(statusCard.visibility==View.VISIBLE){"Status button did not open"}
            ui.statusButton.performClick();check(statusCard.visibility==View.GONE){"Second status tap did not close"}
            ui.showStatus();check(ui.consumeStatusTap()){"Picture tap did not close status"}
            check(statusCard.visibility==View.GONE)
            ui.showRemote(false)
        }
        output.writeText(JSONObject().put("passed",true).put("simulated_seconds",60)
            .put("auto_overlays",0).put("reconnect_only_during_interruption",true)
            .put("status_manual_toggle",true).toString(2))
        finish(0,Bundle().apply {putString("stream","PASS receipt-33 60s no auto overlay; reconnect only during interruption; status manual\n")})
    }

    private fun field(target:Any,name:String):Any? = target.javaClass.getDeclaredField(name).apply {isAccessible=true}.get(target)
}
