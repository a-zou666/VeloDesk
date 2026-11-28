<div align="center">
  <img src="docs/assets/velodesk-logo.png" alt="VeloDesk Logo" width="128" height="128" />
  <h1>VeloDesk</h1>
  <p><strong>极速、抗丢包、完全自托管的低延迟跨端远程桌面</strong></p>
  <p><em>Ultra-low-latency, loss-resilient, self-hosted remote desktop powered by custom RS-FEC UDP transport, hardware H.264, and Surface-native multi-touch.</em></p>

  <p>
    <a href="https://github.com/a-zou666/VeloDesk/releases/latest">
      <img src="https://img.shields.io/github/v/release/a-zou666/VeloDesk?include_prereleases&style=flat-square&color=10b981&label=Release" alt="Latest Release" />
    </a>
    <a href="LICENSE">
      <img src="https://img.shields.io/badge/License-MIT-0ea5e9?style=flat-square" alt="License: MIT" />
    </a>
    <img src="https://img.shields.io/badge/Platform-Windows%20%7C%20Android%20%7C%20Linux%20Server-1e293b?style=flat-square" alt="Platforms" />
    <img src="https://img.shields.io/badge/Stack-C%2B%2B20%20%C2%B7%20Rust%20%C2%B7%20Go%20%C2%B7%20Kotlin-6366f1?style=flat-square" alt="Tech Stack" />
  </p>

  <p>
    <a href="#核心特性">核心特性</a> ·
    <a href="#快速下载与使用">快速下载</a> ·
    <a href="#架构总览">架构总览</a> ·
    <a href="#服务端一键部署3-步完成">服务端部署</a> ·
    <a href="#本地从源码构建">源码构建</a>
  </p>
</div>

---

## 为什么选择 VeloDesk？

传统远程桌面在**移动网络 / 热点 / 跨省弱网**下容易出现花屏、掉帧、断流或鼠标漂移；在平板上触摸控制 Windows 时，往往只能模拟笨拙的“鼠标拖拽”。**VeloDesk** 从零设计了一套面向量产与日常高频使用的自托管链路：

- **自研抗丢包视频传输层（RDPT）**：在纯 UDP 上实现 GF(2⁸) Cauchy Reed-Solomon 纠删码，结合 RTT、突发连丢率与排队延迟自适应调速与动态加冗余，高丢包环境下依然丝滑跟手。
- **微软 Surface 级原生多点触控**：Android 控制端在直触模式下直接通过 Windows `InjectTouchInput` 注入 1–10 指原生触控，完整支持轻点左键、单指惯性滑动滚动、长按方框右键、双指捏合缩放与应用内滑块拖动。
- **全链路低延迟硬件加速**：Windows 被控端支持 DXGI 采集 + NVENC（含参考帧失效快速恢复 RFI）及 Media Foundation 硬件 H.264（Intel QSV / AMD AMF）；Android 端使用 `MediaCodec` 硬解，Windows 查看端使用 Rust + Slint + D3D11 硬解。
- **独立系统音频与虚拟麦摄**：通过 Windows Process Loopback 直接采集被控端应用声音（**被控电脑静音或音量调为 0 也不影响控制端收听**），并支持把手机/平板麦克风与摄像头经加密媒体通道传入被控电脑。
- **极简自托管，单文件开箱即用**：Go 编写的一体化服务端内置自签名证书 Pinning、设备配对、TURN 中继与 RDPT 单端口复用中转，**无需 Nginx、无需独立搭建 coturn、无需数据库**。

---

## 核心特性

| 维度 | 特性说明 |
|---|---|
| **自研传输（RDPT）** | 基于 `GF(2^8)` Cauchy Reed-Solomon 前向纠错、延迟感知速率控制、AES-256-GCM 数据报加密与防重放、NAT 漂移热切换 |
| **双网热备份** | Android 端支持 Wi-Fi + 蜂窝数据双通道路由关键帧与修复包，弱网切换几乎零感知 |
| **原生多点触控 & 键鼠** | Windows 原生触控注入（`InjectTouchInput`）、高回报率独立指针通道、硬件鼠标指针捕获与相对移动、剪贴板双向同步、物理外接键盘透传 |
| **音视频双向通道** | Process Loopback 独立桌面声音采集 + 手机麦克风回传（支持 VB-Audio Cable）+ 手机前后摄回传（支持共享内存虚拟摄像头） |
| **系统级可用性** | Windows 安装版自带 SYSTEM 级助手服务，可穿透 UAC 提权弹窗与锁屏界面继续控制；局域网内支持零公网服务器直连配对 |

---

## 架构总览

```mermaid
flowchart LR
    C["控制端<br/>Android (Kotlin) / Windows (Rust + Slint)"]
    S["自托管信令与中转服务端<br/>Go 单二进制 (HTTPS :25565 · STUN/TURN/RDPT :3478)"]
    H["Windows 被控端<br/>C++20 (DXGI + NVENC/MF H.264 + RDPT + Touch/Audio)"]

    C -- "1. HTTPS 认证 / 证书指纹校验 / 配对" --> S
    H -- "1. 注册上线 / 获取中继凭证" --> S
    C <-- "2. RDPT UDP 视频流 (RS FEC + AES-256-GCM) / 公网中转" --> H
    C <-- "3. WebRTC DataChannel (原生触控 · 键鼠 · 剪贴板) & 音视频回传" --> H
```

---

## 快速下载与使用

前往 [**Releases 页面**](https://github.com/a-zou666/VeloDesk/releases/latest) 直接下载预编译安装包：

- **Windows 端（被控端 + 控制查看端一体化）**：
  - 安装版：`VeloDesk-Windows-*-Setup.exe`（推荐，自动注册 UAC 穿透助手服务）
  - 便携版：`VeloDesk-Windows-*-portable.zip`（解压即用）
- **Android 端（手机 / 平板控制端）**：
  - 安装包：`VeloDesk-Android-*.apk`
- **Linux 服务端（可选，公网穿透/中继需要）**：
  - 静态二进制：`velodesk-server-linux-amd64`

> 仅在**同一局域网**内连接时，无需部署公网服务端，直接在电脑端切换局域网模式即可配对使用。

---

## 服务端一键部署（3 步完成）

服务端是一个独立的 Go 静态可执行程序，支持任意带公网 IPv4 的 Linux VPS（Ubuntu / Debian / Rocky Linux 等）。

### 第 1 步：放行防火墙 / 云服务器安全组端口

| 端口 / 协议 | 用途 |
|---|---|
| `25565/TCP` | HTTPS 信令、账号登录与设备配对 |
| `3478/UDP` & `3478/TCP` | STUN / TURN 与 RDPT 抗丢包中转复用 |
| `50000-50063/UDP` | TURN 媒体中继端口段 |

### 第 2 步：安装并启动服务

**方式 A：直接下载 Releases 中的 Linux 二进制并一键安装（推荐，无需配置 Go 环境）**

```bash
git clone https://github.com/a-zou666/VeloDesk.git
cd VeloDesk
# 将 Releases 下载的 velodesk-server-linux-amd64 放到当前目录
chmod +x velodesk-server-linux-amd64
BIN_PATH=./velodesk-server-linux-amd64 sudo -E bash deploy/install-server.sh <你的公网IP>
```

**方式 B：在服务器上从源码直接编译安装（需 Go 1.22+）**

```bash
git clone https://github.com/a-zou666/VeloDesk.git
cd VeloDesk
sudo bash deploy/install-server.sh <你的公网IP>
```

安装完成后，终端会直接打印一行客户端配置 JSON（包含你的公网地址与 SHA-256 自签名证书指纹）以及管理注册码查看路径 `/opt/rdpplus/private/public-server.json`。

### 第 3 步：填入客户端

将生成的 `server`、`pin`（与首次注册所需的 `enrollmentToken`）在客户端界面填入保存即可使用；若需自行打包内置默认服务器，可将配置文件写为根目录下的 `default-server.local.json`（已被 `.gitignore` 忽略，不会泄露到仓库）。

<details>
<summary>常用运维与日志命令（点击展开）</summary>

```bash
sudo systemctl status rdpplus-public      # 查看运行状态
sudo journalctl -u rdpplus-public -f      # 查看实时日志
sudo cat /opt/rdpplus/private/server.json # 查看服务端配置
sudo systemctl restart rdpplus-public     # 重启服务端
```

</details>

---

## 目录结构

| 目录 | 说明 |
|---|---|
| `core/` | 跨平台 C++20 核心库（协议线格式、RDPT 纠删码 / 拥塞控制 / 传输层、输入状态机） |
| `apps/windows-host/` | Windows 被控端服务与 DXGI / NVENC / MF 编码、进程环回音频与原生触控注入 |
| `apps/windows-rust/` | Windows 控制查看端（Rust + Slint UI + D3D11 硬件解码） |
| `apps/android/` | Android 控制端应用（Kotlin + Surface 原生直触 + MediaCodec 硬解） |
| `services/signal/` | Go 语言一体化服务端（HTTPS 信令、设备配对、TURN 与 RDPT 中转） |
| `deploy/` | Linux `systemd` 一键部署脚本 |
| `tools/` | 离线依赖引导、Windows/Android 构建打包脚本与网络探针 |
| `tests/` | C++ / Rust / Go / Android 单元测试与环回测试 |
| `docs/` | [自研传输层设计说明](docs/自研传输层设计.md) |

---

## 本地从源码构建

```powershell
# 1. 下载并校验本地构建依赖（MSVC / libwebrtc / NVENC 头文件 / ZXing）
python tools/bootstrap_msvc.py
python tools/bootstrap_webrtc.py

# 2. 运行全部测试并生成 Windows 安装包、便携包与 Android APK
powershell -NoProfile -ExecutionPolicy Bypass -File tools/autobuild.ps1 -Target all

# 3. 交叉编译 Linux x86_64 服务端二进制
powershell -NoProfile -ExecutionPolicy Bypass -File tools/build-public.ps1
```

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。如果 VeloDesk 对你有帮助，欢迎点亮右上角 **Star** ⭐！
