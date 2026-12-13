#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""盒子端自测：注册状态 + 拨 600 回声测试 + 挂断
用法: python3 selftest.py [被叫号，默认 600]
"""
import json
import subprocess
import sys
import time

sys.path.insert(0, "/storage/.kodi/addons/plugin.program.sipclient/resources/lib")
try:
    from ctl import Ctl, CtlError
except ImportError:
    sys.path.insert(0, "/storage")
    from ctl import Ctl, CtlError


def show(tag, obj):
    print("[%s] %s" % (tag, json.dumps(obj, ensure_ascii=False)))


def main():
    num = sys.argv[1] if len(sys.argv) > 1 else "600"
    c = Ctl()
    for i in range(10):
        try:
            st = c.status()
            if st.get("registered"):
                break
        except CtlError as e:
            print("ctl: %s" % e)
        time.sleep(1)
    show("status", c.status())

    print("dial %s ..." % num)
    show("dial", c.dial(num))
    for i in range(12):
        time.sleep(1)
        st = c.status()
        show("t+%ds" % (i + 1), {k: st.get(k) for k in ("state", "peer", "dur", "camera")})
        if st.get("state") == "incall":
            break
    print("挂断")
    show("hangup", c.hangup())
    time.sleep(2)
    show("after", c.status())


if __name__ == "__main__":
    main()