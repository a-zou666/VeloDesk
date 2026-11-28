package dev.rdpplus.client
import android.view.InputDevice
import android.view.KeyEvent
import org.junit.Assert.*
import org.junit.Test
class WinSubstituteTest {
    @Test fun sessionSettingImmediatelyChangesMappingAndEvidence() {
        val s=WinSubstitute();val e=HardwareKeyRouting.Event(KeyEvent.KEYCODE_ALT_RIGHT,InputDevice.SOURCE_KEYBOARD,253,8,false,100)
        assertEquals(0x138,s.scan(e));s.choose(1);assertEquals(0x15b,s.scan(e))
        assertTrue(s.snapshot().contains("received_down=0"));s.observe(e,true,true)
        assertTrue(s.snapshot().contains("received_down=1 sent_down=1"))
        s.choose(2);assertEquals(0x138,s.scan(e));s.choose(0);assertFalse(s.selected(e))
    }
}
