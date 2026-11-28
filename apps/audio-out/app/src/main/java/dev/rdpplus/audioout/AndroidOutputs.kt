package dev.rdpplus.audioout

import android.media.AudioDeviceInfo
import android.media.AudioManager

object AndroidOutputs {
    fun kind(type: Int) = when (type) {
        AudioDeviceInfo.TYPE_BUILTIN_SPEAKER -> OutputDevices.Kind.SPEAKER
        AudioDeviceInfo.TYPE_BUILTIN_EARPIECE -> OutputDevices.Kind.EARPIECE
        AudioDeviceInfo.TYPE_BLUETOOTH_A2DP, AudioDeviceInfo.TYPE_BLUETOOTH_SCO,
        AudioDeviceInfo.TYPE_BLE_HEADSET, AudioDeviceInfo.TYPE_BLE_SPEAKER, AudioDeviceInfo.TYPE_HEARING_AID -> OutputDevices.Kind.BLUETOOTH
        AudioDeviceInfo.TYPE_WIRED_HEADSET, AudioDeviceInfo.TYPE_WIRED_HEADPHONES, AudioDeviceInfo.TYPE_USB_HEADSET -> OutputDevices.Kind.WIRED
        else -> OutputDevices.Kind.OTHER
    }
    fun available(manager: AudioManager) = OutputDevices.available(manager.getDevices(AudioManager.GET_DEVICES_OUTPUTS).map {
        OutputDevices.Device(it.id, kind(it.type), it.productName.toString(), it.isSink)
    })
    fun native(manager: AudioManager, id: Int): AudioDeviceInfo {
        val device = manager.getDevices(AudioManager.GET_DEVICES_OUTPUTS).firstOrNull { it.id == id }
        require(device != null && kind(device.type) != OutputDevices.Kind.OTHER) { "所选输出设备已不可用" }
        return device
    }
}
