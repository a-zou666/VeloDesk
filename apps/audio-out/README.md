# 音频外放

独立 Android app，包名 `dev.rdpplus.audioout`，Android 10（API 29）及以上。运行时不依赖 RDPPlus，也没有网络权限。

选择独立 Gradle 工程，使录放音权限、前台服务和发布版本与远程桌面分开维护；只共用本机已有的 Gradle/SDK 构建缓存，不依赖 RDPPlus 模块或 WebRTC。

选择模式、开启大开关，允许录音、通知和系统的播放声音捕获确认；默认“音质优先”、内置扬声器。输出列表只展示当前可用的扬声器、听筒、蓝牙和有线耳机。通知中的“停止”可结束捕获。模式在关闭时选择，下次开启使用。

捕获 `USAGE_MEDIA`、`USAGE_GAME`、`USAGE_UNKNOWN`，排除本 app 的 UID，避免音频反馈。音频只在内存中流转，不保存文件。播放端调用 `AudioTrack.setPreferredDevice`；系统拒绝路由或所选设备断开时停止并显示原因。

录制和播放是两个音频优先级线程，通过按帧对齐的双声道 PCM16 环形缓冲连接；录制块为 10ms。按 `AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE` 设置录放采样率，系统未报告时明确显示应用采用 48000Hz。录制缓冲取最小值的两倍且至少 20ms。

“音质优先”请求 `PERFORMANCE_MODE_NONE`，应用环形缓冲预填 80ms，AudioTrack 缓冲取最小值四倍与 100ms 中较大者。“低延迟”请求 `PERFORMANCE_MODE_LOW_LATENCY`，预填 30ms，AudioTrack 缓冲取最小值两倍与 30ms 中较大者。播放前填满原生播放缓冲并恢复应用预填水位，避免播放器立即耗尽应用缓冲。普通路径使系统有机会应用普通媒体音效，但不能保证 MIUI/HyperOS 一定启用杜比或小米音效。

环形缓冲高于目标水位 + 40ms（音质）/20ms（低延迟）时丢弃最旧的数据至目标水位；低于 20ms/10ms 下限时等待重新预填真实音频，不插入静音块。丢弃和重填后的块边界进行 3ms 淡出/淡入混合，降低跳变毛刺。

界面每秒显示 underrun 次数、丢弃次数、水位、AudioTrack/AudioRecord 采样率、系统报告的输出采样率和实际性能路径。缓冲延迟估算包括录制缓冲、播放缓冲、当前应用水位和读块，不代表实测端到端延迟，也不包括蓝牙及系统混音延迟。`track.sampleRate` 是流采样率，系统属性是系统报告的输出率，不能据此保证每个输出设备的 HAL 没有重采样。

小米平板 5 的实际采样率尚未由操作者真机核对；开启后在音量滑条下方看“播放 / 录制 Hz”和“系统输出采样率”。对同一音源分别测试两种模式，比较听感、underrun、丢弃和水位，可帮助判断 0.1.0 音质问题；原版没有这些统计，不能直接认定 underrun、音效链或时钟漂移是已验证根因。

禁止播放捕获的 app 无法录取；扩展坞原来的音频输出仍然存在。USB 声卡扩展坞可先尝试开发者选项里的“停用 USB 音频路由”。每次开启都需要新的 MediaProjection 用户授权，系统撤销授权会停止外放。

从仓库根目录构建：

```powershell
$env:JAVA_HOME='B:\school\huanjin\java21'
pwsh -NoProfile -File .\apps\audio-out\build.ps1 -Offline
```

输出位于 `output/audio-out/AudioOut-0.1.1.apk` 与 `AudioOut-0.1.1-debug.apk`。当前为 `0.1.1-alpha`，versionCode 2；Release 使用开发调试证书，供本地安装验证。
