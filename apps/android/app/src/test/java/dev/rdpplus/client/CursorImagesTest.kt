package dev.rdpplus.client

import org.junit.Assert.*
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

class CursorImagesTest {
    /** Same layout as rdpplus::cursor_image_payloads on the host. */
    private fun chunks(id: Long, w: Int, h: Int, hotX: Int = 0, hotY: Int = 0, scale: Int = 691, bgra: ByteArray = ByteArray(w * h * 4) { (it % 4 * 60).toByte() }): List<ByteBuffer> {
        val count = (bgra.size + CursorImages.CHUNK - 1) / CursorImages.CHUNK
        return (0 until count).map { i ->
            val begin = i * CursorImages.CHUNK; val end = minOf(bgra.size, begin + CursorImages.CHUNK)
            ByteBuffer.allocate(CursorImages.HEADER + end - begin).order(ByteOrder.LITTLE_ENDIAN).apply {
                putInt(id.toInt()); putShort(w.toShort()); putShort(h.toShort()); putShort(hotX.toShort()); putShort(hotY.toShort())
                putShort(scale.toShort()); putShort(i.toShort()); putShort(count.toShort()); put(bgra, begin, end - begin); flip()
            }
        }
    }
    private fun select(id: Long): ByteBuffer = ByteBuffer.allocate(CursorImages.HEADER).order(ByteOrder.LITTLE_ENDIAN).putInt(0, id.toInt())

    @Test fun assemblesChunkedImageAndSwapsToPremultipliedRgba() {
        val images = CursorImages()
        val bgra = ByteArray(64 * 64 * 4).also { for (i in it.indices step 4) { it[i] = 10; it[i + 1] = 20; it[i + 2] = 30; it[i + 3] = 25 } }
        val parts = chunks(0xfedcba98L, 64, 64, 63, 1, bgra = bgra)
        assertEquals(5, parts.size)
        parts.dropLast(1).forEach { assertSame(CursorImages.Result.Pending, images.accept(it)) }
        val image = (images.accept(parts.last()) as CursorImages.Result.Selected).image!!
        assertEquals(0xfedcba98L, image.id); assertEquals(63, image.hotX); assertEquals(691, image.scaleQ10)
        // BGRA(10,20,30,25) -> RGBA with red clamped to alpha.
        assertEquals(listOf(25, 20, 10, 25), image.rgba.take(4).map { it.toInt() and 255 })
    }
    @Test fun selectsCachedImagesAndClears() {
        val images = CursorImages()
        chunks(7, 24, 24).forEach { images.accept(it) }
        assertEquals(7L, (images.accept(select(7)) as CursorImages.Result.Selected).image!!.id)
        assertNull((images.accept(select(0)) as CursorImages.Result.Selected).image)
        assertTrue(images.accept(select(8)) is CursorImages.Result.Invalid)
    }
    @Test fun rejectsMalformedOrOutOfOrderChunks() {
        val images = CursorImages()
        val parts = chunks(9, 48, 48)
        assertTrue(images.accept(parts[1]) is CursorImages.Result.Invalid)
        images.accept(parts[0]); assertTrue(images.accept(parts[2]) is CursorImages.Result.Invalid)
        assertTrue(images.accept(chunks(10, 65, 1)[0]) is CursorImages.Result.Invalid)
        assertTrue(images.accept(chunks(11, 4, 4, hotX = 4)[0]) is CursorImages.Result.Invalid)
        val truncated = chunks(12, 4, 4)[0].let { ByteBuffer.wrap(it.array(), 0, it.limit() - 1) }
        assertTrue(images.accept(truncated) is CursorImages.Result.Invalid)
        // A fresh first chunk restarts assembly after an error.
        parts.forEach { images.accept(it) }
        assertEquals(9L, (images.accept(select(9)) as CursorImages.Result.Selected).image!!.id)
    }
    @Test fun cacheEvictsOldestLikeHostMirror() {
        val images = CursorImages()
        for (id in 1L..65L) chunks(id, 2, 2).forEach { images.accept(it) }
        assertTrue(images.accept(select(1)) is CursorImages.Result.Invalid)
        assertTrue(images.accept(select(2)) is CursorImages.Result.Selected)
    }
    @Test fun wireAcceptsCursorTypes() {
        val chunk = chunks(5, 2, 2)[0]
        val payload = ByteArray(chunk.remaining()).also { chunk.get(it) }
        assertNotNull(Wire.decode(Wire.encode(Wire.CURSOR_IMAGE, 1, 1, payload)))
        assertNotNull(Wire.decode(Wire.encode(Wire.CURSOR_SUBSCRIBE, 1, 1, ByteArray(0))))
        assertThrows(IllegalArgumentException::class.java) { Wire.encode(Wire.CURSOR_IMAGE, 1, 1, ByteArray(17)) }
    }
    @Test fun lossPercentUsesIntervalCounters() {
        val before = mapOf<String, Any>("packetsLost" to 10, "packetsReceived" to 1000)
        assertEquals(1.0, LatencyMetrics.lossPercent(mapOf("packetsLost" to 20, "packetsReceived" to 1990), before)!!, 1e-9)
        assertNull(LatencyMetrics.lossPercent(mapOf("packetsLost" to 10, "packetsReceived" to 1000), before))
        assertNull(LatencyMetrics.lossPercent(mapOf("packetsLost" to 20), before))
        assertNull(LatencyMetrics.delta(mapOf("freezeCount" to 1), mapOf("freezeCount" to 2), "freezeCount"))
    }
    @Test fun glitchesDoNotEvictConnectionTimeline() {
        val report = ConnectionDiagnostics("device", "Wi-Fi")
        report.event("ICE CONNECTED")
        repeat(100) { report.glitch("MEDIA_GLITCH $it") }
        val text = report.snapshot()
        assertTrue(text.contains("ICE CONNECTED")); assertTrue(text.contains("媒体波动 100 次"))
        val timelineAt = text.indexOf("最近媒体与网络时间线（按发生顺序）：")
        assertTrue(timelineAt >= 0)
        val glitchSummary = text.substring(0, timelineAt)
        assertEquals(24, glitchSummary.lines().count { it.contains("MEDIA_GLITCH") })
        assertEquals(100, text.substring(timelineAt).lines().count { it.contains("MEDIA_GLITCH") })
    }
}
