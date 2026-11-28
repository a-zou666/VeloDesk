package dev.rdpplus.client

import android.app.Activity
import android.app.Instrumentation
import android.content.Intent
import android.os.Bundle
import android.os.SystemClock
import org.webrtc.PeerConnection
import org.webrtc.SessionDescription
import java.net.InetAddress
import java.net.ServerSocket

/** Runs the actual connection initializer, including native WebRTC callbacks. */
class ConnectionInstrumentation : Instrumentation() {
    override fun onCreate(arguments: Bundle?) { super.onCreate(arguments); start() }
    override fun onStart() {
        var activity: MainActivity? = null
        try {
            val link = "rdpplus://pair?host=127.0.0.1&port=9&key=${"A".repeat(43)}&pin=${"a".repeat(64)}"
            val sessionField=MainActivity::class.java.getDeclaredField("session").apply { isAccessible=true }
            val peerField=RemoteSession::class.java.getDeclaredField("peer").apply { isAccessible=true }
            fun open(pairing:String):MainActivity = (startActivitySync(Intent(targetContext,MainActivity::class.java)
                .putExtra("pairing",pairing).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as MainActivity).also { activity=it }
            ServerSocket(0,8,InetAddress.getByName("127.0.0.1")).use { pending ->
                repeat(3) {
                    val app=open(link.replace("port=9&","port=${pending.localPort}&"))
                    val ui=MainActivity::class.java.getDeclaredField("ui").apply { isAccessible=true }.get(app) as RemoteUi
                    await { val session=sessionField.get(app) as? RemoteSession
                        session?.let { (peerField.get(it) as? PeerConnection)?.localDescription?.type }==SessionDescription.Type.OFFER }
                    main { ui.cancel.performClick();check(app.isFinishing) }
                    await { sessionField.get(app)==null }
                    activity=null
                }
            }
            val app=open(link)
            val ui=MainActivity::class.java.getDeclaredField("ui").apply { isAccessible=true }.get(app) as RemoteUi
            await { sessionField.get(app)==null && ui.connect.isShown && ui.connect.text=="重新连接" && ui.diagnostics.isShown }
            main {
                check(ui.connect.isEnabled && ui.status.text.isNotEmpty())
                ui.diagnostics.performClick()
                val clipboard=app.getSystemService(android.content.Context.CLIPBOARD_SERVICE) as android.content.ClipboardManager
                val report=clipboard.primaryClip!!.getItemAt(0).coerceToText(app).toString()
                check(report.contains("连接诊断") && report.contains("SIGNAL_ERROR"))
                check(!report.contains(link) && !report.contains("A".repeat(43)) && !report.contains("a".repeat(64)))
            }
            finish(Activity.RESULT_OK, Bundle().apply { putString("stream", "PASS: 3 real native SDP offer/cancel/new-window cycles; unreachable server returns an inline error and restores controls. No desktop connection or input injection.") })
        } catch (e: Throwable) {
            finish(Activity.RESULT_CANCELED, Bundle().apply { putString("stream", "FAIL: ${e.stackTraceToString()}") })
        } finally { activity?.let { app -> main { app.finish() } } }
    }
    private fun main(action: () -> Unit) {
        var failure: Throwable? = null
        runOnMainSync { try { action() } catch (e: Throwable) { failure = e } }
        failure?.let { throw it }
    }
    private fun await(condition: () -> Boolean) {
        val deadline = SystemClock.elapsedRealtime() + 25000
        do {
            var ready = false
            main { ready = condition() }
            if (ready) return
            SystemClock.sleep(50)
        } while (SystemClock.elapsedRealtime() < deadline)
        error("Connection did not reach the expected state")
    }
}
