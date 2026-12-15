package dev.rdpplus.client

/** User-facing descriptions of the connection path choices in Android settings. */
internal object ConnectionPathPresentation {
    val options = arrayOf(
        "自动（按可用网络选择直连或服务器中转）",
        "仅使用抗丢包服务器中转"
    )

    const val explanation =
        "自动模式优先尝试局域网直连，跨网时优先使用服务器中转。公网 IPv6 受限时可选择仅中转。"
}
