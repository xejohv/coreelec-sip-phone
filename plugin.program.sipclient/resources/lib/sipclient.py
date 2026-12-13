# -*- coding: utf-8 -*-
"""Kodi front-end for the SIP softphone (v2).

Architecture (v2):

* ``sipclientd`` (systemd service, independent of Kodi) keeps baresip
  registered all day and owns the screen during calls.
* This add-on only provides the remote-friendly nine-slot dial grid and the
  settings page.  Everything it does is: export settings -> ask the daemon to
  dial.
"""

import json
import os
import subprocess
import time

import xbmc
import xbmcgui
import xbmcaddon

import sipconf

ADDON_ID = "plugin.program.sipclient"
UNIT_DIR = "/storage/.config/system.d"
UNIT_NAME = "sipclientd.service"
UNIT_PATH = os.path.join(UNIT_DIR, UNIT_NAME)

SETTING_KEYS = [
    ("sip_server", str), ("sip_user", str), ("sip_password", str),
    ("sip_transport", int), ("sip_local_port", int), ("sip_outbound", str),
    ("nat_stun", str), ("audio_device", str), ("audio_buffer", str),
    ("opus_bitrate", int), ("video_enabled", bool), ("video_source", str),
    ("video_size", str), ("video_bitrate", int), ("video_fps", str),
    ("video_display", str), ("auto_answer", bool), ("answer_delay", int),
    ("call_timeout", int), ("video_fullscreen", bool),
]


def export_settings(addon, quiet=True):
    """Copy Kodi settings into settings.json for the daemon.

    Kodi 有时会先在缓存里给出占位默认值（sip.example.com / 1001），
    这时不能把已经配置好的真实账号冲掉，所以对这两项做了保护。
    """
    prev = sipconf.load_settings()
    data = {}
    for key, kind in SETTING_KEYS:
        try:
            if kind is bool:
                value = bool(addon.getSettingBool(key))
            elif kind is int:
                value = int(addon.getSettingInt(key))
            else:
                value = (addon.getSettingString(key) or "").strip()
        except Exception:
            continue

        if key in ("sip_server", "sip_user") and value in ("sip.example.com", "1001"):
            value = prev.get(key) or value
        if key == "sip_password" and not value:
            value = prev.get(key) or ""
        data[key] = value

    sipconf.save_settings(data)
    if not quiet:
        xbmcgui.Dialog().notification("SIP", "设置已同步到守护进程",
                                      xbmcgui.NOTIFICATION_INFO, 2500)
    return data


class Softphone(object):

    def __init__(self, addon, addon_dir):
        self.addon = addon
        self.dir = addon_dir
        self.launcher = os.path.join(addon_dir, "scripts", "sipclientd.sh")
        self.bin = os.path.join(addon_dir, "bin", "baresip")
        self.share = os.path.join(addon_dir, "share")

    # ------------------------------------------------------------------ setup

    def unit_text(self):
        return (
            "[Unit]\n"
            "Description=SIP softphone daemon (baresip)\n"
            "After=network-online.target\n"
            "Wants=network-online.target\n"
            "StartLimitIntervalSec=0\n"
            "\n"
            "[Service]\n"
            "Type=simple\n"
            "ExecStart=/bin/sh %s\n"
            "Restart=always\n"
            "RestartSec=10\n"
            "\n"
            "[Install]\n"
            "WantedBy=multi-user.target\n" % self.launcher)

    def systemctl(self, *args):
        try:
            subprocess.run(["/usr/bin/systemctl"] + list(args),
                           timeout=30, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, check=False)
        except Exception:
            pass

    def install_service(self, restart=True):
        """(Re)write the systemd unit and make sure the daemon runs."""
        try:
            if not os.path.isdir(UNIT_DIR):
                os.makedirs(UNIT_DIR)
        except Exception:
            pass

        text = self.unit_text()
        old = ""
        try:
            with open(UNIT_PATH) as fh:
                old = fh.read()
        except Exception:
            pass

        if old != text:
            with open(UNIT_PATH, "w") as fh:
                fh.write(text)
            self.systemctl("daemon-reload")

        self.systemctl("enable", UNIT_NAME)

        if restart:
            self.systemctl("restart", UNIT_NAME)
        else:
            self.systemctl("start", UNIT_NAME)

    def service_active(self):
        try:
            out = subprocess.run(["/usr/bin/systemctl", "is-active",
                                  UNIT_NAME], capture_output=True, timeout=10)
            return (out.stdout or b"").strip() == b"active"
        except Exception:
            return False

    # ------------------------------------------------------------------ misc

    def diagnostics(self):
        lines = []
        lines.append("baresip  : %s (%s)" % (
            self.bin, "存在" if os.path.isfile(self.bin) else "缺失"))
        lines.append("守护进程 : %s (%s)" % (
            UNIT_NAME, "运行中" if self.service_active() else "未运行"))
        cams = sipconf.cameras()
        lines.append("摄像头   : %s" % (", ".join(cams) if cams else "未检测到"))
        for dev in ("/dev/fb0", "/dev/input/event0"):
            lines.append("%-9s: %s" % (dev, "存在" if os.path.exists(dev)
                                       else "不存在"))
        lines.append("配置目录 : %s" % sipconf.CFG_DIR)
        try:
            with open(sipconf.ACCOUNTS) as fh:
                acc = fh.read().strip()
            lines.append("账号行   : %s" % (acc.split(" ")[0] if acc else "-"))
        except Exception:
            lines.append("账号行   : 尚未生成")

        st = self._daemon_status()
        if st:
            lines.append("")
            lines.append("守护进程状态: %s" % json.dumps(st, ensure_ascii=False))

        xbmcgui.Dialog().textviewer("SIP 诊断", "\n".join(lines))

    def _daemon_status(self):
        from ui import daemon_request
        return daemon_request({"cmd": "status"}, timeout=2.0)

    def menu_calllog(self):
        try:
            with open(sipconf.CALLLOG) as fh:
                lines = fh.readlines()[-40:]
        except Exception:
            lines = []
        if not lines:
            xbmcgui.Dialog().notification("SIP", "暂无通话记录",
                                          xbmcgui.NOTIFICATION_INFO, 2500)
            return
        xbmcgui.Dialog().textviewer("通话记录", "".join(reversed(lines)))

    def menu_help(self):
        xbmcgui.Dialog().textviewer(
            "SIP 电话 v2",
            "结构：\n"
            "  常驻守护进程 sipclientd 一直保持注册，Kodi 只负责界面。\n\n"
            "用法：\n"
            "  1) 设置里填 SIP 服务器 / 用户名 / 密码，保存即生效。\n"
            "  2) 首页九宫格 = 常用成员，遥控选一格按 OK 立即拨出。\n"
            "  3) 有 USB 摄像头默认开视频 H.264；没摄像头自动走语音。\n"
            "  4) 看电视时来电：Kodi 自动让出屏幕，全屏显示来电，\n"
            "     5 秒后自动接听（设置里可改秒数或关闭）。\n"
            "  5) 通话中按遥控“返回”键挂断，Kodi 自动恢复。\n\n"
            "视频：远端画面铺满屏幕，本地画面由 UVC 摄像头采集，\n"
            "      H.264(libx264) 编码，默认 640x480@25 / 1.2Mbps。\n\n"
            "音频：ALSA default，跟随 CoreELEC 音频输出设置。")

    def run(self):
        sipconf.makedirs()
        export_settings(self.addon)

        if os.path.isfile(self.bin) and not self.service_active():
            self.install_service(restart=False)

        from ui import show_grid
        show_grid(self.addon, self.dir)