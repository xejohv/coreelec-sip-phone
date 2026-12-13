# -*- coding: utf-8 -*-
"""全屏通话窗口：来电 / 拨出 / 通话中（Kodi 常驻，覆盖电视画面）"""
import json
import os
import threading
import time

import xbmc
import xbmcgui
import xbmcaddon

from ctl import Ctl, CtlError

CONF_DIR = "/storage/.config/sipclient"
MEMBERS = os.path.join(CONF_DIR, "members.json")
CONF = os.path.join(CONF_DIR, "sipclient.conf")

XML = "script-sip-call.xml"


DEFAULTS = ["6003", "6004", "6005", "6006", "6007", "6008", "6009", "6010", "6011"]


def peer_name(num):
    n = str(num or "").strip()
    if not n:
        return ""
    for i in range(9):
        cfg = ""
        try:
            cfg = xbmcaddon.Addon().getSetting("m%d" % (i + 1)).strip()
        except Exception:
            cfg = ""
        if (cfg or DEFAULTS[i]) == n:
            return "成员%d" % (i + 1)
    return ""


def auto_answer_ms():
    try:
        with open(CONF, "r") as f:
            for line in f:
                if line.startswith("autoanswer_ms="):
                    return int(line.split("=", 1)[1].strip() or 5000)
    except Exception:
        pass
    return 5000


class CallWindow(xbmcgui.WindowXMLDialog):

    def __init__(self, *args, **kwargs):
        self.peer = kwargs.pop("peer", "")
        self.mode = kwargs.pop("mode", "incoming")
        super().__init__(*args, **kwargs)
        self._stop = False
        self._t0 = time.time()
        self._aa = auto_answer_ms() / 1000.0

    def onInit(self):
        self.setProperty("sip_peer_num", self.peer)
        self.setProperty("sip_peer_name", peer_name(self.peer))
        self.setProperty("sip_call_status", "来电" if self.mode == "incoming" else "正在呼叫")
        self.setProperty("sip_timer", "")
        self.setProperty("sip_hint", "")
        self.setProperty("sip_show_answer", "1" if self.mode == "incoming" else "0")
        self.setProperty("sip_video", "0")
        try:
            self.setFocusId(2010 if self.mode == "incoming" else 2013)
        except Exception:
            pass
        threading.Thread(target=self._poll, daemon=True).start()

    def want_close(self):
        """主线程轮询用：轮询线程只置标志，关窗一律由主线程执行。"""
        return self._stop

    def _shutdown(self):
        self._stop = True

    # ---------- 状态轮询（只写 property，渲染交给 Kodi） ----------
    def _poll(self):
        seen_active = self.mode != "incoming"   # 来电窗口一开就算有效，避免刚弹出时的 idle 误判
        idle_n = 0
        t_open = time.time()
        mon = xbmc.Monitor()
        c = Ctl()
        while not self._stop:
            if mon.abortRequested():
                break
            try:
                st = c.status()
            except Exception:
                self.setProperty("sip_hint", "守护进程不可达")
                time.sleep(1.0)
                continue
            state = st.get("state") or "idle"
            peer = st.get("peer") or self.peer
            if peer and peer != self.peer:
                self.peer = peer
                self.setProperty("sip_peer_num", peer)
                self.setProperty("sip_peer_name", peer_name(peer))
            if state == "idle":
                idle_n += 1
                # 见过通话态之后连续 3 次 idle 才认为已挂断；没进过通话态则最多等 40s
                if seen_active and idle_n >= 3:
                    self._stop = True
                    break
                if not seen_active and time.time() - t_open > 40:
                    self._stop = True
                    break
                time.sleep(0.4)
                continue
            seen_active = True
            idle_n = 0
            if state == "ringing":
                left = int(self._aa - (time.time() - self._t0))
                if left < 0:
                    left = 0
                self.setProperty("sip_call_status", "来电")
                self.setProperty("sip_hint", "%d 秒后自动接听" % left if left > 0 else "正在接听…")
            elif state == "dialing":
                self.setProperty("sip_call_status", "正在呼叫")
                self.setProperty("sip_hint", "等待对方接听…")
            elif state == "incall":
                dur = int(st.get("dur") or 0)
                if self.getProperty("sip_show_answer") == "1":
                    self.setProperty("sip_show_answer", "0")
                    try:
                        self.setFocusId(2013)
                    except Exception:
                        pass
                self.setProperty("sip_call_status", "通话中")
                self.setProperty("sip_timer", "%02d:%02d" % (dur // 60, dur % 60))
                vp = int(st.get("videopeer") or 0)
                vplay = int(st.get("vplaying") or 0)
                self.setProperty("sip_hint", "视频通话" if vp else "语音通话")
                isvid = "1" if vplay else "0"
                if self.getProperty("sip_video") != isvid:
                    self.setProperty("sip_video", isvid)
                    try:
                        self.setFocusId(2012 if vplay else 2013)
                    except Exception:
                        pass
            time.sleep(0.4)
        try:
            c.close()
        except Exception:
            pass
        # 注意：这里绝不直接 self.close()。跨线程关 WindowXMLDialog 在 Kodi 里
        # 不会唤醒主线程的窗口消息泵，窗口会永久悬挂。关闭由 service 主线程做。

    # ---------- 交互 ----------
    def _hangup(self):
        try:
            Ctl().hangup()
        except Exception:
            pass
        self._stop = True
        try:
            self.close()
        except Exception:
            pass

    def _answer(self):
        try:
            Ctl().answer()
        except CtlError:
            pass
        self.setProperty("sip_call_status", "接听中")
        self.setProperty("sip_hint", "")

    def activate(self, cid):
        if cid == 2010:
            self._answer()
        elif cid in (2011, 2012, 2013):
            self._hangup()

    def onAction(self, action):
        aid = action.getId()
        if aid in (xbmcgui.ACTION_PREVIOUS_MENU, xbmcgui.ACTION_NAV_BACK):
            self._hangup()
        elif aid == xbmcgui.ACTION_SELECT_ITEM:
            try:
                self.activate(self.getFocusId())
            except Exception:
                pass