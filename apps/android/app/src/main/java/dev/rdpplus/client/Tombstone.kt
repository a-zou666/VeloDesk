package dev.rdpplus.client

import java.io.File
import java.io.IOException

/** Minimal decoder for AOSP debuggerd/proto/tombstone.proto; field numbers are from that schema. */
object Tombstone {
    data class Signal(
        val number: Int, val name: String, val code: Int, val codeName: String,
        val hasFaultAddress: Boolean, val faultAddress: Long
    )
    data class Frame(val relPc: Long, val fileName: String, val functionName: String, val functionOffset: Long)
    data class CrashThread(val id: Int, val name: String, val frames: List<Frame>)
    data class Record(val pid: Int, val tid: Int, val signal: Signal?, val abortMessage: String, val thread: CrashThread?) {
        fun summary(): String = buildString {
            appendLine("原生 tombstone pid=$pid tid=$tid")
            val signal = signal
            if (signal == null) appendLine("signal_info：缺失") else {
                appendLine("signal=${signal.number} (${signal.name}) code=${signal.code} (${signal.codeName})")
                appendLine("fault addr=${if (signal.hasFaultAddress) hex(signal.faultAddress) else "未提供"}")
            }
            appendLine("abort message=${abortMessage.ifEmpty { "未提供" }}")
            val thread = thread
            if (thread == null) appendLine("崩溃线程：tid=$tid 在 threads map 中缺失") else {
                appendLine("崩溃线程：${thread.name} (tid=$tid)")
                thread.frames.forEachIndexed { index, frame ->
                    val so = frame.fileName.substringAfterLast('/').ifEmpty { "<unknown>" }
                    append("#${index.toString().padStart(2, '0')} $so rel_pc=${hex(frame.relPc)}")
                    if (frame.functionName.isNotEmpty()) append(" ${frame.functionName}+${hex(frame.functionOffset)}")
                    appendLine()
                }
                if (thread.frames.isEmpty()) appendLine("崩溃线程 backtrace：未提供")
            }
        }.trimEnd()
    }

    fun parse(bytes: ByteArray): Record {
        val input = Proto(bytes)
        var pid = 0; var tid = 0; var signal: Signal? = null; var abortMessage = ""
        val threads = mutableMapOf<Int, CrashThread>()
        while (input.hasNext()) {
            when (val field = input.field()) {
                5 -> pid = input.integer().toInt()
                6 -> tid = input.integer().toInt()
                10 -> signal = parseSignal(input.message())
                14 -> abortMessage = input.string()
                16 -> {
                    val entry = input.message()
                    var key = 0; var thread: CrashThread? = null
                    while (entry.hasNext()) when (val item = entry.field()) {
                        1 -> key = entry.integer().toInt()
                        2 -> thread = parseThread(entry.message())
                        else -> entry.skip(item)
                    }
                    thread?.let { threads[key] = it }
                }
                else -> input.skip(field)
            }
        }
        return Record(pid, tid, signal, abortMessage, threads[tid])
    }

    private fun parseSignal(input: Proto): Signal {
        var number = 0; var name = ""; var code = 0; var codeName = ""
        var hasFault = false; var fault = 0L
        while (input.hasNext()) when (val field = input.field()) {
            1 -> number = input.integer().toInt()
            2 -> name = input.string()
            3 -> code = input.integer().toInt()
            4 -> codeName = input.string()
            8 -> hasFault = input.integer() != 0L
            9 -> fault = input.integer()
            else -> input.skip(field)
        }
        return Signal(number, name, code, codeName, hasFault, fault)
    }

    private fun parseThread(input: Proto): CrashThread {
        var id = 0; var name = ""
        val frames = mutableListOf<Frame>()
        while (input.hasNext()) when (val field = input.field()) {
            1 -> id = input.integer().toInt()
            2 -> name = input.string()
            4 -> if (frames.size < 30) frames += parseFrame(input.message()) else input.skip(field)
            else -> input.skip(field)
        }
        return CrashThread(id, name, frames)
    }

    private fun parseFrame(input: Proto): Frame {
        var relPc = 0L; var fileName = ""; var functionName = ""; var functionOffset = 0L
        while (input.hasNext()) when (val field = input.field()) {
            1 -> relPc = input.integer()
            4 -> functionName = input.string()
            5 -> functionOffset = input.integer()
            6 -> fileName = input.string()
            else -> input.skip(field)
        }
        return Frame(relPc, fileName, functionName, functionOffset)
    }

    private fun hex(value: Long) = "0x" + java.lang.Long.toUnsignedString(value, 16)

    /** Length-delimited messages share their byte array; unknown protobuf fields are skipped by wire type. */
    private class Proto(private val bytes: ByteArray, private var position: Int = 0, private val end: Int = bytes.size) {
        private var wire = -1
        fun hasNext() = position < end
        fun field(): Int {
            val tag = varint()
            val number = tag ushr 3
            require(number in 1..0x1fffffffL) { "Invalid protobuf field at byte $position" }
            wire = (tag and 7).toInt()
            return number.toInt()
        }
        fun integer(): Long { expect(0); return varint() }
        fun message(): Proto {
            expect(2)
            val size = length()
            val start = position
            position += size
            return Proto(bytes, start, position)
        }
        fun string(): String {
            expect(2)
            val size = length()
            val value = String(bytes, position, size, Charsets.UTF_8)
            position += size
            return value
        }
        fun skip(field: Int) {
            when (wire) {
                0 -> varint()
                1 -> advance(8)
                2 -> advance(length())
                3 -> {
                    while (true) {
                        require(hasNext()) { "Unterminated protobuf group at byte $position" }
                        val child = field()
                        if (wire == 4) {
                            require(child == field) { "Mismatched protobuf end group at byte $position" }
                            break
                        }
                        skip(child)
                    }
                }
                5 -> advance(4)
                else -> throw IllegalArgumentException("Invalid protobuf wire type $wire at byte $position")
            }
        }
        private fun expect(expected: Int) { require(wire == expected) { "Expected protobuf wire type $expected, got $wire at byte $position" } }
        private fun advance(size: Int) { require(size <= end - position) { "Truncated protobuf at byte $position" }; position += size }
        private fun length(): Int {
            val size = varint()
            require(size in 0..(end - position).toLong()) { "Truncated protobuf length at byte $position" }
            return size.toInt()
        }
        private fun varint(): Long {
            var value = 0L
            for (index in 0..9) {
                require(position < end) { "Truncated protobuf varint at byte $position" }
                val b = bytes[position++].toInt() and 255
                require(index < 9 || b <= 1) { "Overflowing protobuf varint at byte $position" }
                value = value or ((b and 127).toLong() shl (index * 7))
                if (b < 128) return value
            }
            throw IllegalArgumentException("Overflowing protobuf varint at byte $position")
        }
    }
}

/** Raw evidence and its readable summary share the system exit timestamp; retain the latest three exits. */
internal object TombstoneArchive {
    fun store(directory: File, timestamp: Long, bytes: ByteArray): String {
        if (!directory.isDirectory && !directory.mkdirs()) throw IOException("Cannot create ${directory.path}")
        val raw = File(directory, "$timestamp.pb")
        raw.writeBytes(bytes)
        val summary = try {
            Tombstone.parse(bytes).summary()
        } catch (e: IllegalArgumentException) {
            "tombstone 解析失败：${e.message}\n原始证据：${raw.name} (${bytes.size} bytes)"
        }
        File(directory, "$timestamp.txt").writeText(summary)
        val records = directory.listFiles { file -> file.extension == "pb" } ?: throw IOException("Cannot list ${directory.path}")
        records.sortedByDescending { it.nameWithoutExtension.toLong() }.drop(3).forEach {
            if (!it.delete()) throw IOException("Cannot prune ${it.path}")
            val text = File(directory, "${it.nameWithoutExtension}.txt")
            if (text.exists() && !text.delete()) throw IOException("Cannot prune ${text.path}")
        }
        return summary
    }

    fun report(directory: File): String {
        if (!directory.exists()) return ""
        val records = directory.listFiles { file -> file.extension == "txt" } ?: throw IOException("Cannot list ${directory.path}")
        if (records.isEmpty()) return ""
        return "—— 已保留的原生崩溃证据 ——\n" + records.sortedByDescending { it.nameWithoutExtension.toLong() }
            .joinToString("\n\n") { "tombstone ${it.nameWithoutExtension}.pb\n${it.readText()}" }
    }
}
