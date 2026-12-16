# 通过服务器中继开启共享

桌面共享统一使用服务器中继。`rdpplus-signal` 已移除 `--port` 和默认的局域网分享模式。直接启动共享时必须提供 `--public-config`。

在 Windows 安装目录或便携包目录中运行下面的命令。

```powershell
./start-host.ps1 -PublicConfig 'C:\VeloDesk\public-server.json'
```

配置文件需要包含服务器地址、证书指纹和有效的设备注册凭证。也可以通过 `-Profile` 指定已登录账号的客户端配置文件。启动成功后，将唯一的配对链接粘贴到控制设备上的 VeloDesk。关闭命令窗口会停止共享。

直接调用信令程序时使用下面的参数。

```powershell
./rdpplus-signal.exe --public-config 'C:\VeloDesk\public-server.json' --session-dir '.\session'
```

服务端的 `--serve-public`、`--state-dir`、`--init-public` 和 `--public-ip` 保留。桌面客户端的 `--desktop`、`--desktop-command` 和账号配置的 `--profile` 也保留。
