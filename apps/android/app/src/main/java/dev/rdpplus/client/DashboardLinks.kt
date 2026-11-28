package dev.rdpplus.client
import java.net.URI
import java.net.URLDecoder

object DashboardLinks {
    data class Target(val server:String,val pin:String,val device:String?,val code:String?)
    fun parse(link:String):Target {
        val uri=URI(link.trim())
        require(uri.scheme=="rdpplus" && uri.host in listOf("pair","device")) { "请粘贴电脑端生成的完整连接链接" }
        val values=uri.rawQuery.orEmpty().split('&').associate {
            val p=it.split('=',limit=2);require(p.size==2);p[0] to URLDecoder.decode(p[1],"UTF-8")
        }
        require(values["view"]!="1") { "手机画面分享已取消，请使用电脑端控制链接" }
        val host=values["host"] ?: error("缺少主机地址")
        require(host.matches(Regex("[A-Za-z0-9.-]+")) && URI("https://$host").host==host)
        val port=values["port"]?.toInt() ?: 8443;require(port in 1..65535)
        val pin=values["pin"] ?: error("缺少证书指纹");require(pin.matches(Regex("[a-fA-F0-9]{64}")))
        val device=if(uri.host=="device")values["device"] ?: error("缺少设备码")else null
        val code=if(device!=null)values["code"] ?: error("缺少验证码")else null
        if(device!=null) { require(device.matches(Regex("[0-9]{9}")));require(code!!.matches(Regex("[0-9]{6}"))) }
        return Target("https://$host:$port",pin,device,code)
    }
}
