package dev.rdpplus.client.rdpt

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.view.Surface
import org.webrtc.EglBase
import org.webrtc.SurfaceTextureHelper
import org.webrtc.VideoFrame
import java.util.concurrent.locks.LockSupport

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
    private var videoCodec = -1
    @Volatile var lockedCodec: Int = -1
        private set
    private var errors = 0
    private var lastRenderMs = 0L
    private var pendingOutput: Long? = null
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
        LockSupport.unpark(thread)
    }
    @Synchronized fun lockCodec(codecType: Int) {
        require(codecType in 0..1) { "Unsupported RDPT codec: $codecType" }
        check(videoCodec < 0 || videoCodec == codecType) { "RDPT codec already configured" }
        check(lockedCodec < 0 || lockedCodec == codecType) { "RDPT codec already locked" }
        decodeGate.lockCodec(codecType)
        lockedCodec = codecType
    }
    fun close(releaseWorker: java.util.concurrent.Executor) {
        running = false
        LockSupport.unpark(thread)
        // The decode thread owns MediaCodec, Surface and SurfaceTextureHelper and
        // releases them in its finally block. Never wait for vendor codec teardown
        // on the caller (normally Android's main thread).
        releaseWorker.execute { thread.join() }
    }
    private fun loop() {
        val info = MediaCodec.BufferInfo()
        try {
            while (running) {
                val frame = decodeGate.poll()
                try {
                    // The last static input may be the last packet for minutes.
                    // Drain it independently, then park until a new frame arrives.
                    if (pendingOutput != null) drain(info)
                    when {
                        frame != null -> feed(frame)
                        pendingOutput != null -> LockSupport.parkNanos(1_000_000L)
                        else -> LockSupport.park()
                    }
                } catch (e: Exception) {
                    decodeGate.discontinuity(requireIdr = true); release(); wantKey()
                    if (++errors >= 3) { running = false; failed("decoder_${e.javaClass.simpleName}") }
                }
            }
        } finally {
            release()
            try { helper.stopListening() } finally {
                try { surface.release() } finally { helper.dispose() }
            }
        }
    }
    private fun feed(frame: RdptReceiver.Frame) {
        val header = RdptWire.decodeVideoHeader(frame.data) ?: return inputLost()
        val expectedCodec = if (lockedCodec >= 0) lockedCodec else videoCodec
        if (expectedCodec >= 0 && header.codec != expectedCodec) return inputLost()
        if (!decodeGate.canSubmit(frame.key, header.key, recovery = frame.recovery) || !decodeGate.configureForKey(frame.key, header.key, header.codec, header.width, header.height)) {
            if (frame.key != header.key) wantKey()
            return
        }
        if (header.key && (codec == null || header.width != width || header.height != height || header.codec != videoCodec)) configure(header.width, header.height, header.codec)
        val c = codec ?: return inputLost()
        // Never block the decode worker behind a vendor input queue. A transient
        // lack of input capacity leaves the current surface texture intact and
        // lets the next key/recovery frame repair the stream.
        val index = c.dequeueInputBuffer(0)
        if (index < 0) return inputLost()
        val buffer = c.getInputBuffer(index)
        val n = frame.data.size - RdptWire.VIDEO_HEADER_SIZE
        if (buffer == null || n > buffer.capacity()) {
            c.queueInputBuffer(index, 0, 0, 0, 0)
            return inputLost()
        }
        buffer.clear(); buffer.put(frame.data, RdptWire.VIDEO_HEADER_SIZE, n)
        c.queueInputBuffer(index, 0, n, frame.id,
            if (frame.key && Build.VERSION.SDK_INT >= 21) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0)
        pendingOutput = frame.id
        decodeGate.submitted(frame.key, recovery = frame.recovery)
    }
    private fun inputLost() {
        decodeGate.discontinuity(requireIdr = true)
        wantKey()
    }
    private fun drain(info: MediaCodec.BufferInfo) {
        val c = codec ?: return
        var prevIdx = -1
        try {
            while (true) {
                val index = c.dequeueOutputBuffer(info, 0)
                if (index == MediaCodec.INFO_TRY_AGAIN_LATER) break
                if (index < 0) continue
                if (prevIdx >= 0) {
                    val nowMs = android.os.SystemClock.elapsedRealtime()
                    val render = RdptDecodeGate.shouldRenderOutput(
                        hasMoreReadyOutput = true, nowMs = nowMs, lastRenderedMs = lastRenderMs)
                    c.releaseOutputBuffer(prevIdx, render)
                    if (render) lastRenderMs = nowMs
                    decoded++; errors = 0
                }
                prevIdx = index
                if (info.presentationTimeUs == pendingOutput) pendingOutput = null
            }
            if (prevIdx >= 0) {
                c.releaseOutputBuffer(prevIdx, true)
                lastRenderMs = android.os.SystemClock.elapsedRealtime()
                decoded++; errors = 0
                prevIdx = -1
            }
        } finally {
            // Never strand a codec output buffer if dequeue/release fails mid-drain.
            if (prevIdx >= 0) try { c.releaseOutputBuffer(prevIdx, true) } catch (_: Exception) {}
        }
    }
    @Synchronized private fun configure(w: Int, h: Int, codecType: Int) {
        release()
        helper.setTextureSize(w, h)
        var setupCodec: MediaCodec? = null
        try {
            val mime = if (codecType == 1) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC
            val c = MediaCodec.createDecoderByType(mime).also { setupCodec = it }
            val format = MediaFormat.createVideoFormat(mime, w, h)
            format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, maxOf(w * h, 1 shl 20))
            format.setInteger(MediaFormat.KEY_PRIORITY, 0)
            val codecName = c.name.lowercase()
            if (Build.VERSION.SDK_INT >= 30) {
                val caps = c.codecInfo.getCapabilitiesForType(mime)
                if (caps.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)) format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            }
            // Vendor switches that stop the decoder holding frames back for reordering we never use.
            if ("qcom" in codecName || "qti" in codecName) { format.setInteger("vendor.qti-ext-dec-low-latency.enable", 1); format.setInteger(MediaFormat.KEY_OPERATING_RATE, Short.MAX_VALUE.toInt()) }
            if ("mtk" in codecName) format.setInteger("vendor.rtc-ext-dec-low-latency.enable", 1)
            c.configure(format, surface, null, 0)
            c.start()
            codec = c; width = w; height = h; videoCodec = codecType; name = c.name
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
        pendingOutput = null
        try { c.stop() } catch (_: Exception) {}
        try { c.release() } catch (_: Exception) {}
    }
}
