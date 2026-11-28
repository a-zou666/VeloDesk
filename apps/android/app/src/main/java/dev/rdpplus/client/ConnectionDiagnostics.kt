package dev.rdpplus.client

/** Bounded, in-memory metadata only. Never store links, SDP, URLs or credentials. */
class ConnectionDiagnostics(private val device: String, private val network: String, private val version: String = "unknown") {
    private val start = System.nanoTime()
    private val events = ArrayDeque<String>()
    private val requests = ArrayDeque<String>()
    @Synchronized fun http(method: String, path: String, result: String, elapsedMs: Long) {
        val category = when (path.substringBefore('?')) {
            "/v1/offer" -> "offer"
            "/v1/answer" -> "answer"
            "/v1/ice" -> "ice"
            else -> "session"
        }
        if (requests.size == 48) requests.removeFirst()
        requests.addLast("HTTP method=$method path=$category $result elapsed_ms=$elapsedMs")
    }
    @Synchronized fun connecting(state: String) = event("CONNECT_SAMPLE ice=$state " + candidates.entries.joinToString(" ") { "${it.key}=${it.value}" })
    private var media = ""
    private var drop = ""
    @Synchronized fun drop(value:String) { drop=value }
    private val wifi = ArrayDeque<String>()
    @Synchronized fun wifi(value:String) { if(wifi.size==12)wifi.removeFirst();wifi.addLast("${(System.nanoTime()-start)/1_000_000}ms $value") }
    private val renderer = ArrayDeque<String>()
    @Synchronized fun renderer(value:String) { if(renderer.size==12)renderer.removeFirst();renderer.addLast("${(System.nanoTime()-start)/1_000_000}ms RENDERER ${value.substringAfter("Duration:").take(350)} source=EglRenderer") }
    private val samples = ArrayDeque<String>()
    @Synchronized fun sample(value:String) { if(samples.size==240)samples.removeFirst();samples.addLast("${(System.nanoTime()-start)/1_000_000}ms $value") }
    @Synchronized fun media(value:String) { media=value.take(900) }
    /** The latest "RTT · FPS · Mbps · size · path" line, empty before the first video stats. */
    @Synchronized fun lastMedia() = media.substringBefore('\n')
    private val candidates = linkedMapOf("host" to 0, "srflx" to 0, "relay" to 0, "other" to 0)
    private var ipv6 = 0

    @Synchronized fun event(code: String) {
        if (events.size == 48) events.removeFirst()
        events.addLast("${(System.nanoTime() - start) / 1_000_000}ms $code")
    }
    private val glitches = ArrayDeque<String>()
    private var glitchCount = 0
    /** Media glitches have their own bound so they never evict the connection timeline. */
    @Synchronized fun glitch(code: String) {
        glitchCount++
        if (glitches.size == 24) glitches.removeFirst()
        glitches.addLast("${(System.nanoTime() - start) / 1_000_000}ms $code")
    }
    private val trends = ArrayDeque<String>()
    /** One summary per interval, bounded to six hours, to show when a long session degrades. */
    @Synchronized fun trend(code: String) {
        if (trends.size == 72) trends.removeFirst()
        trends.addLast("${(System.nanoTime() - start) / 1_000_000}ms $code")
    }
    private var stall = ""
    /** Latest main-thread stall: code frames only, kept apart so later events cannot evict it. */
    @Synchronized fun stall(ms: Long, stack: String) {
        event("MAIN_STALL ${ms}ms")
        stall = "主线程卡住 ${ms}ms 时的调用栈：\n" + stack.take(3000)
    }
    @Synchronized fun candidate(sdp: String) {
        val found = Regex("(?:^|\\s)typ\\s+(host|srflx|relay)(?:\\s|$)").find(sdp)?.groupValues?.get(1) ?: "other"
        candidates[found] = candidates.getValue(found) + 1
        if (isIpv6(sdp)) ipv6++
    }
    @Synchronized fun snapshot(): String = buildString {
        appendLine("RDPPlus $version 连接诊断")
        appendLine(device); appendLine("网络：$network")
        appendLine("本机候选：" + candidates.entries.joinToString { "${it.key}=${it.value}" } + ", ipv6=$ipv6")
        if(media.isNotEmpty())appendLine(media)
        if(drop.isNotEmpty())appendLine(drop)
        wifi.forEach { appendLine(it) }
        renderer.forEach { appendLine(it) }
        samples.forEach { appendLine(it) }
        events.forEach { appendLine(it) }
        requests.forEach { appendLine(it) }
        if (trends.isNotEmpty()) { appendLine("长时趋势（每 5 分钟）："); trends.forEach { appendLine(it) } }
        if (stall.isNotEmpty()) appendLine(stall)
        if (glitchCount > 0) { appendLine("媒体波动 $glitchCount 次（最近 ${glitches.size} 条）："); glitches.forEach { appendLine(it) } }
        append("仅含状态与计数，不含连接链接、密钥或网络地址。")
    }
    fun description(stage: String, sdp: String) {
        val lines = sdp.lineSequence().filter { it.startsWith("a=candidate:") }.toList()
        event("$stage candidates=${lines.size} relay=${lines.count { it.contains(" typ relay") }} srflx=${lines.count { it.contains(" typ srflx") }} ipv6=${lines.count { isIpv6(it) }}")
    }
    companion object {
        /** Only the address family is kept; the address field itself is discarded. */
        fun isIpv6(candidate: String): Boolean = candidate.trim().split(Regex("\\s+")).getOrNull(4)?.contains(':') == true
        /**
         * Candidate-pair counts by check state, overall and for IPv6, so an IPv6 path that
         * failed its checks can be told apart from one that answered but lost the ranking.
         * Pairs only form within one address family, so the local candidate decides it.
         */
        fun pairSummary(pairs: List<Map<String, Any>>, candidates: Map<String, Map<String, Any>>): String {
            fun ipv6(pair: Map<String, Any>) = candidates[pair["localCandidateId"] as? String]?.let { (it["address"] ?: it["ip"]) as? String }?.contains(':') == true
            fun counts(list: List<Map<String, Any>>) = list.groupingBy { it["state"] as? String ?: "unknown" }.eachCount().entries.sortedBy { it.key }
                .joinToString(" ") { "${it.key}=${it.value}" }.ifEmpty { "none" }
            val v6 = pairs.filter(::ipv6)
            val answered = v6.count { ((it["responsesReceived"] as? Number)?.toLong() ?: 0) > 0 }
            return "pairs ${counts(pairs)}; ipv6 ${counts(v6)} answered=$answered"
        }
        /** Selected path label, e.g. 中继·UDP. TURN over TCP/TLS adds head-of-line blocking. */
        fun path(local: String?, remote: String?, relayProtocol: String?): String =
            if (local == "relay" || remote == "relay") "中继" + (relayProtocol?.takeIf { it.isNotEmpty() }?.let { "·" + it.uppercase(java.util.Locale.US) } ?: "")
            else "直连"
    }
}
