package dev.rdpplus.client

object IceServers {
    fun stunUrls(turnUrls: List<String>): List<String> = turnUrls
        .filter { it.startsWith("turn:") && !it.contains("transport=tcp") }
        .map { it.removePrefix("turn:").substringBefore('?') }
        .filter { it.isNotEmpty() && it.none { c -> c in " /@\r\n" } }
        .map { "stun:$it" }.distinct()
    /** TURN over TCP: unaffected by carriers that throttle long UDP flows. */
    fun tcpUrls(turnUrls: List<String>): List<String> = turnUrls.filter { it.startsWith("turn:") && it.contains("transport=tcp") }
}
