package dev.rdpplus.audioout

/** Only user-facing output categories; stable ordering always puts the built-in speaker first. */
object OutputDevices {
    enum class Kind(val label: String) { SPEAKER("内置扬声器"), EARPIECE("听筒"), BLUETOOTH("蓝牙"), WIRED("有线耳机"), OTHER("其他") }
    data class Device(val id: Int, val kind: Kind, val name: String, val output: Boolean = true)
    fun available(devices: List<Device>) = devices.filter { it.output && it.kind != Kind.OTHER }
        .sortedWith(compareBy<Device> { it.kind.ordinal }.thenBy { it.id })
    fun defaultSpeaker(devices: List<Device>): Int? = available(devices).firstOrNull { it.kind == Kind.SPEAKER }?.id
    fun selected(devices: List<Device>, id: Int): Device? = available(devices).firstOrNull { it.id == id }
}
