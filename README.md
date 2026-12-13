# CoreELEC SIP 可视电话

给 CoreELEC 电视盒子加一个真正的可视电话：来电自动抢屏、拿起遥控器就能接、挂断后自动回到你原来看的那个频道或那部片子。

一套由两部分组成：

- **Kodi 插件** `plugin.program.sipclient`：九宫格拨号盘、来电/通话界面、短信滚动条
- **后台守护进程** `sipclientd`：基于 pjsua2 的 SIP 客户端，负责信令、语音、视频解码和 Kodi 播放控制

## 环境要求

- CoreELEC 21.x，**armhf（32 位 arm）** 架构，Amlogic S905 系列盒子实测可用（S905X2 / g12a）
- 一台 SIP 服务器：Asterisk / FreePBX，UDP 5060
- 可选：USB 摄像头（`/dev/video0`），不插也能打纯语音

x86 盒子、ARM64 系统不能直接用本仓库的二进制。

## 安装（一行命令）

SSH 登录盒子（默认用户 `root`，密码 `coreelec`），执行：

```sh
curl -fsSL https://gh-proxy.com/https://raw.githubusercontent.com/xejohv/coreelec-sip-phone/main/install.sh | sh
```

脚本会依次问你三件事：服务器 IP、分机号、密码，然后自动下载、安装、注册开机自启。

> 前面那段 `gh-proxy.com/` 是国内访问 GitHub 的镜像。机器能直连 GitHub 的话，去掉它就等价于：
> `curl -fsSL https://raw.githubusercontent.com/xejohv/coreelec-sip-phone/main/install.sh | sh`

想全自动、不要交互，把参数跟在后面：

```sh
curl -fsSL https://gh-proxy.com/https://raw.githubusercontent.com/xejohv/coreelec-sip-phone/main/install.sh \
  | sh -s -- 192.168.1.10 6005 '你的密码'
```

加 `--restart-kodi` 可以让脚本装完顺手重启 Kodi，但那会打断正在播放的电视，所以默认交给你手动决定。

### 升级

同一条命令再跑一次即可，插件和二进制会覆盖更新，`/storage/.config/sipclient/sipclient.conf` 保留不动。确实要重写配置加 `--force`。

## 电视上怎么用

1. 开机后进「程序」→「SIP 可视电话」，看到九宫格
2. 方向键选人，OK 拨出；九宫格对应关系在插件设置里改（默认 6003–6011）
3. 有人打进来，界面自动抢占电视并倒计时 5 秒，按「接听」立即接通，5 秒后自动接听
4. 挂断后自动回到来电前的那个频道 / 那部片子，进度也接上

## 配置文件

`/storage/.config/sipclient/sipclient.conf`，改完 `systemctl restart sipclientd` 生效。

| 键 | 说明 |
| --- | --- |
| `server` / `port` / `transport` | SIP 服务器地址、端口、udp/tcp |
| `user` / `password` | 分机号与密码 |
| `sip_port` / `rtp_port` | 本地端口，服务器 `max_contacts=1` 时不要让它乱飘 |
| `audio_out` | 播放设备。Amlogic 盒子用 `surround71:CARD=AMLAUGESOUND,DEV=0` |
| `audio_in` | 录音设备，USB 麦克风可填 `USB` |
| `autoanswer_ms` | 来电自动接听延时，0 = 只手动接 |
| `video` / `video_dev` | 是否启用视频；设备留空自动找 `/dev/video0` |
| `log_level` | 0–6，排障时调 6，日志在 `daemon.log` |

## 常见问题

**装完没声音**

先看 `audio_out` 是否为空。执行 `cat /proc/asound/cards` 确认声卡名，把 `audio_out` 写成 `surround71:CARD=<卡名>,DEV=0`，重启服务。盒子 HDMI 直连电视时，`surround71` 是唯一能同时喂给通话和 Kodi 的通路。

**挂断后画面停在通话界面**

这是 v65 之前的老问题（挂断回调里跨线程碰 pjsua 媒体栈导致的竞态）。确认版本：

```sh
grep version /storage/.kodi/addons/plugin.program.sipclient/addon.xml
md5sum /storage/.kodi/addons/plugin.program.sipclient/bin/sipclientd
```

3.1.0 / `b3918ea39c61ba449fc28109e9dfcbac` 是修好的版本。旧版本请重跑安装脚本。

**下载失败**

脚本会自己按 直连 GitHub → `gh-proxy.com` → `ghfast.top` 的顺序试。三个都失败时，可以手动下载安装包：

```sh
cd /storage/.kodi/addons
curl -fL -O https://gh-proxy.com/https://github.com/xejohv/coreelec-sip-phone/releases/latest/download/sipclient-addon.zip
unzip -o sipclient-addon.zip
chmod +x plugin.program.sipclient/bin/sipclientd
```

然后照样跑安装脚本让它接上服务与配置，或手动按上文写 `sipclient.conf`。

**服务起不来**

```sh
systemctl status sipclientd
tail -50 /storage/.config/sipclient/daemon.log
journalctl -u sipclientd --no-pager | tail -50
```

**卸载**

```sh
systemctl disable --now sipclientd
rm -f /storage/.config/system.d/sipclientd.service
rm -rf /storage/.kodi/addons/plugin.program.sipclient
systemctl daemon-reload
```

配置和通话记录在 `/storage/.config/sipclient/`，要不要一起删自己决定。

## 自己编译

二进制是静态链 ffmpeg 的 armhf 交叉编译产物，只依赖 `libc / libm / libasound`，所以能直接扔到别的 CoreELEC 盒子上跑。

```sh
arm-linux-gnueabihf-g++ -O2 -DNDEBUG -march=armv7-a -mfpu=neon-vfpv4 \
  -mfloat-abi=hard -DPJ_AUTOCONF=1 \
  -I$PREFIX/include -Isrc src/sipclientd.cpp -o sipclientd \
  -L$SYSROOT/lib -lpjsua2 ... -lasound -lopus -lssl -lcrypto -lpthread -lm -ldl -lrt \
  -static-libstdc++ -static-libgcc
```

依赖 pjsip 2.14、ffmpeg、opus、openssl。编好后放到 `plugin.program.sipclient/bin/sipclientd`，再：

```sh
tools/build-release.sh
```

生成的 `dist/sipclient-addon.zip` 就是 Release 资产。

## 目录结构

```
plugin.program.sipclient/    Kodi 插件（界面、service、设置）
  bin/sipclientd             编译产物，随 Release 分发，不进仓库
src/sipclientd.cpp           守护进程源码
install.sh                   一键安装脚本
tools/build-release.sh       打包
```

## 已知限制

- 只做了**下行视频**（电视上看对方），电视端摄像头采集上行尚未实现
- 视频来电路径未做长时间压测，主叫路径已跑过 10 轮连续挂断无崩溃
- 短信是单向滚动条，不支持回执与多媒体

## License

MIT