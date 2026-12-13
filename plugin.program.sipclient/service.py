# -*- coding: utf-8 -*-
"""常驻服务：
- 把插件设置同步到 sipclient.conf
- 来电弹全屏通话窗、短信顶端滚动
- 注册掉线提示
"""
import os
import queue
import sys
import time

import xbmc
import xbmcaddon
import xbmcgui

ADDON = xbmcaddon.Addon()
ADDON_DIR = ADDON.getAddonInfo("path")
sys.path.insert(0, os.path.join(ADDON_DIR, "resources", "lib"))

from ctl import EventWatcher, Ctl, CtlError  # noqa: E402
import callwin  # noqa: E402
import smsbar  # noqa: E402

CONF_DIR = "/storage/.config/sipclient"
CONF_FILE = os.path.join(CONF_DIR, "sipclient.conf")

BOOL_KEYS = ("video", "kodi_stop")
KEYS = ["server", "port", "transport", "user", "password", "sip_port",
        "rtp_port", "autoanswer_ms", "video", "audio_out", "audio_in", "kodi_stop"]
SETTINGS_XML = "/storage/.kodi/userdata/addon_data/plugin.program.sipclient/settings.xml"
SKIN_FONT_XML = "/storage/.kodi/addons/skin.confluence/1080p/Font.xml"

SIP_FONTS = """\t\t<font>
\t\t\t<name>siptiny</name>
\t\t\t<filename>arial.ttf</filename>
\t\t\t<size>30</size>
\t\t</font>
\t\t<font>
\t\t\t<name>siptext</name>
\t\t\t<filename>arial.ttf</filename>
\t\t\t<size>34</size>
\t\t</font>
\t\t<font>
\t\t\t<name>sipbtn</name>
\t\t\t<filename>arial.ttf</filename>
\t\t\t<size>48</size>
\t\t</font>
\t\t<font>
\t\t\t<name>sipmid</name>
\t\t\t<filename>arial.ttf</filename>
\t\t\t<size>64</size>
\t\t</font>
\t\t<font>
\t\t\t<name>sipbig</name>
\t\t\t<filename>arial.ttf</filename>
\t\t\t<size>96</size>
\t\t</font>
"""


def ensure_fonts():
    """把 sip* 字号注入当前皮肤字体表；皮肤里没有这几个名字时字号会整体回退。"""
    try:
        if not os.path.exists(SKIN_FONT_XML):
            return
        with open(SKIN_FONT_XML, "r", encoding="utf-8") as f:
            raw = f.read()
        if "sipbig" in raw:
            return
        i = raw.find("</fontset>")
        if i < 0:
            return
        out = raw[:i] + SIP_FONTS + raw[i:]
        with open(SKIN_FONT_XML, "w", encoding="utf-8") as f:
            f.write(out)
        xbmc.log("sip: injected sip fonts into skin, restart kodi to take effect", xbmc.LOGINFO)
    except Exception as e:
        xbmc.log("sip: ensure_fonts failed %s" % e, xbmc.LOGERROR)

q = queue.Queue()
last = {"registered": None}
cur_call = {"win": None}
CALL = {"closed_at": 0.0}   # 窗口关闭时刻；用于挡掉挂断瞬间残留的通话态事件
cur_sms = {"bar": None, "until": 0.0, "full": "", "t0": 0.0, "text": ""}
SMS_WIN = 61      # 单屏可容纳的全宽字符数
SMS_STEP = 0.16   # 每帧移动间隔（秒）


def notify(msg, t=4000):
    try:
        xbmcgui.Dialog().notification("SIP", msg, time=t)
    except Exception:
        pass


def read_conf():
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


def write_conf(conf):
    try:
        os.makedirs(CONF_DIR, exist_ok=True)
        with open(CONF_FILE, "w") as f:
            for k, v in conf.items():
                f.write("%s=%s\n" % (k, v))
        return True
    except Exception as e:
        xbmc.log("sip: write conf failed %s" % e, xbmc.LOGERROR)
        return False


def sync_settings():
    """插件设置为准；设置为空则用 conf 回填（首次安装不覆盖已有配置）"""
    conf = read_conf()
    changed = False
    for k in KEYS:
        try:
            if k in BOOL_KEYS:
                v = "1" if ADDON.getSettingBool(k) else "0"
                if v == "0" and conf.get(k, "") in ("1", "true", "yes"):
                    ADDON.setSettingBool(k, True)
                    v = "1"
            else:
                v = ADDON.getSetting(k)
                if v == "" and conf.get(k, "") != "":
                    ADDON.setSetting(k, conf[k])
                    continue
        except Exception:
            continue
        if v != conf.get(k):
            conf[k] = v
            changed = True
    return write_conf(conf) if changed else False


# ---------------- 窗口 ----------------
def open_call(peer, mode):
    if cur_call["win"] is not None:
        return
    try:
        win = callwin.CallWindow(callwin.XML, ADDON_DIR, "Default", "1080i",
                                 peer=peer, mode=mode)
    except Exception as e:
        xbmc.log("sip: callwin create error %s" % e, xbmc.LOGERROR)
        return
    cur_call["win"] = win
    _dbg("callwin open peer=%s mode=%s" % (peer, mode))
    mon = xbmc.Monitor()
    t0 = time.time()
    seen_busy = False
    idle_hits = 0
    last_probe = 0.0
    probe = Ctl()
    try:
        # 非模态显示 + 主线程轮询：关窗必须发生在主线程，子线程 close 不会生效
        win.show()
        while not win.want_close():
            if mon.waitForAbort(0.15):
                break
            # 第二道兜底：不依赖 callwin 里的轮询线程，主线程自己盯 daemon 状态
            now = time.time()
            if now - last_probe < 1.0:
                continue
            last_probe = now
            try:
                state = (probe.status().get("state") or "idle")
            except Exception:
                continue
            if state == "idle":
                if seen_busy:
                    idle_hits += 1
                    if idle_hits >= 3:
                        _dbg("callwin force close (main idle poll)")
                        break
                elif now - t0 > 40:
                    _dbg("callwin force close (never busy)")
                    break
            else:
                seen_busy = True
                idle_hits = 0
    except Exception as e:
        xbmc.log("sip: callwin error %s" % e, xbmc.LOGERROR)
    finally:
        try:
            probe.close()
        except Exception:
            pass
        try:
            win.close()
        except Exception:
            pass
        try:
            del win
        except Exception:
            pass
        cur_call["win"] = None
        CALL["closed_at"] = time.time()
        _dbg("callwin closed")


def _dbg(msg):
    try:
        import io, time as _t
        io.open("/storage/.config/sipclient/dbg.txt", "a", encoding="utf-8").write("%.1f %s\n" % (_t.time(), msg))
    except Exception:
        pass


def burn_sms():
    """阅后即焚：显示结束立刻抹掉原文，磁盘不留痕。"""
    text = cur_sms.get("text", "")
    cur_sms["text"] = ""
    if not text:
        return
    try:
        import io
        p = "/storage/.config/sipclient/msgs.jsonl"
        lines = io.open(p, encoding="utf-8", errors="ignore").read().splitlines()
        keep = [l for l in lines if l.strip() and text not in l]
        io.open(p, "w", encoding="utf-8").write("\n".join(keep) + ("\n" if keep else ""))
        try:
            io.open("/storage/.config/sipclient/sms_seen", "w").write("")
        except Exception:
            pass
    except Exception as e:
        xbmc.log("sip: burn error %s" % e, xbmc.LOGERROR)

def close_sms():
    bar = cur_sms["bar"]
    cur_sms["bar"] = None
    cur_sms["until"] = 0.0
    if bar is not None:
        try:
            bar.close()
        except Exception:
            pass
    burn_sms()


def show_sms(ev):
    _dbg("show_sms peer=" + str((ev or {}).get("peer", "?")))
    try:
        close_sms()
        peer = ev.get("peer", "")
        text = (ev.get("text", "") or "").replace("\n", " ")
        full = "  %s：%s  " % (peer, text)
        bar = smsbar.SmsBar(smsbar.XML, ADDON_DIR, "Default", "1080i",
                            text=full, secs=4)
        cur_sms["bar"] = bar
        cur_sms["full"] = full
        cur_sms["text"] = text
        cur_sms["t0"] = time.time()
        cur_sms["until"] = time.time() + max(12, len(full) * SMS_STEP + 8)
        bar.doModal()
        _dbg("doModal returned")
        close_sms()
    except Exception as e:
        xbmc.log("sip: smsbar error %s" % e, xbmc.LOGERROR)


def tick_sms():
    if cur_sms["bar"] is None:
        return
    if time.time() >= cur_sms["until"]:
        close_sms()


# ---------------- 崩溃兜底 watchdog ----------------
# daemon 在通话中被打断（崩溃/被杀）时，恢复信息已落盘 resume.json，
# 这里发现 daemon PID 变了就替它把播放恢复回来。
WD = {"pid": None, "last": 0.0}


def kodi_rpc(method, params):
    import json
    try:
        r = xbmc.executeJSONRPC(json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}))
        return json.loads(r) if r else {}
    except Exception as e:
        xbmc.log("sip: rpc %s error %s" % (method, e), xbmc.LOGERROR)
        return {}


def do_resume(item, pos):
    if "channelid" in item:
        r = kodi_rpc("Player.Open", {"item": {"channelid": item["channelid"]}})
        return "result" in r
    f = item.get("file", "")
    if not f:
        return False
    r = kodi_rpc("Player.Open", {"item": {"file": f}, "options": {"resume": True}})
    ok = "result" in r
    if not ok:
        r = kodi_rpc("Player.Open", {"item": {"file": f}})
        ok = "result" in r
    if ok and pos > 5.0:
        s = float(pos)
        v = {"hours": int(s // 3600), "minutes": int(s % 3600 // 60),
             "seconds": int(s % 60), "milliseconds": int((s - int(s)) * 1000)}
        for _ in range(3):
            time.sleep(1.2)
            kodi_rpc("Player.Seek", {"playerid": 1, "value": {"time": v}})
            break
    return ok


def watchdog_tick():
    now = time.time()
    if now - WD["last"] < 2.0:
        return
    WD["last"] = now
    pid = ""
    try:
        pid = os.popen("pidof sipclientd 2>/dev/null").read().strip().split()[0:1]
        pid = pid[0] if pid else ""
    except Exception:
        return
    prev = WD["pid"]
    WD["pid"] = pid
    if not pid or prev is None or pid == prev:
        return          # 首次、无进程、未重启：都不动
    xbmc.log("sip: watchdog daemon pid %s -> %s" % (prev, pid), xbmc.LOGINFO)
    p = "/storage/.config/sipclient/resume.json"
    if not os.path.exists(p):
        return
    try:
        import json
        with open(p, "r", encoding="utf-8") as f:
            d = json.load(f)
        if now - float(d.get("ts", 0)) > 900:
            os.remove(p)
            return
        time.sleep(1.5)
        ok = do_resume(d.get("item", {}) or {}, float(d.get("pos", 0) or 0))
        xbmc.log("sip: watchdog resume %s" % ("ok" if ok else "fail"), xbmc.LOGINFO)
        if ok:
            os.remove(p)
    except Exception as e:
        xbmc.log("sip: watchdog error %s" % e, xbmc.LOGERROR)


# ---------------- 事件 ----------------
def handle(ev):
    name = ev.get("event")
    if name == "reg":
        ok = bool(ev.get("registered"))
        if last["registered"] is not None and ok != last["registered"]:
            if ok:
                notify("SIP 已注册")
            else:
                notify("SIP 注册失败：%s" % (ev.get("reason") or ev.get("code") or ""), 6000)
        last["registered"] = ok
    elif name == "offline":
        last["registered"] = False
        notify("SIP 服务器断开，正在重连", 6000)
    elif name == "incoming":
        open_call(ev.get("peer", ""), "incoming")
    elif name == "call":
        st = ev.get("state")
        # 挂断后 daemon 仍可能再广播一次 dialing/incall，此处不设抑制会立刻重开
        # 一个永不关闭的"正在呼叫"窗口（实测 16:41:58 就是这样卡住的）。
        if st in ("dialing", "incall") and cur_call["win"] is None \
                and time.time() - CALL["closed_at"] > 4.0:
            open_call(ev.get("peer", ""), "outgoing")
    elif name == "sms":
        show_sms(ev)


if __name__ == "__main__":
    ensure_fonts()
    if sync_settings():
        xbmc.log("sip: settings changed at boot, restart daemon", xbmc.LOGINFO)
        os.system("systemctl restart sipclientd >/dev/null 2>&1")

    def _on_ev(ev):
        try:
            if ev.get("event") == "incoming" and cur_sms.get("bar") is not None:
                cur_sms["bar"].close()
                _dbg("sms closed for incoming")
        except Exception as _e:
            _dbg("sms close on incoming FAIL %s" % _e)
        q.put(ev)

    watcher = EventWatcher(_on_ev)
    watcher.start()

    # 自检：存在 testwin 文件时启动后弹一次通话窗，用于离线验证界面渲染
    if os.path.exists("/storage/.config/sipclient/testwin"):
        try:
            os.remove("/storage/.config/sipclient/testwin")
        except Exception:
            pass
        time.sleep(10)
        try:
            open_call("6003", "incoming")
        except Exception as e:
            xbmc.log("sip: testwin failed %s" % e, xbmc.LOGERROR)

    # 自检：存在 testsms 文件时弹一次短信条，用于离线验证滚动渲染
    if os.path.exists("/storage/.config/sipclient/testsms"):
        try:
            os.remove("/storage/.config/sipclient/testsms")
        except Exception:
            pass
        time.sleep(8)
        _txt = ("自检短信：顶部滚动测试 ABC 123 中文显示，后面继续补字数看看跑马灯能不能滚起来，"
                "一二三四五六七八九十，再补一句凑够长度验证连续滚动效果是否流畅稳定好")
        try:
            import io as _io
            _io.open("/storage/.config/sipclient/msgs.jsonl", "a", encoding="utf-8").write('{"dir":"in","peer":"6003","text":"%s","ts":%d}\n' % (_txt, int(time.time())))
        except Exception as _e:
            _dbg("seed msgs FAIL %s" % _e)
        _dbg("testsms seeded len=%d" % len(_txt))
        try:
            show_sms({"peer": "6003", "text": _txt})
            _dbg("testsms after show, text now=%d" % len(cur_sms.get("text", "")))
        except Exception as e:
            _dbg("testsms failed %s" % e)
    last_mtime = 0
    try:
        last_mtime = os.path.getmtime(SETTINGS_XML)
    except Exception:
        pass

    monitor = xbmc.Monitor()

    while not monitor.abortRequested():
        try:
            ev = q.get(timeout=0.05)
        except queue.Empty:
            ev = None
        if ev:
            try:
                handle(ev)
            except Exception as e:
                xbmc.log("sip: handle error %s" % e, xbmc.LOGERROR)
        # 短信条到期由主线程关闭，期间逐帧推进滚动
        if cur_sms["bar"] is not None:
            if time.time() > cur_sms["until"]:
                close_sms()
            else:
                tick_sms()
        # 设置变更 -> 同步到 conf 并重启守护进程
        try:
            m = os.path.getmtime(SETTINGS_XML)
            if m != last_mtime:
                last_mtime = m
                if sync_settings():
                    xbmc.log("sip: settings changed, restart daemon", xbmc.LOGINFO)
                    os.system("systemctl restart sipclientd >/dev/null 2>&1")
        except Exception:
            pass
        # daemon 崩溃兜底：PID 变化且留有 resume.json 就替它恢复
        try:
            watchdog_tick()
        except Exception as e:
            xbmc.log("sip: watchdog tick error %s" % e, xbmc.LOGERROR)
        if monitor.abortRequested():
            break
    watcher.stop()