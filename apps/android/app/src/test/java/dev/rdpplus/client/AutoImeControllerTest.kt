package dev.rdpplus.client

import org.junit.Assert.assertEquals
import org.junit.Test

class AutoImeControllerTest {
    private fun focus(c: AutoImeController, editable: Boolean, at: Long, ack: Long = Long.MAX_VALUE) =
        c.onHostFocusUpdate(true, editable, false, at, ack)

    @Test fun staleBackgroundEditableAndPreAckCursorCannotShowImeOnFolderTap() {
        val c = AutoImeController()
        assertEquals(AutoImeController.Action.NONE, focus(c, true, 0))
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(100, 10))
        assertEquals(AutoImeController.Action.NONE, focus(c, true, 150, 9))
        assertEquals(AutoImeController.Action.NONE, focus(c, false, 220, 10))
    }

    @Test fun acknowledgedNonEditableTapHidesPreviouslyAutoOpenedIme() {
        val c = AutoImeController()
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(1, 1))
        assertEquals(AutoImeController.Action.SHOW_IME, focus(c, true, 105, 1))
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(200, 10))
        assertEquals(AutoImeController.Action.NONE, focus(c, true, 250, 9))
        assertEquals(AutoImeController.Action.HIDE_IME, focus(c, false, 320, 10))
    }

    @Test fun editableTapWaitsForAcknowledgementAndPostTapSettle() {
        val c = AutoImeController()
        focus(c, false, 0)
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(100, tapSeq = 10))
        assertEquals(AutoImeController.Action.NONE, focus(c, true, 140, 10))
        assertEquals(AutoImeController.Action.SHOW_IME, focus(c, true, 220, 10))
    }

    @Test fun lateFocusUnsupportedHostAndHardwareKeyboardDoNotShow() {
        val late = AutoImeController()
        late.onDirectTap(10, 3)
        assertEquals(AutoImeController.Action.NONE, focus(late, true, 1211, 3))
        val unsupported = AutoImeController()
        unsupported.onDirectTap(10, 1)
        assertEquals(AutoImeController.Action.NONE, unsupported.onHostFocusUpdate(false, true, false, 11, 1))
        assertEquals(AutoImeController.Action.NONE, focus(unsupported, true, 200, 1))
        val hardware = AutoImeController()
        hardware.onDirectTap(10, 1)
        assertEquals(AutoImeController.Action.NONE, hardware.onHostFocusUpdate(true, true, true, 11, 1))
        assertEquals(AutoImeController.Action.NONE, focus(hardware, true, 200, 1))
    }

    @Test fun nonEditableOutsideTapUsesHideDebounceAndManualPinPreventsHide() {
        val c = AutoImeController()
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(1, 1))
        assertEquals(AutoImeController.Action.SHOW_IME, focus(c, true, 105, 1))
        assertEquals(AutoImeController.Action.NONE, focus(c, false, 200))
        assertEquals(AutoImeController.Action.HIDE_IME, focus(c, false, 450))
        c.onManualKeyboardToggle(true)
        assertEquals(AutoImeController.Action.NONE, focus(c, false, 500))
    }

    @Test fun manualPinBlocksTapAndManualCloseClearsPin() {
        val c = AutoImeController()
        c.onManualKeyboardToggle(true)
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(10))
        assertEquals(AutoImeController.Action.NONE, focus(c, true, 120))
        c.onManualKeyboardToggle(false)
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(200))
        assertEquals(AutoImeController.Action.SHOW_IME, focus(c, true, 300))
    }

    @Test fun externalDismissBlocksUntilNextTap() {
        val c = AutoImeController()
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(1, 1))
        assertEquals(AutoImeController.Action.SHOW_IME, focus(c, true, 105, 1))
        c.onImeClosedExternally(110)
        assertEquals(AutoImeController.Action.NONE, focus(c, true, 120))
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(130, 2))
        assertEquals(AutoImeController.Action.SHOW_IME, focus(c, true, 240, 2))
    }

    @Test fun resetClearsTapAndSuppressionState() {
        val c = AutoImeController()
        c.onImeClosedExternally(5)
        c.onDirectTap(10, 4)
        c.reset()
        assertEquals(AutoImeController.Action.NONE, focus(c, true, 20, 4))
        assertEquals(AutoImeController.Action.NONE, c.onDirectTap(30))
        assertEquals(AutoImeController.Action.SHOW_IME, focus(c, true, 130))
    }
}
