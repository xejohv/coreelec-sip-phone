# -*- coding: utf-8 -*-
"""短信条：屏幕顶端横向滚动，不打断播放。"""
import io
import threading
import time
import xbmcgui

XML = "script-sip-sms.xml"
TXT_ID = 11
SMS_WIN = 61
SMS_STEP = 0.22


def dbg(msg):
    try:
        io.open("/storage/.config/sipclient/dbg.txt", "a", encoding="utf-8").write("%.1f smsbar %s\n" % (time.time(), msg))
    except Exception:
        pass


class SmsBar(xbmcgui.WindowXMLDialog):

    def __init__(self, *args, **kwargs):
        self.full = kwargs.pop("text", "") or ""
        self.secs = kwargs.pop("secs", 8)
        dbg("init len=%d" % len(self.full))
        super().__init__(*args, **kwargs)

    def onInit(self):
        dbg("onInit len=%d" % len(self.full))
        self.set_text(self.full[:SMS_WIN])
        th = threading.Thread(target=self._roll)
        th.daemon = True
        th.start()

    def set_text(self, t):
        self.setProperty("sip_sms_text", t)
        try:
            self.getControl(TXT_ID).setLabel(t)
        except Exception as e:
            dbg("label FAIL %s" % e)

    def _roll(self):
        time.sleep(1.0)
        full = self.full
        span = len(full) - SMS_WIN
        limit = time.time() + 12
        if span > 0:
            idx = 0
            while idx <= span and time.time() < limit:
                self.set_text(full[idx:idx + SMS_WIN])
                idx += 1
                time.sleep(SMS_STEP)
        time.sleep(self.secs)
        try:
            self.close()
            dbg("closed")
        except Exception as e:
            dbg("close FAIL %s" % e)