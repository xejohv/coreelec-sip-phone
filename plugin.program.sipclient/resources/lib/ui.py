# -*- coding: utf-8 -*-
"""九宫格拨号界面（SIP 客户端，配合 sipclientd v3 控制通道）"""
import json
import os

import xbmc
import xbmcgui
import xbmcaddon

from ctl import Ctl, CtlError

ADDON_PATH = xbmcaddon.Addon().getAddonInfo("path")
CONF_DIR = "/storage/.config/sipclient"
MEMBERS_FILE = os.path.join(CONF_DIR, "members.json")
CONF_FILE = os.path.join(CONF_DIR, "sipclient.conf")
XML_FILE = "script-sip-main.xml"

DEFAULT_MEMBERS = [
    {"name": "成员1", "num": "6003"},
    {"name": "成员2", "num": "6004"},
    {"name": "成员3", "num": "6005"},
    {"name": "成员4", "num": "6006"},
    {"name": "成员5", "num": "6007"},
    {"name": "成员6", "num": "6008"},
    {"name": "成员7", "num": "6009"},
    {"name": "成员8", "num": "6010"},
    {"name": "成员9", "num": "6011"},
]

CELL_BASE_ID = 1001
ID_STATUS = 1010
ID_SMS = 1011
ID_EDIT = 1012
ID_SETTINGS = 1013
ID_REFRESH = 1014


def loadMembers():
    saved = []
    try:
        with open(MEMBERS_FILE, "r") as f:
            saved = json.load(f)[:9]
    except Exception:
        saved = []
    try:
        addon = xbmcaddon.Addon()
    except Exception:
        addon = None
    out = []
    for i in range(9):
        name = ""
        num = ""
        if i < len(saved):
            name = str(saved[i].get("name") or "").strip()
            num = str(saved[i].get("num") or saved[i].get("number") or "").strip()
        cfg = ""
        if addon is not None:
            try:
                cfg = addon.getSetting("m%d" % (i + 1)).strip()
            except Exception:
                cfg = ""
        if cfg:
            num = cfg
        if not num:
            num = DEFAULT_MEMBERS[i]["num"]
        if not name or name == num or name.isdigit():
            name = "成员%d" % (i + 1)
        out.append({"name": name, "num": num})
    return out


def saveMembers(members):
    try:
        os.makedirs(CONF_DIR, exist_ok=True)
        with open(MEMBERS_FILE, "w") as f:
            json.dump(members[:9], f, ensure_ascii=False, indent=2)
        return True
    except Exception as e:
        xbmc.log("sip: save members failed %s" % e, xbmc.LOGERROR)
        return False


def readConf():
    conf = {}
    try:
        with open(CONF_FILE, "r") as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                conf[k.strip()] = v.strip()
    except Exception:
        pass
    return conf


def writeConf(conf):
    try:
        os.makedirs(CONF_DIR, exist_ok=True)
        with open(CONF_FILE, "w") as f:
            f.write("\n".join("%s=%s" % (k, v) for k, v in conf.items()) + "\n")
        return True
    except Exception as e:
        xbmc.log("sip: write conf failed %s" % e, xbmc.LOGERROR)
        return False


def notify(msg, t=3000):
    xbmcgui.Dialog().notification("SIP", msg, time=t)


class GridWindow(xbmcgui.WindowXMLDialog):
    """3x3 成员格子：遥控选中即拨号"""

    def onInit(self):
        self.members = loadMembers()
        for i in range(9):
            m = self.members[i]
            name = m["name"] or ("成员%d" % (i + 1))
            num = m["num"] or ""
            self.setText(1101 + i, name)
            self.setText(1201 + i, num)
            self.setText(1301 + i, name + "\n" + num)
        self.updateStatus()
        try:
            self.setFocusId(CELL_BASE_ID)
        except Exception:
            pass

    # ---------- 状态 ----------
    def updateStatus(self):
        try:
            st = Ctl().status()
        except CtlError as e:
            self.setText(ID_STATUS, "守护进程未运行或不可达：%s" % e)
            return
        if st.get("registered"):
            txt = "已注册 · %s@%s · %s" % (st.get("user"), st.get("server"),
                                         "摄像头已连接" if st.get("camera") else "无摄像头（语音）")
        else:
            txt = "未注册 · %s" % (st.get("reg_reason") or "未知")
        if st.get("state") and st["state"] != "idle":
            txt += " · 通话中 %s" % st.get("peer", "")
        self.setText(ID_STATUS, txt)

    def setText(self, cid, text):
        try:
            self.getControl(cid).setLabel(text)
        except Exception:
            pass

    # ---------- 交互 ----------
    def onControl(self, control):
        try:
            self.activate(control.getId())
        except Exception:
            pass

    def activate(self, cid):
        if CELL_BASE_ID <= cid < CELL_BASE_ID + 9:
            self.doDial(self.members[cid - CELL_BASE_ID])


    def doDial(self, m):
        num = m.get("num")
        if not num:
            return
        try:
            r = Ctl().dial(num)
        except CtlError as e:
            notify("拨号失败：%s" % e, 4000)
            return
        if r.get("ok"):
            self.close()
            notify("呼叫 %s %s" % (m.get("name", ""), num), 2500)
            return
        notify("拨号被拒（可能正在通话）", 3000)
        self.updateStatus()

    def doSms(self):
        try:
            msgs = Ctl().sms_list(40)
        except CtlError:
            msgs = []
        items = ["[新建短信]"]
        for msg in reversed(msgs[-40:]):
            peer = msg.get("peer", "")
            text = (msg.get("text", "") or "").replace("\n", " ")
            arrow = "->" if msg.get("dir") == "out" else "<-"
            items.append("%s %s  %s" % (arrow, peer, text[:60]))
        idx = xbmcgui.Dialog().select("短信", items)
        if idx < 0:
            return
        if idx == 0:
            self.composeSms()
        else:
            msg = list(reversed(msgs[-40:]))[idx - 1]
            xbmcgui.Dialog().textviewer(
                "%s %s" % ("发给" if msg.get("dir") == "out" else "来自", msg.get("peer", "")),
                msg.get("text", ""))

    def composeSms(self):
        names = ["%s %s" % (m["name"], m["num"]) for m in self.members]
        i = xbmcgui.Dialog().select("发给谁", names + ["手动输入号码"])
        if i < 0:
            return
        if i == len(names):
            to = xbmcgui.Dialog().input("号码", type=xbmcgui.INPUT_NUMERIC)
            if not to:
                return
        else:
            to = self.members[i]["num"]
        text = xbmcgui.Dialog().input("短信内容（仅纯文本）")
        if not text:
            return
        try:
            r = Ctl().sms_send(to, text)
        except CtlError as e:
            notify("发送失败：%s" % e, 4000)
            return
        notify("已发送" if r.get("ok") else "发送失败", 2500)

    def doEdit(self):
        names = ["%d. %s %s" % (i + 1, m["name"], m["num"]) for i, m in enumerate(self.members)]
        i = xbmcgui.Dialog().select("选择要修改的格子", names)
        if i < 0:
            return
        m = self.members[i]
        name = xbmcgui.Dialog().input("名称", defaultt=m["name"])
        if name is None:
            return
        num = xbmcgui.Dialog().input("号码", defaultt=m["num"], type=xbmcgui.INPUT_NUMERIC)
        if num is None:
            return
        m["name"], m["num"] = name, num
        if saveMembers(self.members):
            for i in range(9):
                mm = self.members[i]
                self.setText(CELL_BASE_ID + i, "%s\n%s" % (mm["name"] or "成员%d" % (i + 1), mm["num"]))
            notify("成员已保存", 2000)

    def doSettings(self):
        """设置统一下沉到 Kodi 插件设置，改完由 service.py 同步并重启守护进程"""
        xbmc.executebuiltin("Addon.OpenSettings(plugin.program.sipclient)")

    def onAction(self, action):
        aid = action.getId()
        if aid in (xbmcgui.ACTION_PREVIOUS_MENU, xbmcgui.ACTION_NAV_BACK):
            self.close()
        elif aid == xbmcgui.ACTION_SELECT_ITEM:
            try:
                self.activate(self.getFocusId())
            except Exception:
                pass
        elif aid == xbmcgui.ACTION_CONTEXT_MENU:
            self.doSettings()
