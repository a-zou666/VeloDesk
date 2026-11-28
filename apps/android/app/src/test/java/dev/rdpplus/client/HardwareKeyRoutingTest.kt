package dev.rdpplus.client

import android.view.InputDevice
import android.view.KeyEvent
import org.junit.Assert.*
import org.junit.Test

class HardwareKeyRoutingTest {
    private fun event(key:Int,source:Int=InputDevice.SOURCE_KEYBOARD,id:Int=4,flags:Int=0,mouse:Boolean=false)=HardwareKeyRouting.Event(key,source,id,flags,mouse)
    private fun route(event:HardwareKeyRouting.Event,connected:Boolean=true,captured:Boolean=true,canForward:Boolean=true)=HardwareKeyRouting.decide(event,connected,captured,canForward)

    @Test fun capturedMouseNavigationIsConsumedWithoutKeyboardForwarding() {
        for(key in listOf(KeyEvent.KEYCODE_BACK,KeyEvent.KEYCODE_FORWARD)) {
            assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,InputDevice.SOURCE_MOUSE)))
            assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,InputDevice.SOURCE_MOUSE_RELATIVE)))
            assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,mouse=true)))
        }
    }
    @Test fun capturedPhysicalEscapeOverridesEditingFocusGate() {
        assertEquals(HardwareKeyRouting.Route.FORWARD,route(event(KeyEvent.KEYCODE_ESCAPE),canForward=false))
        assertEquals(1,KeyMap.scanCode(1,KeyEvent.KEYCODE_ESCAPE))
    }
    @Test fun disconnectedEventsPassToLocalUi() {
        assertEquals(HardwareKeyRouting.Route.PASS,route(event(KeyEvent.KEYCODE_ESCAPE),connected=false))
        assertEquals(HardwareKeyRouting.Route.PASS,route(event(KeyEvent.KEYCODE_BACK,InputDevice.SOURCE_MOUSE),connected=false))
    }
    @Test fun softAndVirtualKeyboardEventsStayLocalToHardwareRouting() {
        assertEquals(HardwareKeyRouting.Route.PASS,route(event(KeyEvent.KEYCODE_ESCAPE,flags=KeyEvent.FLAG_SOFT_KEYBOARD)))
        assertEquals(HardwareKeyRouting.Route.PASS,route(event(KeyEvent.KEYCODE_ESCAPE,id=-1)))
        assertEquals(HardwareKeyRouting.Route.PASS,route(event(KeyEvent.KEYCODE_ESCAPE,InputDevice.SOURCE_TOUCHSCREEN)))
    }
    @Test fun uncapturedPhysicalEscapeAlwaysForwards() {
        assertEquals(HardwareKeyRouting.Route.FORWARD,route(event(KeyEvent.KEYCODE_ESCAPE),captured=false,canForward=false))
    }
    @Test fun connectedUncapturedMouseNavigationIsConsumed() {
        for(key in listOf(KeyEvent.KEYCODE_BACK,KeyEvent.KEYCODE_FORWARD)) {
            assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,InputDevice.SOURCE_MOUSE),captured=false))
            assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,mouse=true),captured=false,canForward=false))
            assertEquals(HardwareKeyRouting.Route.PASS,route(event(key,InputDevice.SOURCE_MOUSE),connected=false,captured=false))
        }
    }
    @Test fun mouseNavigationRoutingIsIndependentOfCaptureState() {
        for(key in listOf(KeyEvent.KEYCODE_BACK,KeyEvent.KEYCODE_FORWARD)) {
            for(captured in listOf(false,true)) {
                assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,InputDevice.SOURCE_MOUSE),captured=captured))
                assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,mouse=true),captured=captured,canForward=false))
                assertEquals(HardwareKeyRouting.Route.CONSUME,route(event(key,InputDevice.SOURCE_MOUSE),captured=captured))
                assertEquals(HardwareKeyRouting.Route.PASS,route(event(key,InputDevice.SOURCE_MOUSE),connected=false,captured=captured))
            }
        }
    }
    @Test fun absoluteMouseAndActivityEdgesDoNotDuplicateSidePresses() {
        assertEquals(PointerRouting.Mode.ABSOLUTE,PointerRouting.mode(InputDevice.SOURCE_MOUSE,false,false))
        val changes=MouseButtons.changes(0,8)
        assertEquals(listOf(MouseButtons.Change(3,true)),changes)
        assertTrue(MouseButtons.sideChanges(8,8).isEmpty())
        assertEquals(listOf(MouseButtons.Change(4,true)),MouseButtons.sideChanges(1,17))
        assertEquals(17,MouseButtons.withSideState(1,16))
        assertTrue(MouseButtons.changes(17,17).isEmpty())
        assertEquals(listOf(MouseButtons.Change(4,false)),MouseButtons.sideChanges(17,1))
    }
    @Test fun receivedMetaKeysKeepTheirExistingWindowsMapping() {
        assertEquals(HardwareKeyRouting.Route.FORWARD,route(event(KeyEvent.KEYCODE_META_LEFT)))
        assertEquals(0x15b,KeyMap.scanCode(125,KeyEvent.KEYCODE_META_LEFT))
        assertEquals(0x15c,KeyMap.scanCode(126,KeyEvent.KEYCODE_META_RIGHT))
    }
    @Test fun sideButtonStateEdgesEmitExactlyOnePressAndRelease() {
        assertEquals(listOf(MouseButtons.Change(3,true)),MouseButtons.changes(0,8))
        assertTrue(MouseButtons.changes(8,8).isEmpty())
        assertEquals(listOf(MouseButtons.Change(3,false)),MouseButtons.changes(8,0))
        assertEquals(listOf(MouseButtons.Change(3,true),MouseButtons.Change(4,true)),MouseButtons.changes(0,24))
    }
}
