package dev.rdpplus.audioout

/** Availability only; capture and routing remain in AudioOutService. */
data class AudioUiState(val active:Boolean, val starting:Boolean, val waiting:Boolean,
                        val stopping:Boolean, val serviceReady:Boolean, val hasOutput:Boolean) {
    val modeEnabled get() = !active && !starting && !waiting && !stopping
    val outputEnabled get() = hasOutput && !starting && !waiting && !stopping
    val toggleEnabled get() = serviceReady && !starting && !waiting && !stopping && (hasOutput || active)
}
