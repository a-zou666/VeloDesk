package dev.rdpplus.client

import android.app.Activity
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.view.View
import android.widget.FrameLayout

/**
 * Debug-only preview of the session screen (src/debug; never in the release APK). It builds the
 * real RemoteUi with a placeholder desktop, so the toolbar layout can be screenshotted without a
 * host: tools/android-ui-shots.ps1 starts it with
 *   --ez mouse <bool> --ez keyboard <bool> --ez tools <bool> --ez status <bool>
 */
class UiPreviewActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val ui = RemoteUi(this)
        setContentView(ui.root)
        ui.setHardware(intent.getBooleanExtra("mouse", true), intent.getBooleanExtra("keyboard", true))
        if (intent.hasExtra("touchpad")) ui.setTouchMode(intent.getBooleanExtra("touchpad", false))
        ui.configureToolbar()
        ui.showRemote(true)
        if (intent.hasExtra("touchpad")) ui.setTouchMode(intent.getBooleanExtra("touchpad", false))
        if (intent.hasExtra("floatingMouse")) ui.setFloatingMouseEnabled(intent.getBooleanExtra("floatingMouse", true))
        ui.capabilities(true, true)
        // A desktop-like placeholder: wallpaper gradient with a light window.
        ui.viewport.addView(View(this).apply {
            background = GradientDrawable(GradientDrawable.Orientation.TL_BR, intArrayOf(Color.rgb(46, 92, 132), Color.rgb(28, 54, 82)))
        }, 0, FrameLayout.LayoutParams(-1, -1))
        ui.viewport.addView(View(this).apply { setBackgroundColor(Color.rgb(243, 247, 250)) },
            FrameLayout.LayoutParams(UiTheme.dp(this, 360), UiTheme.dp(this, 220)).apply { leftMargin = UiTheme.dp(this@UiPreviewActivity, 80); topMargin = UiTheme.dp(this@UiPreviewActivity, 70) })
        ui.message("已连接 · 我的电脑")
        ui.updateMetrics("RTT 38 ms · 60 FPS · 9.6 Mbps · 抗丢包线路 · 经服务器中转\n原始丢包 3.2% · 已纠错 412 片 · 放弃 0 帧 · 排队 4 ms · c2.qti.avc.decoder.low_latency")
        if (intent.getBooleanExtra("tools", true)) ui.showTools(true)
        if (intent.getBooleanExtra("status", false)) ui.showStatus()
        if (intent.getBooleanExtra("more", false)) {
            ThemedDialogs.showList(
                this,
                ThemedDialogs.Style.INK_JADE,
                "更多设置",
                listOf(
                    ThemedDialogs.ListItem("电脑声音输出", "开启中，点按静音", badge = "开", badgeActive = true) {},
                    ThemedDialogs.ListItem("剪贴板双向同步", "文本复制后自动同步", badge = "开", badgeActive = true) {},
                    ThemedDialogs.ListItem("触控板滚动方式", "调整双指滑动远程桌面的阻尼与步距", badge = "整格", badgeActive = true) {},
                    ThemedDialogs.ListItem("Win 键替代方案", "避免平板系统拦截外接键盘的 Win 键", badge = "关") {},
                    ThemedDialogs.ListItem("屏幕显示方向", "临时切换当前远程会话横屏或竖屏", badge = "横屏", badgeActive = true) {},
                    ThemedDialogs.ListItem("会话显示设置", "默认全屏与手机方向跟随策略") {},
                    ThemedDialogs.ListItem("实时连接诊断", "查看传输链路、RTT、丢包与解码统计") {},
                    ThemedDialogs.ListItem("手势与操作帮助", "触控、外接键鼠及通话外设说明") {}
                ),
                subtitle = "墨玉会话偏好与传输诊断"
            )
        }
    }
}
