package dev.rdpplus.client.rdpt

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.view.Surface
import org.webrtc.EglBase
import org.webrtc.SurfaceTextureHelper
import org.webrtc.VideoFrame
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit

/**
 * Hardware H.264 decoding of RDPT frames into a WebRTC texture, so they reach the same
 * renderer as WebRTC video. Frames are decoded as they arrive (no jitter buffer): a desktop
 * picture shown 30 ms early is better than one shown smoothly late.
 */
internal class RdptDecoder(egl: EglBase.Context, private val output: (VideoFrame) -> Unit,
                           private val wantKey: () -> Unit, private val failed: (String) -> Unit) {
    private val helper = SurfaceTextureHelper.create("rdpt-render", egl) ?: error("SurfaceTextureHelper")
    private val surface = Surface(helper.surfaceTexture)
    private val queue = ArrayBlockingQueue<RdptReceiver.Frame>(6)
    @Volatile private var running = true
    private var codec: MediaCodec? = null
    private var width = 0
    private var height = 0
    private var errors = 0
    @Volatile var decoded = 0L; private set
    @Volatile var name = "-"; private set
    @Volatile private var waitingKey = true
    private val thread = Thread({ loop() }, "rdpt-decode")

    init {
        helper.startListening { frame -> output(frame) }
        thread.start()
    }
    fun submit(frame: RdptReceiver.Frame) {
        // A decoder that falls behind skips to the next key frame instead of building latency.
        if (!queue.offer(frame)) { queue.clear(); waitingKey = true; wantKey() }
    }
    fun close() {
        running = false
        try { thread.join(1000) } catch (_: InterruptedException) {}
        release()
        helper.stopListening(); surface.release(); helper.dispose()
    }
    private fun loop() {
        val info = MediaCodec.BufferInfo()
        while (running) {
            val frame = try { queue.poll(4, TimeUnit.MILLISECONDS) } catch (_: InterruptedException) { null }
            try {
                if (frame != null) feed(frame)
                drain(info)
            } catch (e: Exception) {
                waitingKey = true; release(); wantKey()
                if (++errors >= 3) { running = false; failed("decoder_${e.javaClass.simpleName}") }
            }
        }
    }
    private fun feed(frame: RdptReceiver.Frame) {
        if (waitingKey && !frame.key) return
        if (frame.key) waitingKey = false
        val header = RdptWire.decodeVideoHeader(frame.data) ?: return
        if (header.key && (codec == null || header.width != width || header.height != height)) configure(header.width, header.height)
        val c = codec ?: run { wantKey(); return }
        val index = c.dequeueInputBuffer(20_000)
        if (index < 0) { wantKey(); return }
        val buffer = c.getInputBuffer(index) ?: return
        val n = frame.data.size - RdptWire.VIDEO_HEADER_SIZE
        if (n > buffer.capacity()) { c.queueInputBuffer(index, 0, 0, 0, 0); wantKey(); return }
        buffer.clear(); buffer.put(frame.data, RdptWire.VIDEO_HEADER_SIZE, n)
        c.queueInputBuffer(index, 0, n, System.nanoTime() / 1000, 0)
    }
    private fun drain(info: MediaCodec.BufferInfo) {
        val c = codec ?: return
        while (true) {
            val index = c.dequeueOutputBuffer(info, 0)
            if (index >= 0) { c.releaseOutputBuffer(index, true); decoded++; errors = 0 }
            else if (index == MediaCodec.INFO_TRY_AGAIN_LATER) return
        }
    }
    private fun configure(w: Int, h: Int) {
        release()
        helper.setTextureSize(w, h)
        val c = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h)
        format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, maxOf(w * h, 1 shl 20))
        format.setInteger(MediaFormat.KEY_PRIORITY, 0)
        val codecName = c.name.lowercase()
        if (Build.VERSION.SDK_INT >= 30) {
            val caps = c.codecInfo.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC)
            if (caps.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)) format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
        }
        // Vendor switches that stop the decoder holding frames back for reordering we never use.
        if ("qcom" in codecName || "qti" in codecName) { format.setInteger("vendor.qti-ext-dec-low-latency.enable", 1); format.setInteger(MediaFormat.KEY_OPERATING_RATE, Short.MAX_VALUE.toInt()) }
        if ("mtk" in codecName) format.setInteger("vendor.rtc-ext-dec-low-latency.enable", 1)
        c.configure(format, surface, null, 0)
        c.start()
        codec = c; width = w; height = h; name = c.name
    }
    private fun release() {
        val c = codec ?: return
        codec = null
        try { c.stop() } catch (_: Exception) {}
        try { c.release() } catch (_: Exception) {}
    }
}
