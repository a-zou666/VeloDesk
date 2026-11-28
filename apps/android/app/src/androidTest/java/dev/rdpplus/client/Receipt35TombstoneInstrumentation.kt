package dev.rdpplus.client

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.app.Instrumentation
import android.os.Build
import android.os.Bundle
import android.os.Process
import java.io.File
import org.json.JSONObject

/**
 * Two separate instrumentation invocations: mode=abort deliberately ends this test process
 * with SIGABRT; mode=capture checks the real API31+ exit record via production ExitRecords.
 * No Activity is started, so MainActivity cannot consume the exit record before this test.
 */
class Receipt35TombstoneInstrumentation : Instrumentation() {
    private lateinit var options: Bundle
    override fun onCreate(arguments: Bundle?) {
        super.onCreate(arguments)
        options = requireNotNull(arguments) { "mode=abort or mode=capture is required" }
        start()
    }

    override fun onStart() {
        val output = File(targetContext.filesDir, "receipt-35-native-abort")
        try {
            check(Build.VERSION.SDK_INT >= 31) { "Native tombstone stream requires API31+" }
            check(output.isDirectory || output.mkdirs()) { "Cannot create ${output.path}" }
            when (val mode = options.getString("mode")) {
                "abort" -> abort(output)
                "capture" -> capture(output)
                else -> error("Unsupported mode=$mode; use abort or capture")
            }
        } catch (e: Throwable) {
            File(output, "failure.txt").writeText(e.stackTraceToString())
            finish(1, Bundle().apply { putString("stream", "FAIL native tombstone ${e.message}\n${e.stackTraceToString()}") })
        }
    }

    private fun abort(output: File) {
        val marker = JSONObject().put("pid", Process.myPid()).put("started_at", System.currentTimeMillis())
            .put("sdk", Build.VERSION.SDK_INT).put("device", Build.MODEL).put("signal", 6)
        File(output, "abort-marker.json").writeText(marker.toString(2))
        // kill(SIGABRT) is a real native process crash. It must not be caught or simulated.
        runOnMainSync { Process.sendSignal(Process.myPid(), 6) }
        error("SIGABRT returned without terminating the process")
    }

    private fun capture(output: File) {
        val marker = JSONObject(File(output, "abort-marker.json").readText())
        val manager = requireNotNull(targetContext.getSystemService(ActivityManager::class.java))
        val exits = manager.getHistoricalProcessExitReasons(targetContext.packageName, 0, 8)
        val exit = requireNotNull(exits.firstOrNull {
            it.pid == marker.getInt("pid") && it.timestamp >= marker.getLong("started_at") &&
                it.reason == ApplicationExitInfo.REASON_CRASH_NATIVE
        }) { "No REASON_CRASH_NATIVE matching the deliberate SIGABRT marker" }
        val report = requireNotNull(ExitRecords.unreported(targetContext)) { "ExitRecords.unreported returned no native crash report" }
        val archive = File(targetContext.filesDir, "tombstones")
        val raw = File(archive, "${exit.timestamp}.pb")
        check(raw.isFile && raw.length() > 0) { "Production ExitRecords did not archive the raw tombstone" }
        val record = Tombstone.parse(raw.readBytes())
        check(record.pid == marker.getInt("pid")) { "Tombstone pid does not match the aborted process" }
        check(record.signal?.number == 6) { "Expected real SIGABRT (6), got ${record.signal}" }
        check(record.tid != 0) { "Crash tid is missing" }
        val thread = requireNotNull(record.thread) { "Crash thread is missing from the AOSP threads map" }
        check(thread.name.isNotEmpty()) { "Crash thread name is empty" }
        check(thread.frames.isNotEmpty()) { "Crash thread backtrace is empty" }
        check(thread.frames.size <= 30) { "Backtrace exceeds the production 30-frame limit" }
        check(report.contains(record.summary())) { "Unreported exit diagnosis omitted the parsed tombstone summary" }
        check(ExitRecords.tombstoneReport(targetContext).contains(record.summary())) { "Export diagnosis omitted the tombstone summary" }
        val systemBytes = requireNotNull(exit.traceInputStream) { "System native trace stream is missing" }.use { it.readBytes() }
        check(systemBytes.contentEquals(raw.readBytes())) { "Archived protobuf differs from the system's native tombstone stream" }
        File(output, "tombstone.pb").writeBytes(raw.readBytes())
        File(output, "tombstone-summary.txt").writeText(record.summary())
        File(output, "exit-report.txt").writeText(report)
        File(output, "result.json").writeText(JSONObject().put("passed", true).put("sdk", Build.VERSION.SDK_INT)
            .put("device", Build.MODEL).put("exit_reason", exit.reason).put("exit_timestamp", exit.timestamp)
            .put("pid", record.pid).put("tid", record.tid).put("signal", record.signal!!.number)
            .put("thread", thread.name).put("frames", thread.frames.size).put("raw_bytes", raw.length())
            .put("raw_equals_system_trace", true).put("production_unreported_contains_summary", true)
            .put("export_contains_summary", true).put("activities_started", 0).toString(2))
        finish(0, Bundle().apply { putString("stream", "PASS real API${Build.VERSION.SDK_INT} native SIGABRT tombstone: thread=${thread.name}, frames=${thread.frames.size}, raw=${raw.length()} bytes\n") })
    }
}
