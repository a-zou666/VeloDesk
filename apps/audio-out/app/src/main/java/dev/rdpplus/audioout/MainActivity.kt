package dev.rdpplus.audioout

import android.Manifest
import android.app.Activity
import android.content.*
import android.content.pm.PackageManager
import android.graphics.Color
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.os.*
import android.view.*
import android.widget.*
import java.util.Locale

class MainActivity : Activity() {
    private lateinit var audio: AudioManager
    private lateinit var toggle: ToggleButton
    private lateinit var outputs: Spinner
    private lateinit var volume: SeekBar
    private lateinit var status: TextView
    private lateinit var latency: TextView
    private lateinit var volumeLabel: TextView
    private lateinit var modes: RadioGroup
    private lateinit var qualityMode: RadioButton
    private lateinit var lowLatencyMode: RadioButton
    private var selectedMode = AudioMode.QUALITY
    private var choices = emptyList<OutputDevices.Device>()
    private var selectedId = -1
    private var rendering = false
    private var awaitingConsent = false
    private var stopping = false
    private lateinit var modeHint: TextView
    private var bound = false
    private var service: AudioOutService? = null
    private var state = AudioOutService.State()
    private val main = Handler(Looper.getMainLooper())
    private val preferences by lazy { getSharedPreferences("audio-out", MODE_PRIVATE) }
    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName, binder: IBinder) {
            service = (binder as AudioOutService.LocalBinder).service
            service!!.observe { value -> state = value;if(!value.active&&!value.starting)stopping=false; render() }
        }
        override fun onServiceDisconnected(name: ComponentName) { service = null; state = AudioOutService.State(); render() }
    }
    private val deviceCallback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(devices: Array<out AudioDeviceInfo>) { refreshOutputs() }
        override fun onAudioDevicesRemoved(devices: Array<out AudioDeviceInfo>) { refreshOutputs() }
    }
    private fun dp(value: Int) = (value * resources.displayMetrics.density).toInt()
    private fun label(value: String, size: Float = 16f) = TextView(this).apply {
        text = value; textSize = size; setTextColor(Color.rgb(30, 51, 71)); setPadding(0, dp(8), 0, dp(8))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        awaitingConsent=savedInstanceState?.getBoolean("awaitingConsent") == true
        audio = getSystemService(AudioManager::class.java)
        selectedMode = AudioMode.valueOf(preferences.getString("mode", AudioMode.QUALITY.name)!!)
        val column = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(dp(24), dp(24), dp(24), dp(24)) }
        column.addView(label("音频外放", 30f))
        column.addView(label("把手机或平板正在播放的声音，送到你选的设备。", 15f))
        toggle = ToggleButton(this).apply {
            textOn = "外放：开"; textOff = "外放：关"; textSize = 26f; isAllCaps = false
            setOnCheckedChangeListener { _, checked -> if (!rendering) { if (checked) beginConsent() else {stopping=true;render();service?.stopCapture()} } }
        }
        column.addView(toggle, LinearLayout.LayoutParams(-1, dp(104)).apply { topMargin = dp(16); bottomMargin = dp(12) })
        column.addView(label("模式"))
        modes = RadioGroup(this).apply { orientation = RadioGroup.HORIZONTAL }
        qualityMode = RadioButton(this).apply { id = View.generateViewId(); text = AudioMode.QUALITY.label }
        lowLatencyMode = RadioButton(this).apply { id = View.generateViewId(); text = AudioMode.LOW_LATENCY.label }
        modes.addView(qualityMode); modes.addView(lowLatencyMode)
        modes.check(if(selectedMode == AudioMode.QUALITY) qualityMode.id else lowLatencyMode.id)
        modes.setOnCheckedChangeListener { _, id -> if(!rendering) {
            selectedMode = if(id == lowLatencyMode.id) AudioMode.LOW_LATENCY else AudioMode.QUALITY
            preferences.edit().putString("mode", selectedMode.name).apply()
        } }
        column.addView(modes)
        modeHint=label("",12f);column.addView(modeHint)
        column.addView(label("输出设备"))
        outputs = Spinner(this).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onNothingSelected(parent: AdapterView<*>?) {}
                override fun onItemSelected(parent: AdapterView<*>?, view: View?, position: Int, id: Long) {
                    if (!rendering && position in choices.indices) {
                        selectedId = choices[position].id
                        preferences.edit().putInt("device", selectedId).apply()
                        if (state.active) service?.selectOutput(selectedId)
                        render()
                    }
                }
            }
        }
        column.addView(outputs, LinearLayout.LayoutParams(-1, dp(56)))
        volumeLabel = label("音量")
        column.addView(volumeLabel)
        volume = SeekBar(this).apply {
            max = 100; progress = preferences.getInt("volume", 80)
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onStartTrackingTouch(bar: SeekBar) {}
                override fun onStopTrackingTouch(bar: SeekBar) {}
                override fun onProgressChanged(bar: SeekBar, progress: Int, fromUser: Boolean) {
                    volumeLabel.text = "音量 $progress%"
                    if (fromUser) { preferences.edit().putInt("volume", progress).apply(); service?.setVolume(progress / 100f) }
                }
            })
        }
        volumeLabel.text = "音量 ${volume.progress}%"
        column.addView(volume, LinearLayout.LayoutParams(-1, dp(56)))
        latency = label("缓冲估算：— ms · underrun — · 丢弃 —\n缓冲水位 — ms · 播放/系统输出采样率 —", 12f); column.addView(latency)
        status = label("已关闭", 14f); column.addView(status)
        val explanation=label("禁止捕获播放声音的 app 无法捕获。扩展坞原来的输出仍然存在。",13f).apply {visibility=View.GONE}
        column.addView(Button(this).apply {text="说明";isAllCaps=false;setOnClickListener {explanation.visibility=if(explanation.visibility==View.VISIBLE)View.GONE else View.VISIBLE}})
        column.addView(explanation)
        val scroll = ScrollView(this).apply { isFillViewport = true; addView(column) }
        scroll.setOnApplyWindowInsetsListener { view, insets ->
            if (Build.VERSION.SDK_INT >= 30) { val bars = insets.getInsets(WindowInsets.Type.systemBars()); view.setPadding(bars.left, bars.top, bars.right, bars.bottom) }
            else { @Suppress("DEPRECATION") view.setPadding(insets.systemWindowInsetLeft, insets.systemWindowInsetTop, insets.systemWindowInsetRight, insets.systemWindowInsetBottom) }
            insets
        }
        setContentView(scroll)
        selectedId = preferences.getInt("device", -1)
        refreshOutputs()
    }

    override fun onStart() {
        super.onStart()
        bound = bindService(Intent(this, AudioOutService::class.java), connection, BIND_AUTO_CREATE)
        audio.registerAudioDeviceCallback(deviceCallback, main)
        render()
    }
    override fun onStop() {
        audio.unregisterAudioDeviceCallback(deviceCallback)
        if (bound) { service?.observe(null); unbindService(connection); bound = false; service = null }
        super.onStop()
    }
    private fun refreshOutputs() {
        choices = AndroidOutputs.available(audio)
        if (!state.active && OutputDevices.selected(choices, selectedId) == null) selectedId = OutputDevices.defaultSpeaker(choices) ?: -1
        rendering = true
        outputs.adapter = ArrayAdapter(this, android.R.layout.simple_spinner_dropdown_item, choices.map {
            if (it.kind == OutputDevices.Kind.SPEAKER || it.kind == OutputDevices.Kind.EARPIECE) it.kind.label else "${it.kind.label} · ${it.name}"
        })
        outputs.setSelection(choices.indexOfFirst { it.id == selectedId })
        rendering = false
        render()
    }
    private fun render() {
        if (!::toggle.isInitialized) return
        rendering = true
        if (state.active || state.starting) selectedId = state.deviceId
        if (state.active || state.starting) selectedMode = state.mode
        val availability=AudioUiState(state.active,state.starting,awaitingConsent,stopping,service!=null,selectedId>=0)
        toggle.isChecked = state.active || state.starting || awaitingConsent
        toggle.isEnabled = availability.toggleEnabled
        toggle.textOn=if(stopping)"正在停止…" else if(awaitingConsent)"等待授权…" else if(state.starting)"正在启动…" else "外放：开"
        toggle.textOff="外放：关"
        toggle.text=if(toggle.isChecked)toggle.textOn else toggle.textOff
        toggle.tooltipText=if(selectedId<0)"没有可用输出设备" else if(service==null)"正在连接音频服务" else ""
        outputs.isEnabled = availability.outputEnabled && choices.isNotEmpty()
        outputs.tooltipText=when { choices.isEmpty()->"没有可用输出设备";!outputs.isEnabled->"请等待当前操作完成";else->"" }
        qualityMode.isEnabled = availability.modeEnabled
        lowLatencyMode.isEnabled = qualityMode.isEnabled
        modeHint.text=if(!qualityMode.isEnabled)"停止外放后可切换模式" else ""
        modeHint.visibility=if(modeHint.text.isEmpty())View.GONE else View.VISIBLE
        qualityMode.tooltipText=modeHint.text;lowLatencyMode.tooltipText=modeHint.text
        modes.check(if(selectedMode == AudioMode.QUALITY) qualityMode.id else lowLatencyMode.id)
        val index = choices.indexOfFirst { it.id == selectedId }
        if (index >= 0 && outputs.selectedItemPosition != index) outputs.setSelection(index)
        latency.text = state.metrics?.let { metrics ->
            String.format(Locale.US, "缓冲估算 %.1f ms · underrun %d · 丢弃 %d\n缓冲水位 %.1f ms · 播放 %d / 录制 %d Hz\n系统输出采样率 %s Hz · 实际路径 %s（估算不含系统/蓝牙延迟）",
                metrics.latencyMs, metrics.underruns, metrics.discards, metrics.bufferMs, metrics.trackRate, metrics.captureRate,
                metrics.systemRate ?: "未报告，采用 48000", if(metrics.performanceMode == android.media.AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)"低延迟" else "普通")
        } ?: "缓冲估算：— ms · underrun — · 丢弃 —\n缓冲水位 — ms · 播放/系统输出采样率 —"
        status.text = if(stopping)"正在停止外放…" else if (awaitingConsent) "请在系统弹窗中允许捕获播放声音" else if (selectedId < 0) "没有可用输出设备" else state.message
        rendering = false
    }
    override fun onSaveInstanceState(out:Bundle) { out.putBoolean("awaitingConsent",awaitingConsent);super.onSaveInstanceState(out) }
    private fun beginConsent() {
        awaitingConsent = true; render()
        val required = mutableListOf(Manifest.permission.RECORD_AUDIO)
        if (Build.VERSION.SDK_INT >= 33) required += Manifest.permission.POST_NOTIFICATIONS
        val missing = required.filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) requestPermissions(missing.toTypedArray(), PERMISSIONS) else requestProjection()
    }
    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, results: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, results)
        if (requestCode == PERMISSIONS) {
            if (results.isNotEmpty() && results.all { it == PackageManager.PERMISSION_GRANTED }) requestProjection()
            else { awaitingConsent = false; state = AudioOutService.State(message = "请允许录音和通知权限，再开启外放"); render() }
        }
    }
    private fun requestProjection() {
        val manager = getSystemService(MediaProjectionManager::class.java)
        val intent = if (Build.VERSION.SDK_INT >= 34) manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay()) else manager.createScreenCaptureIntent()
        startActivityForResult(intent, PROJECTION)
    }
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != PROJECTION) return
        awaitingConsent = false
        if (resultCode != RESULT_OK || data == null) { state = AudioOutService.State(message = "未授权，外放保持关闭"); render(); return }
        state = AudioOutService.State(starting = true, deviceId = selectedId, mode = selectedMode, message = "正在预填缓冲…")
        try {
            startForegroundService(Intent(this, AudioOutService::class.java).setAction(AudioOutService.START)
                .putExtra(AudioOutService.RESULT, resultCode).putExtra(AudioOutService.CAPTURE, data)
                .putExtra(AudioOutService.DEVICE, selectedId).putExtra(AudioOutService.VOLUME, volume.progress / 100f)
                .putExtra(AudioOutService.MODE, selectedMode.name))
        } catch (e: Exception) { android.util.Log.e("AudioOut", "Service start failed", e); state = AudioOutService.State(message = e.message ?: e.javaClass.simpleName) }
        render()
    }
    companion object { private const val PERMISSIONS = 1; private const val PROJECTION = 2 }
}
