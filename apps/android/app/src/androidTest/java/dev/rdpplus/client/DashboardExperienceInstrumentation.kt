package dev.rdpplus.client

import android.app.Activity
import android.app.Instrumentation
import android.content.Intent
import android.os.Bundle
import android.os.SystemClock
import android.view.View
import android.view.ViewGroup
import android.widget.*
import org.json.JSONArray
import org.json.JSONObject

/** Run on a clean test profile. Never starts a remote session or touches a host. */
class DashboardExperienceInstrumentation : Instrumentation() {
    private fun field(app:Activity,name:String):Any?=app.javaClass.getDeclaredField(name).apply { isAccessible=true }.get(app)
    private fun onMain(action:()->Unit) { var failure:Throwable?=null;runOnMainSync { try { action() }catch(e:Throwable){failure=e} };failure?.let { throw it } }
    private fun waitReady(app:Activity) {
        val until=SystemClock.elapsedRealtime()+8000
        while(SystemClock.elapsedRealtime()<until) { var ready=false;onMain { ready=field(app,"pending")==0 && (field(app,"device") as View).width>0 };if(ready)return;SystemClock.sleep(50) }
        error("Dashboard did not become ready")
    }
    override fun onCreate(arguments:Bundle?) { super.onCreate(arguments);start() }
    override fun onStart() {
        var app:DashboardActivity?=null
        try {
            app=startActivitySync(Intent(targetContext,DashboardActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as DashboardActivity
            waitReady(app);val old=app
            onMain {
                val device=field(old,"device") as EditText;val code=field(old,"code") as EditText
                device.setText("123-456-789");code.setText("135790")
                check(device.text.toString()=="123 456 789")
                (field(old,"quality") as Spinner).setSelection(2)
                val profileField=DashboardActivity::class.java.getDeclaredField("profile").apply { isAccessible=true }
                val original=profileField.get(old)
                val fixture=JSONObject().put("config",JSONObject().put("server","a").put("pin","p")).put("token","fixture").put("vault","fixture").put("saved",JSONArray().put(JSONObject().put("id","123"))).put("unrelated","keep")
                profileField.set(old,fixture)
                val apply=DashboardActivity::class.java.getDeclaredMethod("applyServer",JSONObject::class.java).apply { isAccessible=true }
                apply.invoke(old,JSONObject().put("server","a").put("pin","p"));check(fixture.has("token") && fixture.getJSONArray("saved").length()==1)
                apply.invoke(old,JSONObject().put("server","b").put("pin","p"));check(!fixture.has("token") && !fixture.has("saved") && fixture.getString("unrelated")=="keep")
                profileField.set(old,original)
                val min=(48*old.resources.displayMetrics.density).toInt()
                fun checkButtons(view:View) {
                    if(view is Button && view.visibility==View.VISIBLE)check(view.layoutParams?.height==min || view.minimumHeight>=min || view.height>=min) { "Small touch target: ${view.text}" }
                    if(view is ViewGroup)for(i in 0 until view.childCount)checkButtons(view.getChildAt(i))
                }
                checkButtons(field(old,"column") as View)
                check((field(old,"tabs") as List<*>).map { (it as Button).text.toString() }.contains("本机与设置"))
                val column=field(old,"column") as View
                check(column.width<=old.resources.displayMetrics.density*(if(layoutMode(old.resources.configuration.smallestScreenWidthDp)==LayoutMode.TABLET)1200 else 560))
                val feedback=TextView(old)
                DashboardActivity::class.java.getDeclaredField("feedback").apply { isAccessible=true }.set(old,feedback)
                DashboardActivity::class.java.getDeclaredMethod("showFeedback",String::class.java,Boolean::class.javaPrimitiveType).apply { isAccessible=true }.invoke(old,"无法连接服务器，请检查网络",true)
                check(feedback.text.toString().contains("检查网络"))
            }
            val monitor=addMonitor(DashboardActivity::class.java.name,null,false)
            onMain { old.recreate() }
            app=waitForMonitorWithTimeout(monitor,8000) as? DashboardActivity ?: error("Recreation failed")
            removeMonitor(monitor);waitReady(app)
            onMain {
                check((field(app,"device") as EditText).text.toString()=="123 456 789")
                check((field(app,"code") as EditText).text.toString()=="135790")
                check((field(app,"quality") as Spinner).selectedItemPosition==2)
                check(app.getSharedPreferences("connection",Activity.MODE_PRIVATE).getString("qualityValue",null)==QualityTiers.values[2])
            }
            finish(Activity.RESULT_OK,Bundle().apply { putString("stream","PASS: device formatting; server switch field preservation; local feedback; 48dp controls; tablet bounds; local tab; activity recreation preserves code, verification and quality.") })
        }catch(e:Throwable) { finish(Activity.RESULT_CANCELED,Bundle().apply { putString("stream",e.stackTraceToString()) }) }
        finally { app?.let { current->onMain { current.finish() } } }
    }
}
