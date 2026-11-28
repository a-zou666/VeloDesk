package dev.rdpplus.client
import java.io.IOException
import javax.net.ssl.SSLException

class DeviceServiceException(val status: Int, val detail: String): IOException("Device service $status")
object DeviceCode {
    fun clean(value: String) = value.filter { it in '0'..'9' }.take(9)
    fun format(value: String) = clean(value).chunked(3).joinToString(" ")
    fun cursor(digitsBefore: Int, value: String): Int {
        if(digitsBefore==0)return 0
        var count=0
        for(i in value.indices)if(value[i].isDigit() && ++count==digitsBefore)return i+1
        return value.length
    }
}
object ServerChange {
    fun changed(oldServer: String?, oldPin: String?, server: String, pin: String) = oldServer!=null && (oldServer!=server || oldPin!=pin)
    fun warning(saved: Int) = "切换到新服务器后会退出登录，并清除 $saved 个常用设备。是否继续？"
}
object ExperienceMessages {
    const val HELP = "1. 在电脑端开启远程协助，查看设备码和验证码。\n\n2. 在手机首页输入设备码、验证码并连接；也可扫一扫电脑上的二维码。\n\n3. 单指滑动移动光标，轻点左键，双指滑动滚动，长按右键。需要拖拽时，点工具栏的“拖动”，移动后再点一次松开。\n\n4. 工具栏可打开电脑键盘、选择滚动方式；Win按钮长按可设置Win替代键。Ctrl+Alt+Backspace释放鼠标。\n\n5. 勾选“记住这台设备”后可免验证码连接；从列表移除只删除本地记录，撤销授权会使服务端授权失效。"
    const val GESTURES = "触控板：单指移动，轻点左键，双指滚动，长按右键\n点“拖动”：开始拖拽，再点一次松开\n直接触摸：双指捏合缩放；铺满或放大后单/双指平移\n触控板缩放：先点“缩放查看”，双指捏合、单/双指平移\n双击恢复；再点“缩放查看”恢复控制\n显示按钮切换适应/铺满；更多里可设置全屏和旋转。"
    const val REVOKE_OLD_SERVER = "公网服务尚未升级。如需彻底取消，请在被控电脑的“远程协助 → 信任的设备”中撤销。"
    fun expired(e: DeviceServiceException) = e.status==410 || e.status==403 && (e.detail.contains("授权已失效") || e.detail.contains("授权已过期"))
    fun grantDetails(kind:String, last:Long, expires:Long, now:Long):String {
        val type=when(kind) { "android"->"Android";"windows"->"Windows";"browser"->"浏览器";else->"设备类型未记录" }
        val date=if(last>0)java.text.SimpleDateFormat("yyyy-MM-dd HH:mm",java.util.Locale.CHINA).format(java.util.Date(last*1000)) else "未记录"
        val days=((expires-now+86399)/86400).coerceAtLeast(0)
        return "$type · 上次连接：$date · "+when { expires<=0 -> "剩余有效期：未记录";days>0 -> "剩余 $days 天";else -> "已过期" }
    }
    fun error(e: Exception): String = when(e) {
        is DeviceServiceException -> when {
            e.status==410 || e.detail.contains("授权已失效") || e.detail.contains("授权已过期") -> "授权已过期，请重新输入验证码连接"
            e.status==401 -> "验证未通过，请在电脑端查看最新验证码后重试；账号操作请重新登录"
            e.status==404 && e.detail.contains("未知操作") -> REVOKE_OLD_SERVER
            e.status==404 -> "设备当前不在线，请确认电脑已开启远程协助"
            e.status==403 -> "你没有这项操作权限，请确认登录账号"
            e.status==429 -> "操作太频繁，请稍后再试"
            e.status>=500 -> "服务器暂时无法处理请求，请稍后重试"
            else -> chinese(e.detail)
        }
        is SSLException -> "安全验证未通过，请重新扫描电脑端的连接二维码"
        is IOException -> "无法连接服务器，请检查网络后重试"
        else -> chinese(e.message.orEmpty())
    }
    private fun chinese(text: String) = if(text.any { it in '\u4e00'..'\u9fff' } && !text.contains("HTTP") && !text.contains("ICE")) text else "操作未完成，请重试"
    fun session(reason: String) = when {
        reason.contains("抗丢包线路") || reason.contains("UDP 通道") -> reason  // RdptPolicy.message, already user text (mentions UDP)
        reason.contains("序号") || reason.contains("序列") || reason.contains("显示信息") || reason.contains("输入确认") || reason.contains("消息") -> "电脑连接信息异常，请重新连接；仍失败时查看电脑端最新验证码"
        reason.contains("协商失败") -> "手机与电脑未能建立连接，请检查双方网络后重试"
        reason.contains("ICE") -> "网络连接中断，请重试或更换网络"
        reason.contains("配对链接") -> "连接凭证已失效，请在电脑端查看最新验证码后重试"
        reason.contains("HTTP") -> "电脑未接受连接，请在电脑端查看最新验证码后重试"
        reason.contains("输入通道") -> "电脑暂时无法接收操作，请检查网络后重新连接"
        reason.contains("TCP") || reason.contains("UDP") -> if(reason.contains("正在"))"网络受限，正在调整连接…" else "连接线路已调整"
        reason.contains("网络通道") -> "网络连接已中断，请重新连接"
        reason.none { it in '\u4e00'..'\u9fff' } -> "连接未完成，请检查网络后重试"
        else -> reason
    }
}
