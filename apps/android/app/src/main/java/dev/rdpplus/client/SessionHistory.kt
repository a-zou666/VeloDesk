package dev.rdpplus.client

import android.content.Context
import java.io.File

/**
 * How each recent session ended, kept across restarts so drops per hour can be counted.
 * A marker is written when a session starts; if the process dies before [end], the next
 * [begin] or [report] in a later process turns it into a KILLED record. Codes, times and metrics only.
 */
object SessionHistory {
    private const val FILE = "session-history.txt"
    private const val OPEN = "session-open.txt"
    private const val KEEP = 30
    private val NORMAL = setOf("USER_REQUEST", "ACTIVITY_DESTROYED", "QUALITY_SWITCH")

    @Synchronized fun begin(context: Context, network: String) {
        recover(context)
        write(File(context.filesDir, OPEN), "${System.currentTimeMillis()}|${clean(network)}|0|${android.os.Process.myPid()}")
    }
    /** The host welcomed the session; drops after this count against connected time. */
    @Synchronized fun connected(context: Context) {
        val open = File(context.filesDir, OPEN)
        val marker = marker(open) ?: return
        write(open, "${marker.start}|${marker.network}|1|${marker.pid}")
    }
    /** Called periodically during a session, so a killed process still shows roughly how long it ran. */
    @Synchronized fun alive(context: Context) { File(context.filesDir, OPEN).setLastModified(System.currentTimeMillis()) }
    @Synchronized fun end(context: Context, cause: String, metrics: String) {
        val open = File(context.filesDir, OPEN)
        val marker = marker(open) ?: return
        open.delete()
        append(context, record(marker.start, System.currentTimeMillis() - marker.start, marker.network, cause, marker.connected, metrics))
    }
    @Synchronized fun report(context: Context): String {
        recover(context)
        return summary(try { File(context.filesDir, FILE).readLines() } catch (_: Exception) { emptyList() })
    }

    private fun recover(context: Context) {
        val open = File(context.filesDir, OPEN)
        // Only a marker left by an earlier process is stale; this process may still be in that session.
        val marker = marker(open)?.takeIf { it.pid != android.os.Process.myPid() } ?: return
        val lastAlive = open.lastModified()
        open.delete()
        append(context, record(marker.start, maxOf(0, lastAlive - marker.start), marker.network, "KILLED", marker.connected, ""))
    }
    private class Marker(val start: Long, val network: String, val connected: Boolean, val pid: Int)
    private fun marker(file: File): Marker? = try {
        val parts = file.readText().split('|')
        Marker(parts[0].toLong(), parts.getOrElse(1) { "" }, parts.getOrElse(2) { "0" } == "1", parts.getOrElse(3) { "0" }.toInt())
    } catch (_: Exception) { null }
    private fun append(context: Context, line: String) {
        val file = File(context.filesDir, FILE)
        val lines = (try { file.readLines() } catch (_: Exception) { emptyList() }) + line
        write(file, lines.takeLast(KEEP).joinToString("\n"))
    }
    private fun write(file: File, text: String) {
        try { val tmp = File(file.path + ".tmp"); tmp.writeText(text); tmp.renameTo(file) } catch (_: Exception) {}
    }
    private fun clean(text: String) = text.replace(Regex("[|\\r\\n]"), " ").take(120)

    fun record(start: Long, durationMs: Long, network: String, cause: String, connected: Boolean, metrics: String) =
        "$start|${durationMs / 1000}|${clean(network)}|${clean(cause)}|${if (connected) 1 else 0}|${clean(metrics)}"

    /** Newest first; the rate counts abnormal ends against connected time only. */
    fun summary(lines: List<String>): String {
        val records = lines.mapNotNull { line ->
            val p = line.split('|')
            if (p.size < 6) null else try { Record(p[0].toLong(), p[1].toLong(), p[2], p[3], p[4] == "1", p[5]) } catch (_: Exception) { null }
        }
        if (records.isEmpty()) return "最近会话：暂无记录"
        val connected = records.filter { it.connected }
        val hours = connected.sumOf { it.seconds } / 3600.0
        val abnormal = connected.count { it.cause !in NORMAL }
        val rate = if (hours >= 0.1) String.format(java.util.Locale.US, "，约 %.1f 次/小时", abnormal / hours) else ""
        val time = java.text.SimpleDateFormat("MM-dd HH:mm", java.util.Locale.US)
        return buildString {
            appendLine(String.format(java.util.Locale.US, "最近 %d 次会话（已连接共 %.1f 小时）：异常结束 %d 次%s；未连上 %d 次",
                records.size, hours, abnormal, rate, records.size - connected.size))
            records.asReversed().take(12).forEach {
                val length = if (it.seconds >= 60) "${it.seconds / 60}分${it.seconds % 60}秒" else "${it.seconds}秒"
                append("${time.format(java.util.Date(it.start))} ${it.network} $length ${if (it.connected) it.cause else "未连上 ${it.cause}"}")
                appendLine(if (it.metrics.isEmpty()) "" else " · ${it.metrics}")
            }
        }.trimEnd()
    }
    private class Record(val start: Long, val seconds: Long, val network: String, val cause: String, val connected: Boolean, val metrics: String)
}
