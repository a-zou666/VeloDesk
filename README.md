<div align="center">
  <img src="docs/assets/velodesk-logo.png" alt="VeloDesk Logo" width="112" height="112" />
  <h1>VeloDesk</h1>
  <p><strong>面向平板触控与弱网流畅体验的自托管远程桌面</strong></p>
  <p>让 Android 平板像 Surface 一样直触 Windows，也能接上键鼠像笔记本一样工作。支持 Windows x64 / ARM64 控制 Windows x64 / ARM64。</p>
  <p>
    <a href="https://github.com/a-zou666/VeloDesk/releases/tag/v0.5.11-alpha"><img src="https://img.shields.io/badge/Release-v0.5.11--alpha-orange?style=flat-square" alt="v0.5.11-alpha" /></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-0ea5e9?style=flat-square" alt="MIT License" /></a>
    <img src="https://img.shields.io/badge/Windows-x64%20%7C%20ARM64-1e293b?style=flat-square" alt="Windows x64 and ARM64" />
    <img src="https://img.shields.io/badge/Android-8.0%2B-10b981?style=flat-square" alt="Android 8.0 and later" />
    <img src="https://img.shields.io/badge/Linux-Relay-64748b?style=flat-square" alt="Linux relay" />
  </p>
</div>

VeloDesk 是一款开源、自托管的远程桌面。用自己的轻量 Linux 服务器连接 Android 平板与 Windows 电脑：触控、键鼠、弱网画面传输和设备授权都在一套产品里。中继只转发端到端加密的媒体数据，无法查看屏幕画面。

## 为什么选择 VeloDesk

### 平板直触像 Surface，外接键鼠像笔记本

- Windows 原生多点触控直触（`InjectTouchInput`），无波纹、超低延迟跟手响应；滚动平滑并按 1:1 跟随。
- 只有确认点中可编辑输入框后才自动弹出输入法，点桌面或文件夹不会误弹。
- 触控板模式提供屏幕两侧可自由拖动定位的「左 / 右」快捷圆点。
- 接入蓝牙或外接键鼠后自动切换指针捕获与 Win 键映射，兼顾移动办公和桌面操控。

### RDPT v2 为弱网和高动态画面而打磨

- 单中继固定连接，并在首帧前锁定 HEVC / H.264 媒体承载；会话中不反复切线抖动。
- 滑动窗口跨帧前向纠错（Sliding FEC）、关键帧优先保活的分级队列、选择性 NACK，以及时间层级（T1）零阻塞丢帧，兼顾办公清晰度与刷网页、看短视频的流畅度。

### 独显零拷贝，无独显也能自适应

- 配备 NVIDIA GTX / RTX 时，使用 DXGI 桌面采集、D3D11 与 NVENC 零拷贝流水线，支持 HEVC 和长期参考帧恢复。
- 无独显的轻薄本及 ARM64 设备自动适配 Media Foundation 硬件或软件编码，并自适应降帧、降分辨率以优先保持画面清晰。

### 轻量自托管，中继看不到画面

- 单个 Go 服务集成 HTTPS 信令、账号自注册、设备授权管理、TURN 与 RDPT 转发及诊断上报。
- 服务端不转码；systemd 建议配置 `GOMAXPROCS=2`、`GOMEMLIMIT=160MiB` 与 `MemoryMax=192M`。媒体画面端到端加密，中继服务器不可见画面内容。

## 适用设备、服务器与带宽

| 场景 | 支持与建议 |
|---|---|
| Windows 远控端 / 被控端 | Windows x64 / ARM64。安装版提供带 UAC 与锁屏支持的系统服务；也提供便携版。 |
| Android 控制端 | Android 8.0+，ARM64 / x86_64；支持硬件 HEVC / H.264 解码的设备体验更好。 |
| 自托管 Linux 中继 | amd64 或 arm64；轻量起步建议 1–2 vCPU、512 MB–1 GB RAM。实际容量取决于并发会话与网络出口。 |
| 静态办公 | 每条活动会话建议 1–3 Mbps。 |
| 网页滚动 | 每条活动会话建议 3–5 Mbps。 |
| 1080p 高动态视频（如抖音） | 建议 6–12 Mbps 或更高，并为突发画面与协议开销留余量。 |

## 弱网测试：生产追踪与可复现仿真

**生产基线追踪（v1 修复前）**：一段 530.8 分钟的实际链路追踪中，10 分钟平均卡顿时长为 **50.3 秒**，恢复时长 p95 为 **27.4 秒**，单次最长卡顿为 **887.8 秒**。这是修复前的生产基线，用于说明问题与改进背景。

**RDPT 包级仿真（固定参数）**：在 `5%` 丢包、`burst=2.5`、`RTT=70ms` 的可复现控制测试中：

| 方案 | 按时到达 | 最坏连续卡顿 | FEC 开销 |
|---|---:|---:|---:|
| Pre-v2 RDPT | 90.1% | 150 ms | 30.3% |
| RDPT v2（Sliding FEC + Priority Shedding + T1） | 94.0% | 83 ms | — |

仿真是固定条件下的包级测试，不是生产链路测量，也不代表任意设备或网络都能达到相同结果。

## 快速开始

1. 从 [v0.5.11-alpha Releases](https://github.com/a-zou666/VeloDesk/releases/tag/v0.5.11-alpha) 下载 Windows 客户端、Linux 中继和 `SHA256SUMS.txt`；Android APK 版本为 **0.4.12**。可用 [SHA256SUMS.txt](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.11-alpha/SHA256SUMS.txt) 验证发行包。
2. 准备有公网 IPv4 的 Linux 主机，按仓库说明配置防火墙端口，然后用 `deploy/install-server.sh` 安装单进程 Go 中继。脚本位于 [deploy/install-server.sh](deploy/install-server.sh)。
3. 启动客户端，连接到自己的中继，自行注册账号并配对授权设备，即可开始远控。

新用户可以从 [完整安装说明](https://github.com/a-zou666/VeloDesk#快速开始) 开始；发行文件和校验文件见 [Releases](https://github.com/a-zou666/VeloDesk/releases/tag/v0.5.11-alpha)。

## 开放架构与文档

VeloDesk 采用 MIT License。欢迎阅读协议设计、连接诊断说明并参与改进：

- [自研传输层设计](docs/自研传输层设计.md)
- [连接与诊断说明](docs/connection-and-diagnostics.md)
- [MIT License](LICENSE)

欢迎通过 GitHub Issues 提交问题与建议。
