package dev.rdpplus.client

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context

/** Active-session text synchronization. Android only allows reads while focused. */
class SharedClipboard(context:Context,private val send:(String)->Boolean) {
    private val manager=context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
    private var last:String?=null
    private var enabled=false
    private val listener=ClipboardManager.OnPrimaryClipChangedListener { publish() }
    fun start(){if(enabled){publish();return};enabled=true;manager.addPrimaryClipChangedListener(listener);publish()}
    fun stop(){enabled=false;manager.removePrimaryClipChangedListener(listener);last=null}
    fun push(value:String,force:Boolean=false):Boolean {
        val safe=sanitizeForSync(value)
        if(!enabled||!valid(safe))return false
        if(!force&&safe==last)return true
        return if(send(safe)){last=safe;true}else false
    }
    fun publish(){
        if(!enabled)return
        try {
            val clip=manager.primaryClip?:return
            if(clip.itemCount==0)return
            val value=clip.getItemAt(0).text?.toString()?:return
            if(valid(value)&&value!=last&&send(value))last=value
        }catch(_:SecurityException){}
    }
    fun receive(value:String){
        if(!enabled||!valid(value)||value==last)return
        try{last=value;manager.setPrimaryClip(ClipData.newPlainText("RDPPlus",value))}catch(_:SecurityException){last=null}
    }
    companion object {
        fun valid(value:String):Boolean {
            if(value.length>32768||value.contains('\u0000'))return false
            var i=0;while(i<value.length){val c=value[i++];if(Character.isHighSurrogate(c)){if(i==value.length||!Character.isLowSurrogate(value[i++]))return false}else if(Character.isLowSurrogate(c))return false};return true
        }
        fun sanitizeForSync(value:String):String {
            val cleaned=StringBuilder(value.length)
            var i=0
            while(i<value.length){
                val c=value[i++]
                if(c=='\u0000')continue
                if(Character.isHighSurrogate(c)){
                    if(i<value.length&&Character.isLowSurrogate(value[i]))cleaned.append(c).append(value[i++])
                    else cleaned.append('\uFFFD')
                }else if(Character.isLowSurrogate(c)){
                    cleaned.append('\uFFFD')
                }else{
                    cleaned.append(c)
                }
            }
            if(cleaned.length<=32768)return cleaned.toString()
            val marker="\n...[已截断]...\n"
            var headEnd=4096.coerceAtMost(cleaned.length)
            if(headEnd>0&&Character.isHighSurrogate(cleaned[headEnd-1]))headEnd--
            val tailBudget=(32768-headEnd-marker.length).coerceAtLeast(0)
            var tailStart=(cleaned.length-tailBudget).coerceAtLeast(headEnd)
            if(tailStart<cleaned.length&&Character.isLowSurrogate(cleaned[tailStart]))tailStart++
            return buildString(headEnd+marker.length+(cleaned.length-tailStart)) {
                append(cleaned,0,headEnd)
                append(marker)
                append(cleaned,tailStart,cleaned.length)
            }
        }
    }
}
