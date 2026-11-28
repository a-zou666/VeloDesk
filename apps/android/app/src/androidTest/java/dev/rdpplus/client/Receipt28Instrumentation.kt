package dev.rdpplus.client

import android.app.Activity
import android.app.Instrumentation
import android.content.Intent
import android.graphics.Rect
import android.os.Bundle
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.widget.EditText
import android.widget.LinearLayout
import java.io.File

/** Optional device verification; only UI state is inspected, no remote input is sent. */
class Receipt28Instrumentation:Instrumentation() {
    private fun field(owner:Any,name:String)=owner.javaClass.getDeclaredField(name).apply { isAccessible=true }.get(owner)
    private fun main(action:()->Unit) {var failure:Throwable?=null;runOnMainSync {try{action()}catch(e:Throwable){failure=e}};failure?.let{throw it}}
    override fun onCreate(arguments:Bundle?) {super.onCreate(arguments);start()}
    override fun onStart() {
        var dashboard:DashboardActivity?=null;var viewer:MainActivity?=null
        try {
            dashboard=startActivitySync(Intent(targetContext,DashboardActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as DashboardActivity
            val app=dashboard;val until=SystemClock.elapsedRealtime()+15000
            while(true) {var ready=false;main{ready=field(app,"pending")==0 && field(app,"refreshing")==false && (field(app,"column")as View).width>0};if(ready)break;check(SystemClock.elapsedRealtime()<until);SystemClock.sleep(50)}
            val device=field(app,"device")as EditText;val code=field(app,"code")as EditText
            val devices=field(app,"devices")as LinearLayout
            val render=DashboardActivity::class.java.getDeclaredMethod("renderDevices").apply{isAccessible=true}
            val masked=mutableListOf<Rect>();val area=Rect()
            main {
                device.setText("123456789");code.setText("135790");code.requestFocus()
                val before=(0 until devices.childCount).map{devices.getChildAt(it)}
                render.invoke(app);render.invoke(app)
                check(before==(0 until devices.childCount).map{devices.getChildAt(it)}) {"Equal data rebuilt device rows"}
                check(code.hasFocus() && code.text.toString()=="135790" && device.text.toString()=="123 456 789")
                (field(app,"column")as View).getGlobalVisibleRect(area)
                for(input in listOf(device,code))Rect().also{input.getGlobalVisibleRect(it);masked.add(it)}
            }
            val samples=mutableListOf<String>();var previous:IntArray?=null;var max=0;val start=SystemClock.elapsedRealtime()
            while(SystemClock.elapsedRealtime()-start<=31000) {
                main{check(field(app,"pending")==0);check(code.hasFocus());check(code.text.toString()=="135790");check(device.text.toString()=="123 456 789")}
                val bitmap=uiAutomation.takeScreenshot() ?: error("Screenshot unavailable")
                val pixels=IntArray(area.width()*area.height());bitmap.getPixels(pixels,0,area.width(),area.left,area.top,area.width(),area.height())
                // Exclude only the two editable fields' intentional cursor/password animations.
                for(rect in masked)for(y in maxOf(area.top,rect.top)until minOf(area.bottom,rect.bottom))for(x in maxOf(area.left,rect.left)until minOf(area.right,rect.right))pixels[(y-area.top)*area.width()+x-area.left]=0
                val old=previous;val changed=if(old==null)0 else pixels.indices.count{pixels[it]!=old[it]};max=maxOf(max,changed)
                samples.add("${SystemClock.elapsedRealtime()-start},$changed")
                if(previous==null)File(targetContext.cacheDir,"receipt-28-idle-before.png").outputStream().use{bitmap.compress(android.graphics.Bitmap.CompressFormat.PNG,100,it)}
                previous=pixels;bitmap.recycle();SystemClock.sleep(1000)
            }
            File(targetContext.cacheDir,"receipt-28-idle-diff.csv").writeText("elapsed_ms,changed_pixels\n"+samples.joinToString("\n"))
            check(max==0) {"Idle pixels changed: $max; raw samples preserved"}
            // Exercise the tablet detail path without changing the device configuration.
            main {
                val original=field(app,"homeLayout")
                DashboardActivity::class.java.getDeclaredField("homeLayout").apply{isAccessible=true}.set(app,TabletHomeLayout(app))
                val selected=org.json.JSONObject().put("id","987654321").put("name","隔离详情夹具").put("online",true)
                DashboardActivity::class.java.getDeclaredField("deviceItems").apply{isAccessible=true}.set(app,org.json.JSONArray().put(selected))
                DashboardActivity::class.java.getDeclaredField("selectedDevice").apply{isAccessible=true}.set(app,"987654321")
                render.invoke(app)
                val detail=field(app,"deviceDetail")as LinearLayout
                val children=(0 until detail.childCount).map{detail.getChildAt(it)}
                render.invoke(app);render.invoke(app)
                check(children==(0 until detail.childCount).map{detail.getChildAt(it)}) {"Identical refresh replaced tablet detail"}
                DashboardActivity::class.java.getDeclaredField("homeLayout").apply{isAccessible=true}.set(app,original)
            }
            main{app.finish()};dashboard=null
            viewer=startActivitySync(Intent(targetContext,MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))as MainActivity
            val current=viewer;val ui=field(current,"ui")as RemoteUi
            main {
                ui.showRemote(true);ui.message("会话状态夹具 · 未连接电脑")
                check(ui.menu.parent is LinearLayout && ui.menu.layoutParams is LinearLayout.LayoutParams)
                ui.showTools(false);ui.showKeyboard(false);ui.showMouse(false)
                ui.showGestureHelp()
                if((field(ui,"gestureHelp")as View).visibility==View.VISIBLE) {check(ui.consumeGestureHelp(MotionEvent.ACTION_DOWN));check(ui.consumeGestureHelp(MotionEvent.ACTION_UP))}
            }
            SystemClock.sleep(3400)
            main{check((field(ui,"statusCard")as View).visibility==View.GONE);check((field(ui,"gestureHelp")as View).visibility==View.GONE);check(!ui.toolsShown()&&!ui.keyboardShown()&&!ui.mouseShown());check(ui.keyboardOcclusion==0){"Bottom tool strip incorrectly crops the fitted video"};ui.showStatus();check((field(ui,"statusCard")as View).visibility==View.VISIBLE)}
            finish(Activity.RESULT_OK,Bundle().apply{putString("stream","PASS: identical row identity, preserved input/focus, 31s idle pixels (editable field masks), no passive overlay after timeout, status reopen. No remote host/input used.")})
        }catch(e:Throwable){finish(Activity.RESULT_CANCELED,Bundle().apply{putString("stream",e.stackTraceToString())})}
        finally{dashboard?.let{main{it.finish()}};viewer?.let{main{it.finish()}}}
    }
}
