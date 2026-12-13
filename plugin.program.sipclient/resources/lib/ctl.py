#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""sipclientd v3 控制通道客户端（unix socket，行协议 + JSON 应答）

命令: status / dial <num> / answer / hangup / dtmf <d> / sms_send <to> <text> / sms_list [n]
应答: 单行 JSON，至少含 ok 字段
事件: 单行 JSON，含 event 字段（reg / incoming / call / sms / sms_status / offline）
"""
import json
import os
import socket
import threading
import time

SOCK_PATH = "/storage/.config/sipclient/ctl.sock"


class CtlError(Exception):
    pass


class Ctl(object):
    def __init__(self, path=None):
        self.path = path or SOCK_PATH
        self.sock = None
        self.buf = b""
        self.lock = threading.Lock()

    # ---------- 连接 ----------
    def connect(self, timeout=2.0):
        with self.lock:
            if self.sock:
                return True
            if not os.path.exists(self.path):
                return False
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(timeout)
            try:
                s.connect(self.path)
            except OSError:
                s.close()
                return False
            # 连接成功后放宽读超时：dial 需要等 daemon 抢到声卡（最长约 8 秒）
            s.settimeout(25.0)
            self.sock = s
            self.buf = b""
            return True

    def close(self):
        with self.lock:
            if self.sock:
                try:
                    self.sock.close()
                except OSError:
                    pass
                self.sock = None

    # ---------- 请求 ----------
    def cmd(self, line):
        """发一条命令，读一行 JSON 应答。失败抛 CtlError。"""
        if not self.connect():
            raise CtlError("daemon not reachable")
        payload = (line.rstrip("\n") + "\n").encode("utf-8")
        with self.lock:
            try:
                self.sock.sendall(payload)
                # daemon 会向所有连接广播事件；应答可能排在事件后面，必须跳过 event 行
                while True:
                    while b"\n" not in self.buf:
                        chunk = self.sock.recv(65536)
                        if not chunk:
                            self.sock.close()
                            self.sock = None
                            raise CtlError("connection closed")
                        self.buf += chunk
                    raw, self.buf = self.buf.split(b"\n", 1)
                    try:
                        obj = json.loads(raw.decode("utf-8", "replace"))
                    except ValueError:
                        continue
                    if isinstance(obj, dict) and "event" in obj:
                        continue
                    return obj
            except OSError as e:
                try:
                    self.sock.close()
                except Exception:
                    pass
                self.sock = None
                raise CtlError(str(e))

    # ---------- 便捷方法 ----------
    def status(self):
        return self.cmd("status")

    def dial(self, number):
        return self.cmd("dial %s" % number)

    def answer(self):
        return self.cmd("answer")

    def hangup(self):
        return self.cmd("hangup")

    def dtmf(self, digits):
        return self.cmd("dtmf %s" % digits)

    def sms_send(self, to, text):
        # 单行协议：正文里的换行转义成 \n 字面量
        text = text.replace("\r", "").replace("\n", "\\n")
        return self.cmd("sms_send %s %s" % (to, text))

    def sms_list(self, n=30):
        r = self.cmd("sms_list %d" % n)
        return r.get("msgs", [])


class EventWatcher(threading.Thread):
    """长连接旁听事件（daemon 会往所有已连接客户端广播）。"""

    def __init__(self, callback, path=None, name="sip-events"):
        threading.Thread.__init__(self)
        self.daemon = True
        self.name = name
        self.path = path or SOCK_PATH
        self.callback = callback
        self._stop = threading.Event()

    def stop(self):
        self._stop.set()

    def run(self):
        while not self._stop.is_set():
            if not os.path.exists(self.path):
                time.sleep(2)
                continue
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(1.0)
                s.connect(self.path)
            except OSError:
                time.sleep(2)
                continue
            buf = b""
            while not self._stop.is_set():
                try:
                    chunk = s.recv(65536)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    if not raw.strip():
                        continue
                    try:
                        ev = json.loads(raw.decode("utf-8", "replace"))
                    except ValueError:
                        continue
                    if "event" in ev:
                        try:
                            self.callback(ev)
                        except Exception:
                            pass
            try:
                s.close()
            except OSError:
                pass
            time.sleep(1)


if __name__ == "__main__":
    import sys
    c = Ctl()
    print(json.dumps(c.cmd(" ".join(sys.argv[1:]) or "status"), ensure_ascii=False))