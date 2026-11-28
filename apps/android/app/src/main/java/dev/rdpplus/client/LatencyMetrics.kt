package dev.rdpplus.client

/** Interval means; cumulative processing includes buffer time, so never sum the two. */
object LatencyMetrics {
    fun averageMs(current: Map<String, Any>, previous: Map<String, Any>?, total: String, count: String): Double? {
        fun number(map:Map<String,Any>?,key:String)=(map?.get(key) as? Number)?.toDouble()?.takeIf{it.isFinite()&&it>=0}
        val seconds=number(current,total)?:return null
        val priorSeconds=number(previous,total)?:return null
        val samples=number(current,count)?:return null
        val priorSamples=number(previous,count)?:return null
        if(seconds<priorSeconds || samples<=priorSamples)return null
        return (seconds-priorSeconds)*1000/(samples-priorSamples)
    }
    /** Interval loss in percent: newly lost / (newly lost + newly received). */
    fun lossPercent(current: Map<String, Any>, previous: Map<String, Any>?): Double? {
        val lost=delta(current,previous,"packetsLost")?:return null
        val received=delta(current,previous,"packetsReceived")?:return null
        val total=lost+received
        return if(total>0) (lost.coerceAtLeast(0.0)*100/total).coerceIn(0.0,100.0) else null
    }
    /** Non-negative counter increase since the previous report. */
    fun delta(current: Map<String, Any>, previous: Map<String, Any>?, key: String): Double? {
        val now=(current[key] as? Number)?.toDouble()?.takeIf{it.isFinite()}?:return null
        val before=(previous?.get(key) as? Number)?.toDouble()?.takeIf{it.isFinite()}?:return null
        return (now-before).takeIf{it>=0}
    }
    fun label(value:Double?):String=value?.takeIf{it.isFinite()&&it>=0}?.let{String.format(java.util.Locale.US,"%.1f",it)}?:"—"
    /** Standard deviation of the interval between decoded frames, in ms; uneven pacing shows up here before the frame rate drops. */
    fun frameIntervalJitterMs(current: Map<String, Any>, previous: Map<String, Any>?): Double? {
        val sum=delta(current,previous,"totalInterFrameDelay")?:return null
        val squares=delta(current,previous,"totalSquaredInterFrameDelay")?:return null
        val count=delta(current,previous,"framesDecoded")?.takeIf{it>1}?:return null
        val mean=sum/count
        return kotlin.math.sqrt((squares/count-mean*mean).coerceAtLeast(0.0))*1000
    }
}
