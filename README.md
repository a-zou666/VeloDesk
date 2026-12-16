<div align="center">
  <img src="docs/assets/velodesk-logo.png" alt="VeloDesk Logo" width="112" height="112" />
  <h1>VeloDesk</h1>
  <p><strong>把 Windows 带到你的平板上</strong></p>
  <p>自托管、固定中继的跨平台远程桌面：Android 8.0+ / Windows x64 / Windows ARM64 控制 Windows x64 / ARM64。</p>
  <p>
    <a href="https://github.com/a-zou666/VeloDesk/releases/tag/v0.5.10-alpha"><img src="https://img.shields.io/badge/Release-v0.5.10--alpha-orange?style=flat-square" alt="v0.5.10-alpha prerelease" /></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-0ea5e9?style=flat-square" alt="MIT License" /></a>
    <img src="https://img.shields.io/badge/Windows-x64%20%7C%20ARM64-1e293b?style=flat-square" alt="Windows x64 and ARM64" />
    <img src="https://img.shields.io/badge/Android-8.0%2B-10b981?style=flat-square" alt="Android 8.0 and later" />
  </p>
</div>

VeloDesk 面向平板日常办公、网页浏览和流畅视频播放。Android 平板可以直接控制 Windows；Windows 也可以控制另一台 Windows。信令、账号、设备和媒体都经过你自己部署的中继服务器，连接路径清楚、可诊断、可掌控。

## 两种设备形态，一套远程桌面

### 无外设平板：类 Surface 体验

- 原生多点触控直触：Android 触点经 `DirectTouch` 传到 Windows，再由 `InjectTouchInput` 注入系统触控栈。
- 输入焦点进入可编辑控件时，依据 `CAPABILITY_TEXT_EDITABLE` 让 `AutoImeController` 自动弹起手机键盘。
- 直接触摸、双指滚动和系统键盘协同工作，不在画面上堆叠一排常驻浮窗按键。

### 外接键鼠 / 外出便携：类笔记本体验

- 自动识别硬件鼠标和物理键盘，并按输入来源选择直触、指针或键盘路径。
- 支持指针捕获、相对移动、滚轮和释放快捷键；鼠标捕获后可在完整桌面中操作。
- Win 键支持自定义替代映射，适合平板键盘、折叠键盘和外出办公场景。

Windows 安装版还带系统助手服务，可在 UAC、安全桌面和锁屏阶段继续提供控制；便携版不会安装该服务。

## 为什么适合自托管

### 一个 Go 中继进程

服务端是单一的 Go 进程，集成：

- HTTPS 信令、账号注册与登录；
- 设备注册、设备列表、授权、撤销和删除；
- TURN/UDP、TURN/TCP，以及 RDPT/UDP 转发；
- 诊断接收、确认、去重和查询。

媒体在端到端建立的加密包中传输。中继只做鉴权、路由和转发，不读取画面内容。

### 零转码、低内存

服务端不解码、不转码、不依赖 GPU，只转发加密数据报。安装脚本为 `rdpplus-public` 写入以下 systemd 限制：

| 限制 | 值 |
|---|---:|
| Go 堆上限 `GOMEMLIMIT` | `160MiB` |
| Go 最大处理器 `GOMAXPROCS` | `2` |
| systemd `MemoryMax` | `192M` |

实际容量仍取决于并发会话、媒体码率、网络收发和服务器出口；下面的规格表是单会话及轻量并发的起点，不是容量保证。

### 固定中继、首帧锁定

连接建立时，客户端在 RDPT/UDP 与 WebRTC/TURN 之间自动择优。首帧交给渲染器之前锁定视频承载，播放过程中不盲目探测、不频繁切换线路；拥塞时只调整码率、帧率和分辨率。承载真正失效时，重新建立连接。

### RDPT：为弱网视频设计

RDPT 负责 H.264 分片、恢复、有界排队和速率控制，WebRTC 保留音频、输入、剪贴板及启动阶段的兼容视频承载。

- 自适应 FEC：同时处理随机丢包和突发丢包，并对关键帧提高冗余；冗余计入总发送预算。
- 选择性 NACK：只请求仍有机会按时修复的缺片，修复窗口按 RTT 有界在 **120–450 ms**，超时帧丢弃并请求恢复。
- 多级限速探测：区分无线随机丢包与运营商 UDP 限速；识别到 policer 后在 **45 秒** 稳态窗口内收敛，避免周期性大幅降速。
- NVENC LTR 长参考帧恢复：在参考帧仍可用时恢复画面，减少因单个 P 帧丢失而无休止重建关键帧。

协议细节见[自研传输层设计](docs/自研传输层设计.md)。

## 硬件、服务器与带宽建议

### 端侧要求

| 角色 | 推荐配置 | 说明 |
|---|---|---|
| 被控端（Windows x64/ARM64） | 普通双核或四核以上 CPU；优先 NVIDIA GTX/RTX NVENC，或 Intel QSV、AMD VCE、Media Foundation 硬件编码 | 安装版含系统助手服务，支持 UAC 与锁屏控制；编码能力决定高帧率视频余量 |
| 控制端（Android） | Android 8.0+，ARM64 或 x86_64，支持 H.264 硬解 | 平板、手机均可；硬解能力决定视频播放功耗和稳定性 |
| 控制端（Windows x64/ARM64） | 支持 H.264 硬解的 Windows 设备 | 可控制 Windows x64/ARM64 被控端 |

### 中继服务器与带宽

| 项目 | 建议 |
|---|---|
| 服务器 | 轻量 Linux 云服务器，**1–2 vCPU、512 MB–1 GB 内存**，amd64 或 arm64，具备公网 IPv4 |
| 静态办公、文档、网页 | 约 **1–3 Mbps** |
| 网页滚动与常规操作 | 建议 **3–5 Mbps** |
| 1080p 高帧率视频（抖音、直播等） | 服务器上下行与客户端接入带宽建议 **6–12 Mbps+** |

带宽按每条活动会话估算，并为协议开销、突发画面和并发连接留余量。服务器只转发，所以需要同时覆盖入口上行和出口下行。

## 弱网证据：模拟与生产追踪分开看

### 真实生产追踪：`rdpplus-public`

一段 **530.8 分钟**的生产 trace 暴露了本轮修复前的 **0-FPS 卡死**与 UDP policer 瓶颈：

| 指标（修复前基线） | 数值 |
|---|---:|
| 10 分钟平均卡死时长 | **50.3 s** |
| 恢复时长 p95 | **27.4 s** |
| 单次最长卡死 | **887.8 s** |

这是实际 `rdpplus-public` 生产链路的观测，用来定位问题和验证修复方向；它不等同于任意公网、设备或运营商网络的体验承诺。

### RDPT 包级仿真：固定参数、可复现

以下是修复后的 RDPT packet-level simulation 结果。它是模型仿真，不是生产 trace，也不是全设备画质测试：

| 丢包 / burst / RTT | 按时到达 | 最坏连续卡顿 | FEC 开销 |
|---|---:|---:|---:|
| `5% 丢包, burst=2.5, RTT=70ms` | **90.1%** | **150 ms** | **30.3%** |
| `5% 丢包, burst=3, RTT=70ms` | **82.2%** | **200 ms** | — |

更多测试边界见[自研传输层设计](docs/自研传输层设计.md)和发布说明。仿真结果不能外推为“任何网络都不卡”或固定带宽下的画质保证。

## 下载

当前预发布版本为 [v0.5.10-alpha](https://github.com/a-zou666/VeloDesk/releases/tag/v0.5.10-alpha)，包含 Windows 0.5.10-alpha、Android 0.4.11 和 Linux 中继服务端。

| 平台 | 用途 | 下载 |
|---|---|---|
| Windows x64 | 控制端 / 被控端 | [安装版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-Setup.exe) · [便携版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-portable.zip) |
| Windows ARM64 | 控制端 / 被控端 | [安装版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-arm64-Setup.exe) · [便携版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-arm64-portable.zip) |
| Android 8.0+ | 控制端（ARM64 / x86_64） | [Android 0.4.11 APK](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Android-0.4.11.apk) |
| Linux amd64 | 中继服务端 | [二进制](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-amd64) · [压缩包](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-amd64-0.5.10-alpha.tar.gz) |
| Linux ARM64 | 中继服务端 | [二进制](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-arm64) · [压缩包](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-arm64-0.5.10-alpha.tar.gz) |

下载后可用 [SHA256SUMS.txt](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/SHA256SUMS.txt) 或 [SHA256.json](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/SHA256.json) 校验。公开发布包不内置服务器地址、证书指纹或私人凭据；Android APK 使用项目现有开发签名，供手动安装。

## 五分钟自托管

中继需要公网 IPv4、systemd 和管理员权限。先在云安全组及主机防火墙放行下表端口，再执行安装脚本。

| 端口 | 用途 |
|---|---|
| `25565/TCP` | HTTPS 信令、账号注册/登录、设备与配对管理 |
| `3478/UDP+TCP` | TURN/UDP、TURN/TCP 与 RDPT/UDP 入口 |
| `50000-50063/UDP` | TURN 媒体中继端口段 |

```bash
git clone --depth 1 --branch v0.5.10-alpha https://github.com/a-zou666/VeloDesk.git
cd VeloDesk
PUBLIC_IP='你的公网IPv4'
ARCH=amd64
curl -fL "https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-$ARCH" -o "velodesk-server-linux-$ARCH"
curl -fL https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/SHA256SUMS.txt -o SHA256SUMS.txt
sha256sum --ignore-missing -c SHA256SUMS.txt
sudo env BIN_PATH="$PWD/velodesk-server-linux-$ARCH" bash deploy/install-server.sh "$PUBLIC_IP"
```

ARM64 服务器将 `ARCH=amd64` 改为 `ARCH=arm64`。脚本会安装并启动 `rdpplus-public`，首次运行在 `/opt/rdpplus/private/` 初始化配置；已有配置会保留证书和密钥。

```bash
sudo systemctl status rdpplus-public
sudo journalctl -u rdpplus-public -f
```

把安装脚本输出的服务器地址和证书指纹填入两端客户端，然后在自己的服务器上注册或登录账号、登记被控设备并连接。账号注册不需要邀请码；保持被控端共享进程在线。

## 诊断与隐私

客户端通常每 5 秒批量上传网络与媒体状态，关键连接事件尽快上传。诊断字段包括设备/会话标识、事件时间、帧率、码率、RTT、丢包和连接状态，用于对齐同一会话两端的问题。

诊断不包含画面、输入文本、剪贴板内容、配对密钥、令牌或原始 SDP。服务器只保存脱敏诊断事件；客户端离线时把事件放入有界队列，恢复后补传并在服务器确认后移除。管理员可按来源、设备和会话筛选记录。

| 留存位置 | 上限 |
|---|---|
| Android 待传队列 | 每服务器最多 8 个会话，每会话 1024 条 |
| Windows 查看端 | 本地会话队列与桥接器汇总队列各最多 2048 条 |
| Windows 被控端 | 每会话最多 2048 条 |
| 服务端 | 按接收时间保留 7 个 UTC 日期；每日 16 MiB、总量 128 MiB |

达到上限会裁剪旧记录并保留丢弃计数；进程突然终止时，最后尚未异步落盘的少量事件可能丢失。完整字段和留存边界见[连接与诊断说明](docs/connection-and-diagnostics.md)。

## 构建

Windows 构建需要 Python 3、Go 1.23+、Rust MSVC 工具链、Windows SDK、Visual Studio CMake/Ninja 和 Inno Setup 6。Android 还需要 JDK 17、Android SDK 36、Gradle 与项目指定的 ZXing JAR；Linux 服务端由 Go 打包脚本生成 amd64/ARM64 二进制。

```powershell
python tools/bootstrap_msvc.py --arch x64
. ./tools/rust-env.ps1
cargo fetch --locked --manifest-path apps/windows-rust/Cargo.toml
./tools/build.ps1 -Windows -Arch x64 -PublicRelease
rustup target add aarch64-pc-windows-msvc
./tools/build.ps1 -Windows -Arch arm64 -PublicRelease
./tools/build.ps1 -Android -PublicRelease
./tools/package-linux-server.ps1
```

公开发布 Windows 和 Android 客户端必须使用 `-PublicRelease`；该参数要求源码中的服务器配置为空，并忽略本地默认服务器文件。依赖齐备后可加 `-Offline`。当前发布验证包括 Android 249 项单元测试、Windows 31 项 Rust 测试、14 项原生 CTest 和 Go 测试；Windows ARM64 尚未实机运行，Android 本轮未连接实机。

## 许可

VeloDesk 采用 [MIT License](LICENSE)。发行包中的第三方依赖许可见随包附带的 NOTICE 文件。
