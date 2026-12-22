package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.DataOutputStream
import java.io.ByteArrayInputStream
import java.util.zip.GZIPInputStream
import java.util.Collections
import java.util.UUID
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

class DiagnosticUploadTest {
    @get:Rule val temporary = TemporaryFolder()
    private val device = UUID.randomUUID().toString()
    private fun queue(capacity: Int = 1024) = DiagnosticUploadQueue(device, "Test / Android 16", capacity = capacity)
    private fun accepted(json: String): Pair<Int, String> {
        val last = json.split("\"seq\":").drop(1).maxOf { it.substringBefore(',').toLong() }
        return 200 to ("{\"acceptedThrough\":" + last + "}")
    }
    private fun stored(directory: File, capacity: Int = 1024): DiagnosticUploadQueue {
        val session = UUID.randomUUID().toString()
        return DiagnosticUploadQueue(device, "Test / Android 16", session, capacity, File(directory, session + ".queue"))
    }

    @Test fun gzipCompressesRepetitivePayloadAndLeavesShortTextUnchanged() {
        val source = ("NET sample=1 ".repeat(100)).toByteArray(Charsets.UTF_8)
        val (compressed, used) = gzipIfSmaller(source)
        assertTrue(used)
        assertArrayEquals(source, GZIPInputStream(ByteArrayInputStream(compressed)).readBytes())
        val short = "NET x=1".toByteArray(Charsets.UTF_8)
        assertFalse(gzipIfSmaller(short).second)
        assertArrayEquals(short, gzipIfSmaller(short).first)
    }

    @Test fun corruptQueueIsDeletedAndDoesNotBlockHealthyQueue() {
        val directory = temporary.newFolder()
        val outbox = File(directory, "diagnostic-outbox").apply { mkdirs() }
        File(outbox, "bad.queue").writeBytes(byteArrayOf(1, 2, 3))
        val healthy = stored(outbox)
        healthy.offer("NET healthy=1", 0)
        DiagnosticUploadQueue.awaitPersistence()
        val sent = mutableListOf<String>()
        val result = ManualDiagnosticUpload.upload(directory, "https://example.test", "a".repeat(64), null, null, "token", device, "Android", "NET current=1") { json, _, _, _ -> sent += json; accepted(json) }
        assertTrue(result.ok)
        assertFalse(File(outbox, "bad.queue").exists())
        assertTrue(sent.any { it.contains("DIAGNOSTICS_CORRUPT_SKIPPED") })
        assertTrue(sent.any { it.contains("healthy=1") })
        assertTrue(sent.any { it.contains("current=1") })
    }

    @Test fun manualUploadRetries503AndPersistsSnapshotAfterExhaustion() {
        val directory = temporary.newFolder()
        var attempts = 0
        val success = ManualDiagnosticUpload.upload(directory, "https://example.test", "a".repeat(64), null, null, "token", device, "Android", "NET retry=1") { json, _, _, _ ->
            attempts++; if (attempts < 2) 503 to "" else accepted(json)
        }
        assertTrue(success.ok)
        assertEquals(2, attempts)
        attempts = 0
        val failed = ManualDiagnosticUpload.upload(directory, "https://example.test", "a".repeat(64), null, null, "token", device, "Android", "NET pending=1") { _, _, _, _ -> attempts++; 503 to "" }
        assertFalse(failed.ok)
        assertTrue(failed.message.contains("服务器暂不可用"))
        assertEquals(3, attempts)
        DiagnosticUploadQueue.awaitPersistence()
        assertTrue(directory.resolve("diagnostic-outbox").walkTopDown().any { it.extension == "queue" })
    }

    @Test fun invalidPinAndCorruptMarkerPrivacyHaveClearMessages() {
        val result = ManualDiagnosticUpload.upload(temporary.newFolder(), "https://example.test", "bad", null, null, "token", device, "Android", null) { _, _, _, _ -> accepted("{\"acceptedThrough\":1}") }
        assertFalse(result.ok)
        assertEquals("缺少或无效的服务器证书指纹", result.message)
        assertNotNull(DiagnosticPrivacy.line("DIAGNOSTICS_CORRUPT_SKIPPED reason=IOException"))
    }

    @Test fun onlyMetadataCrossesBoundaryAndSensitiveValuesAreRemoved() {
        val line = DiagnosticPrivacy.line("12ms NET ip=192.0.2.1 remote=2001:db8::10 mac=aa:bb:cc:dd:ee:ff token=very-secret ssid=home-wifi link=rdpplus://pair?key=secret text=typed-value fps=60")!!
        for (secret in listOf("192.0.2.1", "2001:db8", "aa:bb", "very-secret", "home-wifi", "rdpplus://", "typed-value")) assertFalse(secret, line.contains(secret))
        assertTrue(line.contains("fps=60"))
        val longLabel = DiagnosticPrivacy.label("设备".repeat(120))
        assertTrue(longLabel.codePointCount(0, longLabel.length) <= 80)
        for (privateLine in listOf("CLIPBOARD_RECEIVED some text", "KEY scan=30", "INPUT text=private", "v=0\r\nm=video")) assertNull(DiagnosticPrivacy.line(privateLine))
        assertEquals("SIGNAL_ERROR detail=[redacted]", DiagnosticPrivacy.line("SIGNAL_ERROR v=0\r\na=ice-ufrag:secret"))
        assertTrue(DiagnosticPrivacy.urgent("200ms RDPT_SESSION_FAILED reason=silent"))
    }

    @Test fun batchesRetainOrderingAndStableSequenceUntilAcknowledged() {
        val queue = queue()
        queue.offer("NET rtt_ms=20", 0); queue.offer("VIDEO_SELECTED carrier=rdpt", 1)
        val first = queue.batch()!!
        assertEquals(first, queue.batch())
        assertEquals(listOf(1L, 2L), first.events.map { it.seq })
        assertEquals("1970-01-01T00:00:00Z", first.events.first().at)
        queue.acknowledge(1)
        assertEquals(listOf(2L), queue.batch()!!.events.map { it.seq })
        queue.offer("NET rtt_ms=30", 2)
        assertEquals(listOf(2L, 3L), queue.batch()!!.events.map { it.seq })
        queue.acknowledge(3); assertNull(queue.batch())
    }

    @Test fun fullQueueEvictsOldestAndKeepsLatestTail() {
        val queue = queue(2)
        assertTrue(queue.offer("NET one=1", 0)); assertTrue(queue.offer("NET two=2", 1))
        assertTrue(queue.offer("NET three=3", 2))
        assertTrue(queue.offer("NET four=4", 3))
        val events = queue.batch()!!.events
        assertEquals(2, events.size)
        assertTrue(events.any { it.line.contains("three=3") })
        assertTrue(events.any { it.line.contains("four=4") })
        assertFalse(events.any { it.line.contains("one=1") || it.line.contains("two=2") })
    }

    @Test fun manualUploadFallsBackFromRoomAuthAndUploadsSanitizedSnapshot() {
        val filesDir = temporary.newFolder()
        val attempts = mutableListOf<Pair<String?, String?>>()
        val result = ManualDiagnosticUpload.upload(filesDir, "https://example.test", "a".repeat(64), "room-token", "room-id", "login-token", device, "Android", "NET rtt_ms=12\nINPUT text=secret", { json, auth, room, _ ->
            attempts.add(auth to room)
            if (attempts.size == 1) 401 to "" else accepted(json)
        })
        assertTrue(result.ok)
        assertEquals(1, result.uploadedCount)
        assertEquals("已上传 1 条日志", result.message)
        assertEquals(listOf("room-token" to "room-id", "login-token" to null), attempts)
    }

    @Test fun unicodeBatchesRespectActualUtf8BudgetAndEscapeJson() {
        val queue = queue()
        repeat(180) { queue.offer("MEDIA tag=\"quoted\" value=\\ " + "😀".repeat(400), it.toLong()) }
        var count = 0
        while (queue.size() > 0) {
            val batch = queue.batch()!!
            assertTrue(batch.events.size <= 200)
            assertTrue(batch.json.toByteArray(Charsets.UTF_8).size <= 48 * 1024)
            assertTrue(batch.json.contains("\\\"quoted\\\""))
            assertTrue(batch.json.contains("value=\\\\ "))
            batch.events.forEach {
                assertTrue(it.line.codePointCount(0, it.line.length) <= 400)
                assertEquals(it.line, String(it.line.toByteArray(Charsets.UTF_8), Charsets.UTF_8))
            }
            count += batch.events.size; queue.acknowledge(batch.events.last().seq)
        }
        assertEquals(180, count)
    }

    @Test fun failureRetriesTheIdenticalBatchAndCloseDrainsFollowingEvents() {
        val queue = queue()
        val requests = Collections.synchronizedList(mutableListOf<String>())
        val failures = Collections.synchronizedList(mutableListOf<String>())
        val failed = CountDownLatch(1)
        val uploader = DiagnosticUploader(queue, send = { json ->
            requests.add(json)
            if (requests.size == 1) { failed.countDown(); 503 to "" } else accepted(json)
        }, failure = { failures.add(it) }, intervalMs = 10, retryBaseMs = 20)
        uploader.offer("NET rtt_ms=25", 0)
        assertTrue(failed.await(2, TimeUnit.SECONDS))
        uploader.offer("NET rtt_ms=30", 1)
        assertTrue(uploader.close(2000).get(3, TimeUnit.SECONDS))
        assertTrue(requests.size >= 2)
        assertTrue(requests[0].contains("\"seq\":1"))
        assertTrue(requests[1].contains("\"seq\":1"))
        assertEquals(requests[0], requests[1])
        assertTrue(requests.last().contains("\"seq\":2"))
        assertTrue(failures.any { it.contains("status=503") })
        assertEquals(0, queue.size())
    }

    @Test fun old204AndInvalidAcknowledgementsNeverDiscardPendingEvents() {
        for (response in listOf(204 to "", 200 to "{}", 200 to "{\"acceptedThrough\":0}")) {
            val queue = queue()
            val failures = Collections.synchronizedList(mutableListOf<String>())
            val uploader = DiagnosticUploader(queue, { response }, { failures.add(it) }, intervalMs = 5, retryBaseMs = 5)
            uploader.offer("NET rtt_ms=25", 0)
            assertFalse(uploader.close(80).get(2, TimeUnit.SECONDS))
            assertEquals(1, queue.size())
            assertTrue(failures.any { it.startsWith("DIAGNOSTICS_UPLOAD_INCOMPLETE") })
        }
        assertEquals(42L, DiagnosticUploader.acknowledgedThrough(" { \"acceptedThrough\" : 42 } \n"))
        assertNull(DiagnosticUploader.acknowledgedThrough("{\"acceptedThrough\":-1}"))
        assertNull(DiagnosticUploader.acknowledgedThrough("{\"acceptedThrough\":999999999999999999999999}"))
    }

    @Test fun urgentErrorsUploadBeforeNormalInterval() {
        val uploaded = CountDownLatch(1)
        val uploader = DiagnosticUploader(queue(), { json -> uploaded.countDown(); accepted(json) }, { fail(it) }, intervalMs = 30_000)
        uploader.offer("RDPT_SESSION_FAILED reason=silent", 0)
        assertTrue(uploaded.await(2, TimeUnit.SECONDS))
        assertTrue(uploader.close(2000).get(3, TimeUnit.SECONDS))
    }

    @Test fun closeDrainsMultipleBatchesWithoutWaitingForNormalInterval() {
        val queue = queue()
        repeat(181) { queue.offer("NET sample=" + it, it.toLong()) }
        val requests = AtomicInteger()
        val uploader = DiagnosticUploader(queue, { json -> requests.incrementAndGet(); accepted(json) }, { fail(it) }, intervalMs = 30_000)
        assertTrue(uploader.close(2000).get(3, TimeUnit.SECONDS))
        assertEquals(2, requests.get())
        assertEquals(0, queue.size())
    }

    @Test fun persistedQueueRecoversOriginalSessionAndSequenceWithoutCredentials() {
        val directory = temporary.newFolder()
        val queue = stored(directory)
        queue.offer("NET token=must-never-persist ip=192.0.2.9 rtt_ms=15", 0)
        queue.offer("MEDIA fps=60", 1)
        queue.acknowledge(1)
        DiagnosticUploadQueue.awaitPersistence()
        val file = directory.listFiles()!!.single { it.extension == "queue" }
        assertFalse(String(file.readBytes(), Charsets.ISO_8859_1).contains("must-never-persist"))
        val restored = DiagnosticUploadQueue.restore(file) { fail(it) }
        assertEquals(queue.session, restored.session)
        assertEquals(queue.batch(), restored.batch())
        restored.offer("NET rtt_ms=20", 2)
        assertEquals(listOf(2L, 3L), restored.batch()!!.events.map { it.seq })
        restored.acknowledge(3); DiagnosticUploadQueue.awaitPersistence()
        assertFalse(file.exists())
    }

    @Test fun versionOneQueueRestoresWithoutDroppedSequenceField() {
        val directory = temporary.newFolder()
        val session = UUID.randomUUID().toString()
        val file = File(directory, "$session.queue")
        DataOutputStream(file.outputStream().buffered()).use { output ->
            output.writeInt(1)
            output.writeUTF(device); output.writeUTF("Legacy Android"); output.writeUTF(session)
            output.writeLong(3); output.writeLong(1); output.writeLong(1234)
            output.writeInt(1)
            output.writeLong(2); output.writeUTF("1970-01-01T00:00:00.002Z"); output.writeUTF("NET legacy=1")
        }
        val restored = DiagnosticUploadQueue.restore(file) { fail(it) }
        assertEquals(listOf(2L, 4L), restored.batch()!!.events.map { it.seq })
        assertTrue(restored.batch()!!.events.last().line.startsWith("DIAGNOSTICS_DROPPED count=1"))
        restored.offer("NET after_restore=1", 2000)
        assertEquals(listOf(2L, 4L, 5L), restored.batch()!!.events.map { it.seq })
    }

    @Test fun newPairingUploadsHistoricalSessionsAndRetainsFailedOnes() {
        val directory = temporary.newFolder()
        val old = stored(directory)
        old.offer("NET prior=1", 0)
        DiagnosticUploadQueue.awaitPersistence()
        val current = DiagnosticSpool.current(directory, device, "Android", { fail(it) })
        val requests = Collections.synchronizedList(mutableListOf<String>())
        val uploader = DiagnosticUploader(current, { json -> requests.add(json); accepted(json) }, { fail(it) }, historyDirectory = directory)
        uploader.offer("SESSION_OPEN reconnect_attempt=1", 1)
        assertTrue(uploader.close(2000).get(3, TimeUnit.SECONDS))
        assertEquals(2, requests.size)
        assertTrue(requests.any { it.contains(old.session) && it.contains("prior=1") })
        assertTrue(requests.any { it.contains(current.session) && it.contains("reconnect_attempt=1") })
        DiagnosticUploadQueue.awaitPersistence()
        assertEquals(0, directory.listFiles()!!.count { it.extension == "queue" })
    }

    @Test fun serverScopeIgnoresPairingSecretsAndSeparatesDifferentCertificates() {
        fun client(host: String = "example.test", pin: String = "a".repeat(64), key: String = "k".repeat(43), room: String = "r".repeat(43)) =
            Pairing("rdpplus://pair?host=" + host + "&port=8443&key=" + key + "&room=" + room + "&pin=" + pin)
        val scope = client().diagnosticScope()
        assertEquals(scope, client(key = "x".repeat(43), room = "y".repeat(43)).diagnosticScope())
        assertNotEquals(scope, client(pin = "b".repeat(64)).diagnosticScope())
        assertNotEquals(scope, client(host = "other.test").diagnosticScope())
        assertTrue(scope.matches(Regex("[a-f0-9]{64}")))

        val firstDirectory = temporary.newFolder()
        val secondDirectory = temporary.newFolder()
        stored(firstDirectory).offer("NET private_to_first_server=1", 0)
        DiagnosticUploadQueue.awaitPersistence()
        val current = DiagnosticSpool.current(secondDirectory, device, "Android", { fail(it) })
        current.offer("SESSION_OPEN reconnect_attempt=0", 1)
        val selected = DiagnosticSpool.restore(secondDirectory, current) { fail(it) }
        assertEquals(listOf(current), selected)
    }

    @Test fun spoolBoundProducesExplicitDropCounts() {
        val directory = temporary.newFolder()
        repeat(10) { stored(directory).offer("NET previous=" + it, it.toLong()) }
        DiagnosticUploadQueue.awaitPersistence()
        val current = DiagnosticSpool.current(directory, device, "Android", { fail(it) })
        current.offer("SESSION_OPEN reconnect_attempt=1", 20)
        val restored = DiagnosticSpool.restore(directory, current) { fail(it) }
        assertEquals(8, restored.size)
        assertEquals(3, current.batch()!!.events.count { it.line == "DIAGNOSTICS_DROPPED count=1 reason=spool_limit" })
        DiagnosticUploadQueue.awaitPersistence()
        assertEquals(8, directory.listFiles()!!.count { it.extension == "queue" })
    }

    @Test fun collectorForwardsDiagnosticsWithoutRecursingOnUploadRequests() {
        val diagnostics = ConnectionDiagnostics("Android", "Wi-Fi", "1.0")
        val observed = mutableListOf<String>()
        val detach = diagnostics.observeUploads { observed.add(it) }
        diagnostics.sample("RDPT_SAMPLE rtt_ms=20")
        diagnostics.media("fps=60")
        diagnostics.trend("MEDIA_TREND fps=60")
        diagnostics.renderer("Duration: 10 fps=60")
        diagnostics.http("POST", "/v1/offer", "status=201", 10)
        diagnostics.http("POST", "/v1/diag-log", "status=200", 10)
        assertEquals(5, observed.size)
        assertTrue(observed.any { it.contains("RENDERER") })
        assertTrue(observed.any { it.contains("path=offer") })
        detach(); diagnostics.event("CLOSE")
        assertEquals(5, observed.size)
    }

    @Test fun batchAndManualUploadRespectServerMaxEventsLimit() {
        val queue = queue()
        repeat(250) { queue.offer("NET line=$it", it.toLong()) }
        val batch = queue.batch()!!
        assertEquals(120, batch.events.size)

        val directory = temporary.newFolder()
        val snapshot = (1..250).joinToString("\n") { "NET snap=$it" }
        val batchSizes = mutableListOf<Int>()
        val result = ManualDiagnosticUpload.upload(directory, "https://example.test", "a".repeat(64), null, null, "token", device, "Android", snapshot) { json, _, _, _ ->
            batchSizes += json.split("\"seq\":").size - 1
            accepted(json)
        }
        assertTrue(result.ok)
        assertEquals(250, result.uploadedCount)
        assertTrue(batchSizes.all { it in 1..120 })
        assertEquals(listOf(120, 120, 10), batchSizes)
    }
}
