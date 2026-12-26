package dev.rdpplus.client

import java.time.Instant
import java.util.concurrent.CompletableFuture
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean
import java.io.ByteArrayOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import android.content.Context
import java.net.URL
import java.net.URLEncoder
import java.security.SecureRandom
import java.security.cert.X509Certificate
import javax.net.ssl.*

/** Only connection metadata may cross the diagnostic upload boundary. */
internal object DiagnosticPrivacy {
    private val permitted = Regex("""^(?:RDPT_[A-Z_]+|MEDIA(?:_[A-Z_]+)?|DROP|WIFI|NET(?:_[A-Z_]+)?|ICE(?:_[A-Z_]+)?|PEER(?:_[A-Z_]+)?|CONNECT(?:_[A-Z_]+)?|SIGNAL(?:ING|_[A-Z_]+)?|GATHERING|MODE|VIDEO(?:_[A-Z_]+)?|AUTO_RECONNECT(?:_[A-Z_]+)?|CLOSE(?:_[A-Z_]+)?|END_REASON|INPUT_CONGESTED|INPUT_PATH_CLOSED|HEARTBEAT_STALL|MAIN_STALL(?:_[A-Z_]+)?|NETWORK_CAP|SESSION_(?:OPEN|FAILURE|CLOSED)|HTTP|TREND|ANOMALY_[A-Z_]+|RENDERER|AUDIO_[A-Z_]+|DISPLAY(?:_[A-Z_]+)?|DIAGNOSTICS_[A-Z_]+)(?:\s|$)""")
    private val url = Regex("""(?i)(?:https?|rdpplus)://[^\s]+""")
    private val mac = Regex("""(?i)(?<![0-9a-f])(?:[0-9a-f]{2}[:-]){5}[0-9a-f]{2}(?![0-9a-f])""")
    private val privateField = Regex("""(?i)\b(password|passwd|token|secret|credential|authorization|api[_-]?key|key|pwd|ufrag|room|ssid|bssid|session(?:_?id)?|peer(?:_?id)?|candidate(?:_?id)?|username|text|clipboard|payload|sdp|link|url|mac|address|ip)\b\s*([=:])\s*("[^"]*"|'[^']*'|[^\s,;]+)""")
    private val ipv4 = Regex("""(?<![0-9A-Za-z])(?:[0-9]{1,3}\.){3}[0-9]{1,3}(?![0-9A-Za-z])""")
    private val ipv6 = Regex("""(?i)(?<![0-9a-f:])(?:[0-9a-f]{0,4}:){2,7}[0-9a-f]{0,4}(?![0-9a-f:])""")
    private val controls = Regex("""[\p{Cntrl}\u2028\u2029]+""")
    private val negotiation = Regex("""^(?:LOCAL_OFFER|REMOTE_ANSWER|OFFER_HTTP|ANSWER_HTTP|CANDIDATE_COLLECTION_TIMEOUT|COMPATIBILITY_[A-Z_]+|SESSION_TAKEOVER)(?:\s|$)""")
    private fun bounded(value: String, points: Int): String = value.substring(0, value.offsetByCodePoints(0, minOf(points, value.codePointCount(0, value.length))))
    fun label(raw: String): String = bounded(controls.replace(scrub(raw), " "), 80)
    private fun scrub(raw: String): String = ipv6.replace(ipv4.replace(mac.replace(
        privateField.replace(url.replace(raw, "[redacted]")) { "${it.groupValues[1]}${it.groupValues[2]}[redacted]" }, "[redacted]"), "x.x.x.x"), "x:x")
    fun line(raw: String): String? {
        val detail = raw.replace(Regex("""^\d+ms\s+"""), "").trim()
        if (!permitted.containsMatchIn(detail) && !negotiation.containsMatchIn(detail)) return null
        // SDP and input payloads have no place in telemetry, even inside an error.
        if (Regex("""(?i)(?:a=candidate:|a=ice-|a=fingerprint:|m=video|m=audio|v=0(?:\s|$))""").containsMatchIn(detail))
            return detail.substringBefore(' ') + " detail=[redacted]"
        return bounded(controls.replace(scrub(raw), " "), 400)
    }
    fun urgent(line: String): Boolean = Regex("(?:SESSION_FAILURE|END_REASON|RDPT_(?:STOP|GIVE_UP|SESSION_FAILED)|CONNECT_TIMEOUT|MEDIA_GLITCH|ANOMALY_|MAIN_STALL|AUTO_RECONNECT|CLOSE|ICE FAILED)").containsMatchIn(line)
}

internal data class DiagnosticEvent(val seq: Long, val at: String, val line: String)
internal data class DiagnosticBatch(val events: List<DiagnosticEvent>, val json: String)

internal fun gzipIfSmaller(utf8Bytes: ByteArray): Pair<ByteArray, Boolean> {
    if (utf8Bytes.size < 256) return utf8Bytes to false
    val output = ByteArrayOutputStream()
    java.util.zip.GZIPOutputStream(output).use { it.write(utf8Bytes) }
    val compressed = output.toByteArray()
    return if (compressed.size < utf8Bytes.size) compressed to true else utf8Bytes to false
}

/** A failed batch stays at the head and is retried with the same sequence numbers. */
internal class DiagnosticUploadQueue(
    private val device: String, private val deviceName: String, val session: String = UUID.randomUUID().toString(),
    private val capacity: Int = 1024,
    private val storage: File? = null,
    private val storageFailure: (String) -> Unit = {}
) {
    private val pending = ArrayDeque<DiagnosticEvent>()
    private var sequence = 0L
    private var dropped = 0L
    private var droppedAtMs = 0L
    private var droppedSeq = 0L
    private var lastBatchIncludedDropped = false
    private var generation = 0L
    private var persistenceScheduled = false
    internal fun storagePath(): String? = storage?.absolutePath
    init { require(capacity >= 2) }
    @Synchronized fun offer(raw: String, atMs: Long): Boolean {
        val line = DiagnosticPrivacy.line(raw) ?: return false
        if (pending.size >= capacity) {
            pending.removeFirst(); dropped++; droppedAtMs = atMs
            if (droppedSeq == 0L) droppedSeq = ++sequence
        }
        val at = Instant.ofEpochMilli(atMs).toString()
        pending.addLast(DiagnosticEvent(++sequence, at, line))
        changed()
        return true
    }
    @Synchronized fun batch(maxEvents: Int = MAX_BATCH_EVENTS): DiagnosticBatch? {
        if (pending.isEmpty() && dropped == 0L) return null
        val selected = ArrayList<DiagnosticEvent>()
        var json = ""
        val summary = if (dropped > 0) DiagnosticEvent(droppedSeq, Instant.ofEpochMilli(droppedAtMs).toString(), "DIAGNOSTICS_DROPPED count=$dropped reason=queue_full") else null
        val eventLimit = maxEvents.coerceAtLeast(1)
        // Real queued records take precedence; append the summary only when the
        // batch has a slot. This preserves the ring buffer's latest real records.
        val realEvents = pending.toList().take(eventLimit)
        val candidates = (realEvents + if (pending.size < capacity && realEvents.size < eventLimit) listOfNotNull(summary) else emptyList()).sortedBy { it.seq }
        lastBatchIncludedDropped = false
        for (event in candidates) {
            if (selected.size >= eventLimit) break
            val candidate = selected + event
            val encoded = encode(candidate)
            if (encoded.toByteArray(Charsets.UTF_8).size > 48 * 1024) break
            selected.add(event); json = encoded
            if (event === summary) lastBatchIncludedDropped = true
        }
        check(selected.isNotEmpty()) { "A diagnostic event exceeds the request size budget" }
        return DiagnosticBatch(selected, json)
    }
    @Synchronized fun acknowledge(lastSeq: Long) {
        val before = pending.size
        while (pending.isNotEmpty() && pending.first().seq <= lastSeq) pending.removeFirst()
        if (dropped > 0 && lastBatchIncludedDropped && droppedSeq <= lastSeq) { dropped = 0; droppedSeq = 0L }
        lastBatchIncludedDropped = false
        if (before != pending.size || dropped == 0L) changed()
    }
    @Synchronized fun size(): Int = pending.size + if (dropped > 0) 1 else 0
    @Synchronized fun discard(): Int {
        val count = pending.size.toLong() + dropped
        pending.clear(); dropped = 0; droppedSeq = 0L; changed()
        return count.coerceAtMost(Int.MAX_VALUE.toLong()).toInt()
    }
    private fun changed() {
        generation++
        if (storage == null || persistenceScheduled) return
        persistenceScheduled = true
        WRITER.execute(::persist)
    }
    private fun persist() {
        val target = storage ?: return
        try {
            val directory = requireNotNull(target.absoluteFile.parentFile) { "Diagnostic queue requires a parent directory" }
            while (true) {
                val (version, bytes) = synchronized(this) { generation to stateBytes() }
                Files.createDirectories(directory.toPath())
                if (bytes == null) Files.deleteIfExists(target.toPath())
                else {
                    val temporary = File(directory, target.name + ".tmp")
                    FileOutputStream(temporary).use { output -> output.write(bytes); output.fd.sync() }
                    try { Files.move(temporary.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING) }
                    catch (_: AtomicMoveNotSupportedException) { Files.move(temporary.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING) }
                }
                synchronized(this) {
                    if (generation == version) { persistenceScheduled = false; return }
                }
            }
        } catch (error: Exception) {
            storageFailure("DIAGNOSTICS_STORAGE_ERROR type=" + error.javaClass.simpleName)
            WRITER.schedule(::persist, 1000L, TimeUnit.MILLISECONDS)
        }
    }
    private fun stateBytes(): ByteArray? {
        if (pending.isEmpty() && dropped == 0L) return null
        val bytes = ByteArrayOutputStream()
        DataOutputStream(bytes).use { output ->
            output.writeInt(2); output.writeUTF(device); output.writeUTF(DiagnosticPrivacy.label(deviceName)); output.writeUTF(session)
            output.writeLong(sequence); output.writeLong(dropped); output.writeLong(droppedAtMs); output.writeLong(droppedSeq); output.writeInt(pending.size)
            pending.forEach { event -> output.writeLong(event.seq); output.writeUTF(event.at); output.writeUTF(event.line) }
        }
        return bytes.toByteArray()
    }
    private fun encode(events: List<DiagnosticEvent>): String = buildString {
        append("{\"source\":\"android\",\"device\":"); append(quote(device))
        append(",\"device_name\":"); append(quote(DiagnosticPrivacy.label(deviceName)))
        append(",\"session\":"); append(quote(session)); append(",\"events\":[")
        events.forEachIndexed { index, event ->
            if (index > 0) append(',')
            append("{\"seq\":${event.seq},\"at\":${quote(event.at)},\"line\":${quote(event.line)}}")
        }
        append("]}")
    }
    private fun quote(value: String): String = buildString {
        append('\"')
        value.forEach { c -> when (c) {
            '\"' -> append("\\\""); '\\' -> append("\\\\"); '\n' -> append("\\n"); '\r' -> append("\\r"); '\t' -> append("\\t")
            else -> if (c < ' ') append("\\u%04x".format(c.code)) else append(c)
        } }
        append('\"')
    }
    companion object {
    internal const val MAX_BATCH_EVENTS = 120
    private val WRITER = Executors.newSingleThreadScheduledExecutor { task -> Thread(task, "diagnostics-store").apply { isDaemon = true } }
        internal fun awaitPersistence(timeoutMs: Long = 5000L) { WRITER.submit {}.get(timeoutMs, TimeUnit.MILLISECONDS) }
        internal fun restore(file: File, failure: (String) -> Unit): DiagnosticUploadQueue {
            require(file.length() in 1..2_097_152) { "Invalid diagnostic queue size" }
            DataInputStream(file.inputStream().buffered()).use { input ->
                val formatVersion = input.readInt()
                require(formatVersion == 1 || formatVersion == 2) { "Unsupported diagnostic queue format" }
                val device = input.readUTF(); val name = input.readUTF(); val session = input.readUTF()
                require(UUID.fromString(device).toString() == device && UUID.fromString(session).toString() == session)
                require(file.name == session + ".queue")
                val queue = DiagnosticUploadQueue(device, name, session, storage = file, storageFailure = failure)
                queue.sequence = input.readLong(); queue.dropped = input.readLong(); queue.droppedAtMs = input.readLong()
                queue.droppedSeq = if (formatVersion == 2) input.readLong() else if (queue.dropped > 0) ++queue.sequence else 0L
                val count = input.readInt()
                require(queue.sequence >= 0 && queue.dropped >= 0 && count in 0..1024)
                require((queue.dropped == 0L && queue.droppedSeq == 0L) || (queue.dropped > 0 && queue.droppedSeq in 1..queue.sequence))
                repeat(count) {
                    val event = DiagnosticEvent(input.readLong(), input.readUTF(), input.readUTF())
                    require(event.seq > (queue.pending.lastOrNull()?.seq ?: 0L) && event.seq <= queue.sequence)
                    Instant.parse(event.at)
                    require(DiagnosticPrivacy.line(event.line) == event.line) { "Unsafe diagnostic queue content" }
                    queue.pending.addLast(event)
                }
                require(input.read() == -1) { "Unexpected diagnostic queue data" }
                return queue
            }
        }
    }
}

/** A destination binds both certificate trust and the local spool to one HTTPS authority. */
internal class DiagnosticDestination(server: String, pin: String) {
    private val url = java.net.URI(server.trimEnd('/'))
    private val fingerprint = pin.lowercase(java.util.Locale.ROOT)
    init {
        require(url.scheme == "https" && url.host != null && url.userInfo == null &&
            url.query == null && url.fragment == null && url.path.isNullOrEmpty() &&
            (url.port == -1 || url.port in 1..65535)) { "服务器地址不正确" }
        require(fingerprint.matches(Regex("[a-f0-9]{64}"))) { "缺少或无效的服务器证书指纹" }
    }
    private val authority = url.host.lowercase(java.util.Locale.ROOT) + ":" + (if (url.port == -1) 443 else url.port)
    val scope = java.security.MessageDigest.getInstance("SHA-256")
        .digest("$authority|$fingerprint".toByteArray(Charsets.UTF_8)).joinToString("") { "%02x".format(it) }

    fun directory(filesDir: File) = File(File(filesDir, "diagnostic-outbox"), scope)

    fun matches(server: String, pin: String): Boolean =
        fingerprint.equals(pin, ignoreCase = true) && url.toString().equals(server.trimEnd('/'), ignoreCase = true)
}

/** A path belongs to exactly one uploader until its last acknowledgement is persisted.
 * Never run queue callbacks, read queue contents or perform HTTP under this monitor. */
internal object DiagnosticSpool {
    private val owners = mutableMapOf<String, DiagnosticUploadQueue>()

    fun current(directory: File, device: String, name: String, failure: (String) -> Unit): DiagnosticUploadQueue {
        val session = UUID.randomUUID().toString()
        val file = File(directory, "$session.queue")
        return DiagnosticUploadQueue(device, name, session, storage = file, storageFailure = failure).also { reserve(it) }
    }

    @Synchronized private fun reserve(owner: DiagnosticUploadQueue) {
        val path = owner.storagePath() ?: return
        check(path !in owners || owners[path] === owner)
        owners[path] = owner
    }

    fun claim(directory: File, owner: DiagnosticUploadQueue): List<File> {
        if (!directory.exists()) return emptyList()
        val files = directory.listFiles { file -> file.extension == "queue" } ?: throw IOException("无法读取日志目录")
        val claimed = synchronized(this) {
            files.filter { it.absolutePath !in owners }.onEach { owners[it.absolutePath] = owner }
        }
        // A previous owner may have drained a file between listing it and claiming it.
        return claimed.filter { Files.isRegularFile(it.toPath(), java.nio.file.LinkOption.NOFOLLOW_LINKS) }
    }

    @Synchronized fun release(owner: DiagnosticUploadQueue) {
        owners.entries.removeAll { it.value === owner }
    }

    fun restore(directory: File, current: DiagnosticUploadQueue, failure: (String) -> Unit): List<DiagnosticUploadQueue> {
        val queues = mutableListOf<DiagnosticUploadQueue>()
        for (file in claim(directory, current).sortedBy { it.lastModified() }) {
            try { queues.add(DiagnosticUploadQueue.restore(file, failure)) }
            catch (error: Exception) {
                failure("DIAGNOSTICS_RESTORE_ERROR type=" + error.javaClass.simpleName)
                if (!file.delete()) throw IllegalStateException("Could not remove invalid diagnostic queue", error)
            }
        }
        queues.add(current)
        while (queues.size > 8) {
            val count = queues.removeAt(0).discard()
            current.offer("DIAGNOSTICS_DROPPED count=$count reason=spool_limit", System.currentTimeMillis())
        }
        return queues
    }
}

/** One worker serializes requests, including retries, without blocking video or the UI. */
internal class DiagnosticUploader(
    private val queue: DiagnosticUploadQueue,
    private val send: (String) -> Pair<Int, String>,
    private val failure: (String) -> Unit,
    private val intervalMs: Long = 5000L,
    private val retryBaseMs: Long = 1000L,
    private val historyDirectory: File? = null,
    private val onPendingRemaining: () -> Unit = {},
    /** Routine samples stay local unless explicitly enabled. Urgent failures still upload. */
    private val routineUploads: Boolean = true
) {
    private val executor = Executors.newSingleThreadScheduledExecutor { task -> Thread(task, "diagnostics-upload").apply { isDaemon = true } }
    private val lock = Any()
    private var scheduled: ScheduledFuture<*>? = null
    private var due = Long.MAX_VALUE
    private var retryAt = 0L
    private var failures = 0
    @Volatile private var closingAt = Long.MAX_VALUE
    private var finishing = false
    private val completion = CompletableFuture<Boolean>()
    private var queues: List<DiagnosticUploadQueue>? = null
    private var retryBatch: Pair<DiagnosticUploadQueue, DiagnosticBatch>? = null
    // Only the upload worker loads history. The UI never has to enter the spool monitor.
    private fun pendingQueues(): List<DiagnosticUploadQueue> = queues ?:
        (historyDirectory?.let { DiagnosticSpool.restore(it, queue, failure) } ?: listOf(queue)).also { queues = it }
    private fun pendingCount(): Int = (queues ?: listOf(queue)).sumOf { it.size() }
    private fun now() = System.nanoTime() / 1_000_000L
    fun offer(line: String, atMs: Long = System.currentTimeMillis()) {
        synchronized(lock) {
            if (completion.isDone || finishing || closingAt != Long.MAX_VALUE) return
            if (!routineUploads && !DiagnosticPrivacy.urgent(line)) return
            queue.offer(line, atMs)
            scheduleLocked(if (DiagnosticPrivacy.urgent(line)) 0 else intervalMs)
        }
    }
    fun flush() { synchronized(lock) { scheduleLocked(0) } }
    fun close(flushMs: Long = 15_000L): CompletableFuture<Boolean> = synchronized(lock) {
        if (closingAt == Long.MAX_VALUE) closingAt = now() + flushMs
        scheduleLocked(0); completion
    }
    private fun scheduleLocked(delay: Long) {
        if (completion.isDone || finishing) return
        val target = minOf(closingAt, maxOf(now() + delay, retryAt))
        if (scheduled != null && due <= target) return
        scheduled?.cancel(false); due = target
        scheduled = executor.schedule(::upload, maxOf(0, target - now()), TimeUnit.MILLISECONDS)
    }
    private fun finish(success: Boolean) {
        synchronized(lock) {
            if (completion.isDone || finishing) return
            finishing = true; scheduled?.cancel(false); scheduled = null
        }
        try { DiagnosticUploadQueue.awaitPersistence() }
        catch (error: Exception) { failure("DIAGNOSTICS_STORAGE_WAIT_ERROR type=" + error.javaClass.simpleName) }
        val remaining = pendingCount()
        DiagnosticSpool.release(queue)
        executor.shutdown()
        completion.complete(success)
        if (!success && remaining > 0) onPendingRemaining()
    }
    private fun upload() {
        try { uploadNext() }
        catch (error: Exception) {
            failure("DIAGNOSTICS_WORKER_ERROR type=" + error.javaClass.simpleName)
            finish(false)
        }
    }
    private fun uploadNext() {
        synchronized(lock) {
            scheduled = null; due = Long.MAX_VALUE
            if (now() < retryAt && now() < closingAt) { scheduleLocked(0); return }
        }
        if (now() >= closingAt) { failure("DIAGNOSTICS_UPLOAD_INCOMPLETE pending=" + pendingCount()); finish(false); return }
        val selected = retryBatch ?: pendingQueues().firstOrNull { it.size() > 0 }?.let { selectedQueue -> selectedQueue.batch()?.let { selectedQueue to it } }
        if (selected == null) {
            if (synchronized(lock) { closingAt != Long.MAX_VALUE && pendingCount() == 0 }) finish(true)
            return
        }
        val (selectedQueue, batch) = selected
        val succeeded = try {
            val (status, response) = send(batch.json)
            val acknowledged = acknowledgedThrough(response)
            when {
                status != 200 -> { failure("DIAGNOSTICS_UPLOAD_HTTP status=$status"); false }
                acknowledged == null || acknowledged < batch.events.last().seq -> { failure("DIAGNOSTICS_UPLOAD_ACK_INVALID"); false }
                else -> true
            }
        } catch (error: Exception) { failure("DIAGNOSTICS_UPLOAD_ERROR type=${error.javaClass.simpleName}"); false }
        var drained = false
        synchronized(lock) {
            if (succeeded) {
                retryBatch = null
                selectedQueue.acknowledge(batch.events.last().seq); failures = 0; retryAt = 0
                drained = closingAt != Long.MAX_VALUE && pendingCount() == 0
            } else {
                retryBatch = selected
                failures = (failures + 1).coerceAtMost(6)
                retryAt = now() + minOf(30_000L, retryBaseMs * (1L shl (failures - 1)))
            }
            if (!drained && (pendingCount() > 0 || closingAt != Long.MAX_VALUE)) scheduleLocked(if (succeeded && closingAt != Long.MAX_VALUE) 0 else intervalMs)
        }
        if (drained) finish(true)
    }
    companion object {
        internal fun acknowledgedThrough(json: String): Long? =
            Regex("""^\s*\{\s*"acceptedThrough"\s*:\s*(\d+)\s*\}\s*$""").matchEntire(json)?.groupValues?.get(1)?.toLongOrNull()
    }
}

data class ManualUploadResult(val ok: Boolean, val uploadedCount: Int, val message: String)

/** Synchronous by design; callers should invoke this from a worker thread. */
object ManualDiagnosticUpload {
    private val uploading = AtomicBoolean(false)
    fun uploadNow(context: Context, serverUrl: String, pin: String, roomCapability: String? = null,
                  room: String? = null, deviceName: String? = null, currentSnapshot: String? = null): ManualUploadResult {
        val destination = DiagnosticDestination(serverUrl, pin)
        val profile = DeviceAccount(context).read()
        val config = profile.optJSONObject("config")
        val matches = config != null && destination.matches(config.optString("server"), config.optString("pin"))
        val account = if (matches) profile.optString("token").takeIf { it.isNotBlank() } else null
        val directory = destination.directory(context.filesDir)
        val result = uploadDirectory(directory, serverUrl, pin, roomCapability, room, account,
            DiagnosticDevice.id(context), deviceName, currentSnapshot) { json, auth, targetRoom, base ->
            sendHttps(json, auth, targetRoom, base, pin)
        }
        if (!result.ok && result.message.contains("后台补传")) DiagnosticUploadJobService.schedule(context)
        return result
    }

    /** File-backed, single-destination store with a caller-supplied transport. Android's
     * shared filesDir must go through uploadNow for profile verification and scope selection. */
    internal fun upload(filesDir: File, serverUrl: String, pin: String, roomCapability: String?, room: String?,
                        loginToken: String?, deviceId: String?, deviceName: String?, currentSnapshot: String?,
                        send: (String, String?, String?, String) -> Pair<Int, String>): ManualUploadResult =
        uploadDirectory(File(filesDir, "diagnostic-outbox"), serverUrl, pin, roomCapability, room,
            loginToken, deviceId, deviceName, currentSnapshot, send)

    internal fun uploadDirectory(directory: File, serverUrl: String, pin: String, roomCapability: String?, room: String?,
                        loginToken: String?, deviceId: String?, deviceName: String?, currentSnapshot: String?,
                        send: (String, String?, String?, String) -> Pair<Int, String>): ManualUploadResult {
        if (!pin.matches(Regex("[a-fA-F0-9]{64}"))) return ManualUploadResult(false, 0, "缺少或无效的服务器证书指纹")
        val account = loginToken?.takeIf { it.isNotBlank() }
        val capability = roomCapability?.takeIf { it.isNotBlank() && !room.isNullOrBlank() }
        if (capability == null && account == null) return ManualUploadResult(false, 0, "请先登录账号或连接服务器")
        if (!uploading.compareAndSet(false, true)) return ManualUploadResult(false, 0, "正在上传日志，请稍候")
        var count = 0
        val device = deviceId ?: UUID.randomUUID().toString()
        val name = deviceName ?: "Android"
        val failure: (String) -> Unit = { android.util.Log.w("VeloDeskDiagnostics", it) }
        val snapshot = DiagnosticSpool.current(directory, device, name, failure)
        try {
            val files = DiagnosticSpool.claim(directory, snapshot).sortedBy { it.lastModified() }
            currentSnapshot.orEmpty().lineSequence().take(10000).forEach { snapshot.offer(it, System.currentTimeMillis()) }
            // Restore one queue at a time. Only file ownership spans retries and network I/O.
            val queues = files.asSequence().map { file ->
                try { DiagnosticUploadQueue.restore(file, failure) }
                catch (error: Exception) {
                    if (!file.delete()) throw IOException("无法删除损坏的日志队列", error)
                    DiagnosticUploadQueue(device, name).apply {
                        offer("DIAGNOSTICS_CORRUPT_SKIPPED reason=${error.javaClass.simpleName}", System.currentTimeMillis())
                    }
                }
            } + sequenceOf(snapshot)
            for (queue in queues) while (queue.size() > 0) {
                val batch = queue.batch() ?: break
                var response = capability?.let { sendWithRetry(batch.json, it, room, serverUrl, send) }
                if (response == null || response.first == 401 || response.first == 403) {
                    if (account == null) return ManualUploadResult(false, count, "请先登录账号或连接服务器")
                    response = sendWithRetry(batch.json, account, null, serverUrl, send)
                }
                val (status, body) = response
                if (status !in 200..299) {
                    val message = when (status) {
                        429 -> "服务器请求过于频繁（HTTP 429），已加入后台补传队列"
                        in 500..599 -> "服务器暂不可用（HTTP $status），已加入后台补传队列"
                        401, 403 -> "登录已过期，请重新登录"
                        else -> "上传失败（HTTP $status）"
                    }
                    return ManualUploadResult(false, count, message)
                }
                val ack = DiagnosticUploader.acknowledgedThrough(body)
                if (ack == null || ack < batch.events.last().seq) return ManualUploadResult(false, count, "上传失败（服务器确认无效）")
                count += batch.events.size
                queue.acknowledge(batch.events.last().seq)
            }
            return ManualUploadResult(true, count, "已上传 $count 条日志")
        } catch (error: Exception) {
            val message = if (error is IOException) "上传失败，已加入后台补传队列" else "上传失败（${error.javaClass.simpleName}）"
            return ManualUploadResult(false, count, message)
        } finally {
            try { DiagnosticUploadQueue.awaitPersistence() }
            finally {
                DiagnosticSpool.release(snapshot)
                uploading.set(false)
            }
        }
    }

    private fun sendWithRetry(json: String, auth: String, room: String?, serverUrl: String,
                              send: (String, String?, String?, String) -> Pair<Int, String>): Pair<Int, String> {
        var last: Pair<Int, String> = 599 to ""
        repeat(3) { attempt ->
            try {
                last = send(json, auth, room, serverUrl)
                if (last.first !in 500..599 && last.first != 429) return last
            } catch (error: IOException) { if (attempt == 2) throw error }
            if (attempt < 2) Thread.sleep(if (attempt == 0) 400L else 1200L)
        }
        return last
    }
    private fun sendHttps(json: String, auth: String?, room: String?, serverUrl: String, pin: String): Pair<Int, String> {
        if (!pin.matches(Regex("[a-fA-F0-9]{64}"))) throw IllegalArgumentException("缺少或无效的服务器证书指纹")
        val expected = pin.chunked(2).map { it.toInt(16).toByte() }.toByteArray()
        val trust = object : X509TrustManager {
            override fun getAcceptedIssuers() = emptyArray<X509Certificate>()
            override fun checkClientTrusted(chain: Array<X509Certificate>?, type: String?) = error("Not a TLS client")
            override fun checkServerTrusted(chain: Array<X509Certificate>?, type: String?) {
                val cert = chain?.firstOrNull() ?: error("缺少服务器证书")
                cert.checkValidity()
                if (!java.security.MessageDigest.isEqual(expected, java.security.MessageDigest.getInstance("SHA-256").digest(cert.encoded))) throw SSLPeerUnverifiedException("服务器证书不匹配")
            }
        }
        val ssl = SSLContext.getInstance("TLS").apply { init(null, arrayOf<TrustManager>(trust), SecureRandom()) }
        val query = room?.let { "?room=" + URLEncoder.encode(it, "UTF-8") }.orEmpty()
        val connection = URL(serverUrl.trimEnd('/') + "/v1/diag-log$query").openConnection() as HttpsURLConnection
        connection.sslSocketFactory = ssl.socketFactory
        connection.hostnameVerifier = HostnameVerifier { _, _ -> true }
        connection.connectTimeout = 8000; connection.readTimeout = 12000; connection.instanceFollowRedirects = false
        connection.requestMethod = "POST"; connection.setRequestProperty("Authorization", "Bearer $auth")
        val (payload, compressed) = gzipIfSmaller(json.toByteArray(Charsets.UTF_8))
        connection.setRequestProperty("Content-Type", "application/json")
        if (compressed) connection.setRequestProperty("Content-Encoding", "gzip")
        connection.doOutput = true
        try {
            connection.outputStream.use { it.write(payload) }
            val status = connection.responseCode
            val input = if (status in 200..299) connection.inputStream else connection.errorStream
            val body = input?.bufferedReader(Charsets.UTF_8)?.use { it.readText().take(262144) }.orEmpty()
            return status to body
        } finally { connection.disconnect() }
    }
}
