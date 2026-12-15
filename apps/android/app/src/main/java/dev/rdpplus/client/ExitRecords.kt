package dev.rdpplus.client

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.Context
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import java.io.File
import java.io.IOException

/** What survives a frozen or killed process: the last saved session report and the system's exit record. */
object ExitRecords {
    private const val SESSION_FILE = "last-session.txt"

    /** Safe from any thread; the rename keeps a later reader from seeing half a file. */
    @Synchronized fun save(context: Context, text: String) {
        try {
            val tmp = File(context.filesDir, "$SESSION_FILE.tmp"); tmp.writeText(text)
            if (!tmp.renameTo(File(context.filesDir, SESSION_FILE))) throw IOException("Cannot replace $SESSION_FILE")
        } catch (e: IOException) { Log.e("RDPPlus", "SESSION_SAVE_FAILED", e) }
    }

    /** ANR/crash records not shown before, plus the saved session; null when the last exit was normal. Android 11+. */
    fun unreported(context: Context): String? {
        if (android.os.Build.VERSION.SDK_INT < 30) return null
        val prefs = context.getSharedPreferences("exit-records", Context.MODE_PRIVATE)
        val seen = prefs.getLong("seen", 0)
        val exits = try {
            context.getSystemService(ActivityManager::class.java)?.getHistoricalProcessExitReasons(context.packageName, 0, 8)
        } catch (_: Exception) { null } ?: return null
        exits.maxOfOrNull { it.timestamp }?.let { prefs.edit().putLong("seen", maxOf(seen, it)).apply() }
        val abnormal = exits.filter { it.timestamp > seen && it.reason in setOf(ApplicationExitInfo.REASON_ANR, ApplicationExitInfo.REASON_CRASH, ApplicationExitInfo.REASON_CRASH_NATIVE) }
        if (abnormal.isEmpty()) return null
        val time = java.text.SimpleDateFormat("MM-dd HH:mm:ss", java.util.Locale.US)
        val saved = try { File(context.filesDir, SESSION_FILE).readText() } catch (_: Exception) { "" }
        return buildString {
            appendLine("VeloDesk 上次异常退出")
            for (exit in abnormal) {
                val kind = when (exit.reason) { ApplicationExitInfo.REASON_ANR -> "无响应(ANR)"; ApplicationExitInfo.REASON_CRASH -> "崩溃"; else -> "原生崩溃" }
                appendLine("$kind ${time.format(java.util.Date(exit.timestamp))} ${exit.description?.take(1000) ?: ""}")
                if (exit.reason == ApplicationExitInfo.REASON_ANR) try {
                    exit.traceInputStream?.bufferedReader()?.useLines { mainThread(it) }?.let { appendLine(it) }
                } catch (_: Exception) {}
                if (exit.reason == ApplicationExitInfo.REASON_CRASH_NATIVE && android.os.Build.VERSION.SDK_INT >= 31) {
                    try {
                        val bytes = exit.traceInputStream?.use { it.readBytes() }
                        if (bytes == null) appendLine("原生 tombstone：系统未提供 traceInputStream") else {
                            appendLine(TombstoneArchive.store(File(context.filesDir, "tombstones"), exit.timestamp, bytes))
                        }
                    } catch (e: Exception) {
                        appendLine("原生 tombstone 取证失败：${e.javaClass.simpleName}: ${e.message}")
                        Log.e("RDPPlus", "TOMBSTONE_CAPTURE_FAILED timestamp=${exit.timestamp}", e)
                    }
                }
            }
            if (saved.isNotEmpty()) { appendLine("—— 退出前保存的会话诊断 ——"); append(saved) }
        }
    }

    /** Available after the exit dialog was dismissed, including in copied/shared connection diagnostics. */
    fun tombstoneReport(context: Context): String = try {
        TombstoneArchive.report(File(context.filesDir, "tombstones"))
    } catch (e: IOException) {
        "原生 tombstone 诊断读取失败：${e.message}"
    }

    /** The "main" thread block of an ANR trace dump, bounded. */
    fun mainThread(lines: Sequence<String>): String? {
        val block = lines.dropWhile { !it.startsWith("\"main\"") }.takeWhile { it.isNotBlank() }.take(60).toList()
        return if (block.isEmpty()) null else block.joinToString("\n")
    }
}

/** Notices a stalled main thread before Android's ANR dialog, so the blocking stack is kept even if the user taps "wait". */
class MainWatchdog(private val stalled: (Long, String) -> Unit, private val recovered: (Long) -> Unit, private val periodic: () -> Unit) {
    private val main = Handler(Looper.getMainLooper())
    @Volatile private var answered = SystemClock.uptimeMillis()
    @Volatile private var thread: Thread? = null

    fun start() {
        if (thread != null) return
        answered = SystemClock.uptimeMillis()
        thread = Thread({ loop() }, "rdpplus-watchdog").apply { isDaemon = true; start() }
    }
    fun stop() { thread?.interrupt(); thread = null }

    private fun loop() {
        var stalledSince = 0L; var ticks = 0
        while (thread === Thread.currentThread()) {
            main.post { answered = SystemClock.uptimeMillis() }
            try { Thread.sleep(500) } catch (_: InterruptedException) { return }
            val late = SystemClock.uptimeMillis() - answered
            if (late >= 2000 && stalledSince == 0L) {
                stalledSince = answered
                stalled(late, Looper.getMainLooper().thread.stackTrace.take(30).joinToString("\n") { "  at $it" })
            } else if (late < 2000 && stalledSince != 0L) { recovered(answered - stalledSince); stalledSince = 0 }
            if (++ticks % 60 == 0) periodic()
        }
    }
}
