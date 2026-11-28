package dev.rdpplus.client

/** RTT of pong copies by receiving channel, using the callback's arrival time. */
class InputLatency {
    enum class Path(val code: String, val label: String) {
        PRIMARY("primary", "主"), BACKUP("backup", "备"), POINTER("pointer", "鼠标移动")
    }
    data class Summary(val p50: Double, val p95: Double, val max: Double, val count: Int)
    private data class Sample(val receivedAt: Long, val rttMs: Double, val path: Path)
    private val samples = mutableListOf<Sample>()

    @Synchronized fun pong(sent: Long, receivedAt: Long, path: Path) {
        if (sent !in 0..receivedAt) return
        expire(receivedAt)
        samples += Sample(receivedAt, (receivedAt - sent).toDouble(), path)
    }

    /** Arrivals in (now - 5 seconds, now]; percentiles use nearest rank. */
    @Synchronized fun snapshot(now: Long): Map<Path, Summary> {
        expire(now)
        return buildMap {
            for (path in Path.entries) {
                val values = samples.filter { it.path == path && it.receivedAt <= now }.map { it.rttMs }.sorted()
                if (values.isNotEmpty()) {
                    fun percentile(p: Double) = values[kotlin.math.ceil(values.size * p).toInt() - 1]
                    put(path, Summary(percentile(0.50), percentile(0.95), values.last(), values.size))
                }
            }
        }
    }

    private fun expire(now: Long) {
        samples.removeAll { it.receivedAt <= now - 5_000L }
    }
}
