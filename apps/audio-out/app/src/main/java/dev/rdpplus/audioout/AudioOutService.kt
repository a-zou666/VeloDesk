package dev.rdpplus.audioout

import android.app.*
import android.content.Intent
import android.content.pm.ServiceInfo
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.media.projection.MediaProjectionManager
import android.os.*
import android.util.Log

class AudioOutService : Service() {
    data class State(val active: Boolean = false, val starting: Boolean = false, val latencyMs: Double? = null,
                     val deviceId: Int = -1, val mode: AudioMode = AudioMode.QUALITY,
                     val metrics: AudioRelay.Metrics? = null, val message: String = "已关闭")
    inner class LocalBinder : Binder() { val service get() = this@AudioOutService }
    private val binder = LocalBinder()
    private val main = Handler(Looper.getMainLooper())
    private lateinit var audio: AudioManager
    private var relay: AudioRelay? = null
    private var observer: ((State) -> Unit)? = null
    var state = State(); private set
    private val devices = object : AudioDeviceCallback() {
        override fun onAudioDevicesRemoved(removed: Array<out AudioDeviceInfo>) {
            relay?.let { engine -> if (removed.any { it.id == engine.deviceId }) engine.stop("所选输出设备已断开，外放已停止") }
        }
    }

    override fun onCreate() {
        super.onCreate()
        audio = getSystemService(AudioManager::class.java)
        audio.registerAudioDeviceCallback(devices, main)
        getSystemService(NotificationManager::class.java).createNotificationChannel(
            NotificationChannel(CHANNEL, "音频外放", NotificationManager.IMPORTANCE_LOW))
    }
    override fun onBind(intent: Intent) = binder
    fun observe(value: ((State) -> Unit)?) { observer = value; value?.invoke(state) }
    private fun publish(value: State) { state = value; observer?.invoke(value) }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            STOP -> stopCapture()
            START -> if (relay == null) startCapture(intent)
        }
        return START_NOT_STICKY
    }

    private fun notification(): Notification {
        val open = PendingIntent.getActivity(this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        val stop = PendingIntent.getService(this, 1, Intent(this, AudioOutService::class.java).setAction(STOP), PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        return Notification.Builder(this, CHANNEL).setSmallIcon(R.drawable.ic_speaker).setContentTitle("音频外放已开启")
            .setContentText("正在将播放声音送到所选输出设备").setContentIntent(open).setOngoing(true).setOnlyAlertOnce(true)
            .setCategory(Notification.CATEGORY_SERVICE).addAction(Notification.Action.Builder(null, "停止", stop).build()).build()
    }

    private fun startCapture(intent: Intent) {
        try {
            val data = if (Build.VERSION.SDK_INT >= 33) intent.getParcelableExtra(CAPTURE, Intent::class.java)
                else { @Suppress("DEPRECATION") intent.getParcelableExtra<Intent>(CAPTURE) }
            require(data != null && intent.getIntExtra(RESULT, Activity.RESULT_CANCELED) == Activity.RESULT_OK) { "未取得播放声音捕获授权" }
            val id = intent.getIntExtra(DEVICE, -1)
            AndroidOutputs.native(audio, id)
            val volume = intent.getFloatExtra(VOLUME, 0.8f)
            val mode = AudioMode.valueOf(intent.getStringExtra(MODE) ?: AudioMode.QUALITY.name)
            startForeground(NOTIFICATION, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)
            publish(State(starting = true, deviceId = id, mode = mode, message = "正在预填缓冲…"))
            val projection = getSystemService(MediaProjectionManager::class.java).getMediaProjection(Activity.RESULT_OK, data)
            check(projection != null) { "播放声音捕获授权无效" }
            val engine = AudioRelay(projection, audio, id, volume, mode, main,
                { metrics -> relay?.let { publish(State(active = true, latencyMs = metrics.latencyMs, deviceId = it.deviceId, mode = it.mode,
                    metrics = metrics, message = if(metrics.refilling)"正在重新预填缓冲…" else "已开启")) } },
                { error -> relay = null; publish(state.copy(active = false, starting = false, message = error ?: "已关闭")); stopForeground(STOP_FOREGROUND_REMOVE); stopSelf() })
            relay = engine
            engine.start()
        } catch (e: Exception) {
            Log.e("AudioOut", "Capture start failed", e)
            relay?.stop(e.message ?: e.javaClass.simpleName)
            relay = null
            publish(State(message = e.message ?: e.javaClass.simpleName)); stopForeground(STOP_FOREGROUND_REMOVE); stopSelf()
        }
    }

    fun stopCapture() {
        val engine = relay
        if (engine != null) engine.stop()
        else { publish(State()); stopForeground(STOP_FOREGROUND_REMOVE); stopSelf() }
    }
    fun selectOutput(id: Int) {
        try {
            relay?.setDevice(id)
            if (relay != null) publish(state.copy(deviceId = id))
        } catch (e: Exception) { Log.e("AudioOut", "Output selection failed", e); relay?.stop(e.message ?: e.javaClass.simpleName) }
    }
    fun setVolume(value: Float) {
        try { relay?.setVolume(value) }
        catch (e: Exception) { Log.e("AudioOut", "Volume change failed", e); relay?.stop(e.message ?: e.javaClass.simpleName) }
    }
    override fun onDestroy() {
        relay?.stop(); observer = null
        audio.unregisterAudioDeviceCallback(devices)
        super.onDestroy()
    }

    companion object {
        const val START = "dev.rdpplus.audioout.START"
        const val STOP = "dev.rdpplus.audioout.STOP"
        const val CAPTURE = "capture"
        const val RESULT = "result"
        const val DEVICE = "device"
        const val VOLUME = "volume"
        const val MODE = "mode"
        private const val CHANNEL = "audio-out"
        private const val NOTIFICATION = 1
    }
}
