package dev.rdpplus.client

import android.view.MotionEvent
import org.junit.Assert.*
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

class DirectTouchTest {
    private val rect = DesktopGeometry(100, 50, 1920, 1080, 1920, 1080)

    private fun decodeContacts(payload: ByteArray): List<Triple<Int, Int, Pair<Int, Int>>> {
        val b = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val count = b.get().toInt() and 255
        val out = mutableListOf<Triple<Int, Int, Pair<Int, Int>>>()
        for (i in 0 until count) {
            val id = b.short.toInt() and 0xffff
            val state = b.get().toInt() and 255
            b.get()
            val x = b.int
            val y = b.int
            out += Triple(id, state, x to y)
        }
        return out
    }

    @Test
    fun wireValidatesTouchPayloadSizes() {
        assertNotNull(Wire.decode(Wire.encode(Wire.TOUCH, 42, 1, ByteArray(13))))
        assertNotNull(Wire.decode(Wire.encode(Wire.TOUCH, 42, 1, ByteArray(121))))
        assertThrows(IllegalArgumentException::class.java) { Wire.encode(Wire.TOUCH, 42, 1, ByteArray(12)) }
        assertThrows(IllegalArgumentException::class.java) { Wire.encode(Wire.TOUCH, 42, 1, ByteArray(122)) }
        assertThrows(IllegalArgumentException::class.java) { Wire.encode(Wire.TOUCH, 42, 1, ByteArray(14)) }
    }

    @Test
    fun ignoresInitialTouchOutsideRemoteRect() {
        val tracker = DirectTouchTracker()
        assertNull(tracker.onEvent(MotionEvent.ACTION_DOWN, 0, listOf(RawTouchPointer(0, 10f, 10f)), rect, 1920, 1080))
        assertFalse(tracker.hasActive)
        assertNull(tracker.onEvent(MotionEvent.ACTION_MOVE, 0, listOf(RawTouchPointer(0, 200f, 200f)), rect, 1920, 1080))
    }

    @Test
    fun singleFingerDownMoveUpLifecycle() {
        val tracker = DirectTouchTracker()
        val down = tracker.onEvent(MotionEvent.ACTION_DOWN, 0, listOf(RawTouchPointer(3, 200f, 150f)), rect, 1920, 1080)!!
        assertEquals(listOf(Triple(3, Wire.TOUCH_DOWN, 100 to 100)), decodeContacts(down))
        assertTrue(tracker.hasActive)

        val move = tracker.onEvent(MotionEvent.ACTION_MOVE, 0, listOf(RawTouchPointer(3, 250f, 180f)), rect, 1920, 1080)!!
        assertEquals(listOf(Triple(3, Wire.TOUCH_UPDATE, 150 to 130)), decodeContacts(move))

        val up = tracker.onEvent(MotionEvent.ACTION_UP, 0, listOf(RawTouchPointer(3, 250f, 180f)), rect, 1920, 1080)!!
        assertEquals(listOf(Triple(3, Wire.TOUCH_UP, 150 to 130)), decodeContacts(up))
        assertFalse(tracker.hasActive)
    }

    @Test
    fun twoFingerPinchKeepsPrimaryAsUpdateAndCleansUp() {
        val tracker = DirectTouchTracker()
        tracker.onEvent(MotionEvent.ACTION_DOWN, 0, listOf(RawTouchPointer(1, 300f, 200f)), rect, 1920, 1080)

        val p2Down = tracker.onEvent(
            MotionEvent.ACTION_POINTER_DOWN, 1,
            listOf(RawTouchPointer(1, 305f, 205f), RawTouchPointer(2, 600f, 400f)),
            rect, 1920, 1080
        )!!
        assertEquals(
            listOf(
                Triple(1, Wire.TOUCH_UPDATE, 205 to 155),
                Triple(2, Wire.TOUCH_DOWN, 500 to 350)
            ),
            decodeContacts(p2Down)
        )

        val p2Up = tracker.onEvent(
            MotionEvent.ACTION_POINTER_UP, 1,
            listOf(RawTouchPointer(1, 310f, 210f), RawTouchPointer(2, 650f, 450f)),
            rect, 1920, 1080
        )!!
        assertEquals(
            listOf(
                Triple(1, Wire.TOUCH_UPDATE, 210 to 160),
                Triple(2, Wire.TOUCH_UP, 550 to 400)
            ),
            decodeContacts(p2Up)
        )
        assertTrue(tracker.hasActive)

        val p1Up = tracker.onEvent(
            MotionEvent.ACTION_UP, 0,
            listOf(RawTouchPointer(1, 310f, 210f)),
            rect, 1920, 1080
        )!!
        assertEquals(listOf(Triple(1, Wire.TOUCH_UP, 210 to 160)), decodeContacts(p1Up))
        assertFalse(tracker.hasActive)
    }

    @Test
    fun cancelPayloadCancelsAllActiveContacts() {
        val tracker = DirectTouchTracker()
        tracker.onEvent(MotionEvent.ACTION_DOWN, 0, listOf(RawTouchPointer(0, 200f, 150f)), rect, 1920, 1080)
        tracker.onEvent(
            MotionEvent.ACTION_POINTER_DOWN, 1,
            listOf(RawTouchPointer(0, 200f, 150f), RawTouchPointer(4, 300f, 250f)),
            rect, 1920, 1080
        )
        val cancel = tracker.cancelPayload()!!
        assertEquals(
            listOf(
                Triple(0, Wire.TOUCH_CANCEL, 100 to 100),
                Triple(4, Wire.TOUCH_CANCEL, 200 to 200)
            ),
            decodeContacts(cancel)
        )
        assertFalse(tracker.hasActive)
        assertNull(tracker.cancelPayload())
    }

    @Test
    fun newActionDownCancelsStaleLeftoverContacts() {
        val tracker = DirectTouchTracker()
        tracker.onEvent(MotionEvent.ACTION_DOWN, 0, listOf(RawTouchPointer(0, 200f, 150f)), rect, 1920, 1080)
        assertNull(tracker.staleCancelOnDown(MotionEvent.ACTION_MOVE))

        val stale = tracker.staleCancelOnDown(MotionEvent.ACTION_DOWN)!!
        assertEquals(listOf(Triple(0, Wire.TOUCH_CANCEL, 100 to 100)), decodeContacts(stale))
        assertFalse(tracker.hasActive)

        val nextDown = tracker.onEvent(MotionEvent.ACTION_DOWN, 0, listOf(RawTouchPointer(0, 300f, 250f)), rect, 1920, 1080)!!
        assertEquals(listOf(Triple(0, Wire.TOUCH_DOWN, 200 to 200)), decodeContacts(nextDown))
        assertTrue(tracker.hasActive)
    }
}
