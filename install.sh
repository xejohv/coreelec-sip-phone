#!/bin/sh
# CoreELEC SIP 可视电话 —— 一键安装 / 升级脚本
# 用法见 README；本脚本只用 busybox sh 支持的语法。
set -e

REPO="xejohv/coreelec-sip-phone"
ASSET="sipclient-addon.zip"
REL="https://github.com/$REPO/releases/latest/download"
# 下载源按顺序尝试：直连 → 镜像。SIP_MIRROR 可指定优先使用的镜像前缀。
if [ -n "${SIP_MIRROR:-}" ]; then
  SOURCES="${SIP_MIRROR}${REL}/|${REL}/|https://gh-proxy.com/${REL}/"
else
  SOURCES="${REL}/|https://gh-proxy.com/${REL}/|https://ghfast.top/${REL}/"
fi

ADDON_DIR="/storage/.kodi/addons/plugin.program.sipclient"
CFG_DIR="/storage/.config/sipclient"
CONF="$CFG_DIR/sipclient.conf"
UNIT_DST="/storage/.config/system.d/sipclientd.service"

SRV=""
USR=""
PWD_SIP=""
PORT="5060"
FORCE=0
RESTART_KODI=0

usage() {
  cat <<'USAGE'
用法:
  sh install.sh                          交互式安装
  sh install.sh <服务器IP> <分机号> <密码>   无交互安装
选项:
  --force         覆盖已存在的配置文件
  --restart-kodi  安装完成后自动重启 Kodi（会打断当前播放）
  -h              显示本帮助
USAGE
}

while [ $# -gt 0 ]; do
  case "$1" in
    --force) FORCE=1 ;;
    --restart-kodi) RESTART_KODI=1 ;;
    -h|--help) usage; exit 0 ;;
    --*) echo "未知参数: $1"; usage; exit 2 ;;
    *)
      if [ -z "$SRV" ]; then SRV="$1"
      elif [ -z "$USR" ]; then USR="$1"
      elif [ -z "$PWD_SIP" ]; then PWD_SIP="$1"
      else echo "多余参数: $1"; usage; exit 2
      fi
      ;;
  esac
  shift
done

say() { echo "== $* =="; }
die() { echo "!! $*" >&2; exit 1; }

# ---------- 环境检查 ----------
[ -d /storage ] || die "没找到 /storage，这个脚本只能在 CoreELEC / LibreELEC 上运行"
command -v unzip >/dev/null 2>&1 || die "缺少 unzip，无法继续"
if command -v curl >/dev/null 2>&1; then
  FETCH="curl"
elif command -v wget >/dev/null 2>&1; then
  FETCH="wget"
else
  die "缺少 curl / wget，无法下载安装包"
fi

fetch() {
  if [ "$FETCH" = "curl" ]; then
    curl -fL --connect-timeout 20 --retry 2 -o "$2" "$1"
  else
    wget -q -O "$2" "$1"
  fi
}

# ---------- 下载 ----------
TMP="$(mktemp -d /storage/.cache/sipinst.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

say "下载安装包"
OLDIFS="$IFS"
IFS='|'
GOT=0
for BASE in $SOURCES; do
  IFS="$OLDIFS"
  echo "   尝试 $BASE"
  if fetch "$BASE$ASSET" "$TMP/$ASSET" 2>/dev/null; then
    SIZE="$(wc -c < "$TMP/$ASSET" | tr -d ' ')"
    if [ "$SIZE" -gt 1000000 ]; then
      echo "   成功，$SIZE 字节"
      GOT=1
      break
    fi
    echo "   文件不完整（$SIZE 字节），换下一个源"
  else
    echo "   失败，换下一个源"
  fi
  IFS='|'
done
IFS="$OLDIFS"
[ "$GOT" = "1" ] || die "所有下载源都失败。请检查盒子能否上网，或手动下载安装包后执行：
   unzip -o sipclient-addon.zip -d /storage/.kodi/addons/"

say "解压"
unzip -q -o "$TMP/$ASSET" -d "$TMP" || die "解压失败，安装包可能损坏"
[ -f "$TMP/plugin.program.sipclient/addon.xml" ] || die "安装包结构异常，找不到 addon.xml"

# ---------- 安装插件 ----------
say "安装插件到 $ADDON_DIR"
mkdir -p /storage/.kodi/addons
rm -rf "$ADDON_DIR"
cp -a "$TMP/plugin.program.sipclient" "$ADDON_DIR"
chmod 755 "$ADDON_DIR/bin/sipclientd" 2>/dev/null || die "安装包缺少 bin/sipclientd"

VERSION="$(grep -m1 '<addon ' "$ADDON_DIR/addon.xml" | sed -n 's/.*version="\([0-9.]*\)".*/\1/p')"
echo "   插件版本: ${VERSION:-未知}"

# ---------- 配置 ----------
mkdir -p "$CFG_DIR" "$CFG_DIR/msgs"

WRITE_CONF=1
if [ -f "$CONF" ] && [ "$FORCE" != "1" ]; then
  WRITE_CONF=0
  say "检测到已有配置，保留不动：$CONF（要重写加 --force）"
fi

if [ "$WRITE_CONF" = "1" ]; then
  if [ -z "$SRV" ]; then
    printf 'SIP 服务器地址（Asterisk/FreePBX 的 IP）: '
    read -r SRV < /dev/tty || true
  fi
  [ -n "$SRV" ] || die "服务器地址不能为空"

  if [ -z "$USR" ]; then
    printf '分机号 [6005]: '
    read -r USR < /dev/tty || true
    [ -n "$USR" ] || USR="6005"
  fi

  if [ -z "$PWD_SIP" ]; then
    printf '分机 %s 的密码: ' "$USR"
    read -r PWD_SIP < /dev/tty || true
  fi
  [ -n "$PWD_SIP" ] || die "密码不能为空"

  # 音频设备：CoreELEC 上是 Amlogic 声卡，用 surround71 才能拿到多声道通路
  AUDIO_OUT=""
  AUDIO_IN=""
  if grep -qi 'AMLAUGESOUND' /proc/asound/cards 2>/dev/null; then
    AUDIO_OUT="surround71:CARD=AMLAUGESOUND,DEV=0"
    AUDIO_IN="default:CARD=AMLAUGESOUND"
  fi

  say "写入配置 $CONF"
  {
    printf 'server=%s\n' "$SRV"
    printf 'port=%s\n' "$PORT"
    printf 'transport=udp\n'
    printf 'user=%s\n' "$USR"
    printf 'password=%s\n' "$PWD_SIP"
    printf 'sip_port=5060\n'
    printf 'rtp_port=4000\n'
    printf 'audio_out=%s\n' "$AUDIO_OUT"
    printf 'audio_in=%s\n' "$AUDIO_IN"
    printf 'autoanswer_ms=5000\n'
    printf 'kodi_stop=0\n'
    printf 'video=1\n'
    printf 'video_dev=\n'
    printf 'video_port=5002\n'
    printf 'log_level=3\n'
  } > "$CONF"
  chmod 600 "$CONF"
fi

# ---------- systemd ----------
say "注册系统服务"
cp "$ADDON_DIR/resources/sipclientd.service" "$UNIT_DST"
systemctl daemon-reload
systemctl enable sipclientd >/dev/null 2>&1 || true
systemctl restart sipclientd
sleep 3
STATE="$(systemctl is-active sipclientd 2>/dev/null || true)"
echo "   sipclientd: $STATE"
if [ "$STATE" != "active" ]; then
  echo "--- 最近日志 ---"
  tail -n 20 "$CFG_DIR/daemon.log" 2>/dev/null || true
  die "服务没有起来，把上面的日志发给作者"
fi

# ---------- 收尾 ----------
if [ "$WRITE_CONF" != "1" ]; then
  SRV="$(sed -n 's/^server=//p' "$CONF" | head -n 1)"
  USR="$(sed -n 's/^user=//p' "$CONF" | head -n 1)"
fi

say "完成"
echo "   服务器 : $SRV"
echo "   分机号 : $USR"
[ "$WRITE_CONF" = "1" ] || echo "   配置   : 沿用原有文件"
echo "   日志   : $CFG_DIR/daemon.log"

if [ "$RESTART_KODI" = "1" ]; then
  say "重启 Kodi 以加载插件"
  systemctl restart kodi
  echo "   Kodi 已重启，稍等十几秒进入「程序」→「SIP 可视电话」"
else
  echo
  echo "插件需要重启 Kodi 才会出现在「程序」里。"
  echo "现在就重启请执行：systemctl restart kodi"
  echo "（会打断正在播放的电视/影片，所以留给你自己决定）"
fi