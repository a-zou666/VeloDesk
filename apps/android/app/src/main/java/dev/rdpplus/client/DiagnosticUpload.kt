package dev.rdpplus.client

import java.time.Instant
import java.util.concurrent.CompletableFuture
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.UUID
import java.io.ByteArrayOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.File
import java.io.FileOutputStream
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption

/** Only connection metadata may cross the diagnostic upload boundary. */
internal object DiagnosticPrivacy {
    private val permitted = Regex("""^(?:RDPT_[A-Z_]+|MEDIA(?:_[A-Z_]+)?|DROP|WIFI|NET(?:_[A-Z_]+)?|ICE(?:_[A-Z_]+)?|PEER(?:_[A-Z_]+)?|CONNECT(?:_[A-Z_]+)?|SIGNAL(?:ING|_[A-Z_]+)?|GATHERING|MODE|VIDEO(?:_[A-Z_]+)?|AUTO_RECONNECT(?:_[A-Z_]+)?|CLOSE(?:_[A-Z_]+)?|END_REASON|INPUT_CONGESTED|INPUT_PATH_CLOSED|HEARTBEAT_STALL|MAIN_STALL(?:_[A-Z_]+)?|NETWORK_CAP|SESSION_(?:OPEN|FAILURE|CLOSED)|HTTP|TREND|ANOMALY_[A-Z_]+|RENDERER|AUDIO_[A-Z_]+|DISPLAY(?:_[A-Z_]+)?|DIAGNOSTICS_DROPPED)(?:\s|$)""")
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
    private var generation = 0L
    private var persistenceScheduled = false
    @Volatile var retired: Boolean = false
        private set
    fun retire() { retired = true }
    init { require(capacity >= 2) }
    @Synchronized fun offer(raw: String, atMs: Long): Boolean {
        val line = DiagnosticPrivacy.line(raw) ?: return false
        if (pending.size >= capacity) { dropped++; droppedAtMs = atMs; changed(); return false }
        val at = Instant.ofEpochMilli(atMs).toString()
        if (dropped > 0) {
            pending.addLast(DiagnosticEvent(++sequence, at, "DIAGNOSTICS_DROPPED count=$dropped reason=queue_full"))
            dropped = 0
            if (pending.size >= capacity) { dropped++; droppedAtMs = atMs; changed(); return false }
        }
        pending.addLast(DiagnosticEvent(++sequence, at, line))
        changed()
        return true
    }
    @Synchronized fun batch(): DiagnosticBatch? {
        if (dropped > 0 && pending.size < capacity) {
            pending.addLast(DiagnosticEvent(++sequence, Instant.ofEpochMilli(droppedAtMs).toString(), "DIAGNOSTICS_DROPPED count=$dropped reason=queue_full"))
            dropped = 0
            changed()
        }
        if (pending.isEmpty()) return null
        val selected = ArrayList<DiagnosticEvent>()
        var json = ""
        for (event in pending) {
            val candidate = selected + event
            val encoded = encode(candidate)
            if (candidate.size > 80 || encoded.toByteArray(Charsets.UTF_8).size > 48 * 1024) break
            selected.add(event); json = encoded
        }
        check(selected.isNotEmpty()) { "A diagnostic event exceeds the request size budget" }
        return DiagnosticBatch(selected, json)
    }
    @Synchronized fun acknowledge(lastSeq: Long) {
        val before = pending.size
        while (pending.isNotEmpty() && pending.first().seq <= lastSeq) pending.removeFirst()
        if (before != pending.size) changed()
    }
    @Synchronized fun size(): Int = pending.size + if (dropped > 0) 1 else 0
    @Synchronized fun discard(): Int {
        val count = pending.size.toLong() + dropped
        pending.clear(); dropped = 0; changed()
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
            output.writeInt(1); output.writeUTF(device); output.writeUTF(DiagnosticPrivacy.label(deviceName)); output.writeUTF(session)
            output.writeLong(sequence); output.writeLong(dropped); output.writeLong(droppedAtMs); output.writeInt(pending.size)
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
    private val WRITER = Executors.newSingleThreadScheduledExecutor { task -> Thread(task, "diagnostics-store").apply { isDaemon = true } }
        internal fun awaitPersistence(timeoutMs: Long = 5000L) { WRITER.submit {}.get(timeoutMs, TimeUnit.MILLISECONDS) }
        internal fun restore(file: File, failure: (String) -> Unit): DiagnosticUploadQueue {
            require(file.length() in 1..2_097_152) { "Invalid diagnostic queue size" }
            DataInputStream(file.inputStream().buffered()).use { input ->
                require(input.readInt() == 1) { "Unsupported diagnostic queue format" }
                val device = input.readUTF(); val name = input.readUTF(); val session = input.readUTF()
                require(UUID.fromString(device).toString() == device && UUID.fromString(session).toString() == session)
                require(file.name == session + ".queue")
                val queue = DiagnosticUploadQueue(device, name, session, storage = file, storageFailure = failure)
                queue.retire()
                queue.sequence = input.readLong(); queue.dropped = input.readLong(); queue.droppedAtMs = input.readLong()
                val count = input.readInt()
                require(queue.sequence >= 0 && queue.dropped >= 0 && count in 0..1024)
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

/** Shared queue objects prevent reconnecting sessions from overwriting each other's acknowledgements. */
internal object DiagnosticSpool {
    private val live = LinkedHashMap<String, DiagnosticUploadQueue>()
    @Synchronized fun current(directory: File, device: String, name: String, failure: (String) -> Unit): DiagnosticUploadQueue {
        val session = UUID.randomUUID().toString()
        val file = File(directory, session + ".queue")
        return DiagnosticUploadQueue(device, name, session, storage = file, storageFailure = failure).also { live[file.absolutePath] = it }
    }
    @Synchronized fun restore(directory: File, current: DiagnosticUploadQueue, failure: (String) -> Unit): List<DiagnosticUploadQueue> {
        directory.listFiles()?.filter { it.isFile && it.name.endsWith(".queue") }?.sortedBy { it.lastModified() }?.forEach { file ->
            if (file.absolutePath !in live) {
                try { live[file.absolutePath] = DiagnosticUploadQueue.restore(file, failure) }
                catch (error: Exception) {
                    failure("DIAGNOSTICS_RESTORE_ERROR type=" + error.javaClass.simpleName)
                    if (!file.delete()) throw IllegalStateException("Could not remove invalid diagnostic queue", error)
                }
            }
        }
        val queues = live.filterKeys { File(it).absoluteFile.parentFile == directory.absoluteFile }.values.filter { it.size() > 0 }.sortedBy { it === current }.toMutableList()
        if (current !in queues) queues.add(current)
        while (queues.size > 8) {
            val expired = queues.first { it !== current }
            val count = expired.discard(); queues.remove(expired)
            current.offer("DIAGNOSTICS_DROPPED count=$count reason=spool_limit", System.currentTimeMillis())
        }
        live.entries.removeAll { it.value.retired && it.value.size() == 0 }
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
    private val historyDirectory: File? = null
) {
    private val executor = Executors.newSingleThreadScheduledExecutor { task -> Thread(task, "diagnostics-upload").apply { isDaemon = true } }
    private val lock = Any()
    private var scheduled: ScheduledFuture<*>? = null
    private var due = Long.MAX_VALUE
    private var retryAt = 0L
    private var failures = 0
    private var closingAt = Long.MAX_VALUE
    private var finishing = false
    private val completion = CompletableFuture<Boolean>()
    private var queues: List<DiagnosticUploadQueue>? = null
    private var retryBatch: Pair<DiagnosticUploadQueue, DiagnosticBatch>? = null
    private fun pendingQueues(): List<DiagnosticUploadQueue> = queues ?: (historyDirectory?.let { DiagnosticSpool.restore(it, queue, failure) } ?: listOf(queue)).also { queues = it }
    private fun pendingCount(): Int = pendingQueues().sumOf { it.size() }
    private fun now() = System.nanoTime() / 1_000_000L
    fun offer(line: String, atMs: Long = System.currentTimeMillis()) {
        synchronized(lock) {
            if (completion.isDone || finishing || closingAt != Long.MAX_VALUE) return
            queue.offer(line, atMs)
            scheduleLocked(if (DiagnosticPrivacy.urgent(line)) 0 else intervalMs)
        }
    }
    fun flush() { synchronized(lock) { scheduleLocked(0) } }
    fun close(flushMs: Long = 15_000L): CompletableFuture<Boolean> = synchronized(lock) {
        queue.retire()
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
        synchronized(lock) { completion.complete(success); scheduled?.cancel(false); scheduled = null; executor.shutdown() }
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
            if (synchronized(lock) { closingAt != Long.MAX_VALUE }) finish(true)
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
