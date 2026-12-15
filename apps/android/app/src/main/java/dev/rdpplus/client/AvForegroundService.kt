package dev.rdpplus.client

import android.Manifest
import android.app.ActivityManager
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder

internal sealed class AvSyncAction {
    object None : AvSyncAction()
    object StartService : AvSyncAction()
    data class UpdateInPlace(val fgType: Int, val mic: Boolean, val cam: Boolean) : AvSyncAction()
    object StopInPlace : AvSyncAction()
}

internal data class AvStartDecision(
    val fgType: Int,
    val mic: Boolean,
    val cam: Boolean,
    val stopImmediately: Boolean
)

/**
 * Coordinates foreground service transitions so every startForegroundService() is matched by
 * startForeground() before stopping, and background calls never start or add new FGS types.
 */
internal class AvForegroundController {
    private val lock = Any()
    private var pendingStart = false
    private var running = false
    private var activeType = 0
    private var launchType = 0
    private var wantMic = false
    private var wantCam = false

    fun onSync(effMic: Boolean, effCam: Boolean, inForeground: Boolean): AvSyncAction = synchronized(lock) {
        wantMic = effMic
        wantCam = effCam
        val desiredType = (if (effMic) TYPE_MIC else 0) or (if (effCam) TYPE_CAM else 0)
        if (running) {
            val effectiveType = if (inForeground) desiredType else (desiredType and activeType)
            if (effectiveType == 0) {
                running = false
                activeType = 0
                AvSyncAction.StopInPlace
            } else {
                activeType = effectiveType
                AvSyncAction.UpdateInPlace(
                    fgType = effectiveType,
                    mic = (effectiveType and TYPE_MIC) != 0,
                    cam = (effectiveType and TYPE_CAM) != 0
                )
            }
        } else if (pendingStart) {
            AvSyncAction.None
        } else if (desiredType != 0 && inForeground) {
            pendingStart = true
            launchType = desiredType
            AvSyncAction.StartService
        } else {
            AvSyncAction.None
        }
    }

    fun onStartCommand(grantedMask: Int): AvStartDecision = synchronized(lock) {
        pendingStart = false
        val desiredType = ((if (wantMic) TYPE_MIC else 0) or (if (wantCam) TYPE_CAM else 0)) and grantedMask
        if (desiredType != 0) {
            running = true
            activeType = desiredType
            AvStartDecision(
                fgType = desiredType,
                mic = (desiredType and TYPE_MIC) != 0,
                cam = (desiredType and TYPE_CAM) != 0,
                stopImmediately = false
            )
        } else {
            running = false
            activeType = 0
            val fallback = (launchType and grantedMask).let { if (it != 0) it else grantedMask }
            launchType = 0
            AvStartDecision(
                fgType = fallback,
                mic = false,
                cam = false,
                stopImmediately = true
            )
        }
    }

    fun onStartFailed() = synchronized(lock) {
        pendingStart = false
        launchType = 0
    }

    fun onDestroyed() = synchronized(lock) {
        running = false
        pendingStart = false
        activeType = 0
        launchType = 0
    }

    companion object {
        const val TYPE_MIC = 128
        const val TYPE_CAM = 64
    }
}

/** Keeps tablet microphone and camera uplink active when the session briefly moves to the background. */
class AvForegroundService : Service() {
    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val grantedMask = currentGrantedMask(this)
        val decision = controller.onStartCommand(grantedMask)
        val notification = buildNotification(decision.mic, decision.cam)
        val started = callStartForeground(toAndroidFgType(decision.fgType), notification)
        if (decision.stopImmediately || !started) {
            controller.onDestroyed()
            if (instance === this) instance = null
            stopForegroundCompat()
            stopSelf()
            return START_NOT_STICKY
        }
        instance = this
        return START_NOT_STICKY
    }

    private fun updateInPlace(fgType: Int, mic: Boolean, cam: Boolean) {
        val notification = buildNotification(mic, cam)
        if (!callStartForeground(toAndroidFgType(fgType), notification)) {
            stopInPlace()
        }
    }

    private fun stopInPlace() {
        if (instance === this) instance = null
        controller.onDestroyed()
        stopForegroundCompat()
        stopSelf()
    }

    private fun callStartForeground(androidFgType: Int, notification: Notification): Boolean = try {
        if (Build.VERSION.SDK_INT >= 30 && androidFgType != 0) {
            startForeground(NOTIFICATION_ID, notification, androidFgType)
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
        true
    } catch (_: Exception) {
        false
    }

    private fun buildNotification(mic: Boolean, cam: Boolean): Notification {
        try {
            val nm = getSystemService(NotificationManager::class.java)
            if (Build.VERSION.SDK_INT >= 26 && nm != null && nm.getNotificationChannel(CHANNEL_ID) == null) {
                nm.createNotificationChannel(
                    NotificationChannel(CHANNEL_ID, "远程音视频通话", NotificationManager.IMPORTANCE_LOW)
                )
            }
        } catch (_: Exception) {}
        val label = when {
            mic && cam -> "麦克风和摄像头正在向电脑传送"
            mic -> "麦克风正在向电脑传送"
            cam -> "摄像头正在向电脑传送"
            else -> "正在更新音视频传输状态"
        }
        val builder = if (Build.VERSION.SDK_INT >= 26) {
            Notification.Builder(this, CHANNEL_ID)
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
        }
        return builder
            .setSmallIcon(R.drawable.app_icon)
            .setContentTitle("VeloDesk 音视频传输中")
            .setContentText(label)
            .setOngoing(true)
            .build()
    }

    private fun stopForegroundCompat() {
        try {
            if (Build.VERSION.SDK_INT >= 24) stopForeground(STOP_FOREGROUND_REMOVE)
            else @Suppress("DEPRECATION") stopForeground(true)
        } catch (_: Exception) {}
    }

    override fun onDestroy() {
        if (instance === this) instance = null
        controller.onDestroyed()
        stopForegroundCompat()
        super.onDestroy()
    }

    companion object {
        private const val CHANNEL_ID = "rdpplus_av"
        private const val NOTIFICATION_ID = 4102
        private val controller = AvForegroundController()
        @Volatile
        private var instance: AvForegroundService? = null

        private fun currentGrantedMask(context: Context): Int {
            var mask = 0
            if (Build.VERSION.SDK_INT < 30 ||
                context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
            ) {
                mask = mask or AvForegroundController.TYPE_MIC
            }
            if (Build.VERSION.SDK_INT < 30 ||
                context.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
            ) {
                mask = mask or AvForegroundController.TYPE_CAM
            }
            return mask
        }

        private fun toAndroidFgType(mask: Int): Int {
            var fgType = 0
            if ((mask and AvForegroundController.TYPE_MIC) != 0) {
                fgType = fgType or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE
            }
            if ((mask and AvForegroundController.TYPE_CAM) != 0) {
                fgType = fgType or ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA
            }
            return fgType
        }

        private fun isAppInForeground(context: Context): Boolean = try {
            val info = ActivityManager.RunningAppProcessInfo()
            ActivityManager.getMyMemoryState(info)
            info.importance <= ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
        } catch (_: Exception) {
            false
        }

        fun sync(context: Context, mic: Boolean, camera: Boolean) {
            val app = context.applicationContext
            val granted = currentGrantedMask(app)
            val effMic = mic && (granted and AvForegroundController.TYPE_MIC) != 0
            val effCam = camera && (granted and AvForegroundController.TYPE_CAM) != 0
            val inForeground = isAppInForeground(app)
            when (val action = controller.onSync(effMic, effCam, inForeground)) {
                AvSyncAction.None -> Unit
                AvSyncAction.StartService -> {
                    try {
                        app.startForegroundService(Intent(app, AvForegroundService::class.java))
                    } catch (_: Exception) {
                        controller.onStartFailed()
                    }
                }
                is AvSyncAction.UpdateInPlace -> {
                    val svc = instance
                    if (svc != null) svc.updateInPlace(action.fgType, action.mic, action.cam)
                    else controller.onDestroyed()
                }
                AvSyncAction.StopInPlace -> {
                    val svc = instance
                    if (svc != null) svc.stopInPlace()
                    else controller.onDestroyed()
                }
            }
        }
    }
}
