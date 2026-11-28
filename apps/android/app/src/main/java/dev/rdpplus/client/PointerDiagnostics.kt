package dev.rdpplus.client

/** Counts only: no pointer coordinates, typed keys, device names or identifiers. */
class PointerDiagnostics {
    private val routes = linkedMapOf<String, LongArray>()
    var captureChanges = 0; private set
    var hostCorrections = 0; private set
    var touches = 0; private set
    fun captureChanged() { captureChanges++ }
    fun hostCorrection() { hostCorrections++ }
    fun touch() { touches++ }
    fun record(source:Int, tool:Int, captured:Boolean, mode:PointerRouting.Mode,
               moving:Boolean, history:Int, axesDiffer:Boolean) {
        val key = "source=${source.toString(16)} tool=$tool captured=$captured mode=$mode"
        if(key !in routes && routes.size>=8) return
        val counts=routes.getOrPut(key){LongArray(4)}
        counts[0]++; if(moving)counts[1]++; counts[2]+=history; if(axesDiffer)counts[3]++
    }
    fun snapshot():String = buildString {
        appendLine("POINTER captureChanges=$captureChanges hostCorrections=$hostCorrections touchEvents=$touches")
        routes.forEach { (key,c) -> appendLine("$key events=${c[0]} moving=${c[1]} history=${c[2]} axesDiffer=${c[3]}") }
    }.trimEnd()
}
