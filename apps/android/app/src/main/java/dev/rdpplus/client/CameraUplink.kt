package dev.rdpplus.client

import android.content.Context
import org.webrtc.Camera2Enumerator
import org.webrtc.CameraVideoCapturer
import org.webrtc.EglBase
import org.webrtc.PeerConnectionFactory
import org.webrtc.SurfaceTextureHelper
import org.webrtc.VideoSource
import org.webrtc.VideoTrack

/** Captures the tablet/phone camera into a WebRTC VideoTrack for remote video calls. */
internal class CameraUplink(
    private val context: Context,
    private val egl: EglBase.Context,
    private val factory: PeerConnectionFactory
) {
    private var capturer: CameraVideoCapturer? = null
    private var helper: SurfaceTextureHelper? = null
    private var source: VideoSource? = null
    var track: VideoTrack? = null; private set
    var frontFacing = true; private set

    fun start(front: Boolean = true, onError: ((String) -> Unit)? = null): VideoTrack? {
        stop()
        val enumerator = Camera2Enumerator(context)
        val names = enumerator.deviceNames
        if (names.isEmpty()) return null
        val chosen = names.firstOrNull { if (front) enumerator.isFrontFacing(it) else enumerator.isBackFacing(it) }
            ?: names.first()
        frontFacing = enumerator.isFrontFacing(chosen)
        val events = object : CameraVideoCapturer.CameraEventsHandler {
            override fun onCameraError(errorDescription: String?) { onError?.invoke(errorDescription ?: "error") }
            override fun onCameraDisconnected() { onError?.invoke("disconnected") }
            override fun onCameraFreezed(errorDescription: String?) {}
            override fun onCameraOpening(cameraName: String?) {}
            override fun onFirstFrameAvailable() {}
            override fun onCameraClosed() {}
        }
        val cap = enumerator.createCapturer(chosen, events) ?: return null
        val texHelper = SurfaceTextureHelper.create("RdptCam", egl)
        val src = factory.createVideoSource(cap.isScreencast)
        cap.initialize(texHelper, context.applicationContext, src.capturerObserver)
        try {
            cap.startCapture(1280, 720, 30)
        } catch (e: Exception) {
            try { cap.dispose() } catch (_: Exception) {}
            try { src.dispose() } catch (_: Exception) {}
            try { texHelper.dispose() } catch (_: Exception) {}
            return null
        }
        val vt = factory.createVideoTrack("tablet-cam", src)
        capturer = cap
        helper = texHelper
        source = src
        track = vt
        return vt
    }

    fun switchCamera(onDone: ((Boolean) -> Unit)? = null, onError: ((String) -> Unit)? = null): Boolean {
        val cap = capturer ?: return false
        cap.switchCamera(object : CameraVideoCapturer.CameraSwitchHandler {
            override fun onCameraSwitchDone(isFrontCamera: Boolean) {
                frontFacing = isFrontCamera
                onDone?.invoke(isFrontCamera)
            }
            override fun onCameraSwitchError(errorDescription: String?) {
                onError?.invoke(errorDescription ?: "switch_error")
            }
        })
        return true
    }

    fun stop() {
        val cap = capturer; capturer = null
        val t = track; track = null
        val src = source; source = null
        val h = helper; helper = null
        try { cap?.stopCapture() } catch (_: Exception) {}
        try { cap?.dispose() } catch (_: Exception) {}
        try { t?.dispose() } catch (_: Exception) {}
        try { src?.dispose() } catch (_: Exception) {}
        try { h?.dispose() } catch (_: Exception) {}
    }
}
