package dev.rdpplus.client

import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Base64
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

object SdpAuth {
    fun capability(key: String): String = MessageDigest.getInstance("SHA-256")
        .digest(key.toByteArray(Charsets.UTF_8)).joinToString("") { "%02x".format(it.toInt() and 255) }
    fun nonce(): String = Base64.getUrlEncoder().withoutPadding().encodeToString(ByteArray(32).also { SecureRandom().nextBytes(it) })
    private fun mac(key: String, purpose: String, context: String, sdp: String): ByteArray = Mac.getInstance("HmacSHA256").run {
        init(SecretKeySpec(key.toByteArray(Charsets.UTF_8), "HmacSHA256"))
        doFinal("$purpose\n$context\n$sdp".toByteArray(Charsets.UTF_8))
    }
    fun seal(key: String, purpose: String, context: String, sdp: String): String =
        "rp1:$context:${Base64.getUrlEncoder().withoutPadding().encodeToString(mac(key,purpose,context,sdp))}\n$sdp"
    fun open(key: String, purpose: String, expectedContext: String, body: String): String {
        val lines = body.split('\n', limit=2)
        require(lines.size == 2) { "无效的公网协商消息" }
        val fields = lines[0].split(':')
        require(fields.size == 3 && fields[0] == "rp1" && fields[1] == expectedContext && expectedContext.length == 43 && lines[1].startsWith("v=0")) { "公网会话标识不一致" }
        require(MessageDigest.isEqual(Base64.getUrlDecoder().decode(fields[2]), mac(key,purpose,expectedContext,lines[1]))) { "远端身份校验失败，连接已停止" }
        return lines[1]
    }
}
