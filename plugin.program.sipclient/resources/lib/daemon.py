#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""sipclientd - resident SIP registration daemon for CoreELEC / Amlogic-ng.

Why a daemon:

Kodi owns the framebuffer, the GPU and ALSA, so an add-on script cannot keep a
SIP registration alive nor receive calls.  This daemon runs baresip as a
long-lived child process, keeps it registered, watches the ctrl_tcp event
stream and, when a call arrives, hands the screen and sound card over to
baresip (``systemctl stop kodi``) before the 5 s auto-answer fires.

Layout on the device:

  /storage/.config/sipclient/config          baresip config (generated)
  /storage/.config/sipclient/accounts        baresip account  (generated)
  /storage/.config/sipclient/settings.json   written by the Kodi add-on
  /storage/.config/sipclient/members.json    nine speed-dial slots
  /storage/.config/sipclient/overlay.txt     status text painted by fbdev.so
  /storage/.config/sipclient/ctl.sock        unix socket used by the add-on
  /storage/.config/sipclient/daemon.log      baresip + daemon log
"""

import errno
import json
import os
import queue
import select
import socket
import struct
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import sipconf                                      # noqa: E402
import sipmsg                                       # noqa: E402

CTRL_HOST = "127.0.0.1"
CTRL_PORT = 4444
KODI_STOP_MARK = "/run/sipclient-kodi-stopped"

KEY_OK = {28, 352, 164}            # ENTER, BTN_A/OK, PLAYPAUSE
KEY_BACK = {158, 1, 172, 174}      # BACK, ESC, HOMEPAGE, EXIT


def log(msg):
    line = "%s %s" % (time.strftime("%Y-%m-%d %H:%M:%S"), msg)
    try:
        with open(sipconf.DAEMON_LOG, "a") as fh:
            fh.write(line + "\n")
    except Exception:
        pass
    sys.stdout.write(line + "\n")
    sys.stdout.flush()


# --------------------------------------------------------------------- netstring

def ns_encode(payload):
    if isinstance(payload, str):
        payload = payload.encode("utf-8")
    return str(len(payload)).encode() + b":" + payload + b","


class NetstringParser(object):
    def __init__(self):
        self.buf = b""

    def feed(self, data):
        self.buf += data
        out = []
        while True:
            idx = self.buf.find(b":")
            if idx < 0:
                return out
            try:
                length = int(self.buf[:idx])
            except ValueError:
                self.buf = self.buf[idx + 1:]
                continue
            if len(self.buf) < idx + 1 + length + 1:
                return out
            body = self.buf[idx + 1:idx + 1 + length]
            self.buf = self.buf[idx + 1 + length + 1:]
            out.append(body)


# --------------------------------------------------------------------- daemon

class Daemon(object):

    def __init__(self, addon_dir):
        self.dir = addon_dir
        self.bin = os.path.join(addon_dir, "bin", "baresip")
        self.share = os.path.join(addon_dir, "share")

        self.lock = threading.RLock()
        self.proc = None
        self.state = "idle"           # idle | dialing | ringing | incall
        self.peer = ""
        self.registered = False
        self.kodi_stopped = os.path.exists(KODI_STOP_MARK)
        self.running = True
        self.ctrl_sock = None
        self.responses = queue.Queue()
        self.camera = None
        self.config_src = None
        self.camera_lost = False

    # ------------------------------------------------------------ baresip

    def _settings(self):
        return sipconf.load_settings()

    def write_config(self):
        s = self._settings()
        src = sipconf.resolve_video_source(s)
        self.camera = src
        cfg, acc = sipconf.write_config(s, self.share)
        self.config_src = src
        log("config written (video source: %s)" % (src or "none/recvonly"))
        return cfg, acc

    def start_baresip(self):
        if self.proc and self.proc.poll() is None:
            return
        if not os.path.isfile(self.bin):
            log("baresip missing: %s" % self.bin)
            return

        self.write_config()

        env = dict(os.environ)
        env["SIPCLIENT_OVERLAY"] = sipconf.OVERLAY
        env["BARESIP_OVERLAY"] = sipconf.OVERLAY

        logfh = open(sipconf.DAEMON_LOG, "a")
        try:
            self.proc = subprocess.Popen(
                [self.bin, "-f", sipconf.CFG_DIR, "-p", self.share],
                stdin=subprocess.DEVNULL,
                stdout=logfh,
                stderr=subprocess.STDOUT,
                cwd=sipconf.CFG_DIR,
                env=env,
                close_fds=True)
        except Exception as exc:
            log("failed to start baresip: %s" % exc)
            self.proc = None
            return
        log("baresip started pid=%d" % self.proc.pid)

    def restart_baresip(self):
        proc = self.proc
        self.proc = None
        if proc and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
        self.start_baresip()

    def supervise(self):
        while self.running:
            time.sleep(3)
            if self.proc is None or self.proc.poll() is not None:
                log("baresip not running, restarting")
                time.sleep(2)
                self.start_baresip()
                continue

            # USB 摄像头热插拔：空闲时来源变了就重启 baresip，
            # 这样插上摄像头后接进来的视频电话也能自动带画面
            try:
                with self.lock:
                    idle = self.state == "idle"
                    peer = self.peer
                if idle:
                    self.camera_lost = False
                    want = sipconf.resolve_video_source(self._settings())
                    if want != self.config_src:
                        log("video source changed (%s -> %s), restarting"
                            % (self.config_src, want))
                        self.restart_baresip()
                        time.sleep(1.0)
                elif self.config_src and not self.camera_lost:
                    # 通话中摄像头被拔掉：绝不重启 baresip（会掐断通话），
                    # 只把画面标成“仅语音”，音频继续走
                    if not sipconf.cameras():
                        self.camera_lost = True
                        log("camera lost during call, staying on audio")
                        sipconf.write_overlay(["通话中  %s" % (peer or ""),
                                               "摄像头已断开  仅语音"])
            except Exception as exc:
                log("hotplug check failed: %s" % exc)

    # ------------------------------------------------------------ ctrl_tcp

    def _connect(self):
        sock = socket.create_connection((CTRL_HOST, CTRL_PORT), timeout=5)
        sock.settimeout(None)
        self.ctrl_sock = sock
        return sock

    def ctrl_loop(self):
        parser = NetstringParser()
        while self.running:
            sock = self.ctrl_sock
            if sock is None:
                try:
                    sock = self._connect()
                    log("ctrl_tcp connected")
                    threading.Thread(target=self._refresh_reginfo,
                                     daemon=True).start()
                except Exception:
                    time.sleep(2)
                    continue
            try:
                data = sock.recv(4096)
            except Exception:
                data = b""
            if not data:
                log("ctrl_tcp disconnected")
                try:
                    sock.close()
                except Exception:
                    pass
                self.ctrl_sock = None
                time.sleep(2)
                continue
            for body in parser.feed(data):
                try:
                    msg = json.loads(body.decode("utf-8", "replace"))
                except Exception:
                    continue
                self._dispatch(msg)

    def _dispatch(self, msg):
        if msg.get("response"):
            self.responses.put(msg)
            return
        if not msg.get("event"):
            return

        cls = msg.get("class") or ""
        typ = (msg.get("type") or "").upper()
        peer = msg.get("peeruri") or msg.get("param") or ""
        peer = peer.strip('"')

        log("event %s/%s peer=%s dir=%s" % (cls, typ, peer, msg.get("direction")))

        if cls == "call":
            self._on_call_event(typ, peer, msg)
        elif cls in ("registration", "register"):
            self.registered = typ in ("REGISTER_OK", "REGISTERED")
        elif typ in ("REGISTER_OK", "REGISTER_FAIL"):
            self.registered = typ == "REGISTER_OK"

    def _pretty_peer(self, peer):
        p = peer.replace("sip:", "").replace("sips:", "")
        p = p.split("@")[0] if "@" in p else p
        return p.strip('"')

    def _on_call_event(self, typ, peer, msg):
        who = self._pretty_peer(peer)

        if typ in ("CALL_INCOMING",):
            with self.lock:
                self.state = "ringing"
                self.peer = who
            delay = int(self._settings().get("answer_delay") or 5)
            auto = self._settings().get("auto_answer", True)
            self.kodi_stop()
            if auto:
                sipconf.write_overlay(["来电  %s" % who,
                                       "%d 秒后自动接听" % delay,
                                       "OK 立即接听 / 返回 拒接"])
            else:
                sipconf.write_overlay(["来电  %s" % who,
                                       "OK 接听 / 返回 拒接"])
            threading.Thread(target=self._countdown, args=(who, delay, auto),
                             daemon=True).start()

        elif typ in ("CALL_RINGING", "CALL_OUTGOING"):
            with self.lock:
                if self.state == "idle":
                    self.state = "dialing"
                self.peer = who or self.peer
            sipconf.write_overlay(["正在呼叫  %s" % (who or self.peer),
                                   "返回 取消"])

        elif typ in ("CALL_ESTABLISHED", "CALL_ACCEPTED"):
            with self.lock:
                self.state = "incall"
                self.peer = who or self.peer
            sipconf.write_overlay(["通话中  %s" % self.peer,
                                   "返回键 挂断"])

        elif typ in ("CALL_CLOSED", "CALL_LOCAL_CLOSED", "CALL_CLOSING",
                     "CALL_FAILED"):
            with self.lock:
                was = self.state
                self.state = "idle"
                who2 = self.peer
                self.peer = ""
            sipconf.clear_overlay()
            if was != "idle":
                try:
                    sipconf.log_call(who2, typ)
                except Exception:
                    pass
            self.kodi_start()

    def _countdown(self, who, delay, auto):
        if not auto:
            return
        left = delay
        while left > 1 and self.running:
            time.sleep(1)
            left -= 1
            with self.lock:
                if self.state != "ringing":
                    return
            sipconf.write_overlay(["来电  %s" % who,
                                   "%d 秒后自动接听" % left])

    def _refresh_reginfo(self):
        """启动后主动问一次注册状态，避免等下一个 120s REGISTER 周期。"""
        for _ in range(25):
            time.sleep(1)
            if not self.running:
                return
            try:
                resp = self.ctrl_cmd("reginfo", "", timeout=5.0)
            except Exception:
                continue
            data = resp.get("data") or ""
            if "OK" in data:
                self.registered = True
                log("registration confirmed via reginfo")
                return
            if "FAIL" in data or "not registered" in data:
                log("registration not ok: %s" % data.strip()[:120])
                return

    def ctrl_cmd(self, command, params="", timeout=6.0):
        sock = self.ctrl_sock
        if sock is None:
            raise IOError("ctrl_tcp not connected")

        token = "%d" % int(time.time() * 1000)
        payload = {"command": command, "params": params, "token": token}
        with self.lock:
            sock.sendall(ns_encode(json.dumps(payload)))

        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                resp = self.responses.get(timeout=max(0.1, deadline - time.time()))
            except queue.Empty:
                break
            if str(resp.get("token")) == token:
                return resp
            self.responses.put(resp)
            time.sleep(0.01)
        raise IOError("no response for %s" % command)

    # ------------------------------------------------------------ kodi

    def _systemctl(self, *args):
        try:
            subprocess.run(["/usr/bin/systemctl"] + list(args),
                           timeout=25, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, check=False)
        except Exception as exc:
            log("systemctl %s failed: %s" % (" ".join(args), exc))

    def kodi_stop(self):
        with self.lock:
            if self.kodi_stopped:
                return
            self.kodi_stopped = True
        log("stopping kodi to take over the display")
        try:
            open(KODI_STOP_MARK, "w").close()
        except Exception:
            pass
        self._systemctl("stop", "kodi")
        # 把虚拟终端切到 1，避免 Kodi 退出后留下空白/异位的控制台画面
        try:
            subprocess.run(["/bin/sh", "-c",
                            "command -v chvt >/dev/null && chvt 1"],
                           timeout=5, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, check=False)
        except Exception:
            pass

    def kodi_start(self):
        with self.lock:
            was = self.kodi_stopped
            self.kodi_stopped = False
        try:
            os.remove(KODI_STOP_MARK)
        except Exception:
            pass
        if was:
            log("starting kodi again")
            self._systemctl("start", "kodi")

    def _wait_kodi_gone(self, timeout=8.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                out = subprocess.run(["/usr/bin/pgrep", "-x", "kodi"],
                                     capture_output=True, timeout=5)
                if out.returncode != 0:
                    return True
            except Exception:
                return True
            time.sleep(0.3)
        return False

    # ------------------------------------------------------------ actions

    def ensure_running(self):
        if self.proc is None or self.proc.poll() is not None:
            self.start_baresip()
            time.sleep(1.5)

    def dial(self, number, video=True):
        s = self._settings()
        if not (s.get("sip_server") and s.get("sip_user")):
            return {"ok": False, "error": "SIP 账号未配置"}

        with self.lock:
            if self.state != "idle":
                return {"ok": False, "error": "已有通话"}

        num = (number or "").strip()
        if not num:
            return {"ok": False, "error": "号码为空"}
        if num.lower().startswith("sip:"):
            uri = num
        elif "@" in num:
            uri = "sip:%s" % num
        else:
            uri = "sip:%s@%s" % (num, s.get("sip_server"))

        self.ensure_running()
        self.kodi_stop()
        self._wait_kodi_gone()

        # 摄像头热插拔：配置里的 video_source 与当前设备不一致就重启 baresip
        want = sipconf.resolve_video_source(s) if video else None
        if want != self.config_src:
            self.restart_baresip()
            time.sleep(2.0)

        with self.lock:
            self.state = "dialing"
            self.peer = num
        sipconf.write_overlay(["正在呼叫  %s" % num, "返回 取消"])

        try:
            # baresip 的 /dial 参数格式为 "<uri> [ua_index]"，把 UA 显式钉到 0
            self.ctrl_cmd("dial", "%s 0" % uri)
        except Exception as exc:
            log("dial failed: %s" % exc)
            with self.lock:
                self.state = "idle"
                self.peer = ""
            sipconf.clear_overlay()
            self.kodi_start()
            return {"ok": False, "error": str(exc)}

        try:
            sipconf.log_call(num, "dial")
        except Exception:
            pass
        return {"ok": True, "uri": uri, "video": bool(want)}

    def hangup(self):
        try:
            self.ctrl_cmd("hangup", "")
        except Exception as exc:
            log("hangup failed: %s" % exc)
            return {"ok": False, "error": str(exc)}
        return {"ok": True}

    def accept(self):
        try:
            self.ctrl_cmd("accept", "")
        except Exception as exc:
            return {"ok": False, "error": str(exc)}
        return {"ok": True}

    def sms_send(self, to, text, files):
        """发一条 SIP 短信；files 非空时走 multipart/mixed 带附件。"""
        try:
            res = sipmsg.MessageSender(self._settings()).send(
                to, text, [f for f in files if f])
        except Exception as exc:
            log("sms send error: %s" % exc)
            return {"ok": False, "error": str(exc)}
        if res.get("ok"):
            log("sms sent to %s (%d attachment(s))" % (to, len(files)))
        else:
            log("sms to %s failed: %s" % (to, res.get("error")))
        return res

    def status(self):
        with self.lock:
            state = {"state": self.state, "peer": self.peer,
                     "registered": self.registered,
                     "kodi_stopped": self.kodi_stopped,
                     "camera": self.camera,
                     "camera_lost": self.camera_lost,
                     "baresip": bool(self.proc and self.proc.poll() is None),
                     "ctrl": self.ctrl_sock is not None}
        state["ok"] = True
        return state

    # ------------------------------------------------------------ unix socket

    def serve_ctl(self):
        try:
            if os.path.exists(sipconf.CTL_SOCK):
                os.remove(sipconf.CTL_SOCK)
        except Exception:
            pass
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(sipconf.CTL_SOCK)
        os.chmod(sipconf.CTL_SOCK, 0o600)
        srv.listen(8)
        srv.settimeout(1.0)
        log("control socket ready: %s" % sipconf.CTL_SOCK)

        while self.running:
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except Exception:
                break
            threading.Thread(target=self._handle_ctl, args=(conn,),
                             daemon=True).start()

    def _handle_ctl(self, conn):
        try:
            conn.settimeout(10)
            data = b""
            while b"\n" not in data and len(data) < 65536:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                data += chunk
            if not data:
                return
            try:
                req = json.loads(data.decode("utf-8").strip() or "{}")
            except Exception:
                conn.sendall(b'{"ok":false,"error":"bad json"}\n')
                return

            cmd = (req.get("cmd") or "").lower()
            if cmd == "dial":
                res = self.dial(req.get("number", ""),
                                req.get("video", True))
            elif cmd == "hangup":
                res = self.hangup()
            elif cmd == "accept":
                res = self.accept()
            elif cmd == "reload":
                self.write_config()
                self.restart_baresip()
                res = {"ok": True}
            elif cmd == "status" or cmd == "ping":
                res = self.status()
            elif cmd == "sms_send":
                res = self.sms_send(req.get("to", ""), req.get("text", ""),
                                    req.get("files") or [])
            elif cmd == "sms_list":
                res = {"ok": True, "messages": sipmsg.list_messages(50)}
            elif cmd == "quit":
                res = {"ok": True}
                self.running = False
            else:
                res = {"ok": False, "error": "unknown cmd"}
            conn.sendall((json.dumps(res, ensure_ascii=False) + "\n")
                         .encode("utf-8"))
        except Exception as exc:
            log("ctl error: %s" % exc)
        finally:
            try:
                conn.close()
            except Exception:
                pass

    # ------------------------------------------------------------ input

    @staticmethod
    def _pick_input():
        """Prefer a keyboard/remote event device."""
        try:
            with open("/proc/bus/input/devices") as fh:
                blocks = fh.read().split("\n\n")
        except Exception:
            blocks = []

        fallback = None
        for block in blocks:
            name = ""
            handlers = ""
            for line in block.splitlines():
                if line.startswith("N: Name="):
                    name = line[8:].strip('"')
                elif line.startswith("H: Handlers="):
                    handlers = line[12:]
            m = None
            for tok in handlers.split():
                if tok.startswith("event"):
                    m = "/dev/input/" + tok
            if not m:
                continue
            if "kbd" in handlers or "Keyboard" in name or "keyboard" in name:
                return m
            if fallback is None and "mouse" not in name.lower():
                fallback = m
        return fallback or "/dev/input/event0"

    def input_loop(self):
        path = self._pick_input()
        log("watching input device %s" % path)
        fmt = "llHHi" if struct.calcsize("l") == 8 else "iiHHi"
        size = struct.calcsize(fmt)

        while self.running:
            try:
                fd = os.open(path, os.O_RDONLY)
            except Exception:
                time.sleep(5)
                continue
            try:
                while self.running:
                    rlist, _, _ = select.select([fd], [], [], 1.0)
                    if not rlist:
                        continue
                    raw = os.read(fd, size * 32)
                    for off in range(0, len(raw) - size + 1, size):
                        _, _, etype, code, value = struct.unpack(
                            fmt, raw[off:off + size])
                        if etype != 1 or value != 1:
                            continue
                        self._on_key(code)
            except Exception:
                time.sleep(2)
            finally:
                try:
                    os.close(fd)
                except Exception:
                    pass

    def _on_key(self, code):
        with self.lock:
            state = self.state
        if state == "idle":
            return
        if code in KEY_BACK:
            log("remote BACK -> hangup")
            self.hangup()
        elif code in KEY_OK:
            if state == "ringing":
                log("remote OK -> accept")
                self.accept()
            else:
                log("remote OK -> hangup")
                self.hangup()

    # ------------------------------------------------------------ main

    def run(self):
        sipconf.makedirs()
        log("sipclientd starting (addon dir %s)" % self.dir)

        self.start_baresip()

        threading.Thread(target=self.supervise, daemon=True).start()
        threading.Thread(target=self.ctrl_loop, daemon=True).start()
        threading.Thread(target=self.input_loop, daemon=True).start()

        # 旁路抓包：接收 SIP 短信（baresip 不会把 MESSAGE 内容交出来）
        try:
            sipmsg.ensure_dirs()
            self.sniffer = sipmsg.MessageSniffer(
                int(self._settings().get("sip_local_port") or 5060))
            self.sniffer.start()
        except Exception as exc:
            log("sms sniffer failed: %s" % exc)

        # 上次异常退出时 Kodi 可能还停着
        if os.path.exists(KODI_STOP_MARK) and self.proc is None:
            self.kodi_start()

        try:
            self.serve_ctl()
        except KeyboardInterrupt:
            pass
        finally:
            self.running = False
            if self.proc and self.proc.poll() is None:
                try:
                    self.ctrl_cmd("quit", "")
                except Exception:
                    pass
                try:
                    self.proc.terminate()
                except Exception:
                    pass
            log("sipclientd stopped")


def main():
    addon_dir = sys.argv[1] if len(sys.argv) > 1 else \
        "/storage/.kodi/addons/plugin.program.sipclient"
    Daemon(addon_dir).run()


if __name__ == "__main__":
    main()