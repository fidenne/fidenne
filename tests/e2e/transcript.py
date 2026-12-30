#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Protocol transcript of the unauthenticated control and stream planes.

Sends a fixed script of well-formed and malformed frames and prints every
reply byte-exactly. Only the two per-run values in the hello frame (core_id,
nonce) are replaced by placeholders. Compare the output with
tests/e2e/transcript.golden to prove a refactor did not change the wire.
Usage: transcript.py <host> <port> [--check golden-file]
"""
import base64, os, re, socket, ssl, struct, sys


def connect(host, port, path, proto):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    s = ctx.wrap_socket(socket.create_connection((host, port), timeout=10))
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: %s\r\n\r\n"
               % (path, host, key, proto)).encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = s.recv(4096)
        if not d:
            break
        buf += d
    head, _, rest = buf.partition(b"\r\n\r\n")
    return s, head.split(b"\r\n")[0].decode(), rest


class Ws:
    def __init__(self, s, rest):
        self.s, self.buf = s, rest

    def need(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise EOFError
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def send(self, text, op=1):
        p = text.encode() if isinstance(text, str) else text
        m = os.urandom(4)
        h = bytes([0x80 | op])
        if len(p) < 126:
            h += bytes([0x80 | len(p)])
        elif len(p) < 65536:
            h += bytes([0x80 | 126]) + struct.pack(">H", len(p))
        else:
            h += bytes([0x80 | 127]) + struct.pack(">Q", len(p))
        self.s.sendall(h + m + bytes(b ^ m[i % 4] for i, b in enumerate(p)))

    def recv(self):
        try:
            b0, b1 = self.need(2)
            n = b1 & 0x7f
            if n == 126:
                n = struct.unpack(">H", self.need(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self.need(8))[0]
            p = self.need(n)
        except (EOFError, ConnectionError, ssl.SSLError, socket.timeout):
            return "EOF", b""
        return {1: "text", 2: "binary", 8: "close"}.get(b0 & 15, "op%d" % (b0 & 15)), p


def show(ws, out, label, norm=False):
    kind, p = ws.recv()
    if kind == "close":
        out.append("%s <- close %d" % (label, struct.unpack(">H", p[:2])[0] if len(p) >= 2 else 0))
        return
    t = p.decode("utf-8", "replace")
    if norm:
        t = re.sub(r'("core_id":")[0-9a-f]+(")', r'\1<core_id>\2', t)
        t = re.sub(r'("nonce":")[A-Za-z0-9_-]+(")', r'\1<nonce>\2', t)
    out.append("%s <- %s %s" % (label, kind, t))


def control(host, port, label, frames):
    out = []
    s, status, rest = connect(host, port, "/control", "fidenne-core.1")
    out.append("[%s] %s" % (label, status))
    ws = Ws(s, rest)
    show(ws, out, "hello", norm=True)
    for name, f in frames:
        ws.send(f)
        show(ws, out, name)
    s.close()
    return out


def main():
    host, port = sys.argv[1], int(sys.argv[2])
    out = []
    deep = '{"id":1,"cmd":"x","args":' + "[" * 20 + "]" * 20 + "}"
    out += control(host, port, "unauth shapes", [
        ("notjson", "{{{"), ("noid", '{"cmd":"info"}'), ("badidtype", '{"id":[1],"cmd":"info"}'),
        ("longid", '{"id":"%s","cmd":"info"}' % ("a" * 65)), ("extrakey", '{"id":2,"cmd":"info","zzz":1}'),
        ("argsnotobj", '{"id":3,"cmd":"info","args":[1]}'), ("deep", deep),
        ("cmd-before-auth", '{"id":4,"cmd":"info"}'),
        ("cmd-string-id", '{"id":"abc","cmd":"library.browse","args":{}}'),
        ("pair-extra-arg", '{"id":5,"cmd":"pair","args":{"device_pub":"AA","proof":"AA","x":1}}'),
        ("pair-bad-key", '{"id":6,"cmd":"pair","args":{"device_pub":"AA","proof":"AA"}}'),
        ("pair-closed", '{"id":7,"cmd":"pair","args":{}}'),
        ("pair-number", '{"id":8,"cmd":"pair","args":{"device_pub":5,"proof":"AA"}}'),
        ("pair-null", '{"id":9,"cmd":"pair","args":{"device_pub":"AA","proof":null}}'),
    ])
    out += control(host, port, "auth bad request", [
        ("auth-extra", '{"id":1,"cmd":"auth","args":{"zzz":1}}'),
        ("auth-number", '{"id":3,"cmd":"auth","args":{"device_id":5,"token":"t","sig":"AAAA"}}'),
        ("auth-list", '{"id":4,"cmd":"auth","args":{"device_id":"A","token":["t"],"sig":"AAAA"}}'),
        ("auth-object", '{"id":5,"cmd":"auth","args":{"device_id":"A","token":"t","sig":{}}}'),
        ("auth-empty", '{"id":2,"cmd":"auth","args":{}}')])
    out += control(host, port, "auth unknown device", [
        ("auth-unknown", '{"id":1,"cmd":"auth","args":{"device_id":"NOSUCHDEVICE","token":"t","sig":"AAAA"}}'),
        ("after-failed-auth", '{"id":2,"cmd":"info"}')])
    s, status, rest = connect(host, port, "/control", "fidenne-core.1")
    ws = Ws(s, rest)
    out.append("[binary frame] " + status)
    show(ws, out, "hello", norm=True)
    ws.send(b"\x00\x01", op=2)
    show(ws, out, "binary")
    s.close()
    for label, first in (("badjson", "nope"), ("noticket", '{"x":1}'), ("badticket", '{"ticket":"deadbeef"}'),
                         ("extra", '{"ticket":"a","b":2}'), ("nonstring", '{"ticket":5}')):
        s, status, rest = connect(host, port, "/stream", "fidenne-stream.1")
        out.append("[stream %s] %s" % (label, status))
        ws = Ws(s, rest)
        ws.send(first)
        show(ws, out, "reply1")
        show(ws, out, "reply2")
        s.close()
    for label, path, proto in (("bad proto", "/control", "fidenne-stream.1"), ("bad path", "/nope", "fidenne-core.1")):
        try:
            s, status, rest = connect(host, port, path, proto)
            out.append("[%s] %s" % (label, status))
            s.close()
        except Exception as e:
            out.append("[%s] error %s" % (label, type(e).__name__))
    text = "\n".join(out) + "\n"
    if len(sys.argv) > 4 and sys.argv[3] == "--check":
        want = open(sys.argv[4], encoding="utf-8").read()
        if want != text:
            import difflib
            sys.stdout.write("".join(difflib.unified_diff(want.splitlines(True), text.splitlines(True), "golden", "actual")))
            print("TRANSCRIPT MISMATCH")
            sys.exit(1)
        print("TRANSCRIPT IDENTICAL (%d lines)" % len(out))
        return
    sys.stdout.write(text)


if __name__ == "__main__":
    main()
