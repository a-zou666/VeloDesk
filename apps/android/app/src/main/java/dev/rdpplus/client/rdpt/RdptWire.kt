package dev.rdpplus.client.rdpt

/** RDPT v3 datagrams. Layout is byte-for-byte compatible with core/include/rdpplus/rdpt/wire.hpp. */
internal object RdptWire {
    const val MAGIC = 0x5452
    const val VERSION = 1
    const val SHARD = 1
    const val FEEDBACK = 2
    const val PING = 3
    const val PONG = 4
    const val WINDOW_PARITY = 5
    const val BUNDLE = 6
    const val COMMON_SIZE = 12
    const val SHARD_HEADER_SIZE = 32
    const val FEEDBACK_HEADER_SIZE = 28
    const val NACK_SIZE = 8
    const val MAX_NACKS = 64
    const val WHOLE_FRAME = 0xFF
    const val MAX_SHARD_PAYLOAD = 1100
    const val MAX_DATA_SHARDS_PER_BLOCK = 64
    const val VIDEO_HEADER_SIZE = 8
    const val MAX_PLAINTEXT = 1206
    const val MAX_BUNDLE_SHARDS = 4
    const val BUNDLE_HEADER_SIZE = COMMON_SIZE + 2
    const val MAX_SWRS_ROW = 190

    const val SHARD_KEY = 1
    const val SHARD_RECOVERY = 2
    const val SHARD_DROPPABLE = 4
    const val SHARD_GDR = 8
    const val SHARD_FINAL_STATIC = 16
    const val FEEDBACK_KEY = 1
    const val FEEDBACK_ACK = 2
    const val FEEDBACK_REF_INVALID = 4
    const val FEEDBACK_DELIVERY = 8
    const val FEEDBACK_DECODED = 16
    const val FEEDBACK_IDLE = 32

    fun get(p: ByteArray, at: Int, n: Int): Long { var v=0L; for(i in 0 until n) v = v or ((p[at+i].toLong() and 255) shl (8*i)); return v }
    fun put(out: java.io.ByteArrayOutputStream, v: Long, n: Int) { for(i in 0 until n) out.write(((v ushr (8*i)) and 255).toInt()) }
    fun common(o: java.io.ByteArrayOutputStream, type:Int, session:Long, seq:Long) { put(o,MAGIC.toLong(),2);put(o,VERSION.toLong(),1);put(o,type.toLong(),1);put(o,session,4);put(o,seq,4) }

    data class Layout(val shardLen:Int,val ks:IntArray) { val shards get()=ks.sum(); fun firstShard(block:Int)=(0 until block).sumOf { ks[it] } }
    fun layout(size:Long):Layout? {
        if(size<=0 || size>255L*MAX_SHARD_PAYLOAD*MAX_DATA_SHARDS_PER_BLOCK)return null
        val n=((size+MAX_SHARD_PAYLOAD-1)/MAX_SHARD_PAYLOAD).toInt();val blocks=(n+MAX_DATA_SHARDS_PER_BLOCK-1)/MAX_DATA_SHARDS_PER_BLOCK
        if(blocks>255)return null
        return Layout(((size+n-1)/n).toInt(),IntArray(blocks){n/blocks+if(it<n%blocks)1 else 0})
    }
    data class ShardHeader(val session:Long,val seq:Long,val frame:Long,val size:Long,val captureMs:Long,val block:Int,val blocks:Int,val k:Int,val index:Int,val flags:Int,val len:Int) {
        val key get()=flags and SHARD_KEY!=0; val recovery get()=flags and SHARD_RECOVERY!=0; val droppable get()=flags and SHARD_DROPPABLE!=0; val gdr get()=flags and SHARD_GDR!=0; val finalStatic get()=flags and SHARD_FINAL_STATIC!=0
    }
    private fun validShard(h:ShardHeader,idle:Boolean)=h.session!=0L&&h.size>0&&h.size<=255L*MAX_SHARD_PAYLOAD*MAX_DATA_SHARDS_PER_BLOCK&&h.len in 1..MAX_SHARD_PAYLOAD&&h.k in 1..MAX_DATA_SHARDS_PER_BLOCK&&h.blocks>0&&h.block<h.blocks&&h.index<255&&h.flags and 0xE0==0&&(!h.finalStatic||idle)&&!(h.droppable&&(h.key||h.recovery||h.finalStatic))
    fun type(p:ByteArray,n:Int=p.size):Int? { if(n<COMMON_SIZE||n>MAX_PLAINTEXT||p.size<n||get(p,0,2).toInt()!=MAGIC||(p[2].toInt() and 255)!=VERSION)return null;val t=p[3].toInt() and 255;if(t !in SHARD..BUNDLE)return null;if((t==PING||t==PONG)&&n!=COMMON_SIZE+4)return null;if(t!=PING&&t!=PONG&&get(p,4,4)==0L)return null;return t }
    fun decodeShard(p:ByteArray,n:Int=p.size,idle:Boolean=false):ShardHeader? { if(type(p,n)!=SHARD||n<SHARD_HEADER_SIZE)return null;val h=ShardHeader(get(p,4,4),get(p,8,4),get(p,12,4),get(p,16,4),get(p,20,4),p[24].toInt() and 255,p[25].toInt() and 255,p[26].toInt() and 255,p[27].toInt() and 255,p[28].toInt() and 255,get(p,30,2).toInt());return h.takeIf{n==SHARD_HEADER_SIZE+h.len&&p[29].toInt()==0&&validShard(it,idle)} }
    fun encodeShard(h:ShardHeader,shard:ByteArray,idle:Boolean=false):ByteArray { require(shard.size>=h.len&&validShard(h,idle));return java.io.ByteArrayOutputStream(SHARD_HEADER_SIZE+h.len).also{o->common(o,SHARD,h.session,h.seq);put(o,h.frame,4);put(o,h.size,4);put(o,h.captureMs,4);put(o,h.block.toLong(),1);put(o,h.blocks.toLong(),1);put(o,h.k.toLong(),1);put(o,h.index.toLong(),1);put(o,h.flags.toLong(),1);put(o,0,1);put(o,h.len.toLong(),2);o.write(shard,0,h.len)}.toByteArray() }

    data class BundleView(val session:Long,val seq:Long,val shards:List<ByteArray>)
    private fun sameBundleClass(a:ShardHeader,b:ShardHeader)=a.session==b.session&&(a.index>=a.k)==(b.index>=b.k)&&(a.key||a.recovery)==(b.key||b.recovery)&&a.droppable==b.droppable
    fun decodeBundle(p:ByteArray,n:Int=p.size,idle:Boolean=false):BundleView? { if(type(p,n)!=BUNDLE||n<BUNDLE_HEADER_SIZE||p[13].toInt()!=0)return null;val count=p[12].toInt() and 255;if(count !in 2..MAX_BUNDLE_SHARDS)return null;var at=BUNDLE_HEADER_SIZE;val out=ArrayList<ByteArray>(count);val hs=ArrayList<ShardHeader>(count);repeat(count){if(n-at<2)return null;val len=get(p,at,2).toInt();at+=2;if(len>n-at)return null;val inner=p.copyOfRange(at,at+len);at+=len;val h=decodeShard(inner,inner.size,idle)?:return null;if(h.session!=get(p,4,4)||(hs.isNotEmpty()&&!sameBundleClass(hs[0],h))||hs.any{it.seq==h.seq})return null;hs+=h;out+=inner};if(at!=n||n>MAX_PLAINTEXT)return null;return BundleView(get(p,4,4),get(p,8,4),out) }
    fun encodeBundle(session:Long,seq:Long,shards:List<ByteArray>,idle:Boolean=false):ByteArray { require(shards.size in 2..MAX_BUNDLE_SHARDS);val hs=shards.map{decodeShard(it,it.size,idle)?:error("invalid bundle shard")};require(hs.all{it.session==session}&&hs.zipWithNext().all{sameBundleClass(it.first,it.second)}&&hs.map{it.seq}.toSet().size==hs.size);val total=BUNDLE_HEADER_SIZE+shards.sumOf{it.size+2};require(total<=MAX_PLAINTEXT);return java.io.ByteArrayOutputStream(total).also{o->common(o,BUNDLE,session,seq);put(o,shards.size.toLong(),1);put(o,0,1);shards.forEach{put(o,it.size.toLong(),2);o.write(it)}}.toByteArray() }

    data class Nack(val frame:Long,val block:Int,val have:Int)
    data class Feedback(val session:Long,val seq:Long,val received:Long,val lost:Long,val runs:Long,val keyRequest:Boolean,val nacks:List<Nack>,val delayMs:Int=0,val refInvalid:Boolean=false,val hasAck:Boolean=false,val ackFrame:Long=0L,val hasDelivery:Boolean=false,val deliveredBytes:Long=0L,val deliveryWindowMs:Int=0,val hasDecoded:Boolean=false,val decodedFrame:Long=0L,val hasIdle:Boolean=false,val idleEpoch:Long=0L)
    private fun validFeedback(f: Feedback) =
        f.session != 0L && f.nacks.size <= MAX_NACKS &&
            (!f.hasDelivery || f.deliveryWindowMs in 1..65535) &&
            (!f.refInvalid || (f.hasAck && !f.keyRequest)) &&
            (!f.hasIdle || (f.hasDecoded && !f.refInvalid && !f.keyRequest)) &&
            f.nacks.all { it.have in 0 until MAX_DATA_SHARDS_PER_BLOCK && (it.block != WHOLE_FRAME || it.have == 0) }

    // C3 extensions are independent and follow the complete NACK array in bit order.
    private fun feedbackSize(flags: Int, count: Int): Int {
        var size = FEEDBACK_HEADER_SIZE + count * NACK_SIZE
        if (flags and FEEDBACK_ACK != 0) size += 4
        if (flags and FEEDBACK_DELIVERY != 0) size += 6
        if (flags and FEEDBACK_DECODED != 0) size += 4
        if (flags and FEEDBACK_IDLE != 0) size += 4
        return size
    }

    fun encodeFeedback(f: Feedback): ByteArray {
        require(validFeedback(f))
        var flags = 0
        if (f.keyRequest) flags = flags or FEEDBACK_KEY
        if (f.hasAck) flags = flags or FEEDBACK_ACK
        if (f.refInvalid) flags = flags or FEEDBACK_REF_INVALID
        if (f.hasDelivery) flags = flags or FEEDBACK_DELIVERY
        if (f.hasDecoded) flags = flags or FEEDBACK_DECODED
        if (f.hasIdle) flags = flags or FEEDBACK_IDLE
        val out = java.io.ByteArrayOutputStream(feedbackSize(flags, f.nacks.size))
        common(out, FEEDBACK, f.session, f.seq)
        put(out, f.received, 4)
        put(out, f.lost, 4)
        put(out, f.runs, 4)
        out.write(flags)
        out.write(f.nacks.size)
        put(out, f.delayMs.coerceIn(0, 65535).toLong(), 2)
        for (nack in f.nacks) {
            put(out, nack.frame, 4)
            out.write(nack.block)
            out.write(nack.have)
            put(out, 0, 2)
        }
        if (f.hasAck) put(out, f.ackFrame, 4)
        if (f.hasDelivery) {
            put(out, f.deliveredBytes, 4)
            put(out, f.deliveryWindowMs.toLong(), 2)
        }
        if (f.hasDecoded) put(out, f.decodedFrame, 4)
        if (f.hasIdle) put(out, f.idleEpoch, 4)
        return out.toByteArray()
    }

    fun decodeFeedback(p: ByteArray, n: Int = p.size, expectedSession: Long = 0L): Feedback? {
        if (type(p, n) != FEEDBACK || n < FEEDBACK_HEADER_SIZE) return null
        val session = get(p, 4, 4)
        if (expectedSession != 0L && session != expectedSession) return null
        val flags = p[24].toInt() and 255
        val count = p[25].toInt() and 255
        if (flags and 0xC0 != 0 || count > MAX_NACKS || n != feedbackSize(flags, count)) return null

        var at = FEEDBACK_HEADER_SIZE
        val nacks = ArrayList<Nack>(count)
        repeat(count) {
            if (p[at + 6].toInt() != 0 || p[at + 7].toInt() != 0) return null
            nacks.add(Nack(get(p, at, 4), p[at + 4].toInt() and 255, p[at + 5].toInt() and 255))
            at += NACK_SIZE
        }
        fun extension(bit: Int, size: Int): Long {
            if (flags and bit == 0) return 0L
            return get(p, at, size).also { at += size }
        }
        return Feedback(
            session, get(p, 8, 4), get(p, 12, 4), get(p, 16, 4), get(p, 20, 4),
            keyRequest = flags and FEEDBACK_KEY != 0, nacks = nacks, delayMs = get(p, 26, 2).toInt(),
            refInvalid = flags and FEEDBACK_REF_INVALID != 0,
            hasAck = flags and FEEDBACK_ACK != 0, ackFrame = extension(FEEDBACK_ACK, 4),
            hasDelivery = flags and FEEDBACK_DELIVERY != 0, deliveredBytes = extension(FEEDBACK_DELIVERY, 4),
            deliveryWindowMs = extension(FEEDBACK_DELIVERY, 2).toInt(),
            hasDecoded = flags and FEEDBACK_DECODED != 0, decodedFrame = extension(FEEDBACK_DECODED, 4),
            hasIdle = flags and FEEDBACK_IDLE != 0, idleEpoch = extension(FEEDBACK_IDLE, 4)
        ).takeIf { validFeedback(it) }
    }

    data class VideoHeader(val width:Int,val height:Int,val key:Boolean,val codec:Int=0)
    fun decodeVideoHeader(p: ByteArray): VideoHeader? {
        if (p.size <= VIDEO_HEADER_SIZE || p[4].toInt() and 0xFE != 0 ||
            p[6].toInt() != 0 || p[7].toInt() != 0) return null
        val h = VideoHeader(get(p, 0, 2).toInt(), get(p, 2, 2).toInt(), p[4].toInt() == 1, p[5].toInt() and 255)
        return h.takeIf { it.width > 0 && it.height > 0 }
    }
    data class WindowParityHeader(val session:Long,val seq:Long,val baseSeq:Long,val windowLen:Int,val payloadLen:Int,val seed:Long,val parity:ByteArray)
    private fun validWindow(h:WindowParityHeader,swrs:Boolean)=h.session!=0L&&h.windowLen in 1..64&&h.payloadLen in 1..1150&&(!swrs||(h.windowLen>=4&&h.seed<=MAX_SWRS_ROW&&h.payloadLen>SHARD_HEADER_SIZE-COMMON_SIZE&&h.payloadLen<=SHARD_HEADER_SIZE-COMMON_SIZE+MAX_SHARD_PAYLOAD))
    fun decodeWindowParity(p: ByteArray, n: Int = p.size, swrs: Boolean = false): WindowParityHeader? {
        if (type(p, n) != WINDOW_PARITY || n < 24) return null
        val len = get(p, 18, 2).toInt()
        if (n != 24 + len) return null
        val h = WindowParityHeader(get(p, 4, 4), get(p, 8, 4), get(p, 12, 4),
            get(p, 16, 2).toInt(), len, get(p, 20, 4), p.copyOfRange(24, n))
        return h.takeIf { validWindow(it, swrs) }
    }
    fun encodeWindowParity(h:WindowParityHeader,swrs:Boolean=false):ByteArray { require(h.parity.size>=h.payloadLen&&validWindow(h,swrs));return java.io.ByteArrayOutputStream(24+h.payloadLen).also{o->common(o,WINDOW_PARITY,h.session,h.seq);put(o,h.baseSeq,4);put(o,h.windowLen.toLong(),2);put(o,h.payloadLen.toLong(),2);put(o,h.seed,4);o.write(h.parity,0,h.payloadLen)}.toByteArray() }
    fun encodePing(type:Int,session:Long,seq:Long,timeUs:Long):ByteArray { require(type==PING||type==PONG);return java.io.ByteArrayOutputStream(COMMON_SIZE+4).also{o->common(o,type,session,seq);put(o,timeUs,4)}.toByteArray() }
}
