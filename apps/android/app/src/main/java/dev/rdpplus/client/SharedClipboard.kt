package dev.rdpplus.client

import android.content.ClipData
import android.content.ClipDescription
import android.content.ClipboardManager
import android.content.Context
import android.os.Build

/** Active-session text synchronization (no files). Android only allows reads while focused. */
class SharedClipboard(context:Context,private val send:(String)->Boolean) {
    private val manager=context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
    private var last:String?=null
    private var hadSyncedText=false
    private var enabled=false
    private val listener=ClipboardManager.OnPrimaryClipChangedListener { publish(initialScan=false) }
    fun start(){
        if(enabled){publish(initialScan=false);return}
        enabled=true
        manager.addPrimaryClipChangedListener(listener)
        publish(initialScan=true)
    }
    fun stop(){
        enabled=false
        manager.removePrimaryClipChangedListener(listener)
        last=null
        hadSyncedText=false
    }
    fun push(value:String,force:Boolean=false):Boolean {
        val safe=sanitizeForSync(value)
        if(!enabled||!valid(safe))return false
        if(!force&&safe==last)return true
        return if(send(safe)){
            last=safe
            hadSyncedText=safe.isNotEmpty()
            true
        }else false
    }
    fun publish(initialScan:Boolean=false){
        if(!enabled)return
        try {
            val clip=manager.primaryClip?:return
            if(clip.itemCount==0)return
            val desc=clip.description
            val hasTextMime=desc?.hasMimeType(ClipDescription.MIMETYPE_TEXT_PLAIN)==true ||
                desc?.hasMimeType(ClipDescription.MIMETYPE_TEXT_HTML)==true
            val item=clip.getItemAt(0)
            val uriScheme=item.uri?.scheme
            val decided=classifyClipItem(
                hasTextMime=hasTextMime,
                itemText=item.text,
                itemUriScheme=uriScheme,
                initialScan=initialScan,
                hadSyncedText=hadSyncedText
            )?:return
            if(decided.isEmpty()){
                if(last!=""&&send("")){
                    last=""
                    hadSyncedText=false
                }
                return
            }
            if(valid(decided)&&decided!=last&&send(decided)){
                last=decided
                hadSyncedText=true
            }
        }catch(_:SecurityException){}
    }
    fun receive(value:String){
        if(!enabled||!valid(value)||value==last)return
        try{
            last=value
            hadSyncedText=false
            if(value.isEmpty()){
                if(Build.VERSION.SDK_INT>=Build.VERSION_CODES.P)manager.clearPrimaryClip()
                else manager.setPrimaryClip(ClipData.newPlainText("VeloDesk",""))
            }else{
                manager.setPrimaryClip(ClipData.newPlainText("VeloDesk",value))
            }
        }catch(_:SecurityException){last=null}
    }
    companion object {
        const val MAX_UNITS = 32768
        fun valid(value:String):Boolean {
            if(value.length>MAX_UNITS||value.contains('\u0000'))return false
            var i=0;while(i<value.length){val c=value[i++];if(Character.isHighSurrogate(c)){if(i==value.length||!Character.isLowSurrogate(value[i++]))return false}else if(Character.isLowSurrogate(c))return false};return true
        }
        /**
         * Classifies a primary clip item for text-only sync.
         * Returns null when nothing should be sent, "" to clear previously synced remote text
         * (e.g. when a file/media URI was copied), or sanitized plain text <= MAX_UNITS UTF-16 units.
         */
        fun classifyClipItem(
            hasTextMime:Boolean,
            itemText:CharSequence?,
            itemUriScheme:String?,
            initialScan:Boolean,
            hadSyncedText:Boolean
        ):String? {
            val scheme=itemUriScheme?.lowercase()
            val isFileUriScheme=scheme=="file"||scheme=="content"
            val trimmedText=itemText?.toString()?.trim()
            val looksLikeFileUri=trimmedText!=null&&(
                trimmedText.startsWith("content://",ignoreCase=true)||
                trimmedText.startsWith("file://",ignoreCase=true)
            )
            if(isFileUriScheme&&(!hasTextMime||trimmedText.isNullOrEmpty()||looksLikeFileUri)){
                return if(!initialScan&&hadSyncedText)"" else null
            }
            if(itemText==null)return null
            val safe=sanitizeUserText(itemText.toString())
            if(safe.isEmpty())return if(!initialScan&&hadSyncedText)"" else null
            return safe
        }
        /** Cleans NUL/unpaired surrogates and truncates on a UTF-16 boundary without diagnostic markers. */
        fun sanitizeUserText(value:String):String {
            val out=StringBuilder(value.length.coerceAtMost(MAX_UNITS))
            var i=0
            while(i<value.length&&out.length<MAX_UNITS){
                val c=value[i++]
                if(c=='\u0000')continue
                if(Character.isHighSurrogate(c)){
                    if(i<value.length&&Character.isLowSurrogate(value[i])){
                        if(out.length+2>MAX_UNITS)break
                        out.append(c).append(value[i++])
                    }else{
                        out.append('\uFFFD')
                    }
                }else if(Character.isLowSurrogate(c)){
                    out.append('\uFFFD')
                }else{
                    out.append(c)
                }
            }
            return out.toString()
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
            if(cleaned.length<=MAX_UNITS)return cleaned.toString()
            val marker="\n...[已截断]...\n"
            var headEnd=4096.coerceAtMost(cleaned.length)
            if(headEnd>0&&Character.isHighSurrogate(cleaned[headEnd-1]))headEnd--
            val tailBudget=(MAX_UNITS-headEnd-marker.length).coerceAtLeast(0)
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
