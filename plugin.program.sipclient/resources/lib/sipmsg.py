# -*- coding: utf-8 -*-
"""SIP 多媒体短信（MMS）支持，不依赖 baresip。

发送：自己构造 SIP MESSAGE（multipart/mixed：文本 + base64 附件），带
      digest 认证直接投给 Asterisk，由 PBX 路由到目标分机。
接收：baresip 收下 MESSAGE 后既不记日志也不发事件，所以这里用 AF_PACKET
      在 UDP/5060 上旁路抓包，解析进来的 MESSAGE（含 IP 分片重组）并存盘。

存储：/storage/.config/sipclient/msgs/<时间戳>-<序号>.json
      /storage/.config/sipclient/msgs/attach/<同名>.<扩展名>
"""

import base64
import email.parser
import email.policy
import hashlib
import json
import os
import random
import re
import socket
import struct
import threading
import time

import sipconf

MSG_DIR = os.path.join(sipconf.CFG_DIR, "msgs")
ATTACH_DIR = os.path.join(MSG_DIR, "attach")

MAX_ATTACH = 400 * 1024          # 单个附件上限（UDP 分片过多会不稳）


def _log(msg):
    try:
        with open(sipconf.DAEMON_LOG, "a") as fh:
            fh.write("%s %s\n" % (time.strftime("%Y-%m-%d %H:%M:%S"), msg))
    except Exception:
        pass


def ensure_dirs():
    for d in (MSG_DIR, ATTACH_DIR):
        if not os.path.isdir(d):
            os.makedirs(d)


# ------------------------------------------------------------------ helpers

def _md5(text):
    return hashlib.md5(text.encode("utf-8")).hexdigest()


def _split_host(server):
    """'192.168.10.12:5060' -> ('192.168.10.12', 5060)"""
    server = (server or "").strip()
    if not server:
        return "", 5060
    if server.count(":") == 1:
        host, _, port = server.partition(":")
        try:
            return host, int(port)
        except ValueError:
            return host, 5060
    return server, 5060


def _guess_mime(path):
    ext = os.path.splitext(path)[1].lower()
    return {
        ".jpg": "image/jpeg", ".jpeg": "image/jpeg", ".png": "image/png",
        ".gif": "image/gif", ".webp": "image/webp", ".bmp": "image/bmp",
        ".mp4": "video/mp4", ".3gp": "video/3gpp", ".amr": "audio/amr",
        ".mp3": "audio/mpeg", ".wav": "audio/wav", ".txt": "text/plain",
    }.get(ext, "application/octet-stream")


# ------------------------------------------------------------------ sending

class MessageSender(object):

    def __init__(self, settings=None):
        self.settings = settings or sipconf.load_settings()

    def _endpoint(self):
        s = self.settings
        host, port = _split_host(s.get("sip_server"))
        return host, port, (s.get("sip_user") or "").strip(), \
            (s.get("sip_password") or "")

    def build_body(self, text, attachments):
        """返回 (content_type, body)。有附件时用 multipart/mixed。"""
        if not attachments:
            return "text/plain", (text or "").encode("utf-8")

        boundary = "sipclient-%d" % random.randint(10 ** 8, 10 ** 9)
        parts = []
        parts.append(
            "--%s\r\nContent-Type: text/plain; charset=utf-8\r\n"
            "Content-Transfer-Encoding: 8bit\r\n\r\n%s\r\n"
            % (boundary, text or ""))
        for path in attachments:
            try:
                with open(path, "rb") as fh:
                    raw = fh.read(MAX_ATTACH)
            except Exception as exc:
                _log("sms: read %s failed: %s" % (path, exc))
                continue
            name = os.path.basename(path)
            parts.append(
                "--%s\r\nContent-Type: %s; name=\"%s\"\r\n"
                "Content-Disposition: attachment; filename=\"%s\"\r\n"
                "Content-Transfer-Encoding: base64\r\n\r\n%s\r\n"
                % (boundary, _guess_mime(path), name, name,
                   base64.encodebytes(raw).decode("ascii")))
        parts.append("--%s--\r\n" % boundary)
        body = "".join(parts).encode("utf-8")
        return ("multipart/mixed; boundary=%s" % boundary), body

    def send(self, target, text="", attachments=(), timeout=6.0):
        host, port, user, password = self._endpoint()
        if not host or not user:
            return {"ok": False, "error": "SIP 账号未配置"}

        target = (target or "").strip()
        if not target:
            return {"ok": False, "error": "收件人为空"}
        if target.lower().startswith("sip:"):
            uri = target
        elif "@" in target:
            uri = "sip:%s" % target
        else:
            uri = "sip:%s@%s" % (target, host)

        ctype, body = self.build_body(text, list(attachments))
        callid = "%d-%d@%s" % (int(time.time()), random.randint(1000, 9999),
                               sipconf.load_settings().get("sip_user") or "x")
        from_tag = "%08x" % random.getrandbits(32)
        branch = "z9hG4bK%08x" % random.getrandbits(32)
        cseq = 1

        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("0.0.0.0", 0))
        sock.settimeout(timeout)
        local_port = sock.getsockname()[1]

        def build(auth=None):
            lines = [
                "MESSAGE %s SIP/2.0" % uri,
                "Via: SIP/2.0/UDP 0.0.0.0:%d;branch=%s;rport" % (local_port,
                                                                branch),
                "Max-Forwards: 70",
                "From: <sip:%s@%s>;tag=%s" % (user, host, from_tag),
                "To: <%s>" % uri,
                "Call-ID: %s" % callid,
                "CSeq: %d MESSAGE" % cseq,
                "Contact: <sip:%s@0.0.0.0:%d>" % (user, local_port),
                "User-Agent: sipclient-mms",
            ]
            if auth:
                lines.append(auth)
            lines.append("Content-Type: %s" % ctype)
            lines.append("Content-Length: %d" % len(body))
            return ("\r\n".join(lines) + "\r\n\r\n").encode("utf-8") + body

        try:
            sock.sendto(build(), (host, port))
        except Exception as exc:
            sock.close()
            return {"ok": False, "error": "发送失败: %s" % exc}

        deadline = time.time() + timeout
        auth_hdr = None
        tries = 0
        while time.time() < deadline:
            try:
                data, _ = sock.recvfrom(65535)
            except socket.timeout:
                break
            text_msg = data.decode("utf-8", "replace")
            first = text_msg.split("\r\n")[0]
            code = first.split(" ")[1] if " " in first else ""
            if code.startswith("1"):
                continue
            if code == "401" and tries < 2:
                challenge = ""
                for line in text_msg.split("\r\n"):
                    if line.lower().startswith("www-authenticate:"):
                        challenge = line.split(":", 1)[1].strip()
                if challenge:
                    cseq += 1
                    branch = "z9hG4bK%08x" % random.getrandbits(32)
                    auth_hdr = self._auth_header(challenge, "MESSAGE", uri,
                                                 user, password)
                    tries += 1
                    sock.sendto(build(auth_hdr), (host, port))
                    continue
                sock.close()
                return {"ok": False, "error": "认证挑战解析失败"}
            sock.close()
            if code.startswith("2"):
                return {"ok": True, "to": target, "bytes": len(body)}
            return {"ok": False, "error": "对端返回 %s" % first}
        sock.close()
        return {"ok": False, "error": "超时无响应"}

    @staticmethod
    def _auth_header(challenge, method, uri, user, password):
        params = {}
        for key, _q, val in re.findall(r'(\w+)=("?)([^",]*)\2', challenge):
            params[key] = val
        realm = params.get("realm", "")
        nonce = params.get("nonce", "")
        qop = params.get("qop", "")
        opaque = params.get("opaque")
        algorithm = params.get("algorithm", "MD5")

        ha1 = _md5("%s:%s:%s" % (user, realm, password))
        ha2 = _md5("%s:%s" % (method, uri))
        fields = ['username="%s"' % user, 'realm="%s"' % realm,
                  'nonce="%s"' % nonce, 'uri="%s"' % uri,
                  'algorithm=%s' % algorithm]
        if "auth" in qop:
            nc = "00000001"
            cnonce = "%08x" % random.getrandbits(32)
            resp = _md5("%s:%s:%s:%s:auth:%s" % (ha1, nonce, nc, cnonce, ha2))
            fields += ['qop=auth', 'nc=%s' % nc, 'cnonce="%s"' % cnonce,
                       'response="%s"' % resp]
        else:
            resp = _md5("%s:%s:%s" % (ha1, nonce, ha2))
            fields.append('response="%s"' % resp)
        if opaque:
            fields.append('opaque="%s"' % opaque)
        return "Authorization: Digest " + ", ".join(fields)


# ------------------------------------------------------------------ storing

def store_message(sender, target, text, attachments, raw_ct=""):
    """把一条收到的消息落盘，返回文件路径。"""
    ensure_dirs()
    stamp = time.strftime("%Y%m%d-%H%M%S")
    base = "%s-%03d" % (stamp, random.randint(0, 999))
    saved = []
    for idx, (name, mime, payload) in enumerate(attachments):
        safe = re.sub(r"[^\w.\-]", "_", name or "file%d" % idx)
        dest = os.path.join(ATTACH_DIR, "%s-%s" % (base, safe))
        try:
            with open(dest, "wb") as fh:
                fh.write(payload)
            saved.append({"name": name, "mime": mime, "path": dest})
        except Exception as exc:
            _log("sms: save attachment failed: %s" % exc)

    record = {"from": sender, "to": target, "time": int(time.time()),
              "text": text, "attachments": saved, "content_type": raw_ct}
    path = os.path.join(MSG_DIR, base + ".json")
    tmp = path + ".tmp"
    try:
        with open(tmp, "w") as fh:
            json.dump(record, fh, ensure_ascii=False, indent=2)
        os.replace(tmp, path)
    except Exception as exc:
        _log("sms: save message failed: %s" % exc)
        return None
    _log("sms: received message from %s (%d attachment(s))"
         % (sender, len(saved)))
    return path


def list_messages(limit=50):
    ensure_dirs()
    out = []
    try:
        names = sorted((n for n in os.listdir(MSG_DIR) if n.endswith(".json")),
                       reverse=True)[:limit]
    except Exception:
        return out
    for name in names:
        try:
            with open(os.path.join(MSG_DIR, name)) as fh:
                rec = json.load(fh)
            rec["_file"] = os.path.join(MSG_DIR, name)
            out.append(rec)
        except Exception:
            continue
    return out


def unread_count(marker="/storage/.config/sipclient/sms_seen"):
    """比 marker 新的消息条数（marker 里存最后一条的文件名）。"""
    msgs = list_messages(200)
    if not msgs:
        return 0, 0
    last = ""
    try:
        with open(marker) as fh:
            last = fh.read().strip()
    except Exception:
        last = ""
    names = [os.path.basename(m["_file"]) for m in msgs]
    if last not in names:
        return len(names), len(names)
    return names.index(last), len(names)


def mark_seen(marker="/storage/.config/sipclient/sms_seen"):
    msgs = list_messages(1)
    if not msgs:
        return
    try:
        with open(marker, "w") as fh:
            fh.write(os.path.basename(msgs[0]["_file"]))
    except Exception:
        pass


# ------------------------------------------------------------------ receiving

class MessageSniffer(threading.Thread):
    """AF_PACKET 旁路抓 UDP/5060 上的 SIP MESSAGE（baresip 收下但不记录）。"""

    def __init__(self, port=5060):
        threading.Thread.__init__(self)
        self.daemon = True
        self.port = port
        self.running = True
        self.frags = {}

    # ------------------------------------------------------------ pcap

    def run(self):
        try:
            sock = socket.socket(socket.AF_PACKET, socket.SOCK_RAW,
                                 socket.htons(0x0800))       # ETH_P_IP
            sock.bind(("eth0", 0))
        except Exception as exc:
            _log("sms: sniffer unavailable: %s" % exc)
            return
        sock.settimeout(1.0)
        _log("sms: sniffer listening on udp/%d" % self.port)

        while self.running:
            try:
                frame, _ = sock.recvfrom(65535)
            except socket.timeout:
                continue
            except Exception:
                time.sleep(1)
                continue
            try:
                self._on_ip(frame[14:])
            except Exception as exc:
                _log("sms: parse error %s" % exc)
        sock.close()

    def _on_ip(self, pkt):
        if len(pkt) < 20 or (pkt[0] >> 4) != 4:
            return
        ihl = (pkt[0] & 0x0F) * 4
        total = struct.unpack(">H", pkt[2:4])[0]
        ident = struct.unpack(">H", pkt[4:6])[0]
        flags_off = struct.unpack(">H", pkt[6:8])[0]
        mf = bool(flags_off & 0x2000)
        offset = (flags_off & 0x1FFF) * 8
        proto = pkt[9]
        src = socket.inet_ntoa(pkt[12:16])
        dst = socket.inet_ntoa(pkt[16:20])
        payload = pkt[ihl:total] if total else pkt[ihl:]

        if proto != 17:
            return

        if mf or offset:
            key = (src, ident)
            entry = self.frags.setdefault(key, {"parts": {}, "src": src,
                                                "dst": dst, "time": time.time()})
            entry["parts"][offset] = payload
            if mf:
                return
            parts = entry["parts"]
            buf = b"".join(parts[o] for o in sorted(parts))
            self.frags.pop(key, None)
            payload = buf

        if len(payload) < 8:
            return
        dport = struct.unpack(">H", payload[2:4])[0]
        if dport != self.port:
            return
        self._on_udp(payload[8:], src)

    def _on_udp(self, payload, src):
        if not payload.startswith(b"MESSAGE "):
            return
        head, _, body = payload.partition(b"\r\n\r\n")
        try:
            text_headers = head.decode("utf-8", "replace")
        except Exception:
            return

        def hdr(name):
            for line in text_headers.split("\r\n")[1:]:
                if line.lower().startswith(name.lower() + ":"):
                    return line.split(":", 1)[1].strip()
            return ""

        ctype = hdr("Content-Type")
        sender = hdr("From")
        m = re.search(r"sip:([^@;>]+)@", sender)
        sender = m.group(1) if m else sender

        text, files = self._parse_body(ctype, body)
        store_message(sender, "", text, files, ctype)

    @staticmethod
    def _parse_body(ctype, body):
        files = []
        if "multipart" not in (ctype or "").lower():
            try:
                return body.decode("utf-8", "replace").strip(), files
            except Exception:
                return "", files

        # 补一个 MIME 头交给 email 解析器
        raw = ("Content-Type: %s\r\nMIME-Version: 1.0\r\n\r\n"
               % ctype).encode("utf-8") + body
        try:
            msg = email.parser.BytesParser(
                policy=email.policy.default).parsebytes(raw)
        except Exception:
            return "", files

        text = ""
        for part in msg.walk():
            if part.is_multipart():
                continue
            disp = (part.get("Content-Disposition") or "")
            name = part.get_filename() or ""
            payload = part.get_payload(decode=True) or b""
            if "attachment" in disp or name:
                files.append((name or "attachment", part.get_content_type(),
                              payload))
            else:
                try:
                    text += payload.decode("utf-8", "replace")
                except Exception:
                    pass
        return text.strip(), files