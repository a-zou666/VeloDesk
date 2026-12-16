package dev.rdpplus.client

/** Bounded diagnostic metadata, persisted off the calling thread. Never store links, SDP or credentials. */
class ConnectionDiagnostics(private val device: String, private val network: String, private val version: String = "unknown") {
    private val start = System.nanoTime()
    private var logDir: java.io.File? = null
    private var currentLogFile: java.io.File? = null
    // Accessed only by FILE_WRITER. A new day gets a fresh size allowance.
    private var fullLogFile: java.io.File? = null
    private val recent = ArrayDeque<String>()
    private var uploadSink: ((String) -> Unit)? = null
    internal fun deviceLabel(): String = device
    internal fun uploadContext(): String = DiagnosticPrivacy.label("version=$version network=$network")
    @Synchronized internal fun observeUploads(sink: (String) -> Unit): () -> Unit {
        check(uploadSink == null) { "A diagnostic upload session is already attached" }
        uploadSink = sink
        return { synchronized(this) { if (uploadSink === sink) uploadSink = null } }
    }
    @Synchronized fun attachLogDir(dir: java.io.File) {
        logDir = dir
        selectLogFile(java.util.Date())
    }
    private fun selectLogFile(now: java.util.Date): java.io.File? {
        val dir = logDir ?: return null
        val date = java.text.SimpleDateFormat("yyyyMMdd", java.util.Locale.US).format(now)
        val file = java.io.File(dir, "android-$date.log")
        if (currentLogFile == file) return file
        currentLogFile = file
        FILE_WRITER.execute {
            try {
                dir.mkdirs()
                val cutoff = java.text.SimpleDateFormat("yyyyMMdd", java.util.Locale.US).format(java.util.Calendar.getInstance().apply { time = now; add(java.util.Calendar.DAY_OF_YEAR, -7) }.time)
                dir.listFiles()?.filter { it.isFile && it.name.matches(Regex("android-\\d{8}\\.log")) && it.name.substring(8, 16) < cutoff }?.forEach { it.delete() }
            } catch (_: java.io.IOException) {} catch (_: SecurityException) {}
        }
        return file
    }
    private fun appendLineToFile(tagLine: String) {
        val now = java.util.Date()
        val file = selectLogFile(now) ?: return
        val timestamp = java.text.SimpleDateFormat("HH:mm:ss.SSS", java.util.Locale.US).format(now)
        val line = scrubSensitive(tagLine).lineSequence().joinToString("", transform = { "$timestamp $it\n" })
        FILE_WRITER.execute {
            try {
                if (fullLogFile == file) return@execute
                if (file.length() + line.toByteArray(Charsets.UTF_8).size > (2 shl 20)) { fullLogFile = file; return@execute }
                file.parentFile?.mkdirs()
                file.appendText(line, Charsets.UTF_8)
            } catch (_: java.io.IOException) {} catch (_: SecurityException) {}
        }
    }
    private fun rememberLine(line: String, persist: Boolean = true) {
        uploadSink?.invoke(line)
        if (recent.size == 240) recent.removeFirst()
        recent.addLast(scrubSensitive(line))
        if (persist) appendLineToFile(line)
    }
    @Synchronized fun recentLines(maxLines: Int = 120): List<String> = if (maxLines <= 0) emptyList() else recent.toList().takeLast(maxLines)
    @Synchronized fun logFilePath(): String? = currentLogFile?.absolutePath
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
        val line = scrubSensitive("HTTP method=$method path=$category $result elapsed_ms=$elapsedMs")
        requests.addLast(line)
        if (path.substringBefore('?') != "/v1/diag-log") uploadSink?.invoke(line)
    }
    @Synchronized fun connecting(state: String) = event("CONNECT_SAMPLE ice=$state " + candidates.entries.joinToString(" ") { "${it.key}=${it.value}" })
    private var media = ""
    private var drop = ""
    @Synchronized fun drop(value:String) { drop=scrubSensitive(value); rememberLine("${(System.nanoTime()-start)/1_000_000}ms DROP $value") }
    private val wifi = ArrayDeque<String>()
    @Synchronized fun wifi(value:String) { if(wifi.size==12)wifi.removeFirst();val line=scrubSensitive("${(System.nanoTime()-start)/1_000_000}ms WIFI $value");wifi.addLast(line);rememberLine(line) }
    private val renderer = ArrayDeque<String>()
    @Synchronized fun renderer(value:String) {
        if(renderer.size==12)renderer.removeFirst()
        val line = scrubSensitive("${(System.nanoTime()-start)/1_000_000}ms RENDERER ${value.substringAfter("Duration:").take(350)} source=EglRenderer")
        renderer.addLast(line); uploadSink?.invoke(line)
    }
    private val samples = ArrayDeque<String>()
    private var qualityFloor = ""
    @Synchronized fun sample(value:String) {
        if(samples.size==240)samples.removeFirst()
        val line=scrubSensitive("${(System.nanoTime()-start)/1_000_000}ms $value")
        samples.addLast(line);rememberLine(line)
        val floorSummary = parseQualityFloor(value)
        if (floorSummary != null) qualityFloor = floorSummary
        else if (value.startsWith("RDPT_SAMPLE "))
            qualityFloor = "主机样本未上报编码尺寸下限字段，无法判定是否触底"
    }
    @Synchronized fun media(value:String) {
        media=scrubSensitive(value.take(900))
        val timelineValue = value.replace('\n', ' ').replace(Regex("\\s+"), " ").trim().take(700)
        rememberLine("${(System.nanoTime()-start)/1_000_000}ms MEDIA $timelineValue", persist = false)
    }
    /** The latest "RTT · FPS · Mbps · size · path" line, empty before the first video stats. */
    @Synchronized fun lastMedia() = media.substringBefore('\n')
    private val candidates = linkedMapOf("host" to 0, "srflx" to 0, "relay" to 0, "other" to 0)
    private var ipv6 = 0
    private var selectedVideo = ""
    private var playbackStall = ""

    @Synchronized fun event(code: String) {
        if (events.size == 48) events.removeFirst()
        val line=scrubSensitive("${(System.nanoTime() - start) / 1_000_000}ms $code")
        events.addLast(line);rememberLine(line)
        updateExperience(code)
    }
    private val glitches = ArrayDeque<String>()
    private var glitchCount = 0
    /** Media glitches have their own bound so they never evict the connection timeline. */
    @Synchronized fun glitch(code: String) {
        glitchCount++
        if (glitches.size == 24) glitches.removeFirst()
        val line=scrubSensitive("${(System.nanoTime() - start) / 1_000_000}ms $code")
        glitches.addLast(line);rememberLine(line)
    }
    private val trends = ArrayDeque<String>()
    /** One summary per interval, bounded to six hours, to show when a long session degrades. */
    @Synchronized fun trend(code: String) {
        if (trends.size == 72) trends.removeFirst()
        val line = scrubSensitive("${(System.nanoTime() - start) / 1_000_000}ms $code")
        trends.addLast(line); uploadSink?.invoke(line)
    }
    private var stall = ""
    /** Latest main-thread stall: code frames only, kept apart so later events cannot evict it. */
    @Synchronized fun stall(ms: Long, stack: String) {
        event("MAIN_STALL ${ms}ms")
        stall = scrubSensitive("主线程卡住 ${ms}ms 时的调用栈：\n" + stack.take(3000))
    }
    @Synchronized fun candidate(sdp: String) {
        val found = Regex("(?:^|\\s)typ\\s+(host|srflx|relay)(?:\\s|$)").find(sdp)?.groupValues?.get(1) ?: "other"
        candidates[found] = candidates.getValue(found) + 1
        if (isIpv6(sdp)) ipv6++
    }
    @Synchronized fun snapshot(): String = buildString {
        appendLine("VeloDesk ${scrubSensitive(version)} 连接诊断")
        appendLine(scrubSensitive(device)); appendLine("网络：${scrubSensitive(network)}")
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
        if (selectedVideo.isNotEmpty() || playbackStall.isNotEmpty() || qualityFloor.isNotEmpty()) {
            appendLine("媒体体验结果：")
            if (selectedVideo.isNotEmpty()) appendLine("视频载体：$selectedVideo")
            if (playbackStall.isNotEmpty()) appendLine("画面停滞：$playbackStall")
            if (qualityFloor.isNotEmpty()) appendLine("画质下限：$qualityFloor")
        }
        if (glitchCount > 0) { appendLine("媒体波动 $glitchCount 次（最近 ${glitches.size} 条）："); glitches.forEach { appendLine(it) } }
        val timeline = recent.filter(::isTimelineEntry).takeLast(120)
        if (timeline.isNotEmpty()) {
            appendLine("最近媒体与网络时间线（按发生顺序）：")
            timeline.forEach { appendLine(it) }
        }
        append("仅含状态与计数，不含连接链接、密钥或网络地址。")
        logFilePath()?.let { appendLine(); append("本地日志文件：${java.io.File(it).name}") }
    }
    private fun isTimelineEntry(line: String): Boolean {
        val detail = line.substringAfter("ms ", "")
        return detail.startsWith("MEDIA ") || detail.startsWith("MEDIA_SAMPLE ") ||
            detail.startsWith("MEDIA_GLITCH ") || detail.startsWith("RDPT_") ||
            detail.startsWith("ANOMALY_") || detail.startsWith("BUFFER_") ||
            detail.startsWith("MAIN_STALL ") || detail.startsWith("NET ") ||
            detail.startsWith("WIFI ") || detail.startsWith("DROP ") ||
            detail.startsWith("ICE ") || detail.startsWith("FIRST_PATH ") ||
            detail.startsWith("PEER ") || detail.startsWith("PEER_DISPOSE_") ||
            detail.startsWith("VIDEO_SELECTED ") || detail.startsWith("COMPATIBILITY_") ||
            detail.startsWith("VIDEO_RECOVERY ")
    }

    private fun updateExperience(code: String) {
        if (code.startsWith("VIDEO_SELECTED ")) {
            selectedVideo = when (field(code, "carrier")) {
                "rdpt" -> "抗丢包视频"
                "webrtc" -> "兼容视频"
                else -> "已选择"
            }
            playbackStall = ""
        }
        if (code.startsWith("RDPT_SESSION_FAILED ")) {
            playbackStall = when (field(code, "reason")) {
                "client_stall", "silent", "host_silent" -> "画面或数据持续停滞"
                "severe_loss" -> "持续丢包且画面无进展"
                "no_video" -> "连接后未收到可播放画面"
                else -> "媒体进展中断"
            }
        }
    }

    private fun parseQualityFloor(value: String): String? {
        val current = resolutionField(value, "size") ?: return null
        val minimum = resolutionField(value, "min_res") ?: return null
        val atFloor = booleanField(value, "floor_hit") ?: return null
        val pressure = booleanField(value, "floor_pressure") ?: return null
        val floor = resolutionField(value, "floor_res")
        return "最近观测编码 ${current.first}×${current.second}，配置下限 ${minimum.first}×${minimum.second}" +
            (floor?.let { "，预算适配下限 ${it.first}×${it.second}" } ?: "") +
            "，已触达下限=${if (atFloor) "是" else "否"}，预算低于下限=${if (pressure) "是" else "否"}"
    }

    private fun resolutionField(value: String, name: String): Pair<Int, Int>? {
        val raw = field(value, name) ?: return null
        val match = Regex("^(\\d{2,5})x(\\d{2,5})$").matchEntire(raw) ?: return null
        val width = match.groupValues[1].toIntOrNull() ?: return null
        val height = match.groupValues[2].toIntOrNull() ?: return null
        return if (width in 2..16384 && height in 2..16384) width to height else null
    }

    private fun booleanField(value: String, name: String): Boolean? = when (field(value, name)) {
        "yes" -> true
        "no" -> false
        else -> null
    }

    private fun field(value: String, name: String): String? =
        Regex("(?:^|\\s)${Regex.escape(name)}=([^\\s]+)").find(value)?.groupValues?.get(1)

    fun description(stage: String, sdp: String) {
        val lines = sdp.lineSequence().filter { it.startsWith("a=candidate:") }.toList()
        event("$stage candidates=${lines.size} relay=${lines.count { it.contains(" typ relay") }} srflx=${lines.count { it.contains(" typ srflx") }} ipv6=${lines.count { isIpv6(it) }}")
    }
    companion object {
        private val FILE_WRITER = java.util.concurrent.Executors.newSingleThreadExecutor { task -> Thread(task, "diagnostics-log").apply { isDaemon = true } }
        private val IPV4 = Regex("(?<![0-9A-Za-z])(?:[0-9]{1,3}\\.){3}[0-9]{1,3}(?![0-9A-Za-z])")
        private val IPV6 = Regex("(?i)(?<![0-9a-f:])(?:[0-9a-f]{0,4}:){2,7}[0-9a-f]{0,4}(?![0-9a-f:])")
        private val PRIVATE_FIELD = Regex("(?i)\\b(password|passwd|token|secret|credential|authorization|api[_-]?key|key|pwd|ufrag|room|ssid|bssid|session(?:_?id)?|peer(?:_?id)?|candidate(?:_?id)?|username)\\b\\s*([=:])\\s*(\\\"[^\\\"]*\\\"|'[^']*'|[^\\s,;]+)")
        private fun scrubSensitive(line: String): String = IPV6.replace(
            IPV4.replace(PRIVATE_FIELD.replace(line) { "${it.groupValues[1]}${it.groupValues[2]}[redacted]" }, "x.x.x.x"), "x:x")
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
        /** Selected path label for the server relay transport. */
        fun path(local: String?, remote: String?, relayProtocol: String?): String =
            if (local == "relay" || remote == "relay") "中继" + (relayProtocol?.takeIf { it.isNotEmpty() }?.let { "·" + it.uppercase(java.util.Locale.US) } ?: "")
            else "中继状态待确认"
    }
}
