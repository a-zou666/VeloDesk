package dev.rdpplus.client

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

/** Android Canvas renders the real RemoteUi layout with an offline 16:10 desktop fixture. */
class Receipt31Instrumentation : Receipt30Instrumentation() {
    private lateinit var options:Bundle
    override fun onCreate(arguments:Bundle?) {options=arguments!!;super.onCreate(arguments)}
    override fun onStart() {
        if(options.getString("screenshots")!="1"){super.onStart();return}
        var activity:MainActivity?=null
        val output=File(targetContext.filesDir,"receipt-31-layout").apply {mkdirs()}
        try {
            activity=startActivitySync(Intent(targetContext,MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as MainActivity
            val a=activity
            val evidence=JSONArray()
            runOnMainSync {
                val original=Configuration(a.resources.configuration)
                try {
                    for(phone in listOf(true,false))for(portrait in listOf(true,false))for(full in listOf(true,false))for(mode in listOf("fit","fill","zoom")) {
                        val w=if(phone)if(portrait)1200 else 2670 else if(portrait)1600 else 2560
                        val h=if(phone)if(portrait)2670 else 1200 else if(portrait)2560 else 1600
                        val config=Configuration(original).apply {smallestScreenWidthDp=if(phone)400 else 800;screenWidthDp=w/2;screenHeightDp=h/2;orientation=if(portrait)Configuration.ORIENTATION_PORTRAIT else Configuration.ORIENTATION_LANDSCAPE}
                        @Suppress("DEPRECATION")
                        a.resources.updateConfiguration(config,a.resources.displayMetrics)
                        val ui=RemoteUi(a);ui.showRemote(true)
                        // Use the exact app-owned display-cutout/non-immersive padding rules.
                        val left=if(phone&&!portrait)84 else 0;val top=if(phone&&portrait)84 else 0
                        if(!full)ui.root.setPadding(left,if(top>0)top else 48,0,48)
                        fun layout() {ui.root.measure(View.MeasureSpec.makeMeasureSpec(w,View.MeasureSpec.EXACTLY),View.MeasureSpec.makeMeasureSpec(h,View.MeasureSpec.EXACTLY));ui.root.layout(0,0,w,h)}
                        layout();ui.safeInsets(if(full)left else 0,if(full)top else 0,0,0);layout();layout()
                        val vp=ui.viewport;val p=vp.layoutParams as FrameLayout.LayoutParams
                        check(p.bottomMargin==0 && ui.keyboardOcclusion==0){"Fixed bottom reservation: $p"}
                        check(vp.height==h-ui.root.paddingTop-ui.root.paddingBottom-(if(full)top else 0))
                        val transform=DesktopTransform(if(mode=="fill")DesktopDisplayMode.FILL else DesktopDisplayMode.FIT)
                        if(mode=="zoom"){transform.scale(2.5f,vp.width*.5f,vp.height*.5f,vp.width,vp.height,1920,1200);transform.pan(-120f,80f,vp.width,vp.height,1920,1200)}
                        val g=transform.geometry(vp.width,vp.height,1920,1200)
                        val video=object:View(a) {
                            val paint=Paint(Paint.ANTI_ALIAS_FLAG)
                            override fun onDraw(c:Canvas) {
                                c.drawColor(Color.rgb(27,52,78));c.save();c.scale(width/1920f,height/1200f)
                                paint.color=Color.rgb(46,78,104);c.drawRect(0f,0f,1920f,74f,paint)
                                paint.color=Color.rgb(66,123,132);c.drawRect(140f,150f,1680f,1040f,paint)
                                paint.color=Color.rgb(20,39,61);c.drawRect(0f,1120f,1920f,1200f,paint)
                                paint.color=Color.rgb(150,192,193);paint.textSize=42f
                                c.drawText("RDPPlus · 1920 × 1200",180f,235f,paint)
                                for(x in 200..1600 step 200)c.drawLine(x.toFloat(),300f,x.toFloat(),940f,paint)
                                for(y in 300..900 step 200)c.drawLine(200f,y.toFloat(),1600f,y.toFloat(),paint)
                                c.restore()
                            }
                        }
                        vp.addView(video,FrameLayout.LayoutParams(g.width,g.height).apply {leftMargin=g.left;topMargin=g.top});layout()
                        val bare=Bitmap.createBitmap(vp.width,vp.height,Bitmap.Config.ARGB_8888);vp.draw(Canvas(bare))
                        var black=0
                        for(y in 0 until vp.height)for(x in 0 until vp.width)if(!g.contains(x.toFloat(),y.toFloat())) {check(bare.getPixel(x,y)==Color.BLACK){"Light border at $x,$y"};black++}
                        bare.recycle()
                        val screenshot=Bitmap.createBitmap(w,h,Bitmap.Config.ARGB_8888);ui.root.draw(Canvas(screenshot))
                        if(full&&phone){val sx=if(portrait)w/2 else left/2;val sy=if(portrait)top/2 else h/2;check(screenshot.getPixel(sx,sy)==Color.BLACK)}
                        val name="${if(phone)"phone" else "tablet"}-${if(portrait)"portrait" else "landscape"}-${if(full)"fullscreen" else "windowed"}-$mode.png"
                        File(output,name).outputStream().use {check(screenshot.compress(Bitmap.CompressFormat.PNG,100,it))};screenshot.recycle()
                        evidence.put(JSONObject().put("file",name).put("width",w).put("height",h).put("black_border_pixels",black).put("viewport_bottom_margin",p.bottomMargin).put("geometry",g.toString()).put("render","Android Canvas / real RemoteUi / offline desktop"))
                        // Actual keyboard height alone reserves space; closing restores the full viewport.
                        ui.setImeHeight(320);layout();check(ui.keyboardOcclusion==320)
                        ui.setImeHeight(0);layout();check(ui.keyboardOcclusion==0 && (vp.layoutParams as FrameLayout.LayoutParams).bottomMargin==0)
                        ui.showRemote(false)
                    }
                } finally {@Suppress("DEPRECATION") a.resources.updateConfiguration(original,a.resources.displayMetrics)}
            }
            File(output,"evidence.json").writeText(evidence.toString(2))
            finish(0,Bundle().apply {putString("stream","PASS receipt-31 24 offline layout screenshots / black border / no 56dp reservation / IME close\n")})
        } catch(e:Throwable) {File(output,"failure.txt").writeText(e.stackTraceToString());finish(1,Bundle().apply {putString("stream",e.stackTraceToString())})}
        finally {activity?.let {runOnMainSync {it.finish()}}}
    }
}
