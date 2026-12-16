package dev.rdpplus.client

/** Coordinates host text focus with direct taps without depending on Android UI classes. */
class AutoImeController {
    enum class Action { SHOW_IME, HIDE_IME, NONE }

    private var tapAt: Long? = null
    private var pendingTapSeq = 0L
    private var suppressedTapAt: Long? = null
    private var textSupported = false
    private var textEditable = false
    private var hardwareKeyboard = false
    private var nonEditableSince: Long? = null
    private var autoOpened = false
    private var manualPinned = false

    fun onDirectTap(nowMs: Long, tapSeq: Long = 0L): Action {
        tapAt = nowMs
        pendingTapSeq = tapSeq
        nonEditableSince = null
        return Action.NONE
    }

    fun onHostFocusUpdate(textSupported: Boolean, textEditable: Boolean, hardwareKeyboard: Boolean, nowMs: Long, ackSeq: Long = Long.MAX_VALUE): Action {
        this.textSupported = textSupported
        this.hardwareKeyboard = hardwareKeyboard
        this.textEditable = textEditable

        if (!textSupported || hardwareKeyboard) {
            tapAt = null
            pendingTapSeq = 0L
            nonEditableSince = null
            return Action.NONE
        }

        val tap = tapAt
        if (tap != null) {
            if (nowMs - tap !in 0..TAP_WINDOW_MS) {
                tapAt = null
                pendingTapSeq = 0L
            } else if (ackSeq < pendingTapSeq) {
                // Ignore focus updates that Windows emitted before processing this tap.
                return Action.NONE
            } else if (!textEditable) {
                tapAt = null
                pendingTapSeq = 0L
                if (autoOpened && !manualPinned) {
                    autoOpened = false
                    nonEditableSince = null
                    return Action.HIDE_IME
                }
            } else {
                nonEditableSince = null
                if (nowMs - tap >= POST_TAP_SETTLE_MS) return maybeShow(nowMs)
                return Action.NONE
            }
        }

        if (textEditable) {
            nonEditableSince = null
            return Action.NONE
        }

        if (autoOpened && !manualPinned) {
            val since = nonEditableSince ?: nowMs.also { nonEditableSince = it }
            if (nowMs - since >= HIDE_DEBOUNCE_MS) {
                autoOpened = false
                nonEditableSince = null
                return Action.HIDE_IME
            }
        }
        return Action.NONE
    }

    fun onManualKeyboardToggle(opened: Boolean) {
        if (opened) {
            manualPinned = true
            autoOpened = false
            tapAt = null
            pendingTapSeq = 0L
        } else {
            manualPinned = false
            autoOpened = false
            tapAt = null
            pendingTapSeq = 0L
        }
    }

    fun onImeClosedExternally(nowMs: Long) {
        autoOpened = false
        manualPinned = false
        tapAt = null
        pendingTapSeq = 0L
        suppressedTapAt = nowMs
    }

    fun reset() {
        tapAt = null
        pendingTapSeq = 0L
        suppressedTapAt = null
        textSupported = false
        textEditable = false
        hardwareKeyboard = false
        nonEditableSince = null
        autoOpened = false
        manualPinned = false
    }

    private fun maybeShow(nowMs: Long): Action {
        val tap = tapAt ?: return Action.NONE
        if (nowMs - tap !in 0..TAP_WINDOW_MS || !textSupported || hardwareKeyboard || !textEditable) return Action.NONE
        if (suppressedTapAt != null && suppressedTapAt!! >= tap) {
            tapAt = null
            return Action.NONE
        }
        if (manualPinned) {
            tapAt = null
            return Action.NONE
        }
        if (autoOpened) return Action.NONE
        tapAt = null
        suppressedTapAt = null
        autoOpened = true
        return Action.SHOW_IME
    }

    companion object {
        const val TAP_WINDOW_MS = 1200L
        const val HIDE_DEBOUNCE_MS = 250L
        const val POST_TAP_SETTLE_MS = 100L
    }
}
