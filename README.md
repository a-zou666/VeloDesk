<div align="center">
  <img src="docs/assets/velodesk-logo.png" alt="VeloDesk Logo" width="112" height="112" />
  <h1>VeloDesk</h1>
  <p><strong>固定中继、自托管的跨设备远程桌面</strong></p>
  <p>Self-hosted remote desktop for Windows and Android, with a Linux relay server.</p>
  <p>
    <a href="https://github.com/a-zou666/VeloDesk/releases/tag/v0.5.10-alpha"><img src="https://img.shields.io/badge/Release-v0.5.10--alpha-orange?style=flat-square" alt="v0.5.10-alpha prerelease" /></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-0ea5e9?style=flat-square" alt="MIT License" /></a>
    <img src="https://img.shields.io/badge/Windows-x64%20%7C%20ARM64-1e293b?style=flat-square" alt="Windows x64 and ARM64" />
    <img src="https://img.shields.io/badge/Android-8.0%2B-10b981?style=flat-square" alt="Android 8.0 and later" />
  </p>
</div>

VeloDesk 支持 Android 控制 Windows，以及 Windows 电脑之间的远程控制。信令和媒体统一经过自己配置的中继服务器，面向日常办公、触摸操作和远程观看视频。当前版本为预发布版，体验仍取决于两端设备、网络和服务器可用带宽。

## 连接方式

连接建立时，软件自动选择可用的 UDP 或 TCP 承载，并在首帧提交给渲染器前锁定。用户无需手动选择协议，同次会话内不会自动更换承载。拥塞时调整码率、帧率等媒体质量，承载失效后需要重新建立连接。

可用的 UDP 路径支持 RDPT 视频传输，通过前向纠错、丢包反馈和拥塞控制处理弱网。WebRTC 中继提供兼容承载及音频、控制通道。固定中继可以减少路径变化带来的不确定性，仍无法消除网络中断或设备性能不足导致的卡顿。

| 能力 | 当前实现 |
|---|---|
| 桌面音视频 | Windows DXGI 采集、H.264 编码与系统音频，支持设备提供的硬件加速 |
| 远程操作 | 键鼠、剪贴板同步，以及 Android 直触模式下的 Windows 原生多点触控 |
| 系统助手 | Windows 安装版提供助手服务，用于 UAC 和锁屏等系统桌面的控制 |
| 自托管 | 一个 Go 服务集成 HTTPS 信令、账号、设备配对、TURN 和 RDPT 中继 |
| 问题诊断 | Android、Windows 查看端和 Windows 被控端同步网络与媒体诊断元数据 |

RDPT 的协议与纠错设计见[传输层设计说明](docs/自研传输层设计.md)。

## 下载与平台

本次[预发布版本 v0.5.10-alpha](https://github.com/a-zou666/VeloDesk/releases/tag/v0.5.10-alpha) 包含 Windows 0.5.10-alpha、Android 0.4.11 和 Linux 中继服务端。

GitHub 发布的客户端采用空服务器配置，`server` 和 `pin` 均为空，不内置私人服务器。使用前先部署自己的中继，再在客户端配置该服务器。账号可在自己的服务器上自助注册，无需邀请码或 `EnrollmentToken`。

| 平台 | 支持范围 | 下载 |
|---|---|---|
| Windows x64 | 控制端和被控端 | [安装版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-Setup.exe) · [便携版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-portable.zip) |
| Windows ARM64 | 控制端和被控端 | [安装版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-arm64-Setup.exe) · [便携版](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Windows-0.5.10-alpha-arm64-portable.zip) |
| Android 8.0+ | ARM64、x86_64 设备上的控制端 | [Android 0.4.11 APK](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/VeloDesk-Android-0.4.11.apk) |
| Linux amd64 | 中继服务端 | [二进制](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-amd64) · [含许可说明的压缩包](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-amd64-0.5.10-alpha.tar.gz) |
| Linux ARM64 | 中继服务端 | [二进制](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-arm64) · [含许可说明的压缩包](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/velodesk-server-linux-arm64-0.5.10-alpha.tar.gz) |

校验文件可下载 [SHA256SUMS.txt](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/SHA256SUMS.txt) 和 [SHA256.json](https://github.com/a-zou666/VeloDesk/releases/download/v0.5.10-alpha/SHA256.json)。Windows 可用 `Get-FileHash -Algorithm SHA256` 计算下载文件的校验值。

Linux 当前仅提供中继，没有 Linux 桌面控制端或被控端。Windows 安装版包含系统助手，便携版不会安装此服务。Android APK 使用项目现有开发签名，供手动安装。

## 开始使用

1. 部署自己的中继服务器，保存初始化输出的 `server` 地址和 `pin` 证书指纹。
2. 在被控 Windows 上安装对应架构版本，先打开服务器设置并填入 `server` 与 `pin`，保存后自助注册或登录账号，再开启共享。
3. 在 Android 或另一台 Windows 上先配置同一服务器，再注册或登录账号，通过设备列表或配对信息连接被控电脑。

账号注册和登录不需要填写设置中的可选注册码，该字段仅供免登录共享使用。保持被控电脑和共享进程在线。视频播放通常需要比静态办公更高的持续上行带宽，服务器出口和控制端下行也需覆盖实际媒体流量。

## 部署中继服务器

下面的安装方式需要有公网 IPv4 的 Linux 服务器、systemd 和管理员权限。先在云安全组与主机防火墙中放行所需端口。

| 端口 | 用途 |
|---|---|
| `25565/TCP` | HTTPS 信令、账号和配对 |
| `3478/UDP` 与 `3478/TCP` | RDPT/UDP 与 TURN/UDP、TURN/TCP 入口 |
| `50000–50063/UDP` | TURN 媒体中继端口 |

在服务器上运行以下命令。将 `PUBLIC_IP` 改为自己的公网 IPv4，ARM64 服务器将 `ARCH` 改为 `arm64`。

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

[安装脚本](deploy/install-server.sh) 创建并启动 `rdpplus-public` 服务。初始化配置保存在 `/opt/rdpplus/private/`，已有配置会保留证书和密钥。将输出的 `server` 与 `pin` 填入客户端后，即可在该服务器上自助注册账号。

```bash
sudo systemctl status rdpplus-public
sudo journalctl -u rdpplus-public -f
```

服务端转发媒体，无需转码或独立 GPU。实际容量由并发会话、码率、网络收发和带宽决定。安装脚本设置了服务内存限额，应在目标服务器上按实际负载验证容量。

## 诊断与隐私

三类客户端通常每 5 秒批量上传网络和媒体状态，重要连接事件尽快上传。记录包含设备与会话标识、事件时间、帧率、码率、RTT、丢包和连接状态，便于把两端同一次连接的问题对齐分析。上传在后台进行，失败后保留原会话和序号补传，服务器确认后移除待传记录。

诊断不包含画面、输入文本、剪贴板内容、配对密钥、令牌或原始 SDP。管理员可查询服务端诊断，并按 `source`、`device`、`session` 过滤。普通账号和配对会话仅用于上传诊断。每条记录同时保留事件时间和服务器接收时间。

| 留存位置 | 限制 |
|---|---|
| Android 待传队列 | 每服务器最多 8 个会话，每会话 1024 条 |
| Windows 查看端 | 本地会话队列与桥接器汇总队列各最多 2048 条 |
| Windows 被控端 | 每会话最多 2048 条 |
| 服务端 | 按接收时间保留 7 个 UTC 日期，每日 16 MiB、总量 128 MiB |

达到上限会裁剪旧记录，客户端记录丢弃计数。系统突然终止进程时，最后尚未异步落盘的少量事件可能丢失。完整改动和验证边界见[发行说明](docs/release-0.5.10-alpha.md)。

## 构建与测试

Windows 构建需要 Python 3、Go 1.23+、Rust MSVC 工具链、Windows SDK、Visual Studio 的 CMake/Ninja 和 Inno Setup 6。脚本会下载或校验固定版本的 MSVC、WebRTC 与 NVENC 依赖。首次构建先准备 MSVC 和 Rust 依赖缓存。

在仓库根目录使用 PowerShell 运行相应入口。

```powershell
python tools/bootstrap_msvc.py --arch x64
. ./tools/rust-env.ps1
cargo fetch --locked --manifest-path apps/windows-rust/Cargo.toml
./tools/build.ps1 -Windows -Arch x64 -PublicRelease
rustup target add aarch64-pc-windows-msvc
./tools/build.ps1 -Windows -Arch arm64 -PublicRelease
./tools/package-linux-server.ps1
```

Android 另需 JDK 17、Android SDK 36、Gradle 和 `deps/android/zxing-core-3.5.3.jar`。该 JAR 的 SHA256 由构建脚本校验。

```powershell
./tools/build.ps1 -Android -PublicRelease
```

公开发布 Windows 和 Android 客户端必须加 `-PublicRelease`。该参数要求源码中的 `server` 和 `pin` 为空，并忽略 `default-server.local.json`。依赖齐备后可加 `-Offline`。Windows x64 构建运行原生 CTest、Go 和 Rust 测试，ARM64 构建进行交叉编译。Android 构建运行单元测试并生成 APK，Linux 打包入口运行 Go 测试并生成 amd64、ARM64 二进制与压缩包。具体步骤见[构建脚本](tools/build.ps1)与 [Linux 打包脚本](tools/package-linux-server.ps1)。

本次发布已通过 Android 239 项单元测试、Windows 31 项 Rust 测试、13 项原生 CTest 和 Go 测试。公网测试覆盖 RDPT 双向 UDP 转发、TURN/UDP、TURN/TCP 的合成视频与加密数据通道，以及模拟三类客户端的诊断上传、确认、去重和查询。Windows ARM64 尚未实机运行，Android 本轮未连接实机。上述结果不代表任意设备或公网环境下的完整体验验证。

## 许可

项目采用 [MIT License](LICENSE)。发行包中的第三方依赖许可见随包附带的 NOTICE 文件。
