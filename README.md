<div align="center">
  <img src="docs/assets/velodesk-logo.png" alt="VeloDesk Logo" width="108" height="108" />
  <h1>VeloDesk</h1>
  <p><strong>专为平板触控与弱网高动态画面打造的开源自托管远程桌面</strong></p>
  <p>
    不连外设时像 <b>Surface</b> 一样直触与悬浮滚轮操控，接上键鼠后像 <b>笔记本</b> 一样全速办公；<br />
    单台轻量中继锁定承载、端到端加密转发，在丢包与突发限速下依然稳住日常办公、网页浏览与短视频流畅度。
  </p>

  <p>
    <a href="https://github.com/a-zou666/VeloDesk/releases"><img src="https://img.shields.io/badge/Release-v0.5.13--alpha-f97316?style=flat-square" alt="Release v0.5.13-alpha" /></a>
    <a href="https://github.com/a-zou666/VeloDesk/releases"><img src="https://img.shields.io/badge/Android-v0.4.14%20(8.0%2B)-10b981?style=flat-square" alt="Android v0.4.14" /></a>
    <img src="https://img.shields.io/badge/Windows-x64%20%7C%20ARM64-0f172a?style=flat-square" alt="Windows x64 and ARM64" />
    <img src="https://img.shields.io/badge/Linux%20Relay-amd64%20%7C%20arm64-475569?style=flat-square" alt="Linux Relay amd64 and arm64" />
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-0284c7?style=flat-square" alt="MIT License" /></a>
  </p>

  <p>
    <a href="#highlights"><b>核心亮点</b></a> ·
    <a href="#architecture"><b>架构与协议</b></a> ·
    <a href="#benchmarks"><b>实测数据</b></a> ·
    <a href="#requirements"><b>服务器与带宽</b></a> ·
    <a href="#quickstart"><b>快速部署</b></a> ·
    <a href="#docs"><b>文档与源码</b></a>
  </p>
</div>

---

## 💡 VeloDesk 解决什么问题？

大多数远程桌面要么偏重键鼠运维（平板纯触屏点按费劲、输入法乱弹、滚轮难用），要么在公网跨运营商丢包、限速抖动时反复探测切线，导致**画面重建、0 帧假死或糊成马赛克**。

**VeloDesk** 将**移动端触控体验**、**自研 RDPT 弱网抗丢包传输层**与**单二进制自托管中继**做进同一套轻量系统：

| 核心痛点 | 传统通用远控常见表现 | VeloDesk 的解法 |
| :--- | :--- | :--- |
| **平板不接键鼠难用** | 虚拟按键挡屏幕、点文件夹也乱弹键盘、刷信息流滑不动 | **Surface 原生直触** + **精准命中输入框才弹键盘** + **可自由拖动的左右键与滚轮悬浮鼠标** |
| **弱网反复切线卡死** | P2P / TCP / UDP 来回探测重试，每次切线黑屏或卡死数秒 | **单中继固定承载**：连接建立阶段选定通道并在**首帧前锁定**，播放全程零探测、零切线抖动 |
| **突发限速与丢包崩盘** | 排队积压导致延迟飙到数秒，或把随机丢包误判为限速直接砍糊画质 | **RDPT 传输层**：GF(2⁸) 滑动纠删码 + 关键帧优先分级队列 + 区分随机丢包与限速器的闭环速率控制 |
| **自托管部署重、有隐私顾虑** | 多容器微服务占用高，或依赖第三方公共中继 | **单进程 Go 服务**（`MemoryMax=192M`），内置账号自注册与设备授权；媒体 **AES-256-GCM 端到端加密**，中继不转码、不可见画面 |

---

<a id="highlights"></a>

## ✨ 核心亮点

### 1. 双模态触控体验：直触像 Surface，接键鼠像笔记本
- **原生多点直触（`InjectTouchInput`）**：在 Android 平板上直接触摸 Windows 窗口，无光标波纹干扰，滚动按 `1:1` 跟手响应；当目标窗口不响应触控时自动平滑回退指针点击。
- **零误触智能输入法**：结合 Windows UI Automation 焦点与点击区域校验，**只有真正点中可编辑文本输入区时才自动唤起手机/平板输入法**，点击桌面、资源管理器或聊天窗口非输入区绝不乱弹。
- **悬浮虚拟鼠标（左右键 + 中间滑轮）**：触控板模式下配备紧凑的悬浮鼠标控件，自带左键、右键与**中间滚轮滑轮**（上下滑动顺畅翻页/刷视频、轻点触发中键），支持随意拖放到顺手位置。
- **外设无缝接管**：接入蓝牙或 USB 键鼠后自动启用指针捕获与系统快捷键/Win 键映射，在平板随手点按与桌面重度办公之间无缝切换。

### 2. 自研 RDPT 弱网与高动态画面引擎
- **首帧前锁定承载，拒绝中途折腾**：客户端与被控端统一经你配置的同一台中继通信；首帧提交渲染前完成 RDPT / WebRTC 兼容承载锁定，会话中不再发起直连探测、多路复制或 TCP/UDP 切换。
- **微秒级纠删恢复 + 零阻塞丢帧**：采用 **GF(2⁸) 系统 Cauchy Reed-Solomon** 纠删码、跨帧滑动前向纠错（Sliding FEC）、选择性 NACK 与时间层级（T1）零阻塞丢弃——在恢复上限内救回缺片，救不回的非参考帧果断跳过，绝不让旧帧堵死渲染管线。
- **突发限速（Policer）感知与快速收敛**：精确区分**纯随机丢包**与**运营商/网关令牌桶突发限速**——遇到随机丢包靠 FEC 扛住而不误砍画质；遇到突发限速在数百毫秒内压住发送速率并抑制无效重传，限速解除后受控向上探测恢复高码率。
- **高动态音画同步**：针对刷抖音、看视频快速切页等高动态场景，内置解码门控与音频追帧策略，抑制切页瞬间的花屏模糊与音画脱节。

### 3. 硬件零拷贝加速 + 无独显自适应
- **独显零拷贝管线**：在配备 NVIDIA GTX / RTX 的 Windows 主机上，启用 `DXGI 桌面采集 → D3D11 → NVENC` 零拷贝硬件编码（支持 HEVC / H.264），大幅降低采集与编码延迟。
- **核显 / 轻薄本 / ARM64 全兼容**：无独显主机与 Windows ARM64 设备自动切换 Media Foundation 硬件或软件编码，在算力或带宽吃紧时智能调节帧率与分辨率底线，优先保证文字锐利与操作跟手。

### 4. 单二进制轻量自托管 & 离线可追溯诊断
- **一个可执行文件搞定服务端**：单个 Go 二进制同时提供 HTTPS 信令（证书 SHA-256 指纹绑定）、账号自行注册、设备配对与授权移除、TURN 与 RDPT UDP 中继。
- **断网不丢的脱敏诊断队列**：Windows 与 Android 端内置有界持久化诊断队列（Android 支持 `JobScheduler` 网络恢复自动补传），只上报脱敏延迟/丢包/码率元数据，绝不含画面、键鼠、剪贴板或密钥。

---

<a id="architecture"></a>

## 🏗️ 架构与自研 RDPT 传输层

```mermaid
flowchart LR
    subgraph Client["控制端 (Android 8.0+ / Windows x64·ARM64)"]
        C1["Surface 直触 / 悬浮滚轮鼠标 / 外接键鼠"]
        C2["MediaCodec / D3D11 硬解渲染"]
        C3["RDPT 接收器 (GF256 纠删恢复 · 有界交付)"]
    end

    subgraph Relay["自托管单进程中继 (Linux amd64·arm64)"]
        R1["HTTPS :25565 (信令 · 自注册 · 证书指纹校验)"]
        R2["UDP/TCP :3478 (RDPT 数据报转发 · 认证 TURN)"]
    end

    subgraph Host["被控端 (Windows x64·ARM64)"]
        H1["DXGI 桌面采集"]
        H2["NVENC 零拷贝 / Media Foundation 编码"]
        H3["RDPT 发送器 (Sliding FEC · 限速闭环控制)"]
        H4["原生触控/键鼠注入 & UIA 输入框检测"]
    end

    H1 --> H2 --> H3
    H3 -- "AES-256-GCM 加密媒体流" --> R2
    R2 -- "零转码直通转发" --> C3 --> C2
    C1 -- "DTLS 加密输入与反馈通道" --> R2 --> H4
    Client <-. "登录 / 设备授权 / 脱敏诊断" .-> R1
    R1 <-. "设备注册 / 会话协商" .-> Host
```

- **职责清晰**：RDPT 专职负责高帧率视频的分片、纠删码恢复、发送步调（Pacer）和突发限速自适应；WebRTC 负责加密音频、超低延迟触控/键鼠数据通道，并在极端受限网络下提供同一中继上的 TURN/TCP 兼容承载。
- **端到端安全**：RDPT 会话密钥在已认证的 DTLS 数据通道内动态协商，每个媒体分片均使用 **AES-256-GCM + 单调计数器防重放**保护；中继服务器仅做内存级报文转发，既不消耗转码 CPU，也无法解密任何一帧屏幕画面。

---

<a id="benchmarks"></a>

## 📊 实测数据：突发限速与弱网压测

我们拒绝没有测试条件的“空口跑分”。以下数据来自仓库内置的端到端硬件闭环压测套件 [`tests/rdpt_throttle_stress_tests.cpp`](tests/rdpt_throttle_stress_tests.cpp)：
- **测试链路**：真实 `RdptHost`（本机 RTX 4060 硬编，`2560×1600` 动态源画面）→ AES-256-GCM 加密 UDP → `ShapedTestRelay`（字节级精确令牌桶限速、FIFO 队列膨胀、抖动、丢包与彻底断流模拟，基础 RTT `82–84 ms`）→ 真实 `RdptViewer`（Media Foundation 硬解输出）。
- **卡顿定义**：相邻两帧渲染间隔超过 `200 ms` 的超出部分全部计入累计卡顿 `stall_ms`（严苛口径，任何冻帧无处藏身）。

### 端到端硬件闭环压测结果（v0.5.13-alpha 实测）

| 压测场景 | 链路折磨条件（基础 RTT ≈ 83 ms） | 优化前基线累计卡顿 | **v0.5.13-alpha 累计卡顿** | 关键改善与实测表现 |
| :--- | :--- | ---: | ---: | :--- |
| **过山车突发限速** (`rollercoaster`, 28s) | `12 Mbps → 900 kbps → 4 Mbps → 600 kbps → 12 Mbps` 剧烈跳变 | `12,406 ms` | **`2,461 ms`** | **累计卡顿降低 80%（5.0× 改善）**，仅 1 次平滑降分辨率，零死锁 |
| **锯齿反复限速** (`sawtooth`, 15s) | `10 Mbps ↔ 1.2 Mbps ↔ 700 kbps` 每 3 秒高频切换 | `5,884 ms` | **`1,783 ms`** | **累计卡顿降低 70%（3.3× 改善）**，毫秒级贴合新带宽上限 |
| **高随机丢包 + 延迟尖峰** (`random_loss`, 14s) | `12 Mbps` 下叠加 **15% 随机丢包** + 每 2.5s 一次 `200 ms` 延迟尖峰 | `1,278 ms`<br>*(最低跌至 1,862 kbps)* | **`1,423 ms`**<br>*(最低稳在 **4,231 kbps**)* | **全程 0 次分辨率回退（保持 `2560×1600`）**，不把随机丢包误判为限速，保底清晰度码率 **提升 2.3×** |
| **路由器缓冲膨胀** (`bufferbloat`, 14s) | `12 Mbps` 突降至 `800 kbps` + `200 KB` 深队列积压 + `40 ms` 抖动 | `6,270 ms`<br>*(分辨率抖动 22 次)* | **`6,925 ms`**<br>*(分辨率回退 **2 次**)* | 抑制编码尺寸反复横跳（**分辨率震荡减少 91%**），排空积压后平滑恢复 |
| **5 秒彻底断流恢复** (`blackout`, 14s) | `10 Mbps` 正常传输中**彻底断网 5,000 ms**，随后仅恢复至 `1.5 Mbps` 窄带宽 | `5,665 ms` | **`5,966 ms`**<br>*(断流占 5,000 ms)* | 链路恢复后 **`966 ms` 重新出画**，严格贴合 `1.5 Mbps` 窄上限，**零盲目码率假反弹** |

> **严谨性说明**：上方表格为本机真实编解码器 + 受控整形中继的端到端实测结果（可运行 `ctest --test-dir build/native -C Release -R rdpt_throttle_stress -V` 复现）。真实公网体验仍取决于两端运营商线路、Wi-Fi/蜂窝信号与设备硬件编解码器状态。

---

<a id="requirements"></a>

## 🖥️ 服务器配置与带宽建议

VeloDesk 服务端**只做加密包转发，不做视频转码**，因此对 CPU 和内存要求极低，**瓶颈主要取决于云服务器的公网上下行带宽**（每条活动远控会话会同时占用中继等量的上行与下行带宽）。

### 1. 我需要什么配置的云服务器？

| 部署规模 | 推荐 CPU / 内存 | 系统要求 | 适用说明 |
| :--- | :--- | :--- | :--- |
| **个人日常自用（1 台同时在线）** | **1–2 vCPU / 512 MB–1 GB RAM** | Linux `amd64` 或 `arm64`（Ubuntu / Debian 等，带 `systemd`） | 轻量应用服务器或入门 VPS 即可；服务默认限制 `MemoryMax=192M`、常驻内存仅约 `50–80 MB` |
| **多设备 / 小团队（2–5 条并发会话）** | **2 vCPU / 1–2 GB RAM** | Linux `amd64` 或 `arm64` + 公网 IPv4 | CPU 余量充裕，重点确保云服务器公网峰值带宽充足 |

### 2. 多少带宽的服务器能流畅干什么？

| 使用场景 | 典型画面特征 | 单路会话建议服务器带宽 | 体验预期 |
| :--- | :--- | :--- | :--- |
| **轻量运维 / 终端敲代码 / 静态文档** | 画面局部变化，静止帧多 | **1 – 3 Mbps** | 键盘输入响应跟手，文字清晰，静止时自动压低流量 |
| **日常办公 / 网页图文高频滚动 / 聊天多开** | 中等频率滚动与窗口切换 | **3 – 5 Mbps** | `1080p` 级清晰浏览，触控板与悬浮滚轮滑动顺滑 |
| **刷抖音短视频 / 1080p 60FPS 视频播放** | 全屏高频运动画面 + 连续音频 | **6 – 12 Mbps** | 流畅播放高动态视频，快速上下划切视频音画同步 |
| **2K (`2560×1600`) 高刷高清桌面 + 视频混用** | 高分辨率 + 突发大动态画面 | **12 – 20+ Mbps**（或按流量计费大峰值带宽） | 充分发挥 RTX/NVENC 高码率画质，为抗丢包 FEC 冗余留足余量 |

> **选服小贴士**：国内常见“固定 3M 小水管”云服务器适合日常办公和网页浏览；如果你经常在平板上**全屏刷抖音、看 60 帧高清视频**，强烈建议选择**峰值带宽 10–30 Mbps 及以上（按流量计费）**的轻量云主机——VeloDesk 在桌面静止时流量极低，按流量计费既便宜又能喂饱高动态画面峰值。

### 3. 客户端设备要求
- **Windows 被控端 / 控制端**：Windows 10 / 11（`x64` 或 `ARM64`）。推荐安装版（`Setup.exe`，注册系统服务以支持 **UAC 弹窗与锁屏界面**远控），免安装场景可使用便携版（`portable.zip`）。配备 NVIDIA 独显时自动启用 NVENC 硬编，核显/无独显自动启用 Media Foundation。
- **Android 控制端**：Android 8.0（API 26）及以上（`arm64-v8a` / `x86_64`），推荐支持硬件 HEVC / H.264 解码的平板或手机。

---

<a id="quickstart"></a>

## 🚀 3 步快速自托管

### 第 1 步：放行服务器防火墙 / 安全组端口
准备一台拥有公网 IPv4 的 Linux 服务器，在云厂商安全组与本机防火墙中放行：
- `25565/TCP`：HTTPS 信令、账号自注册与设备授权
- `3478/UDP` 与 `3478/TCP`：RDPT 抗丢包中继与认证 TURN 接入
- `50000-50063/UDP`：WebRTC TURN 媒体中继端口段

### 第 2 步：一键安装并启动单进程中继
从 [GitHub Releases](https://github.com/a-zou666/VeloDesk/releases) 下载对应架构的 `velodesk-server-linux-amd64`（或 `arm64`）并上传到服务器（也可用 `SHA256SUMS.txt` 校验完整性），执行仓库自带的一键脚本 [`deploy/install-server.sh`](deploy/install-server.sh)（将 `203.0.113.10` 替换为你的服务器公网 IPv4）：

```bash
BIN_PATH=/tmp/velodesk-server-linux-amd64 sudo -E bash deploy/install-server.sh 203.0.113.10
```

脚本会自动生成自签名 TLS 证书与密钥、配置沙箱化的 `rdpplus-public.service` 并输出客户端连接所需的两项公开参数：
- **服务器 HTTPS 地址**（例如 `https://203.0.113.10:25565`）
- **服务器证书 SHA-256 指纹（Pin）**

### 第 3 步：客户端填入服务器并自注册开连
1. 从 [GitHub Releases](https://github.com/a-zou666/VeloDesk/releases) 下载并安装 Windows 端（`VeloDesk-Windows-*-Setup.exe`）与 Android 端（`VeloDesk-Android-*.apk`）。
2. 打开两端「**服务器设置**」，填入第 2 步输出的 **HTTPS 地址**与 **SHA-256 指纹**。
3. 直接在客户端内**自行注册账号**并登录，在 Windows 端开启共享授权，在 Android 平板或另一台 Windows 端点击设备即可发起远控。

<details>
<summary><b>🛠️ 从源码构建（Windows / Android / Linux 服务端）</b></summary>

<br />

仓库提供完整的离线可复现构建脚本（PowerShell）：

```powershell
# 构建 Windows x64 安装包与便携包（自动执行 C++ CTest、Go 单测与 Rust 单测）
powershell -NoProfile -ExecutionPolicy Bypass -File tools/build.ps1 -Windows -Arch x64

# 构建 Windows ARM64 安装包与便携包
powershell -NoProfile -ExecutionPolicy Bypass -File tools/build.ps1 -Windows -Arch arm64

# 构建 Android APK（输出至 output/android/）
powershell -NoProfile -ExecutionPolicy Bypass -File tools/build.ps1 -Android

# 交叉编译并校验 Linux amd64 + arm64 服务端归档（输出至 output/linux-server/）
powershell -NoProfile -ExecutionPolicy Bypass -File tools/package-linux-server.ps1
```

更多 Linux 原生构建说明请参考 [`docs/linux-server-build.md`](docs/linux-server-build.md)。

</details>

---

<a id="docs"></a>

## 📚 文档与源码导览

### 深入设计文档
- [自研 RDPT 传输层与固定中继设计](docs/自研传输层设计.md)：连接协商流程、GF(2⁸) Cauchy Reed-Solomon 纠删码、速率控制与 AES-256-GCM 报文加密细节。
- [连接稳定策略与诊断日志查询说明](docs/connection-and-diagnostics.md)：单中继锁线策略、三端脱敏诊断留存上限与管理员查询接口。
- [Linux 服务端构建说明](docs/linux-server-build.md) · [Windows 中继共享命令行说明](docs/relay-host-cli.md)

### 核心目录结构

| 目录 / 模块 | 技术栈 | 说明 |
| :--- | :--- | :--- |
| [`core/include/rdpplus/rdpt/`](core/include/rdpplus/rdpt) | C++20 | 自研 RDPT 核心：GF(2⁸) 纠删码、报文封装、发送步调、按序有界接收与突发限速速率控制 |
| [`apps/windows-host/`](apps/windows-host) | C++20 / Win32 / D3D11 | Windows 被控端与系统服务：DXGI 采集、NVENC / MF 编码、原生多点触控注入与输入框焦点检测 |
| [`apps/windows-rust/`](apps/windows-rust) | Rust / Slint / WGPU | Windows 桌面客户端与查看器：设备管理界面、系统托盘与原生 D3D11 硬件解码渲染 |
| [`apps/android/`](apps/android) | Kotlin / MediaCodec | Android 平板与手机客户端：RDPT 接收硬解、Surface 直触、悬浮滚轮虚拟鼠标与断网重连闸门 |
| [`services/signal/`](services/signal) | Go | 单进程自托管服务端（HTTPS 信令、自注册、TURN、RDPT 中继、诊断持久化）与桌面桥接层 |
| [`tests/`](tests) | C++ / Go / Kotlin / Rust | 纠删恢复、接收截止期、限速器状态机与端到端硬件闭环弱网压测套件 |

---

## 📄 开源许可

VeloDesk 基于 [MIT License](LICENSE) 开源，可自由自托管、审查代码与二次开发。欢迎通过 [GitHub Issues](https://github.com/a-zou666/VeloDesk/issues) 反馈真实弱网体验与改进建议。
