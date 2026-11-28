package dev.rdpplus.client

import android.app.Activity
import android.content.SharedPreferences
import android.content.pm.ActivityInfo
import android.widget.LinearLayout

/**
 * Fullscreen is the default on every device. A phone may still choose to follow
 * the system rotation; tablets keep the system orientation.
 */
object SessionDisplaySettings {
    const val FULLSCREEN_KEY = "phoneFullscreen"
    const val FOLLOW_ROTATION_KEY = "phoneSystemRotation"

    fun fullscreen(stored: Boolean?): Boolean = stored ?: true
    fun fullscreen(prefs: SharedPreferences): Boolean = fullscreen(prefs.getBoolean(FULLSCREEN_KEY, true))

    fun orientation(phone: Boolean, followSystem: Boolean): Int = when {
        phone && !followSystem -> ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        else -> ActivityInfo.SCREEN_ORIENTATION_FULL_USER
    }

    fun show(activity: Activity, style: ThemedDialogs.Style = ThemedDialogs.Style.XUAN_PAPER, changed: () -> Unit = {}) {
        val prefs = activity.getSharedPreferences("connection", Activity.MODE_PRIVATE)
        var fullChecked = fullscreen(prefs)
        var rotateChecked = prefs.getBoolean(FOLLOW_ROTATION_KEY, false)
        val dp7 = UiTheme.dp(activity, 7)
        val box = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        box.addView(ThemedDialogs.toggleRow(activity, style, "连接后自动全屏", "适用手机与平板，沉浸显示远程桌面", fullChecked) { fullChecked = it })
        box.addView(ThemedDialogs.toggleRow(activity, style, "手机跟随系统旋转", "关闭时默认横屏显示桌面", rotateChecked) { rotateChecked = it },
            LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp7 })
        ThemedDialogs.showCustom(
            activity,
            style,
            "会话显示设置",
            box,
            listOf(
                ThemedDialogs.DialogAction("取消"),
                ThemedDialogs.DialogAction("保存", primary = true) {
                    prefs.edit().putBoolean(FULLSCREEN_KEY, fullChecked).putBoolean(FOLLOW_ROTATION_KEY, rotateChecked).apply()
                    changed()
                }
            )
        )
    }
}
