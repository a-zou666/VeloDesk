package dev.rdpplus.client

import android.app.Instrumentation
import android.content.Intent
import android.os.Bundle
import android.os.Debug
import android.os.Process
import android.os.SystemClock
import org.json.JSONObject
import java.io.File

/** Real WebRTC video/audio and TURN; acceptance counts actual UDP/TCP mode changes. */
class Receipt35SwitchInstrumentation : Instrumentation() {
    private lateinit var options: Bundle
    override fun onCreate(arguments: Bundle?) { super.onCreate(arguments); options = requireNotNull(arguments); start() }
    private fun field(app: MainActivity, name: String): Any? = MainActivity::class.java.getDeclaredField(name).apply { isAccessible = true }.get(app)

    /** A test failure returns FAIL from the instrumentation thread, never crashes the app's main thread. */
    private fun main(action: () -> Unit) {
        var failure: Throwable? = null
        runOnMainSync { try { action() } catch (error: Throwable) { failure = error } }
        failure?.let { throw it }
    }
    private data class Switch(val peer: Long, val mode: String, val pathChanged: Boolean, val observedAt: Long)

    override fun onStart() {
        val directory = File(targetContext.filesDir, "receipt-35-switch").apply { check(mkdirs() || isDirectory) }
        val csv = File(directory, "native-memory.csv")
        val events = File(directory, "events.log")
        var app: MainActivity? = null
        val start = SystemClock.elapsedRealtime()
        val switches = linkedMapOf<Long, Switch>()
        val displayedPeers = HashSet<Long>()
        var pathChanges = 0
        var sameModeResets = 0
        var previousMode = "udp"
        var audioReceived = false
        var savedSessionChecks = 0
        var previousPeer: Long? = null
        val target = requireNotNull(options.getString("switches")).toInt()
        val limitSeconds = requireNotNull(options.getString("seconds")).toLong()
        val eventLines = HashSet<String>()
        var session: RemoteSession? = null
        File(directory, "result.json").writeText(JSONObject().put("status", "RUNNING").put("target_path_changes", target).put("pid", Process.myPid()).toString())
        try {
            check(options.getString("fixture") == "receipt-35-private")
            check(target >= 2)
            app = startActivitySync(Intent(targetContext, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) as MainActivity
            val activity = app
            main {
                MainActivity::class.java.getDeclaredField("pairingLink").apply { isAccessible = true }.set(activity, requireNotNull(options.getString("link")))
                MainActivity::class.java.getDeclaredField("quality").apply { isAccessible = true }.set(activity, "saver")
                (field(activity, "ui") as RemoteUi).connect.performClick()
            }
            csv.writeText("elapsed_ms,switches,peer_switches,same_mode_resets,native_heap_bytes,native_pss_kb,total_pss_kb,java_heap_bytes,rendered_samples,pid\n")
            events.writeText("fixture=local-synthetic-host cadence=force_tcp_30000ms udp_retry_10000ms initial_mode=udp\n")
            var enabledAt = 0L
            var nextMemoryAt = 0L
            while (SystemClock.elapsedRealtime() - start < limitSeconds * 1000) {
                var snapshot = ""
                main {
                    val active = field(activity, "session") as RemoteSession?
                    snapshot = (field(activity, "connectionDiagnostics") as? ConnectionDiagnostics)?.snapshot().orEmpty()
                    if (session != null) check(active === session && field(activity, "epoch") != 0L) { "Session ended/replaced during stress\n$snapshot" }
                    if (active != null && field(activity, "epoch") != 0L && enabledAt == 0L && snapshot.contains("BACKUP_INPUT OPEN")) {
                        session = active
                        active.enableMediaSwitchStress()
                        enabledAt = SystemClock.elapsedRealtime()
                    }
                }
                val now = SystemClock.elapsedRealtime()
                val newLines = snapshot.lineSequence().filter { Regex("^\\d+ms (MEDIA_|FRAME_|AUDIO_|MAIN_STALL|VIDEO_RECOVERY)").containsMatchIn(it) && eventLines.add(it) }.toList()
                for (line in newLines) {
                    events.appendText("$line\n")
                    if (line.contains("AUDIO_RECEIVED")) audioReceived = true
                    check(!line.contains("MEDIA_SWITCH_FAILED") && !line.contains("MAIN_STALL ")) { line }
                    Regex("VIDEO_RECOVERY peer=(\\d+) stage=displayed_listener(?:\\s|$)").find(line)?.let { displayedPeers.add(it.groupValues[1].toLong()) }
                    val switched = Regex("MEDIA_SWITCHED (tcp|udp) peer=(\\d+) switches=(\\d+)(?:\\s|$)").find(line) ?: continue
                    val mode = switched.groupValues[1]
                    val peer = switched.groupValues[2].toLong()
                    check(!switches.containsKey(peer)) { "Duplicate successful peer event $peer" }
                    val changed = mode != previousMode
                    switches[peer] = Switch(peer, mode, changed, now)
                    if (changed) pathChanges++ else sameModeResets++
                    previousMode = mode

                    val saved = File(targetContext.filesDir, "last-session.txt").readText()
                    check(Regex("MEDIA_SWITCH $mode reason=\\S+ peer=$peer(?:\\s|$)").containsMatchIn(saved)) { "MEDIA_SWITCH missing in saved session: peer=$peer" }
                    check(saved.contains("MEDIA_PC_CREATED peer=$peer mode=$mode")) { "MEDIA_PC_CREATED missing in saved session: peer=$peer" }
                    check(saved.contains("MEDIA_SWITCHED $mode peer=$peer switches=${switched.groupValues[3]}")) { "MEDIA_SWITCHED missing in saved session: peer=$peer" }
                    previousPeer?.let { old ->
                        val begin = saved.indexOf("MEDIA_PC_DISPOSE_BEGIN peer=$old role=active")
                        val end = saved.indexOf("MEDIA_PC_DISPOSE_END peer=$old role=active")
                        check(begin >= 0 && end > begin) { "Old peer disposal markers missing/out of order: peer=$old" }
                    }
                    savedSessionChecks++
                    previousPeer = peer
                    File(directory, "saved-session-evidence.txt").writeText("verified_switches=$savedSessionChecks peer=$peer\n$saved")
                }
                val renderedSwitches = switches.keys.count { it in displayedPeers }
                val renderedPathChanges = switches.values.count { it.pathChanged && it.peer in displayedPeers }
                switches.values.firstOrNull { it.peer !in displayedPeers && now-it.observedAt >= 10000 }?.let { error("No VIDEO_RECOVERY displayed_listener within 10s: peer=${it.peer} mode=${it.mode}") }
                check(enabledAt != 0L || now-start < 90000) { "No connected UDP + TCP backup within 90s\n$snapshot" }
                if (now >= nextMemoryAt || (pathChanges >= target && renderedSwitches == switches.size)) {
                    val memory = Debug.MemoryInfo().also { Debug.getMemoryInfo(it) }
                    val javaHeap = Runtime.getRuntime().totalMemory()-Runtime.getRuntime().freeMemory()
                    csv.appendText("${now-start},$pathChanges,${switches.size},$sameModeResets,${Debug.getNativeHeapAllocatedSize()},${memory.nativePss},${memory.totalPss},$javaHeap,$renderedSwitches,${Process.myPid()}\n")
                    File(directory, "progress.json").writeText(JSONObject().put("switches", pathChanges).put("peer_switches", switches.size).put("same_mode_resets", sameModeResets).put("rendered_switches", renderedSwitches).put("rendered_path_changes", renderedPathChanges).put("saved_session_checks", savedSessionChecks).put("elapsed_ms", now-start).put("pid", Process.myPid()).toString())
                    nextMemoryAt = now+1000
                }
                if (pathChanges >= target && renderedSwitches == switches.size) break
                SystemClock.sleep(250)
            }
            val renderedSwitches = switches.keys.count { it in displayedPeers }
            check(pathChanges >= target && renderedSwitches == switches.size) { "Stress deadline: paths=$pathChanges peers=${switches.size} displayed=$renderedSwitches target=$target" }
            check(audioReceived) { "No decoded audio callback during stress" }
            val result = JSONObject().put("status", "PASS").put("switches", pathChanges).put("peer_switches", switches.size).put("same_mode_resets", sameModeResets).put("rendered_switches", renderedSwitches).put("rendered_path_changes", pathChanges)
                .put("elapsed_ms", SystemClock.elapsedRealtime()-start).put("pid", Process.myPid()).put("crashes", 0)
                .put("force_tcp_ms", 30000).put("udp_retry_ms", 10000).put("native_memory", "native-memory.csv").put("audio_received", audioReceived).put("saved_session_checks", savedSessionChecks)
            File(directory, "result.json").writeText(result.toString(2))
            finish(0, Bundle().apply { putString("stream", "PASS receipt-35 paths=$pathChanges peers=${switches.size} displayed=$renderedSwitches\n") })
        } catch (error: Throwable) {
            File(directory, "result.json").writeText(JSONObject().put("status", "FAIL").put("switches", pathChanges).put("peer_switches", switches.size).put("same_mode_resets", sameModeResets)
                .put("rendered_switches", switches.keys.count { it in displayedPeers }).put("elapsed_ms", SystemClock.elapsedRealtime()-start).put("error", error.stackTraceToString()).toString(2))
            finish(1, Bundle().apply { putString("stream", "FAIL receipt-35 ${error.message}\n") })
        } finally { app?.let { activity -> main { (field(activity, "session") as? RemoteSession)?.close(); activity.finish() } } }
    }
}
