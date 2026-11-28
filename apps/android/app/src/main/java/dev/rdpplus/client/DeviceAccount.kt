package dev.rdpplus.client

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import org.json.JSONObject
import java.net.URL
import java.security.KeyStore
import java.security.MessageDigest
import java.security.SecureRandom
import java.security.cert.X509Certificate
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.SecretKeyFactory
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.PBEKeySpec
import javax.crypto.spec.SecretKeySpec
import javax.net.ssl.*

object DeviceCrypto {
    private val random = SecureRandom()
    fun encode(b: ByteArray): String = Base64.encodeToString(b, Base64.URL_SAFE or Base64.NO_WRAP or Base64.NO_PADDING)
    fun decode(s: String): ByteArray = Base64.decode(s, Base64.URL_SAFE or Base64.NO_WRAP or Base64.NO_PADDING)
    fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it.toInt() and 255) }
    fun salt(): String = hex(ByteArray(32).also { random.nextBytes(it) })
    private fun derive(password: String, salt: String, iterations: Int, bytes: Int): ByteArray {
        require(salt.matches(Regex("[a-fA-F0-9]{64}")))
        val raw = salt.chunked(2).map { it.toInt(16).toByte() }.toByteArray()
        val spec = PBEKeySpec(password.toCharArray(), raw, iterations, bytes * 8)
        return try { SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256").generateSecret(spec).encoded } finally { spec.clearPassword() }
    }
    fun accountKeys(password: String, salt: String): Pair<String, String> {
        val key = derive(password, salt, 210000, 64)
        return hex(key.copyOfRange(0,32)) to encode(key.copyOfRange(32,64))
    }
    fun guestKey(code: String, salt: String) = encode(derive(code,salt,100000,32))
    fun open(key: String, box: String): String {
        val bytes=decode(box); require(bytes.size >= 28)
        val cipher=Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.DECRYPT_MODE,SecretKeySpec(decode(key),"AES"),GCMParameterSpec(128,bytes.copyOfRange(0,12)))
        cipher.updateAAD("rdpplus-device-v1".toByteArray(Charsets.UTF_8))
        return String(cipher.doFinal(bytes,12,bytes.size-12),Charsets.UTF_8)
    }
}

class DeviceAccount(private val context: Context) {
    private val file=android.util.AtomicFile(java.io.File(context.filesDir,"devices.dat"))
    private fun key(): SecretKey {
        val store=KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        (store.getKey("rdpplus-devices",null) as? SecretKey)?.let { return it }
        return KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES,"AndroidKeyStore").apply {
            init(KeyGenParameterSpec.Builder("rdpplus-devices",KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM).setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE).build())
        }.generateKey()
    }
    fun read(): JSONObject {
        val b=try {file.readFully()} catch(_:java.io.FileNotFoundException) {
            val def=JSONObject(context.assets.open("default-server.json").bufferedReader().use { it.readText() })
            return if(def.optString("server").trim().isNotEmpty()) JSONObject().put("config",def) else JSONObject()
        }
        require(b.size>=28);val c=Cipher.getInstance("AES/GCM/NoPadding")
        c.init(Cipher.DECRYPT_MODE,key(),GCMParameterSpec(128,b.copyOfRange(0,12)))
        return JSONObject(String(c.doFinal(b,12,b.size-12),Charsets.UTF_8))
    }
    fun save(profile: JSONObject) {
        val c=Cipher.getInstance("AES/GCM/NoPadding");c.init(Cipher.ENCRYPT_MODE,key())
        val data=c.iv+c.doFinal(profile.toString().toByteArray(Charsets.UTF_8));val stream=file.startWrite()
        try { stream.write(data);file.finishWrite(stream) } catch(e: Exception){file.failWrite(stream);throw e}
    }
}

class DeviceService(config: JSONObject) {
    private val base=config.getString("server").trimEnd('/')
    private val ssl: SSLContext
    init {
        val url=java.net.URI(base);require(url.scheme=="https"&&url.host!=null&&url.userInfo==null&&url.query==null&&url.fragment==null&&(url.path.isNullOrEmpty()||url.path=="/")) { "服务器地址不正确" }
        val pin=config.getString("pin");require(pin.matches(Regex("[a-fA-F0-9]{64}"))) { "证书指纹不完整" }
        val expected=pin.chunked(2).map { it.toInt(16).toByte() }.toByteArray()
        val trust=object:X509TrustManager {
            override fun getAcceptedIssuers():Array<X509Certificate> = emptyArray()
            override fun checkClientTrusted(chain:Array<X509Certificate>?,authType:String?)=error("Not a TLS server")
            override fun checkServerTrusted(chain:Array<X509Certificate>?,authType:String?) {
                val cert=chain?.firstOrNull()?:error("缺少服务器证书");cert.checkValidity()
                require(MessageDigest.isEqual(expected,MessageDigest.getInstance("SHA-256").digest(cert.encoded))) { "服务器证书不匹配" }
            }
        }
        ssl=SSLContext.getInstance("TLS").apply { init(null,arrayOf<TrustManager>(trust),SecureRandom()) }
    }
    fun call(action:String, fields:JSONObject=JSONObject(), token:String=""):JSONObject {
        val c=URL("$base/v2/action").openConnection() as HttpsURLConnection
        c.sslSocketFactory=ssl.socketFactory;c.hostnameVerifier=HostnameVerifier { _,_->true };c.instanceFollowRedirects=false
        c.connectTimeout=8000;c.readTimeout=12000;c.requestMethod="POST";c.setRequestProperty("Authorization","Bearer $token");c.setRequestProperty("Content-Type","application/json");c.doOutput=true
        try {
            c.outputStream.use { it.write(fields.put("action",action).toString().toByteArray(Charsets.UTF_8)) }
            val status=c.responseCode;val input=if(status in 200..299)c.inputStream else c.errorStream
            val output=java.io.ByteArrayOutputStream();input?.use { val buf=ByteArray(4096);while(true){val n=it.read(buf);if(n<0)break;require(output.size()+n<=262144);output.write(buf,0,n)} }
            val text=output.toString("UTF-8");if(status!=200)throw DeviceServiceException(status,text.trim());return JSONObject(text)
        }finally{c.disconnect()}
    }
}
