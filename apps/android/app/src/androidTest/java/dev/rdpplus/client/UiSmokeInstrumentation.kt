package dev.rdpplus.client

import android.app.Activity
import android.app.Instrumentation
import android.content.Intent
import android.graphics.Bitmap
import android.os.Bundle
import android.os.SystemClock
import android.view.View
import android.widget.*
import java.io.File

/** Captures native layouts at the device configuration supplied by the test operator.
 * Remote screenshots are visibly labelled state fixtures; no connection/input is started. */
class UiSmokeInstrumentation : Instrumentation() {
    override fun onCreate(arguments: Bundle?) { super.onCreate(arguments);start() }
    private fun main(action:()->Unit) { var failure:Throwable?=null;runOnMainSync { try { action() } catch(e:Throwable) { failure=e } };failure?.let { throw it } }
    private fun field(app:Activity,name:String)=app.javaClass.getDeclaredField(name).apply { isAccessible=true }.get(app)
    private fun capture(name:String) {
        waitForIdleSync();SystemClock.sleep(250)
        val bitmap=uiAutomation.takeScreenshot() ?: error("Native screenshot unavailable")
        File(targetContext.cacheDir,name).outputStream().use { check(bitmap.compress(Bitmap.CompressFormat.PNG,100,it)) };bitmap.recycle()
    }
    override fun onStart() {
        var dashboard:DashboardActivity?=null
        var session:MainActivity?=null
        try {
            dashboard=startActivitySync(Intent(targetContext,DashboardActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as DashboardActivity
            val app=dashboard
            val mode=layoutMode(app.resources.configuration.smallestScreenWidthDp)
            val prefix="t13-${mode.name.lowercase()}-${app.resources.configuration.orientation}"
            val deadline=SystemClock.elapsedRealtime()+8000
            while(true) {
                var ready=false;main { ready=field(app,"pending")==0 && (field(app,"column") as View).width>0 }
                if(ready)break
                check(SystemClock.elapsedRealtime()<deadline) { "Dashboard did not settle" };SystemClock.sleep(50)
            }
            val tabs=field(app,"tabs") as List<*>
            main {
                check(tabs.size==3)
                check((tabs[2] as Button).text.toString().startsWith("本机与设置"))
                val expected=if(mode==LayoutMode.TABLET)TabletHomeLayout::class.java else PhoneHomeLayout::class.java
                check(field(app,"homeLayout")!!.javaClass==expected)
                check((field(app,"column") as View).width<=UiTheme.dp(app,if(mode==LayoutMode.TABLET)1200 else 560))
            }
            for(i in 0..2) { main { (tabs[i] as Button).performClick() };capture("$prefix-home-$i.png") }
            main { app.finish() };dashboard=null
            session=startActivitySync(Intent(targetContext,MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as MainActivity
            val viewer=session;val ui=field(viewer,"ui") as RemoteUi
            main { ui.connect.performClick();check(ui.connect.text=="重新连接");check(ui.cancel.text=="返回首页") }
            capture("$prefix-session-failure.png")
            main {
                ui.showRemote(true);ui.message("会话状态模拟 · 非真实连接")
                ui.viewport.addView(TextView(viewer).apply { text="布局夹具\n未连接电脑，未解码视频";gravity=android.view.Gravity.CENTER;textSize=22f },FrameLayout.LayoutParams(-1,-1))
                ui.showTools(true)
                check(ui.toolsShown());check(ui.fullscreen.isShown)
                ui.capabilities(false,false);check(!ui.phoneKeyboard.isEnabled && !ui.clipboard.isEnabled)
            }
            capture("$prefix-session-toolbar-fixture.png")
            main { ui.showKeyboard(true);check(ui.keyboardShown());check(!ui.toolsShown()) }
            capture("$prefix-session-keyboard-fixture.png")
            main { ui.showMouse(true);check(ui.mouseShown());check(!ui.keyboardShown()) }
            capture("$prefix-session-mouse-fixture.png")
            finish(Activity.RESULT_OK,Bundle().apply {putString("stream","PASS: independent layout mode; navigation; bounded content; failed connection actions; collapsible toolbar; capability reasons; floating panels. Native screenshots saved in app cache. Session state fixtures are not media validation.")})
        }catch(e:Throwable) {finish(Activity.RESULT_CANCELED,Bundle().apply {putString("stream",e.stackTraceToString())})}
        finally {dashboard?.let {main {it.finish()}};session?.let {main {it.finish()}}}
    }
}
