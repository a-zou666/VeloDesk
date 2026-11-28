package dev.rdpplus.client
import android.app.Instrumentation
import android.content.Intent
import android.os.Bundle
import android.os.SystemClock
import android.view.MotionEvent
import android.view.InputDevice
import java.io.File

/** Private synthetic host only. Reflection is restricted to app test state, never WebRTC handles. */
open class Receipt30Instrumentation : Instrumentation() {
    private lateinit var args: Bundle
    private val wheelsBeforeLift = java.util.concurrent.atomic.AtomicInteger()
    override fun onCreate(arguments: Bundle?) { super.onCreate(arguments);args=arguments!!;start() }
    private fun field(app: MainActivity,name: String): Any? = MainActivity::class.java.getDeclaredField(name).apply { isAccessible=true }.get(app)
    private fun main(f:()->Unit)=runOnMainSync(f)
    override fun onStart() {
        val out=File(targetContext.filesDir,"receipt-30.txt")
        var app: MainActivity?=null
        try {
            check(args.getString("fixture")=="receipt-30-private")
            val link=args.getString("link")!!
            app=startActivitySync(Intent(targetContext,MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as MainActivity
            val a=app
            main {
                MainActivity::class.java.getDeclaredField("pairingLink").apply{isAccessible=true}.set(a,link)
                MainActivity::class.java.getDeclaredField("quality").apply{isAccessible=true}.set(a,"saver")
                (field(a,"touchScroll") as TouchpadScroll).setMode(TouchpadScroll.Mode.SMOOTH)
                (field(a,"ui") as RemoteUi).connect.performClick()
            }
            val start=SystemClock.elapsedRealtime();val seconds=args.getString("seconds")!!.toLong()
            val sendMethod=MainActivity::class.java.getDeclaredMethod("send",Int::class.javaPrimitiveType,ByteArray::class.java).apply{isAccessible=true}
            val moveMethod=MainActivity::class.java.getDeclaredMethod("move").apply{isAccessible=true}
            val xField=MainActivity::class.java.getDeclaredField("x").apply{isAccessible=true}
            val yField=MainActivity::class.java.getDeclaredField("y").apply{isAccessible=true}
            fun send(type:Int,payload:ByteArray)=sendMethod.invoke(a,type,payload) as Boolean
            var moves=0;var keys=0;var nextKey=5000L;var scrollDone=false;var watchConfigured=false;var warmupConfigured=false;var switchForced=false
            while(SystemClock.elapsedRealtime()-start < seconds*1000) {
                main {
                    val epoch=field(a,"epoch") as Long
                    val session=field(a,"session") as RemoteSession?
                    if(epoch!=0L && session!=null) {
                        if(args.getString("switch_at")!=null && !switchForced && SystemClock.elapsedRealtime()-start>=args.getString("switch_at")!!.toLong()*1000) {
                            RemoteSession::class.java.getDeclaredMethod("switchMedia",String::class.java,String::class.java,Boolean::class.javaPrimitiveType)
                                .apply {isAccessible=true}.invoke(session,"tcp","receipt31_controlled_switch",false)
                            switchForced=true
                        }
                        if(!warmupConfigured){
                            RemoteSession::class.java.getDeclaredField("bufferWatch").apply{isAccessible=true}.set(session,BufferWatch(Double.POSITIVE_INFINITY,1000))
                            RemoteSession::class.java.getDeclaredField("videoStallWatch").apply{isAccessible=true}.set(session,VideoStallWatch(Long.MAX_VALUE))
                            warmupConfigured=true
                        }
                        if(!watchConfigured && SystemClock.elapsedRealtime()-start>=15000){
                            val limit=args.getString("threshold")!!.toDouble()
                            RemoteSession::class.java.getDeclaredField("bufferWatch").apply{isAccessible=true}.set(session,BufferWatch(limit,if(limit==250.0)500 else 1000))
                            RemoteSession::class.java.getDeclaredField("videoStallWatch").apply{isAccessible=true}.set(session,VideoStallWatch().also {it.frame(SystemClock.elapsedRealtime())})
                            watchConfigured=true
                        }
                        xField.setFloat(a,(320+moves%300).toFloat());yField.setFloat(a,180f);moveMethod.invoke(a)
                        moves++
                        val elapsed=SystemClock.elapsedRealtime()-start
                        if(elapsed>=nextKey && elapsed<(seconds-10)*1000) {
                            val scan=30+keys%40
                            for(down in 1 downTo 0)check(send(Wire.KEY,Wire.payload(4).putShort(scan.toShort()).put(down.toByte()).put(0).array()))
                            keys++;nextKey=elapsed+1000
                        }
                        if(!scrollDone && elapsed>7000) { twoFinger(a);scrollDone=true }
                    }
                }
                SystemClock.sleep(16)
            }
            val diagnostics=field(a,"connectionDiagnostics") as ConnectionDiagnostics
            val scroll=(field(a,"scrollDiagnostics") as ScrollDiagnostics).snapshot(SystemClock.uptimeMillis())
            check((field(a,"epoch") as Long)!=0L){"Session ended before fixture deadline"}
            check(moves>100);check(scroll.contains("wheel_sends=")&&!Regex("wheel_sends=0(?: |$)").containsMatchIn(scroll.substringAfterLast("SCROLL ")))
            check(wheelsBeforeLift.get()>=2){"Scheduled smooth remainder did not send before pointer lift"}
            out.writeText("quality=saver emulator_software_decode=true receiver_warmup_ms=15000 moves=$moves key_pairs=$keys wheels_before_lift=${wheelsBeforeLift.get()}\n${diagnostics.snapshot()}\n$scroll\nPASS\n")
            finish(0,Bundle().apply { putString("stream","PASS receipt-30 moves=$moves key_pairs=$keys\n") })
        } catch(e:Throwable) {
            out.writeText("FAIL ${e.stackTraceToString()}\n${app?.let{(field(it,"connectionDiagnostics") as? ConnectionDiagnostics)?.snapshot()}}")
            finish(1,Bundle().apply { putString("stream","FAIL ${e.message}\n") })
        } finally { app?.let { a -> main { (field(a,"session") as? RemoteSession)?.close();a.finish() } } }
    }
    private fun twoFinger(a:MainActivity) {
        val pad=(field(a,"ui") as RemoteUi).mousePad
        val base=SystemClock.uptimeMillis()
        fun event(action:Int,n:Int,dy:Float,time:Long) {
            val props=Array(n){i->MotionEvent.PointerProperties().apply{id=i;toolType=MotionEvent.TOOL_TYPE_FINGER}}
            val coords=Array(n){i->MotionEvent.PointerCoords().apply{x=40f+i*30;y=30f+dy;pressure=1f;size=1f}}
            val e=MotionEvent.obtain(base,time,action,n,props,coords,0,0,1f,1f,0,0,InputDevice.SOURCE_TOUCHSCREEN,0)
            check(pad.dispatchTouchEvent(e));e.recycle()
        }
        event(MotionEvent.ACTION_DOWN,1,0f,base)
        event(MotionEvent.ACTION_POINTER_DOWN or (1 shl 8),2,0f,base+1)
        event(MotionEvent.ACTION_MOVE,2,4f,base+2)
        event(MotionEvent.ACTION_MOVE,2,8f,base+3)
        // Keep both fingers down: the queued remainder must be sent by Handler.
        android.os.Handler(android.os.Looper.getMainLooper()).postDelayed({
            val snapshot=(field(a,"scrollDiagnostics") as ScrollDiagnostics).snapshot(SystemClock.uptimeMillis())
            wheelsBeforeLift.set(Regex("wheel_sends=(\\d+)").findAll(snapshot).sumOf{it.groupValues[1].toInt()})
            event(MotionEvent.ACTION_POINTER_UP or (1 shl 8),2,8f,SystemClock.uptimeMillis())
            event(MotionEvent.ACTION_UP,1,8f,SystemClock.uptimeMillis())
        },80)
    }
}
