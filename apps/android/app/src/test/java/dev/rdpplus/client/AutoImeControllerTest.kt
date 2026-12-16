package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Test

class AutoImeControllerTest {
    @Test fun editableFocusWithinTapWindowShowsIme() {
        val c = AutoImeController()
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(100))
        assertEquals(AutoImeController.Action.SHOW_IME, c.onHostFocusUpdate(true, true, false, 400))
        assertEquals(AutoImeController.Action.NONE, c.onHostFocusUpdate(true, true, false, 500))
    }

    @Test fun alreadyEditableTapShowsImmediately() {
        val c = AutoImeController()
        c.onHostFocusUpdate(true, true, false, 10)
        assertEquals(AutoImeController.Action.SHOW_IME, c.onDirectTap(20))
    }

    @Test fun lateFocusAndUnsupportedOrHardwareKeyboardNeverShow() {
        val late = AutoImeController()
        late.onDirectTap(10)
        assertEquals(AutoImeController.Action.NONE, late.onHostFocusUpdate(true, true, false, 1211))
        val unsupported = AutoImeController()
        unsupported.onDirectTap(10)
        assertEquals(AutoImeController.Action.NONE, unsupported.onHostFocusUpdate(false, true, false, 11))
        val hardware = AutoImeController()
        hardware.onDirectTap(10)
        assertEquals(AutoImeController.Action.NONE, hardware.onHostFocusUpdate(true, true, true, 11))
    }

    @Test fun nonEditableFocusHidesAutoOpenedImeAfterDebounce() {
        val c = AutoImeController()
        c.onHostFocusUpdate(true, true, false, 0)
        assertEquals(AutoImeController.Action.SHOW_IME, c.onDirectTap(1))
        assertEquals(AutoImeController.Action.NONE, c.onHostFocusUpdate(true, false, false, 100))
        assertEquals(AutoImeController.Action.HIDE_IME, c.onHostFocusUpdate(true, false, false, 350))
    }

    @Test fun subsequentNonEditableTapHidesImmediatelyAndManualOpenIsPinned() {
        val c = AutoImeController()
        c.onHostFocusUpdate(true, true, false, 0)
        assertEquals(AutoImeController.Action.SHOW_IME, c.onDirectTap(1))
        assertEquals(AutoImeController.Action.HIDE_IME, c.onDirectTap(20).let { tap ->
            if (tap == AutoImeController.Action.NONE) c.onHostFocusUpdate(true, false, false, 20) else tap
        })
        c.onManualKeyboardToggle(true)
        assertEquals(AutoImeController.Action.NONE, c.onHostFocusUpdate(true, false, false, 400))
    }

    @Test fun externalDismissWaitsForAnotherTap() {
        val c = AutoImeController()
        c.onHostFocusUpdate(true, true, false, 0)
        assertEquals(AutoImeController.Action.SHOW_IME, c.onDirectTap(1))
        c.onImeClosedExternally(5)
        assertEquals(AutoImeController.Action.NONE, c.onHostFocusUpdate(true, true, false, 6))
        assertEquals(AutoImeController.Action.SHOW_IME, c.onDirectTap(10))
    }

    @Test fun manualCloseClearsPinAndResetClearsState() {
        val c = AutoImeController()
        c.onManualKeyboardToggle(true)
        assertEquals(AutoImeController.Action.NONE, c.onHostFocusUpdate(true, false, false, 0))
        c.onManualKeyboardToggle(false)
        assertEquals(AutoImeController.Action.NONE, c.onHostFocusUpdate(true, true, false, 1))
        assertEquals(AutoImeController.Action.SHOW_IME, c.onDirectTap(2))
        c.reset()
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(3))
    }
}
