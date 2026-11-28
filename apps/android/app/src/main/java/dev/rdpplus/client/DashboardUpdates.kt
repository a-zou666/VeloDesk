package dev.rdpplus.client

/** Same keys and display values produce no view mutations. */
object DashboardUpdates {
    data class Row(val key: String, val value: String)
    data class Delta(val removed: Set<String>, val changed: Set<String>, val orderChanged: Boolean) {
        val unchanged get() = removed.isEmpty() && changed.isEmpty() && !orderChanged
    }
    fun diff(old: List<Row>, fresh: List<Row>): Delta {
        require(fresh.map { it.key }.distinct().size == fresh.size)
        val before = old.associateBy { it.key }
        val keys = fresh.map { it.key }.toSet()
        return Delta(before.keys - keys, fresh.filter { before[it.key] != it }.map { it.key }.toSet(), old.map { it.key } != fresh.map { it.key })
    }
    fun interval(activeShare: Boolean) = if (activeShare) 5000L else 30000L
    fun due(foreground: Boolean, inFlight: Boolean, now: Long, last: Long, activeShare: Boolean) = foreground && !inFlight && now - last >= interval(activeShare)
    fun affectsBusy(userInitiated: Boolean) = userInitiated
}

object TrustedDevices {
    const val NOTICE = "以下设备可以不输入验证码直接连接本机，有效期 90 天"
    const val REMEMBER = "对方电脑会记住本设备 90 天，期间无需验证码；对方可随时撤销"
    const val LIFETIME = 90L * 86400
    data class Grant(val id: String, val name: String, val kind: String, val expires: Long, val lastConnected: Long) {
        // The existing registry creates a fixed 90-day grant and never renews it.
        val authorizedAt get() = expires - LIFETIME
    }
    fun valid(items: List<Grant>, now: Long) = items.filter { it.expires > now }.sortedBy { it.id }
    fun showSection(items: List<Grant>, now: Long) = valid(items, now).isNotEmpty()
    fun showRevokeAll(items: List<Grant>, now: Long) = valid(items, now).size > 1
    fun revokeAllowed(confirmed: Boolean) = confirmed
}
