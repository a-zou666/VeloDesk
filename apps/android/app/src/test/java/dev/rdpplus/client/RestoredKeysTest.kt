package dev.rdpplus.client
import android.view.InputDevice
import android.view.KeyEvent
import org.junit.Assert.*
import org.junit.Test
class RestoredKeysTest {
    private fun e(key:Int=KeyEvent.KEYCODE_BACK,scan:Int=1,mouse:Boolean=false,source:Int=InputDevice.SOURCE_KEYBOARD,flags:Int=8)=
        HardwareKeyRouting.Event(key,source,253,flags,mouse,scan)
    @Test fun hyperOsBackRestoresEscapeAndConsumesWithoutCapture() {
        assertEquals(1,HardwareKeyRouting.scan(e()))
        assertEquals(HardwareKeyRouting.Route.FORWARD,HardwareKeyRouting.decide(e(),true,false,false))
        assertNull(HardwareKeyRouting.scan(e(mouse=true)))
        assertEquals(HardwareKeyRouting.Route.CONSUME,HardwareKeyRouting.decide(e(mouse=true),true,false,false))
        assertEquals(HardwareKeyRouting.Route.PASS,HardwareKeyRouting.decide(e(source=InputDevice.SOURCE_TOUCHSCREEN),true,false,true))
        assertEquals(HardwareKeyRouting.Route.FORWARD,HardwareKeyRouting.decide(e(),true,true,true))
    }
    @Test fun rewrittenWinAndSubstitutes() {
        assertEquals(0x15b,HardwareKeyRouting.scan(e(scan=125)))
        assertEquals(0x15c,HardwareKeyRouting.scan(e(scan=126)))
        assertEquals(0x138,HardwareKeyRouting.scan(e(KeyEvent.KEYCODE_ALT_RIGHT,100),0))
        assertEquals(0x15b,HardwareKeyRouting.scan(e(KeyEvent.KEYCODE_ALT_RIGHT,100),1))
        assertEquals(0x3a,HardwareKeyRouting.scan(e(KeyEvent.KEYCODE_CAPS_LOCK,58),0))
        assertEquals(0x15b,HardwareKeyRouting.scan(e(KeyEvent.KEYCODE_CAPS_LOCK,58),2))
        assertNull(HardwareKeyRouting.scan(e(scan=900)))
        assertEquals(1,HardwareKeyRouting.scan(e(scan=0,flags=KeyEvent.FLAG_FALLBACK)))
    }
    @Test fun entryAndFallbackCopiesSendOneEdgePerAction() {
        val once=HardwareKeyOnce(); val down=HardwareKeyOnce.Edge(253,50,60,0,0,1)
        assertFalse(once.duplicate(down,false));once.consumed(down)
        assertTrue(once.duplicate(down,false)) // surface-pre -> dispatch
        assertTrue(once.duplicate(down.copy(eventTime=61),true))
        val up=down.copy(eventTime=70,action=1)
        assertFalse(once.duplicate(up,true));once.consumed(up)
        assertTrue(once.duplicate(up.copy(eventTime=71),false))
        assertFalse(once.duplicate(down.copy(downTime=80,eventTime=81),false))
        assertFalse(once.duplicate(down.copy(repeat=1,eventTime=65),false))
    }
    @Test fun substituteSupportsWinEChordAndRelease() {
        val held=HeldKeys();val win=HardwareKeyRouting.scan(e(KeyEvent.KEYCODE_ALT_RIGHT,100),1)!!
        assertEquals(listOf(HeldKeys.Event(0x15b,true)),held.hardware(win,true,false))
        assertEquals(listOf(HeldKeys.Event(0x12,true)),held.hardware(0x12,true,false))
        assertTrue(held.pressed(0x15b))
        assertEquals(listOf(HeldKeys.Event(0x12,false)),held.hardware(0x12,false,false))
        assertEquals(listOf(HeldKeys.Event(0x15b,false)),held.hardware(win,false,false))
    }
}
