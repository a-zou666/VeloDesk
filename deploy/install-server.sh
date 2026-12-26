#!/usr/bin/env bash
set -euo pipefail

# RDPPlus 一键部署脚本（Linux x64/ARM64，systemd）
# 用法：
#   sudo bash deploy/install-server.sh <你的公网IPv4>
#   或使用预编译二进制：
#   BIN_PATH=/tmp/rdpplus-public sudo -E bash deploy/install-server.sh <你的公网IPv4>

PUBLIC_IP="${1:-}"
if [[ -z "$PUBLIC_IP" ]]; then
  echo "用法: sudo bash deploy/install-server.sh <公网IPv4>"
  exit 1
fi

if [[ "${EUID:-$(id -u)}" -ne 0 ]]; then
  echo "请使用 root 或 sudo 运行此脚本。"
  exit 1
fi

if ! command -v systemctl >/dev/null 2>&1; then
  echo "未检测到 systemd，请参考 README.md 中的前台运行方式手动启动。"
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
INSTALL_ROOT="/opt/rdpplus"
BIN_DIR="$INSTALL_ROOT/bin"
PRIVATE_DIR="$INSTALL_ROOT/private"
BIN_TARGET="$BIN_DIR/rdpplus-public"
SERVICE_FILE="/etc/systemd/system/rdpplus-public.service"

mkdir -p "$BIN_DIR" "$PRIVATE_DIR"
chmod 700 "$PRIVATE_DIR"

if [[ -n "${BIN_PATH:-}" ]]; then
  if [[ ! -f "$BIN_PATH" ]]; then
    echo "指定的预编译二进制不存在: $BIN_PATH"
    exit 1
  fi
  echo "[1/4] 安装预编译服务端二进制 -> $BIN_TARGET"
  install -m 0755 "$BIN_PATH" "$BIN_TARGET"
else
  if ! command -v go >/dev/null 2>&1; then
    echo "未找到 Go 编译器，也没有设置 BIN_PATH。"
    echo "请先安装 Go 1.23+，或在本地运行 tools/package-linux-server.ps1 交叉编译后通过 BIN_PATH 上传安装。"
    exit 1
  fi
  echo "[1/4] 编译服务端二进制 -> $BIN_TARGET"
  TMP_BIN="$(mktemp)"
  trap 'rm -f "$TMP_BIN"' EXIT
  (
    cd "$REPO_ROOT/services/signal"
    for name in HTTP_PROXY HTTPS_PROXY ALL_PROXY; do
      if [[ "${!name:-}" == *10808* ]]; then unset "$name"; fi
    done
    CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o "$TMP_BIN" .
  )
  install -m 0755 "$TMP_BIN" "$BIN_TARGET"
fi

echo "[2/4] 检查/初始化服务端配置 ($PRIVATE_DIR/server.json)"
if [[ ! -f "$PRIVATE_DIR/server.json" ]]; then
  "$BIN_TARGET" --init-public "$PRIVATE_DIR" --public-ip "$PUBLIC_IP"
else
  echo "已检测到现有 $PRIVATE_DIR/server.json，保留原有证书指纹与密钥。"
  # Upgrade only the generated 64-port default. Leave custom ranges intact.
  if grep -Eq '^[[:space:]]*"relayMin":[[:space:]]*50000,[[:space:]]*$' "$PRIVATE_DIR/server.json" &&
     grep -Eq '^[[:space:]]*"relayMax":[[:space:]]*50063,[[:space:]]*$' "$PRIVATE_DIR/server.json"; then
    sed -i -E 's/^([[:space:]]*"relayMax":[[:space:]]*)50063,/\150255,/' "$PRIVATE_DIR/server.json"
    echo "旧版默认 TURN 端口池已扩展，请同步放行 50000-50255/UDP。"
  fi
fi
chmod 600 "$PRIVATE_DIR"/*.json

echo "[3/4] 写入 systemd 服务 -> $SERVICE_FILE"
cat > "$SERVICE_FILE" <<EOF
[Unit]
Description=RDPPlus authenticated public signaling, TURN and RDPT relay
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
DynamicUser=yes
StateDirectory=rdpplus
LoadCredential=server.json:$PRIVATE_DIR/server.json
ExecStart=$BIN_TARGET --serve-public --public-config \${CREDENTIALS_DIRECTORY}/server.json --state-dir %S/rdpplus
Restart=on-failure
RestartSec=5
Environment=GOMEMLIMIT=160MiB
Environment=GOMAXPROCS=2
Environment=GOGC=100
Environment=RDPPLUS_RELAY_BATCH=32
Environment=RDPPLUS_RELAY_BATCH_ENABLED=1
Environment=RDPPLUS_RELAY_RCVBUF=2097152
Environment=RDPPLUS_RELAY_SNDBUF=2097152
Environment=RDPPLUS_DIAG_JOURNAL=off
Environment=RDPPLUS_DIAG_SAMPLES=off
Environment=RDPPLUS_RELAY_STATS_INTERVAL=60s
Environment=RDPPLUS_MAX_ROOMS=64
Environment=RDPPLUS_MAX_TURN_ALLOCATIONS=128
MemoryMax=256M
TasksMax=128
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes
ProtectKernelTunables=yes
ProtectControlGroups=yes
RestrictSUIDSGID=yes
LockPersonality=yes
CapabilityBoundingSet=
RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX AF_NETLINK

[Install]
WantedBy=multi-user.target
EOF

echo "[4/4] 启动 rdpplus-public 服务"
systemctl daemon-reload
systemctl enable --now rdpplus-public
systemctl restart rdpplus-public

SERVER_URL="$(grep -o '"server": *"[^"]*"' "$PRIVATE_DIR/public-server.json" | head -n1 | cut -d'"' -f4)"
SERVER_PIN="$(grep -o '"pin": *"[^"]*"' "$PRIVATE_DIR/public-server.json" | head -n1 | cut -d'"' -f4)"

echo ""
echo "============================================================"
echo "RDPPlus 服务端部署完成！"
echo "服务状态: systemctl status rdpplus-public"
echo "实时日志: journalctl -u rdpplus-public -f"
echo ""
echo "请在云服务器安全组 / 防火墙中放行以下端口："
echo "  - 25565/TCP         (HTTPS 信令与账号认证)"
echo "  - 3478/UDP + TCP    (TURN 与 RDPT 抗丢包中转)"
echo "  - 50000-50255/UDP   (默认 TURN 中继端口池，现有配置请按 relayMin 至 relayMax 放行)"
echo ""
echo "将下面这段配置填入客户端 default-server.json（切勿提交到公开仓库）："
echo "{\"server\":\"$SERVER_URL\",\"pin\":\"$SERVER_PIN\"}"
echo "============================================================"
