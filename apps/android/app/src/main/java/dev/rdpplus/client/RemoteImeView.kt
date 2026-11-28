package dev.rdpplus.client

import android.content.Context
import android.text.InputType
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection

/** Keep IME composition local; transmit only committed text to the desktop. */
class RemoteImeView(context: Context) : View(context) {
    var onText: (String) -> Unit = {}
    var onDelete: (Int, Int) -> Unit = { _, _ -> }
    var onKey: (KeyEvent) -> Unit = {}
    var onHardwareKey: (KeyEvent) -> Boolean = { false }
    var onEnter: () -> Unit = {}
    init { isFocusable = true; isFocusableInTouchMode = true; importantForAutofill = IMPORTANT_FOR_AUTOFILL_NO }
    override fun onCheckIsTextEditor() = true
    override fun dispatchKeyEventPreIme(event: KeyEvent): Boolean = onHardwareKey(event) || super.dispatchKeyEventPreIme(event)
    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_MULTI_LINE
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING
        outAttrs.initialSelStart = 0; outAttrs.initialSelEnd = 0
        return object : BaseInputConnection(this, true) {
            override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
                super.commitText(text, newCursorPosition)
                flush(); return true
            }
            override fun finishComposingText(): Boolean {
                super.finishComposingText(); flush(); return true
            }
            private fun flush() {
                val value = editable?.toString().orEmpty()
                editable?.clear()
                if (value.isNotEmpty()) onText(value)
            }
            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                if (!editable.isNullOrEmpty()) return super.deleteSurroundingText(beforeLength, afterLength)
                onDelete(beforeLength.coerceIn(0, 128), afterLength.coerceIn(0, 128)); return true
            }
            override fun deleteSurroundingTextInCodePoints(beforeLength: Int, afterLength: Int) = deleteSurroundingText(beforeLength, afterLength)
            override fun sendKeyEvent(event: KeyEvent): Boolean { onKey(event); return true }
            override fun performEditorAction(actionCode: Int): Boolean { onEnter(); return true }
        }
    }
}
