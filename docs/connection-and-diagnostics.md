# 服务器中继与诊断记录

本文对应 `v0.5.10-alpha` 和 Android 0.4.11，说明连接方式、自动诊断上传与服务端查询。

## 配置自己的服务器

公开发布的 Windows 和 Android 安装包中，`server` 和 `pin` 均为空。首次使用前需要部署自己的中继服务器，再为客户端配置该服务器的 HTTPS 地址和证书 SHA-256 指纹。远程连接和自动诊断上传只使用用户配置的服务器，服务器运营者能够读取保存在自己服务器上的诊断。

Android 在“设置”中的“服务器设置”填写 HTTPS 地址和证书 SHA-256 指纹。Windows 在服务器设置中保存相应配置。控制端和被控端应使用同一服务器，账号与设备记录属于对应服务器。修改服务器地址或证书指纹后，旧服务器的待传诊断不会转发给新服务器。

配置完成后，账号可在该服务器自行注册，无需邀请或服务器注册令牌。服务器注册令牌 `enrollmentToken` 由管理员保管，用于管理诊断读取等权限。

Linux 发布内容仅为 amd64、arm64 中继服务器。构建说明见 [Linux 服务端构建](linux-server-build.md)，Windows 共享启动方法见 [服务器中继共享](relay-host-cli.md)。

## 连接如何保持稳定

控制端和被控端统一经服务器中继通信，客户端不再探测直连线路。软件在连接建立阶段自动选择视频承载，RDPT 无法启动时可使用经同一服务器中继的 WebRTC 兼容视频。开始播放后保持选定的视频承载，用户无需手动选择 TCP 或 UDP。

这减少了会话中切换视频线路的次数。连接仍受两端网络、服务器带宽、设备编码和解码能力影响，断网或持续故障可能触发恢复或重新连接。

## 上传哪些诊断

| 来源标识 | 设备角色 |
| --- | --- |
| `android` | Android 控制端 |
| `windows-viewer` | Windows 控制端 |
| `windows-host` | Windows 被控端 |

诊断包含连接与恢复事件、延迟、丢包、码率、帧率和队列状态等运行元数据。每条记录带有随机安装 ID、设备型号或系统版本、随机会话 ID、递增序号、事件时间与服务器接收时间。随机安装 ID 可关联同一安装产生的记录。

上传入口筛选事件类型并脱敏敏感字段，排除画面、键鼠内容、剪贴板内容、配对口令、令牌、房间密钥和原始 SDP。设备型号、系统版本、时间和连接状态仍属于服务器可见的元数据。中继服务器也会像其他网络服务一样看到连接来源地址，具体访问日志由部署环境决定。

普通诊断约每 5 秒成批上传，重要异常尽快触发。上传与本地队列写盘在后台进行，失败保留待传记录并退避重试。后续上传使用当前有效认证信息，凭据不写入诊断待传队列。服务器确认序号后，客户端才删除对应记录。

## 留存上限

| 位置 | 上限或保留方式 |
| --- | --- |
| Android 待传队列 | 每服务器最多 8 个会话，每会话 1024 条 |
| Windows 控制端待传队列 | 本地每会话 2048 条，桥接器汇总队列 2048 条 |
| Windows 被控端待传队列 | 每会话 2048 条 |
| 服务端应用诊断文件 | 按接收时间保留最近 7 个 UTC 日期，单日 16 MiB，总量 128 MiB |

达到客户端队列上限会丢弃旧记录并记录丢弃计数。突然断电或系统强制终止进程，可能丢失最后尚未异步落盘的少量事件。服务端容量不足时会提前裁剪旧记录，因此这里的 7 个 UTC 日期是保留上限。

服务端诊断文件位于 `--state-dir` 指定目录下的 `diag-logs` 子目录，按 UTC 日期命名为 `diag-YYYYMMDD.log`，以逐行 JSON 保存。去重序号另存于同目录。服务器标准日志也会输出 `DIAG_EVENT`，服务管理器、容器或日志平台可能保留这些输出，其清理周期不受应用诊断文件上限控制。

## 查询认证与权限

`GET /v1/diag-log` 要求在 `Authorization` 请求头中提供服务器注册令牌 `enrollmentToken` 作为 Bearer 凭据，由服务器管理员使用。普通账号登录令牌和用于配对会话的客户端或被控端令牌可以上传诊断，不能读取诊断。`/v1/viewer-log` 等旧路径不提供读取入口。

管理员读取权限覆盖该服务器保存的诊断。`source`、`device`、`session` 用于精确筛选，管理员令牌应由服务器运营者保管，不应发给普通客户端用户或嵌入公开安装包。普通用户排查问题时，可向自己所用服务器的运营者请求对应诊断记录。

## 查询步骤

服务器管理员先从自己的受信任服务器配置取得 HTTPS 地址和 `enrollmentToken`。下列 PowerShell 示例从 `VELODESK_SERVER` 和 `VELODESK_ADMIN_TOKEN` 环境变量读取它们，不包含真实地址或凭据，也不会输出令牌。不要把管理员令牌放进 URL、截图或公开问题报告。

```powershell
$diagHeaders = @{ Authorization = "Bearer $env:VELODESK_ADMIN_TOKEN" }
$diagBase = $env:VELODESK_SERVER.TrimEnd('/')
$diagResponse = Invoke-WebRequest -Uri "$diagBase/v1/diag-log?lines=200" -Headers $diagHeaders
$diagResponse.Content
```

也可以使用支持从标准输入读取请求头的 curl。以下 Bash 示例只把认证头传给 curl，输出为诊断内容。

```bash
printf 'Authorization: Bearer %s\n' "$VELODESK_ADMIN_TOKEN" |
  curl --fail --silent --show-error --header @- \
    "${VELODESK_SERVER%/}/v1/diag-log?lines=200"
```

此接口返回文本，包含 `source`、`device`、`session`、`seq`、`event_at` 和 `received_at` 等字段。未指定 `lines` 时返回最近 200 条，数量被限制在 1 到 1000 条。先从最近记录取得需要排查的设备和会话标识，再进行精确查询。

```powershell
$diagSource = 'android'
$diagDevice = [Uri]::EscapeDataString('DEVICE_ID_FROM_LOG')
$diagSession = [Uri]::EscapeDataString('SESSION_ID_FROM_LOG')
$diagUri = "$diagBase/v1/diag-log?source=$diagSource&device=$diagDevice&session=$diagSession&lines=1000"
(Invoke-WebRequest -Uri $diagUri -Headers $diagHeaders).Content
```

查询 Windows 时将来源替换为 `windows-viewer` 或 `windows-host`。三个筛选条件均为精确匹配且可独立省略，返回记录遵循服务端日志的保存顺序，较早保存的记录在前。离线补传的事件时间可能早于相邻记录，排查时应结合两端的事件时间、服务器接收时间、连接状态与丢弃计数，区分网络延迟、设备处理停顿和诊断缺失。

客户端使用证书指纹校验服务器身份，普通命令行 HTTP 工具不会自动沿用该配置。上述命令要求系统信任服务器证书，使用自签名证书时应先通过受信任渠道核对指纹并配置证书信任。

尚未上传的记录不会出现在服务器查询中。Android 本轮未连接实机，Windows ARM64 尚未实机运行，自动化与公网合成测试的范围见 [发布说明](release-0.5.10-alpha.md)。
