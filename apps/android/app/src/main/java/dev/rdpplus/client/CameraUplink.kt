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

    private fun disposeStartupResources() {
        try {
            capturer?.stopCapture()
        } finally {
            try {
                capturer?.dispose()
            } finally {
                try {
                    track?.dispose()
                } finally {
                    try {
                        source?.dispose()
                    } finally {
                        try {
                            helper?.dispose()
                        } finally {
                            capturer = null
                            helper = null
                            source = null
                            track = null
                        }
                    }
                }
            }
        }
    }

    fun start(front: Boolean = true, onError: ((String) -> Unit)? = null): VideoTrack? {
        check(capturer == null)
        try {
            val enumerator = Camera2Enumerator(context)
            val names = enumerator.deviceNames
            if (names.isEmpty()) return null
            val chosen = names.firstOrNull { if (front) enumerator.isFrontFacing(it) else enumerator.isBackFacing(it) }
                ?: names.first()
            val events = object : CameraVideoCapturer.CameraEventsHandler {
                override fun onCameraError(errorDescription: String?) { onError?.invoke(errorDescription ?: "error") }
                override fun onCameraDisconnected() { onError?.invoke("disconnected") }
                override fun onCameraFreezed(errorDescription: String?) {}
                override fun onCameraOpening(cameraName: String?) {}
                override fun onFirstFrameAvailable() {}
                override fun onCameraClosed() {}
            }
            val cap = enumerator.createCapturer(chosen, events) ?: return null
            // Assign ownership as each resource is created so partial startup can roll back.
            capturer = cap
            val texHelper = SurfaceTextureHelper.create("RdptCam", egl)
            if (texHelper == null) {
                disposeStartupResources()
                onError?.invoke("camera_helper_unavailable")
                return null
            }
            helper = texHelper
            val src = factory.createVideoSource(cap.isScreencast)
            source = src
            cap.initialize(texHelper, context.applicationContext, src.capturerObserver)
            cap.startCapture(1280, 720, 30)
            val vt = factory.createVideoTrack("tablet-cam", src)
            if (vt == null) {
                disposeStartupResources()
                onError?.invoke("camera_track_unavailable")
                return null
            }
            track = vt
            frontFacing = enumerator.isFrontFacing(chosen)
            return vt
        } catch (error: Exception) {
            disposeStartupResources()
            onError?.invoke(error.message ?: "camera_start_failed")
            return null
        }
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

    /** Called once, after the sender is detached and ownership has moved off main. */
    fun stop() {
        check(android.os.Looper.myLooper() !== android.os.Looper.getMainLooper())
        disposeStartupResources()
    }
}
