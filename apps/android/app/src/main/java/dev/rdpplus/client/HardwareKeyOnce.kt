package dev.rdpplus.client

/** Consumed edges shared by pre-IME, dispatch and shortcut, including Android fallback copies. */
class HardwareKeyOnce {
    data class Edge(val device: Int, val downTime: Long, val eventTime: Long, val action: Int, val repeat: Int, val scan: Int)
    private val handled = ArrayDeque<Edge>()
    fun duplicate(edge: Edge, fallback: Boolean): Boolean = handled.any {
        it.device == edge.device && it.downTime == edge.downTime && it.action == edge.action &&
            it.repeat == edge.repeat && it.scan == edge.scan && (fallback || edge.scan == 1 || it.eventTime == edge.eventTime)
    }
    fun consumed(edge: Edge) { if (handled.size == 64) handled.removeFirst(); handled.addLast(edge) }
    fun clear() = handled.clear()
}
