#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# The local admin socket with values of the wrong JSON type (ADMIN.md section 8): every one is refused and the daemon lives.
# Usage: admin_socket_types.py <admin.sock>
import json, socket, sys

ARGS = {"status": ["device_id"], "pair.open": ["device_id"], "pair.status": [], "devices.list": [], "devices.revoke": ["device_id"],
        "devices.rename": ["device_id", "name"], "devices.set_role": ["device_id", "role"], "folders.list": [], "folders.add": ["path"], "folders.remove": ["root_id"],
        "settings.get": ["keys"], "settings.set": ["values"], "rescan": ["root_id"], "no.such.word": ["device_id"]}
WRONG = [5, -1, 1.5, 1e300, True, None, [], ["x"], {}, {"a": 1}]


def ask(raw):
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(20)
    s.connect(sys.argv[1])
    s.sendall(raw + b"\n")
    out = b""
    while not out.endswith(b"\n"):
        part = s.recv(65536)
        if not part:
            break
        out += part
    s.close()
    return json.loads(out)


def refused(req):
    global asked
    raw = req if isinstance(req, bytes) else json.dumps(req).encode()
    try:
        r = ask(raw)
    except (OSError, ValueError) as e:
        sys.exit("no answer (%s) after %d requests to %s" % (e, asked, raw[:80]))
    asked += 1
    if r != {"ok": False, "error": "bad_request"}:
        sys.exit("answered %s to %s" % (json.dumps(r)[:200], raw[:80]))


asked = 0
for v in WRONG:
    refused({"cmd": v})
for cmd, keys in ARGS.items():
    for k in keys:
        for v in WRONG:
            refused({"cmd": cmd, k: v})   # ["x"] and {"a": 1} have the right type for keys / values but an unknown name
for raw in (b"", b"5", b"[]", b'"status"', b"null", b"{", b'{"cmd":"folders.add","path":"/caf\xe9"}', b'{"cmd":' + b"[" * 4000,
            b'{"cmd":"settings.get","keys":' + b"[" * 1900 + b"]" * 1900 + b"}"):
    refused(raw)
if ask(b'{"cmd":"status"}').get("ok") is not True:
    sys.exit("status no longer answers")
print("%d requests refused, the daemon answers" % asked)
