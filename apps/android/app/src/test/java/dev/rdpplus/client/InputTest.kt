package dev.rdpplus.client

import java.nio.ByteBuffer
import org.junit.Assert.*
import org.junit.Test

class InputTest {
    @Test fun capturedMouseUsesDedicatedDeltasAndNeverTreatsFingerPositionsAsMouseMovement() {
        val relative=android.view.InputDevice.SOURCE_MOUSE_RELATIVE
        val mouse=android.view.MotionEvent.TOOL_TYPE_MOUSE
        val finger=android.view.MotionEvent.TOOL_TYPE_FINGER
        assertEquals(PointerRouting.Mode.RELATIVE_AXES,PointerRouting.mode(relative,true,true,mouse,true))
        assertEquals(PointerRouting.Mode.RELATIVE_XY,PointerRouting.mode(relative,true,true,mouse,false))
        assertEquals(PointerRouting.Mode.IGNORE,PointerRouting.mode(relative,true,true,finger,true))
        assertEquals(PointerRouting.Mode.IGNORE,PointerRouting.mode(android.view.InputDevice.SOURCE_TOUCHSCREEN,true,true,finger,true))
        assertTrue(PointerRouting.isMouseSource(relative))
        assertTrue(PointerRouting.isMouseSource(relative or android.view.InputDevice.SOURCE_MOUSE))
        assertTrue(PointerRouting.isMouseSource(android.view.InputDevice.SOURCE_TOUCHPAD))
        assertFalse(PointerRouting.isMouseSource(android.view.InputDevice.SOURCE_TOUCHSCREEN))
    }
    @Test fun pointerDiagnosticCountsAreBoundedAndDoNotIncludeInputContents() {
        val report=PointerDiagnostics()
        repeat(100){report.record(0x20004,3,true,PointerRouting.Mode.RELATIVE_AXES,it<10,2,it<5)}
        report.captureChanged();report.hostCorrection();report.touch()
        val value=report.snapshot()
        assertTrue(value.contains("events=100 moving=10 history=200 axesDiffer=5"))
        assertTrue(value.contains("captureChanges=1 hostCorrections=1 touchEvents=1"))
        assertEquals(2,value.lines().size)
    }
    @Test fun relativeMouseNeverBecomesAbsoluteAndLateHostPositionCannotPullCapturedCursor() {
        val mouse=android.view.InputDevice.SOURCE_MOUSE
        val relative=android.view.InputDevice.SOURCE_MOUSE_RELATIVE
        assertEquals(PointerRouting.Mode.IGNORE,PointerRouting.mode(relative,false,false))
        assertEquals(PointerRouting.Mode.IGNORE,PointerRouting.mode(mouse,false,true))
        assertEquals(PointerRouting.Mode.RELATIVE_XY,PointerRouting.mode(relative,true,true))
        assertEquals(PointerRouting.Mode.RELATIVE_AXES,PointerRouting.mode(mouse,true,true))
        assertEquals(PointerRouting.Mode.ABSOLUTE,PointerRouting.mode(mouse,false,false))
        assertFalse(PointerRouting.acceptPosition(120,120,captured=true))
        assertFalse(PointerRouting.acceptPosition(120,120,localMouse=true))
        assertFalse(PointerRouting.acceptPosition(119,120))
        assertTrue(PointerRouting.acceptPosition(120,120))
        assertFalse(MouseAxes.useExplicitRelative(true, declared=true, populated=false))
        assertTrue(MouseAxes.useExplicitRelative(true, declared=true, populated=true))
        assertTrue(MouseAxes.useExplicitRelative(false, declared=true, populated=false))
        assertFalse(MouseAxes.useExplicitRelative(false, declared=false, populated=false))
        val knownCaps = 1 or 2 or 4 or 16 or 64 or 128 or 256 or 512 or 1024
        assertEquals(2048, Wire.CAPABILITY_CURSOR_LOCKED)
        assertEquals(0, knownCaps and Wire.CAPABILITY_CURSOR_LOCKED)
    }
    @Test fun hardwareUsesActualDownUpAndDoesNotInheritVirtualWin() {
        val keys=HeldKeys()
        keys.toggleWin()
        assertEquals(listOf(HeldKeys.Event(0x15b,false),HeldKeys.Event(0x12,true)),keys.hardware(0x12,true,false))
        assertEquals(listOf(HeldKeys.Event(0x12,false)),keys.hardware(0x12,false,false))
        assertFalse(keys.winLatched)
        for(scan in listOf(0x12,0x20,0x1e,0x01,0x02)) {
            assertEquals(listOf(HeldKeys.Event(scan,true)),keys.hardware(scan,true,false))
            assertEquals(listOf(HeldKeys.Event(scan,false)),keys.hardware(scan,false,false))
        }
        assertEquals(listOf(HeldKeys.Event(0x1d,true)),keys.hardware(0x1d,true,false))
        assertEquals(listOf(HeldKeys.Event(0x2e,true)),keys.hardware(0x2e,true,false))
        assertEquals(listOf(HeldKeys.Event(0x2e,false)),keys.hardware(0x2e,false,false))
        assertEquals(listOf(HeldKeys.Event(0x1d,false)),keys.hardware(0x1d,false,false))
        assertFalse(keys.pressed(0x1d,0x11d))
    }
    @Test fun knownOrdinaryKeysCannotBeMappedToModifiersByReceiverScanCodes() {
        assertEquals(0x12,KeyMap.scanCode(125,android.view.KeyEvent.KEYCODE_E))
        assertEquals(0x20,KeyMap.scanCode(29,android.view.KeyEvent.KEYCODE_D))
        assertEquals(0x01,KeyMap.scanCode(111,android.view.KeyEvent.KEYCODE_ESCAPE))
        assertNull(KeyMap.scanCode(29,android.view.KeyEvent.KEYCODE_VOLUME_UP))
    }
    @Test fun keyboardFallbackHandlesFunctionNavigationAndPunctuationKeys() {
        assertEquals(0x57,KeyMap.scanCode(0,android.view.KeyEvent.KEYCODE_F11))
        assertEquals(0x3e,KeyMap.scanCode(0,android.view.KeyEvent.KEYCODE_F4))
        assertEquals(0x147,KeyMap.scanCode(0,android.view.KeyEvent.KEYCODE_MOVE_HOME))
        assertEquals(0x35,KeyMap.scanCode(0,android.view.KeyEvent.KEYCODE_SLASH))
        assertEquals(0x11c,KeyMap.scanCode(0,android.view.KeyEvent.KEYCODE_NUMPAD_ENTER))
    }
    @Test fun unicodeWirePreservesCompositionAndDoesNotSplitEmoji() {
        val value = "你".repeat(2047) + "🙂好"
        val chunks = Wire.textPayloads(value)
        assertEquals(2,chunks.size)
        assertEquals(value,chunks.joinToString("") { String(it,Charsets.UTF_16LE) })
        chunks.forEach { payload ->
            assertNotNull(Wire.decode(Wire.encode(Wire.TEXT,42,1,payload)))
            assertTrue(payload.size <= 4096 && payload.size % 2 == 0)
        }
        for (bad in listOf("\u0000","\ud800","\udfff")) {
            try { Wire.textPayloads(bad); fail("Invalid Unicode accepted") } catch (_: IllegalArgumentException) {}
        }
    }
    @Test fun virtualChordReleasesOnlyItsOwnKeysInReverseOrder() {
        val keys = HeldKeys()
        keys.physical(0x1d, true, false)
        assertEquals(listOf(HeldKeys.Event(0x2e, true), HeldKeys.Event(0x2e, false)), keys.tap(intArrayOf(0x1d, 0x2e)))
        assertEquals(listOf(HeldKeys.Event(0x1d, false)), keys.physical(0x1d, false, false))
        assertEquals(listOf(HeldKeys.Event(0x38, true), HeldKeys.Event(0x0f, true), HeldKeys.Event(0x0f, false), HeldKeys.Event(0x38, false)), keys.tap(intArrayOf(0x38, 0x0f)))
        keys.toggleWin()
        assertEquals(listOf(HeldKeys.Event(0x12, true), HeldKeys.Event(0x12, false), HeldKeys.Event(0x15b, false)), keys.tap(intArrayOf(0x12)))
        assertFalse(keys.winLatched)
    }
    @Test fun physicalKeyMapPreservesExtendedWindowsKeys() {
        assertEquals(0x15b,KeyMap.scanCode(125,0))
        assertEquals(0x15c,KeyMap.scanCode(126,0))
        assertEquals(0x11d,KeyMap.scanCode(97,0))
        assertEquals(0x1d,KeyMap.scanCode(29,0))
        assertEquals(0x15b,KeyMap.scanCode(0,android.view.KeyEvent.KEYCODE_META_LEFT))
        assertNull(KeyMap.scanCode(900,0))
    }
    @Test fun winShortcutReleasesAfterOrdinaryKey() {
        val keys = HeldKeys()
        assertEquals(listOf(HeldKeys.Event(0x15b,true)), keys.toggleWin())
        assertEquals(listOf(HeldKeys.Event(0x12,true)), keys.physical(0x12,true,false))
        assertEquals(listOf(HeldKeys.Event(0x12,true,true)), keys.physical(0x12,true,true))
        assertEquals(listOf(HeldKeys.Event(0x12,false),HeldKeys.Event(0x15b,false)), keys.physical(0x12,false,false))
        assertFalse(keys.winLatched)
    }
    @Test fun physicalWinOutlivesFallback() {
        val keys = HeldKeys()
        keys.physical(0x15b,true,false)
        assertTrue(keys.toggleWin().isEmpty())
        keys.physical(0x13,true,false)
        assertEquals(listOf(HeldKeys.Event(0x13,false)),keys.physical(0x13,false,false))
        assertEquals(listOf(HeldKeys.Event(0x15b,false)),keys.physical(0x15b,false,false))
    }
    @Test fun focusLossDoesNotRestartHeldKeyOnRepeat() {
        val keys = HeldKeys()
        keys.physical(0x1e,true,false); keys.toggleWin(); keys.clear()
        assertFalse(keys.winLatched)
        assertTrue(keys.physical(0x1e,true,true).isEmpty())
        assertTrue(keys.physical(0x1e,false,false).isEmpty())
        assertEquals(listOf(HeldKeys.Event(0x1e,true)), keys.physical(0x1e,true,false))
    }
    @Test fun relativeMouseWireCarriesRawCountsAndAModeSwitch() {
        val payload = Wire.payload(8).putInt(-4).putInt(3).array()
        val encoded = Wire.encode(Wire.RELATIVE_MOVE,42,2,payload)
        val bytes = ByteArray(encoded.remaining()); encoded.get(bytes)
        val decoded = Wire.decode(ByteBuffer.wrap(bytes))!!
        assertEquals(-4,decoded.payload.int); assertEquals(3,decoded.payload.int)
        assertNotNull(Wire.decode(Wire.encode(Wire.MOUSE_MODE,42,2,byteArrayOf(1))))
        try { Wire.encode(Wire.MOUSE_MODE,42,2,ByteArray(2)); fail("Invalid mode size accepted") }
        catch (_: IllegalArgumentException) {}
        try { Wire.encode(Wire.RELATIVE_MOVE,42,2,ByteArray(7)); fail("Truncated delta accepted") }
        catch (_: IllegalArgumentException) {}
        assertNotNull(Wire.decode(Wire.encode(Wire.HOST_INFO_REQUEST,42,2,ByteArray(0))))
        assertNotNull(Wire.decode(Wire.encode(Wire.HOST_INFO,42,2,"0.5.13-alpha".toByteArray())))
        try { Wire.encode(Wire.HOST_INFO,42,2,ByteArray(0)); fail("Empty host info accepted") }
        catch (_: IllegalArgumentException) {}
    }
    @Test fun wireMatchesNativeLayoutAndRejectsTruncation() {
        val payload = Wire.payload(8).putInt(1919).putInt(1079).array()
        val encoded = Wire.encode(Wire.MOVE,42,1,payload)
        val bytes = ByteArray(encoded.remaining()); encoded.get(bytes)
        assertArrayEquals(byteArrayOf(0x52,0x44,0x50,0x31,1,2,8,0),bytes.copyOf(8))
        val decoded = Wire.decode(ByteBuffer.wrap(bytes))!!
        assertEquals(42L,decoded.epoch); assertEquals(1L,decoded.seq)
        assertEquals(1919,decoded.payload.int); assertEquals(1079,decoded.payload.int)
        for (size in 0 until bytes.size) assertNull(Wire.decode(ByteBuffer.wrap(bytes.copyOf(size))))
        assertNull(Wire.decode(ByteBuffer.wrap(bytes + byteArrayOf(0))))
        bytes[5] = 100; assertNull(Wire.decode(ByteBuffer.wrap(bytes)))
    }
}
