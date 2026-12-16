package dev.rdpplus.client

import java.util.concurrent.atomic.AtomicReference

/** One initial carrier decision. There is no transport recovery or timer after selection. */
internal class DesktopVideoSelection {
    private enum class Carrier { RDPT, WEBRTC }
    private val carrier = AtomicReference<Carrier?>()
    val rdptSelected: Boolean get() = carrier.get() == Carrier.RDPT
    val webrtcSelected: Boolean get() = carrier.get() == Carrier.WEBRTC

    /** Called on the decoder thread before a frame can reach the renderer. */
    fun acceptRdptFrame(): Boolean = carrier.compareAndSet(null, Carrier.RDPT) || rdptSelected
    /** Called before the original WebRTC video is resumed. Late RDPT frames are rejected. */
    fun selectWebrtc(): Boolean = carrier.compareAndSet(null, Carrier.WEBRTC)
}
