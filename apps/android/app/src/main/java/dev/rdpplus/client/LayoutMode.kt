package dev.rdpplus.client

enum class LayoutMode { PHONE, TABLET }

fun layoutMode(smallestScreenWidthDp: Int): LayoutMode =
    if (smallestScreenWidthDp >= 600) LayoutMode.TABLET else LayoutMode.PHONE

data class DevicePresentation(val online: Boolean, val local: Boolean, val expired: Boolean) {
    val connectEnabled get() = online && !local && !expired
    val disabledReason get() = when {
        local -> "这是本机"
        !online -> "设备离线，无法连接"
        expired -> "授权已过期，请重新输入验证码"
        else -> ""
    }
}

fun onlineDeviceCount(items: List<DevicePresentation>) = items.count { it.online && !it.local }
