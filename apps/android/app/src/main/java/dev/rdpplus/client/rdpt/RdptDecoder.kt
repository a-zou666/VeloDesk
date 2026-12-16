package dev.rdpplus.client.rdpt

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.view.Surface
import org.webrtc.EglBase
import org.webrtc.SurfaceTextureHelper
import org.webrtc.VideoFrame

/**
 * Hardware H.264 decoding of RDPT frames into a WebRTC texture, so they reach the same
 * renderer as WebRTC video. Frames are decoded as they arrive (no jitter buffer): a desktop
 * picture shown 30 ms early is better than one shown smoothly late.
 */
internal class RdptDecoder(egl: EglBase.Context, private val output: (VideoFrame) -> Unit,
                           private val wantKey: () -> Unit, private val failed: (String) -> Unit) {
    private val helper = SurfaceTextureHelper.create("rdpt-render", egl) ?: error("SurfaceTextureHelper")
    private val surface = Surface(helper.surfaceTexture)
    @Volatile private var running = true
    private var codec: MediaCodec? = null
    private var width = 0
    private var height = 0
    private var errors = 0
    @Volatile var decoded = 0L; private set
    @Volatile var name = "-"; private set
    private val decodeGate = RdptDecodeGate()
    private val thread = Thread({ loop() }, "rdpt-decode")

    init {
        helper.startListening { frame -> output(frame) }
        thread.start()
    }
    fun submit(frame: RdptReceiver.Frame) {
        if (!decodeGate.offer(frame)) wantKey()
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
            val frame = try { decodeGate.poll() } catch (_: InterruptedException) { null }
            try {
                drain(info)
                if (frame != null) feed(frame, info)
            } catch (e: Exception) {
                decodeGate.discontinuity(requireIdr = true); release(); wantKey()
                if (++errors >= 3) { running = false; failed("decoder_${e.javaClass.simpleName}") }
            }
        }
    }
    private fun feed(frame: RdptReceiver.Frame, info: MediaCodec.BufferInfo) {
        val header = RdptWire.decodeVideoHeader(frame.data) ?: return inputLost()
        if (!decodeGate.canSubmit(frame.key, header.key, recovery = frame.recovery)) {
            if (frame.key != header.key) wantKey()
            return
        }
        if (header.key && (codec == null || header.width != width || header.height != height)) configure(header.width, header.height)
        val c = codec ?: return inputLost()
        var index = c.dequeueInputBuffer(20_000)
        if (index < 0 && (frame.key || frame.recovery)) {
            val until = android.os.SystemClock.elapsedRealtime() + 100L
            while (index < 0 && running && android.os.SystemClock.elapsedRealtime() < until) {
                drain(info)
                index = c.dequeueInputBuffer(10_000)
            }
        }
        if (index < 0) return inputLost()
        val buffer = c.getInputBuffer(index)
        val n = frame.data.size - RdptWire.VIDEO_HEADER_SIZE
        if (buffer == null || n > buffer.capacity()) {
            c.queueInputBuffer(index, 0, 0, 0, 0)
            return inputLost()
        }
        buffer.clear(); buffer.put(frame.data, RdptWire.VIDEO_HEADER_SIZE, n)
        c.queueInputBuffer(index, 0, n, System.nanoTime() / 1000,
            if (frame.key && Build.VERSION.SDK_INT >= 21) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0)
        decodeGate.submitted(frame.key, recovery = frame.recovery)
    }
    private fun inputLost() {
        decodeGate.discontinuity(requireIdr = true)
        wantKey()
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
        var setupCodec: MediaCodec? = null
        try {
            val c = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC).also { setupCodec = it }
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
        } catch (error: Exception) {
            if (codec == null) {
                setupCodec?.let { failedCodec ->
                    try { failedCodec.stop() } catch (_: Exception) {}
                    try { failedCodec.release() } catch (_: Exception) {}
                }
            }
            throw error
        }
    }
    private fun release() {
        val c = codec ?: return
        codec = null
        try { c.stop() } catch (_: Exception) {}
        try { c.release() } catch (_: Exception) {}
    }
}
