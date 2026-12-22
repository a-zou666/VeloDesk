<p align="center">
  <img src="docs/assets/velodesk-hero.svg" alt="VeloDesk 架构概览" width="100%" />
</p>

<p align="center">
  <a href="https://github.com/a-zou666/VeloDesk/releases"><b>下载发行包</b></a> ·
  <a href="#design-bets"><b>三个核心取舍</b></a> ·
  <a href="#packet-lifecycle"><b>弱网传输机制</b></a> ·
  <a href="#deploy"><b>60 秒自建上线</b></a> ·
  <a href="#stress-proof"><b>闭环压测账本</b></a> ·
  <a href="#sizing-and-limits"><b>带宽算账与边界</b></a> ·
  <a href="#source-map"><b>源码地图</b></a>
</p>

---

在移动网络或跨运营商 Wi-Fi 下用平板远控 Windows，大多数工具都会撞上同一组死结：网络一抖就开始在直连、UDP、TCP 之间反复探测切线，画面黑屏重建好几秒；无线信道出现随机丢包时，拥塞算法误以为带宽不够，直接把 `2K` 桌面砍成马赛克；脱离物理键鼠直接摸屏幕时，点一下文件夹也乱弹软键盘，想滚轮翻页或右键菜单只能满屏找按钮。

**VeloDesk** 是一套从传输协议到输入状态机全部重写的开源自托管 Windows 远程桌面（被控端支持 Windows `x64 / ARM64`，控制端支持 Android `8.0+` 与 Windows `x64 / ARM64`，服务端为 Linux `amd64 / arm64` 单静态二进制）。

它不提供公共中继服务，也不做运行期多路切线；你只需要一台自己的轻量 Linux 主机，就能跑起一套端到端加密、中继零转码且针对触屏与弱网深度调校的远控系统。

| 组件 | 当前版本 | 运行平台 | 形态与关键能力 |
| :--- | :--- | :--- | :--- |
| **Windows 客户端 / 被控端** | `0.5.16-alpha` | Windows 10 / 11 (`x64`、`ARM64`) | `Setup.exe`（含 `SYSTEM` 服务，支持锁屏与 UAC 界面操作）及 `portable.zip` 便携包 |
| **Android 控制端** | `0.4.17` | Android 8.0+ (`arm64-v8a`、`x86_64`) | 原生多点直触、可拖动三键触感滚轮悬浮坞、硬件解码与断网重连闸门 |
| **自托管服务端** | `0.5.16-alpha` | Linux (`amd64`、`arm64`) | 零依赖静态 Go 可执行文件（约 `9 MB`），合一承载信令、账号自注册、TURN 与 RDPT 转发 |

---

<a id="design-bets"></a>

## 三个核心取舍

优秀的系统软件靠明确「不做什么」来换取确定性。VeloDesk 的全部架构围绕以下三项工程取舍展开：

### 1. 出画前锁死单一承载，运行期零探测、零切线

许多远控软件喜欢在后台持续跑 STUN 打洞、双发冗余或 UDP/TCP 动态升降级。一旦公网出现几十毫秒抖动，状态机就会触发通道切换，代价就是解码器参考链断裂、数秒黑屏重建。

VeloDesk 采取相反的路线：
- **单点收敛**：被控端与控制端只连接你自己配置的那台服务器，不向任何第三方节点发包，也不暴露两端真实住宅 IP。
- **首帧前锁定**：握手阶段在同一中继上完成 RDPT 加密数据报通道（受限网络下自动回退同机认证 TURN 承载）校验，**在第一帧画面送入渲染器前锁死承载**。
- **故障原地恢复**：播放期间绝不发起直连探测或协议切换；遇到长达数秒的彻底断流时，在原通道内通过参考帧失效修复（RFI）与历史收敛码率原地接续，避免重连风暴。

### 2. 把「无线随机丢包」和「网关令牌桶限速」彻底拆开处理

传统基于丢包的传输控制一见丢包就砍码率；而单纯基于延迟梯度的算法（如早期 GCC）撞上运营商**不排队直接丢超额包的 UDP 令牌桶限速器（Policer）**时，又会因为看不到排队延迟上涨而顶着 `50%+` 丢包盲目硬发，导致画面彻底卡死。

在 [`core/include/rdpplus/rdpt/rate.hpp`](core/include/rdpplus/rdpt/rate.hpp) 中，速率控制器同时消费接收端算出的**纯排队延迟**与**窗口实收吞吐（`delivered_bytes`）**：
- **遇到随机无线丢包**：当排队延迟低于 `15 ms`，短暂下探测试发现「实际送达字节随发送降幅等比缩水、丢包率并未改善」时，立即判定为无线信道随机丢包——**一次性恢复原目标码率与原分辨率并进入探测冷却期**，把缺片交给 `GF(2⁸)` 前向纠删码解决，不委屈画质。
- **遇到令牌桶突发限速**：当发送远高于实收且降速后丢包骤降（或实收卡在固定天花板），在数百毫秒内收敛并闩锁 `policer_cap` 速率上限，同时收紧补包令牌桶防止补包流量再次撞上限速墙；待链路连续干净后再按阶梯向上回探。

### 3. 触屏、虚拟鼠与软键盘各自独立建状态机，不拿手指硬套鼠标模拟

平板不接外设难用，根源往往是客户端把所有屏幕触摸粗暴翻译成「移动光标 + 左键单击」。VeloDesk 在协议层和 Windows 注入层将三套交互彻底解耦：

- **十指原生直触（[`touch_input.hpp`](apps/windows-host/touch_input.hpp)）**：直触模式下直接向 Windows 内核注入最多 `10` 触点的 `InjectTouchInput` 帧（关闭系统触控水波纹干扰，内置 `30 ms` 在途触点保活，遇到 UAC 或锁屏桌面切换时由系统服务自动重绑输入桌面），网页与文档按原生惯性 `1:1` 跟手滑动。
- **异步文本框命中门控（[`ime_focus.hpp`](apps/windows-host/ime_focus.hpp)）**：软键盘绝不靠「点一下屏幕就弹」来猜。被控端后台线程结合 `GetGUIThreadInfo` 闪烁插入符、Win32 可编辑窗口类名以及 `IUIAutomation` 焦点控件的只读属性与外接矩形（`±24 px` 容差命中校验），**只有你真正点进可输入的编辑框时才通知平板拉起输入法**；点桌面图标、资源管理器文件夹或微信/QQ 聊天记录空白处均不会误弹。
- **三键触感滚轮悬浮坞（[`FloatingMouseControls.kt`](apps/android/app/src/main/java/dev/rdpplus/client/FloatingMouseControls.kt)）**：切换到触控板精确定位时，提供一块 `154×100 dp` 的紧凑悬浮鼠标坞，集成**左键、右键与中间滚轮滑槽**（每拖动 `18 dp` 折算一个标准 Windows `120` 滚轮刻度并伴随触感反馈，轻点触发中键），支持全屏自由拖拽、软键盘弹起自动避让、闲置自动半透明隐退（`56%` 不透明度）。接入物理蓝牙/USB 键鼠后，自动切换硬件指针捕获与 `Win` 键系统热键直通。
- **远控音视频外设直通**：除 WASAPI 桌面环回立体声与双向剪贴板外，支持将平板麦克风与摄像头实时上行注入 Windows 虚拟音频线（`CABLE Output`）和虚拟摄像头（`OBS Virtual Camera`），远程开语音/视频会议无需守在电脑前。

---

<a id="packet-lifecycle"></a>

## 弱网传输机制：RDPT 数据面解剖

<p align="center">
  <img src="docs/assets/velodesk-pipeline.svg" alt="RDPT 数据面与双分支速率闭环" width="100%" />
</p>

每一帧桌面图像从采集到呈现在屏幕上，按以下确定性约束流转（详见 [`core/include/rdpplus/rdpt/`](core/include/rdpplus/rdpt)）：

1. **硬件零拷贝采集与净荷码率换算**：配备 NVIDIA 独显时走 `DXGI → D3D11 纹理 → NVENC` 零拷贝硬编（HEVC / H.264）；核显与 Windows ARM64 自动走 Media Foundation。发送端根据过去 `500 ms` 真实线速开销动态反推编码器净荷预算，避免「编码器按满带宽吐帧，加上 FEC 和包头后把网卡队列塞爆」。
2. **免分片尺寸与跨块交织（[`wire.hpp`](core/include/rdpplus/rdpt/wire.hpp)、[`sender.hpp`](core/include/rdpplus/rdpt/sender.hpp)）**：单分片有效载荷硬限制在 `1100 B` 以内，算上 `32 B` 分片头与 `AES-256-GCM` 认证标签后仍远低于 `1280 B` IPv6 最小 MTU，彻底规避公网 IP 层分片丢包放大。大帧按每块最多 `64` 个数据片切块，生成系统 Cauchy Reed-Solomon 校验片后**跨块轮询交织发包**，把连续突发丢包均匀摊薄到多个纠删块中。
3. **永不重传旧分片的修复策略**：接收端 `LossWindow` 允许 `8` 个包以内的网络乱序而不误计丢包，并以 `10 ms` 周期回传 `FEEDBACK`。一旦某个块缺片，发送端**绝不重发原始数据片**，而是直接编码全新的 Cauchy RS 校验片——任何一片新校验片都能填补该块内任意位置的缺口，天然免疫「重传包刚好和迟到原包重复」的带宽浪费。
4. **有界等待与零阻塞跳帧（[`receiver.hpp`](core/include/rdpplus/rdpt/receiver.hpp)）**：标记为 `T1`（非参考时间层）的帧若阻塞超过 `min(25 ms, 0.5 × RTT)` 或后续帧已就绪，接收端立即跳过；普通帧超出恢复窗口则触发定向 `RFI`（基于最后确认帧 `ack_frame` 重建参考链），而非动辄请求体积巨大的全量 IDR 关键帧，从而消除刷短视频和快速切窗口时的周期性顿挫。

---

<a id="deploy"></a>

## 60 秒自建上线

### 1. 准备端口

在一台拥有公网 IPv4 的 Linux 主机（Ubuntu / Debian 等带 `systemd` 发行版）安全组与防火墙放行：

| 端口 / 协议 | 用途 |
| :--- | :--- |
| `25565 / TCP` | HTTPS 信令、证书 SHA-256 指纹校验、客户端账号自注册、设备授权与脱敏诊断入库 |
| `3478 / UDP + TCP` | RDPT 加密媒体数据报直通转发与认证 TURN 接入复用入口 |
| `50000-50063 / UDP` | WebRTC 音频、控制通道与兼容承载的 TURN 媒体中继端口池 |

### 2. 部署单文件中继

从 [Releases](https://github.com/a-zou666/VeloDesk/releases) 下载对应架构的 `velodesk-server-linux-amd64`（或 `arm64`）放到服务器 `/tmp/`，执行仓库内的一键安装脚本 [`deploy/install-server.sh`](deploy/install-server.sh)（把 `203.0.113.10` 换成你的服务器公网 IPv4）：

```bash
BIN_PATH=/tmp/velodesk-server-linux-amd64 sudo -E bash deploy/install-server.sh 203.0.113.10
```

脚本会在 `/opt/rdpplus` 初始化自签名 TLS 证书、启动开启严格内核沙箱的 `rdpplus-public.service`（`DynamicUser=yes`、`ProtectSystem=strict`、`CapabilityBoundingSet=` 空权限集、`MemoryMax=192M`），并在终端打印客户端配对所需的两项参数：

```json
{"server":"https://203.0.113.10:25565","pin":"sha256/..."}
```

### 3. 配对与日常连接

1. 在电脑上安装 `VeloDesk-Windows-0.5.16-alpha-Setup.exe`，在平板或手机上安装 `VeloDesk-Android-0.4.17.apk`。
2. 打开两端「配置服务器」，填入上方输出的 `server` 地址与 `pin` 证书指纹（客户端强校验该公钥指纹，不依赖公共 CA 也能防中间人劫持）。
3. 直接在软件界面内**注册你自己的账号**并登录：
   - **同账号设备直连**：在被控 Windows 的「共享 · 被控」页开启远程协助，勾选记住设备后即可在「我的电脑」列表一键重连，也可在设备管理弹窗内随时撤销或移除历史记录。
   - **临时协助连接**：无需同账号，直接输入对方屏幕显示的 `9 位设备码` + 自动轮换的 `6 位临时验证码`（或扫码）发起加密连接。

---

<a id="stress-proof"></a>

## 闭环压测账本

所有性能结论必须带测试条件与复现命令。下方数据取自仓库内置的硬件闭环压测 [`tests/rdpt_throttle_stress_tests.cpp`](tests/rdpt_throttle_stress_tests.cpp)：

- **实测链路**：真实 `RdptHost`（RTX 4060 硬件编码，`2560×1600` 持续运动画面）→ `AES-256-GCM` UDP 报文 → `ShapedTestRelay`（字节级令牌桶限速、FIFO 队列积压、抖动、随机丢包与物理级断流注入，基础 RTT `82–84 ms`）→ 真实 `RdptViewer`（Windows Media Foundation 硬件解码输出）。
- **卡顿记账口径（`stall_ms`）**：任意相邻两帧出画间隔只要超过 `200 ms`，超出部分按毫秒全额累加进 `stall_ms`。

| 用例名称与时长 | 注入的链路劣化脚本（RTT ≈ 83 ms） | 修复前 `stall_ms` | **`0.5.13-alpha` `stall_ms`** | 关键过程指标（实测值） |
| :--- | :--- | ---: | ---: | :--- |
| `rollercoaster` (28 s) | `12M → 900k → 4M → 600k → 12M` 连续断崖限速 | `12,406 ms` | **`2,461 ms`** | 累计卡顿下降 **80.2%**；单次最大帧间隔 `1,266 ms`，全程仅 `1` 次平滑降分辨率 |
| `sawtooth` (15 s) | `10M → 1.2M → 10M → 700k → 10M` 每 3 秒跳变 | `5,884 ms` | **`1,783 ms`** | 累计卡顿下降 **69.7%**；单次最大帧间隔 `1,319 ms`，快速贴合每次新带宽天花板 |
| `random_loss` (14 s) | `12M` 带宽下持续 **15% 随机丢包** + 每 2.5 s 一次 `200 ms` 延迟尖峰 | `1,278 ms` | **`1,423 ms`** | **分辨率回退 `0` 次（全程稳住 `2560×1600`）**；最低码率从 `1,862 kbps` 提升至 **`4,231 kbps`**（收尾 `5.2–7.8 Mbps`） |
| `bufferbloat` (14 s) | `12M` 突降至 `800k` 并伴随 `200 KB` 深队列 + `40 ms` 抖动，后恢复 `8M` | `6,270 ms` | **`6,925 ms`** | 编码分辨率来回震荡从 `22` 次压至 **`2` 次**（减少 **90.9%**），排空积压后平稳回升 |
| `blackout` (14 s) | `10M` 传输途中**彻底断网 `5,000 ms`**，恢复后仅给 `1.5M` 窄通道 | `5,665 ms` | **`5,966 ms`** | 刨除 `5,000 ms` 物理断网后 **`966 ms` 恢复出画**；恢复即贴合 `1.5M` 窄上限，零盲目码率冲顶 |

在配备硬件编解码器的 Windows 开发机上编译后，可直接运行以下命令本机复现上述五组测试：

```powershell
ctest --test-dir build/native -C Release -R rdpt_throttle_stress -V
```

> 注：以上为真实硬件编解码器配合受控整形中继的实验室可复现数据，不代表任意蜂窝基站、跨国链路或老旧软解设备都能获得同等数值。遇到真实弱网异常时，可在 Windows「我的 → 上传日志」或 Android 端一键上报脱敏诊断包（断网时自动落盘排队，网络恢复后后台补传，仅含延迟/丢包/状态机计数，不含任何画面、按键或剪贴板内容）。

---

<a id="sizing-and-limits"></a>

## 带宽算账与适用边界

### 云服务器怎么选不花冤枉钱？

因为服务端完全不碰视频编解码，**CPU 与内存几乎不构成瓶颈**：哪怕是 `1 vCPU / 512 MB RAM` 的入门 Linux 云主机，跑 `rdpplus-public` 常驻内存也只有几十 MB（硬上限 `192 MiB`）。真正的容量上限只取决于**云主机的公网网卡上下行带宽**：

> **中继带宽公式**：每 `1` 条活跃远控会话，中继需要同时接收被控端上行流并转发给控制端，即同时消耗云服务器 **`1× 实际码率` 的入站带宽 + `1× 实际码率` 的出站带宽**（弱网丢包期还需额外加上 `4%–45%` 的自适应纠删冗余）。

| 你的主要用途 | 画面负载形态 | 单会话建议中继峰值带宽 | 购机计费建议 |
| :--- | :--- | :--- | :--- |
| **终端运维 / 写代码 / 看文档** | 绝大部分时间局部重绘，静止帧占比极高 | **2 – 4 Mbps** | 常规 `3–5 Mbps` 固定带宽轻量机即可胜任 |
| **多窗口办公 / 网页高频图文滚动** | 频繁整页滚动、IM 窗口切换与常规音频 | **5 – 8 Mbps** | 建议 `8 Mbps+` 峰值带宽，保证快速滚动时不触发降质 |
| **平板全屏刷抖音 / 1080p60 视频** | 全画幅高帧率连续运动 + 切页瞬时大关键帧 | **10 – 16 Mbps** | **优先选「按流量计费、峰值 20–30 Mbps+」的轻量云**：静止时几乎不跑流量，刷视频时能吃满峰值不卡顿 |
| **`2560×1600` 高清桌面与视频混用** | 高分辨率文字锐度 + 大动态负载 + FEC 余量 | **18 – 30+ Mbps** | 按流量计费大峰值主机，配合被控端 NVIDIA 独显硬编效果最佳 |

### 适用边界与已知限制（选型前请知悉）

- **不是免服务器局域网工具**：系统设计前提是拥有一台公网可达的 Linux 中继主机；未内置局域网广播发现或无服务器纯 P2P 模式。
- **被控端仅限 Windows 10 / 11**：目前被控端深度依赖 DXGI、Win32 输入桌面、`InjectTouchInput` 与 UI Automation，暂不支持 macOS 或 Linux 作为被控桌面（Linux 仅作为中继服务端，Android 与 Windows 均可作为控制端）。
- **锁屏与 UAC 提权弹窗需要安装版**：`portable.zip` 以普通用户态运行，当远程电脑弹出管理员 UAC 确认框或进入锁屏桌面时无法截取和注入输入；需要完整无人值守控制请安装 `Setup.exe`。
- **服务端无网页看画面功能**：由于画面采用端到端会话密钥 `AES-256-GCM` 加密，中继节点没有密钥，因此无法在服务端直接生成 Web 监控画面或服务端录像。

---

<a id="source-map"></a>

## 源码地图与离线构建

### 目录与核心文件索引

```text
VeloDesk/
├── core/include/rdpplus/rdpt/   # 自研 RDPT 协议核：wire 报文、Cauchy RS(256)、发送步调、有界接收、Policer 速率状态机
├── apps/windows-host/           # Windows 被控端与 SYSTEM 守护服务：DXGI/NVENC/MF 管线、10 指直触注入、UIA 焦点检测、虚拟麦/摄
├── apps/windows-rust/           # Windows 控制端与工作台 (Rust + Slint + WGPU + D3D11 硬解渲染器)
├── apps/android/                # Android 平板/手机控制端 (Kotlin + MediaCodec 硬解 + 悬浮滚轮虚拟鼠 + 诊断持久化补传)
├── services/signal/             # Go 单进程自托管服务端 (HTTPS 指纹信令、自注册、TURN、RDPT 转发) 与桌面本地桥接层
├── deploy/install-server.sh     # Linux systemd 沙箱化一键部署脚本
└── tests/                       # 纠删码、速率控制、接收截止期单测及 rdpt_throttle_stress 端到端硬件闭环压测
```

### 延伸技术文档

- [`docs/自研传输层设计.md`](docs/自研传输层设计.md)：RDPT 协议握手、分片格式、GF(2⁸) Cauchy 矩阵编码与防重放包络规范。
- [`docs/connection-and-diagnostics.md`](docs/connection-and-diagnostics.md)：单中继锁线不变式、三端脱敏诊断容量上限与服务端排障接口。
- [`docs/linux-server-build.md`](docs/linux-server-build.md)：Linux 服务端交叉编译与原生编译说明。
- [`docs/relay-host-cli.md`](docs/relay-host-cli.md)：Windows 被控端命令行参数参考。

### 从源码完整构建四端产物

在配好 C++20 / Rust / Go / Android SDK 的 Windows 开发机上，四条命令可离线复现全部发行包（构建脚本会自动先跑完 C++ CTest、Go、Rust 与 Android 单元测试门禁）：

```powershell
# 1. Windows x64 安装包 + 便携包 -> output/
powershell -NoProfile -ExecutionPolicy Bypass -File tools/build.ps1 -Windows -Arch x64

# 2. Windows ARM64 安装包 + 便携包 -> output/
powershell -NoProfile -ExecutionPolicy Bypass -File tools/build.ps1 -Windows -Arch arm64

# 3. Android Release APK -> output/android/
powershell -NoProfile -ExecutionPolicy Bypass -File tools/build.ps1 -Android

# 4. Linux amd64 + arm64 静态服务端二进制与归档 -> output/linux-server/
powershell -NoProfile -ExecutionPolicy Bypass -File tools/package-linux-server.ps1
```

---

## 许可协议

本项目以 [MIT License](LICENSE) 发布。你可以自由审查源码、私有化部署或在其基础上二次开发；如在真实弱网环境中遇到极端卡顿样本，欢迎附上脱敏诊断片段提交至 [GitHub Issues](https://github.com/a-zou666/VeloDesk/issues)。
