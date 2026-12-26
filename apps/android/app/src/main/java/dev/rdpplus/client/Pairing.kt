package dev.rdpplus.client

import java.net.URI
import java.net.URL
import java.net.URLDecoder
import java.security.MessageDigest
import java.security.SecureRandom
import java.security.cert.X509Certificate
import javax.net.ssl.HttpsURLConnection
import javax.net.ssl.SSLContext
import javax.net.ssl.TrustManager
import javax.net.ssl.X509TrustManager
import org.json.JSONObject

class Pairing(link: String, private val diagnostics: ConnectionDiagnostics? = null,
              private val accessTicket: String = "", private val suppliedIce: Ice? = null) {
    companion object {
        // 3 s connect + 3 s read keeps a lost 4G request within 6 s and allows
        // multiple real answer polls inside the 20 s answer deadline.
        const val REQUEST_TIMEOUT_MS = 3000
        internal fun answerWaitSeconds(readTimeoutMs: Int) = ((readTimeoutMs - 500) / 1000).coerceAtLeast(0)
    }
    internal val serverUrl: String
    internal val certificatePin: String
    private val key: String
    private val context: SSLContext
    internal val room: String
    init {
        val uri = URI(link.trim())
        require(uri.scheme == "rdpplus" && uri.host == "pair") { "请粘贴 Windows 端生成的完整连接链接" }
        val values = uri.rawQuery.orEmpty().split('&').associate {
            val pieces = it.split('=', limit = 2)
            require(pieces.size == 2)
            pieces[0] to URLDecoder.decode(pieces[1], "UTF-8")
        }
        val host = values["host"] ?: error("缺少主机地址")
        require(host.matches(Regex("[A-Za-z0-9.-]+")) && URI("https://$host").host == host) { "无效的主机地址" }
        val port = values["port"]?.toInt() ?: 8443
        require(port in 1..65535)
        key = values["key"] ?: error("缺少配对密钥")
        require(key.matches(Regex("[A-Za-z0-9_-]{43}"))) { "配对密钥不完整" }
        room = values["room"] ?: error("请使用电脑端生成的服务器连接链接")
        require(room.matches(Regex("[A-Za-z0-9_-]{43}"))) { "公网会话标识不完整" }
        require(values["view"] != "1") { "手机画面分享已取消，请使用电脑端控制链接" }
        val pin = values["pin"] ?: error("缺少证书指纹")
        require(pin.matches(Regex("[a-fA-F0-9]{64}"))) { "证书指纹不完整" }
        certificatePin = pin
        val expected = pin.chunked(2).map { it.toInt(16).toByte() }.toByteArray()
        val trust = object : X509TrustManager {
            override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
            override fun checkClientTrusted(chain: Array<X509Certificate>?, authType: String?) = error("Not a TLS server")
            override fun checkServerTrusted(chain: Array<X509Certificate>?, authType: String?) {
                val cert = chain?.firstOrNull() ?: throw java.security.cert.CertificateException("Missing server certificate")
                cert.checkValidity()
                val actual = MessageDigest.getInstance("SHA-256").digest(cert.encoded)
                if (!MessageDigest.isEqual(actual, expected)) throw java.security.cert.CertificateException("配对证书不匹配")
            }
        }
        context = SSLContext.getInstance("TLS").apply { init(null, arrayOf<TrustManager>(trust), SecureRandom()) }
        serverUrl = "https://$host:$port"
    }
    /** Server isolation key for durable diagnostics. It contains no pairing capability. */
    internal fun diagnosticDestination() = DiagnosticDestination(serverUrl, certificatePin)
    internal fun diagnosticScope() = diagnosticDestination().scope
    internal fun diagnosticCapability() = SdpAuth.capability(key)
    /** [rdptRelay]: RDPT relay entries "ip:port" (services/signal/rdpt_relay.go); absent on older servers. */
    data class Ice(val urls: List<String>, val username: String, val password: String, val rdptRelay: List<String> = emptyList()) {
        init {
            require(urls.isNotEmpty() && urls.size <= 4 && urls.all { it.startsWith("turn:") })
            require(username.isNotEmpty() && password.isNotEmpty())
        }
        companion object {
            /** Parse the authenticated ICE object returned by owner-connect/grant-connect. */
            fun fromJson(value: Any?): Ice? = try {
                val json = when (value) {
                    is JSONObject -> value
                    is String -> JSONObject(value)
                    else -> return null
                }
                val raw = json.opt("urls") ?: json.opt("url") ?: return null
                val urls = when (raw) {
                    is org.json.JSONArray -> (0 until raw.length()).map { raw.getString(it) }
                    is String -> listOf(raw)
                    else -> return null
                }.filter { it.startsWith("turn:") }
                val relay = json.optJSONArray("rdptRelay")?.let { r ->
                    (0 until minOf(r.length(), 1)).map { r.optString(it) }
                        .filter { it.isNotEmpty() && it.length < 128 }
                } ?: emptyList()
                Ice(urls, json.getString("username"), json.getString("password"), relay)
            } catch (_: Exception) { null }
        }
    }
    fun ice(budgetMs: Long = Long.MAX_VALUE): Ice {
        suppliedIce?.let { return it }
        val (code, body) = request("GET", "/v1/ice", budgetMs = budgetMs)
        if (code != 200) throw SignalHttpException(code)
        val json = JSONObject(body); val urls = json.getJSONArray("urls")
        require(urls.length() in 1..4)
        val addresses = (0 until urls.length()).map { urls.getString(it).also { value -> require(value.startsWith("turn:")) } }
        val relay = json.optJSONArray("rdptRelay")?.let { r -> (0 until minOf(r.length(), 1)).map { r.optString(it) }.filter { it.isNotEmpty() && it.length < 128 } } ?: emptyList()
        return Ice(addresses,json.getString("username"),json.getString("password"),relay)
    }
    fun request(method: String, path: String, text: String? = null, budgetMs: Long = Long.MAX_VALUE, contentType: String = "application/sdp", contentEncoding: String? = null): Pair<Int, String> {
        if (budgetMs <= 0) throw java.net.SocketTimeoutException()
        val started = System.nanoTime()
        var result = "exception=unknown"
        val remotePath = path + (if ('?' in path) "&" else "?") + "room=$room"
        val c = URL(serverUrl + remotePath).openConnection() as HttpsURLConnection
        c.sslSocketFactory = context.socketFactory
        // Identity is the exact certificate pinned by the out-of-band pairing link.
        c.hostnameVerifier = javax.net.ssl.HostnameVerifier { _, _ -> true }
        val timeout = minOf(REQUEST_TIMEOUT_MS.toLong(), maxOf(1, budgetMs / 2)).toInt()
        c.connectTimeout = timeout; c.readTimeout = timeout
        c.instanceFollowRedirects = false
        c.requestMethod = method; c.setRequestProperty("Authorization", "Bearer ${SdpAuth.capability(key)}")
        if (accessTicket.isNotBlank()) {
            when (path.substringBefore('?')) {
                "/v1/ice", "/v1/offer", "/v1/answer", "/v1/session" ->
                    c.setRequestProperty("X-VeloDesk-Access", accessTicket)
            }
        }
        if (method == "GET" && path.startsWith("/v1/answer?")) {
            val wait = answerWaitSeconds(timeout)
            if (wait > 0) c.setRequestProperty("Prefer", "wait=$wait")
        }
        c.setRequestProperty("Content-Type", contentType)
        try {
            if (text != null) {
                val body = if (method == "POST" && path == "/v1/offer") SdpAuth.seal(key,"offer",SdpAuth.nonce(),text) else text
                val plain = body.toByteArray(Charsets.UTF_8)
                val (bytes, compressed) = if (path == "/v1/diag-log" && contentEncoding != "identity") gzipIfSmaller(plain) else plain to false
                if (compressed) c.setRequestProperty("Content-Encoding", "gzip")
                c.doOutput = true; c.outputStream.use { it.write(bytes) }
            }
            val status = c.responseCode
            result = "status=$status"
            val input = if (status in 200..299) c.inputStream else c.errorStream
            val bytes = input?.use {
                val out = java.io.ByteArrayOutputStream(); val chunk = ByteArray(4096)
                while (true) {
                    val n = it.read(chunk); if (n < 0) break
                    require(out.size() + n <= 262144) { "信令响应过大" }; out.write(chunk, 0, n)
                }; out.toByteArray()
            } ?: byteArrayOf()
            var body = String(bytes, Charsets.UTF_8)
            if (status == 200 && method == "GET" && path.startsWith("/v1/answer?id=")) {
                body = SdpAuth.open(key,"answer",path.substringAfter("id="),body)
            }
            return status to body
        } catch (e: Exception) {
            result = "exception=${e.javaClass.simpleName}"; throw e
        } finally {
            diagnostics?.http(method,path,result,(System.nanoTime()-started)/1_000_000)
            c.disconnect()
        }
    }
}
