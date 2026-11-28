package dev.rdpplus.client
import android.view.KeyEvent

class WinSubstitute {
    var value = 0
        private set
    private var received = 0
    private var sent = 0
    fun choose(next: Int) { require(next in labels.indices);value=next;received=0;sent=0 }
    fun selected(event: HardwareKeyRouting.Event) = HardwareKeyRouting.physical(event) &&
        (value==1 && event.keyCode==KeyEvent.KEYCODE_ALT_RIGHT || value==2 && event.keyCode==KeyEvent.KEYCODE_CAPS_LOCK)
    fun scan(event: HardwareKeyRouting.Event) = HardwareKeyRouting.scan(event,value)
    fun observe(event: HardwareKeyRouting.Event, down: Boolean, forwarded: Boolean) {
        if(down && selected(event)) { received++;if(forwarded)sent++ }
    }
    fun snapshot() = "WIN_SUBSTITUTE mode=${labels[value]} received_down=$received sent_down=$sent" +
        if(value!=0 && received==0) " 未收到替代键事件；按键后仍为0时，系统可能拦截了该键" else ""
    companion object {
        val labels=arrayOf("关","右 Alt","Caps Lock")
        const val explanation="系统会拦截平板上的 Win 键，可用替代键代替。右 Alt 在部分键盘上叫 AltGr。选择 Caps Lock 后，大写锁定功能由远程电脑处理，本机无法再用它切换大小写。"
    }
}
