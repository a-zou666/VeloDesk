package dev.rdpplus.client
import kotlin.math.abs
import kotlin.math.ceil

class ScrollDiagnostics {
    private val recent = ArrayDeque<String>()
    private var active = false
    private var mode = ""
    private var started = 0L
    private var touches = 0
    private var oneContact = 0
    private var twoContacts = 0
    private var manyContacts = 0
    private var scrollHits = 0
    private var pendingEvents = 0
    private var sendFailures = 0
    private var wheels = 0
    private var x = 0L
    private var y = 0L
    private var units = 0L
    private var lastSend: Long? = null
    private val intervals = mutableListOf<Long>()
    fun begin(now: Long, value: String) {
        finish(now);active=true;started=now;mode=value;touches=0;wheels=0;x=0;y=0;units=0;lastSend=null;intervals.clear()
        oneContact=0;twoContacts=0;manyContacts=0;scrollHits=0;pendingEvents=0;sendFailures=0
    }
    fun touch(contacts: Int = 1) { if(active) { touches++;when(contacts){1->oneContact++;2->twoContacts++;else->manyContacts++} } }
    fun hitScroll() { if(active) scrollHits++ }
    fun pending() { if(active) pendingEvents++ }
    fun failed() { if(active) sendFailures++ }
    fun wheel(now: Long, dx: Int, dy: Int) {
        if(!active) return
        lastSend?.let { intervals.add(now-it) };lastSend=now;wheels++;x+=dx;y+=dy;units+=abs(dx.toLong())+abs(dy.toLong())
    }
    private fun summary(now: Long): String {
        val sorted=intervals.sorted()
        fun percentile(p: Double) = if(sorted.isEmpty()) 0 else sorted[(ceil(sorted.size*p).toInt()-1).coerceAtLeast(0)]
        return "SCROLL mode=$mode touch_events=$touches contacts_1=$oneContact contacts_2=$twoContacts contacts_3plus=$manyContacts scroll_hits=$scrollHits pending=$pendingEvents send_failures=$sendFailures wheel_sends=$wheels units_x=$x units_y=$y units_abs=$units interval_p50_ms=${percentile(.5)} interval_p95_ms=${percentile(.95)} interval_max_ms=${sorted.lastOrNull() ?: 0} duration_ms=${now-started}"
    }
    fun finish(now: Long) { if(active) { if(recent.size==24)recent.removeFirst();recent.addLast(summary(now));active=false } }
    fun snapshot(now: Long) = (recent.toList()+if(active)listOf(summary(now)) else emptyList()).joinToString("\n")
}
