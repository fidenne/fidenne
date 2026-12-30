#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""LAN status page checks against a running fidenne-cored (PROTOCOL.md 8.2).

usage: status_page_check.py open   <host> <port> <state> <private-string>...
       status_page_check.py closed <host> <port>

open:   the page answers on the TLS port; each <private-string> (music path, config path, LAN address ...)
        must not appear anywhere in any response.
closed: the page is off; a non-TLS client gets no byte at all.
Prints one "PASS"/"FAIL" line per check and exits 1 on any failure.
"""
import json
import socket
import sys
import time

FORBIDDEN = {"path", "paths", "folders", "label", "device", "devices", "device_name", "title", "address",
             "addresses", "ip", "core_id", "code", "claim_code"}
REQUIRED = ["service", "name", "version", "state", "scan_percent", "tracks", "folders_online",
            "folders_offline", "uptime_sec", "problems"]
fails = 0


def check(name, ok):
    global fails
    print(("PASS  " if ok else "FAIL  ") + name)
    if not ok:
        fails += 1


def exchange(host, port, data, timeout=8.0, shutdown=False):
    s = socket.create_connection((host, port), timeout=timeout)
    try:
        if data:
            s.sendall(data)
        if shutdown:
            s.shutdown(socket.SHUT_WR)
        buf = b""
        while True:
            try:
                c = s.recv(65536)
            except socket.timeout:
                break
            except ConnectionResetError:
                break
            if not c:
                break
            buf += c
        return buf
    finally:
        s.close()


def status_of(resp):
    return int(resp.split(b" ", 2)[1]) if resp.startswith(b"HTTP/1.1 ") else 0


def main():
    mode, host, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
    if mode == "closed":
        r = exchange(host, port, b"GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n")
        check("status page off: a plain HTTP client gets no response", r == b"")
        return
    state = sys.argv[4]
    private = [p.encode() for p in sys.argv[5:] if p]
    seen = b""

    r = exchange(host, port, b"GET /status.json HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n" % host.encode())
    seen += r
    head, _, body = r.partition(b"\r\n\r\n")
    check("GET /status.json -> 200 json", status_of(r) == 200 and b"Content-Type: application/json" in head)
    check("security headers", all(h in head for h in (b"Cache-Control: no-store", b"X-Content-Type-Options: nosniff",
                                                      b"Content-Security-Policy: default-src 'none'")))
    try:
        doc = json.loads(body)
    except ValueError:
        doc = {}
    check("json has exactly the contract keys", sorted(doc) == sorted(REQUIRED))
    check("json has no forbidden keys", not (set(doc) & FORBIDDEN))
    check("state is %s" % state, doc.get("state") == state)
    check("service is fidenne-core", doc.get("service") == "fidenne-core")

    r = exchange(host, port, b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    seen += r
    check("GET / -> 200 html without script", status_of(r) == 200 and b"text/html" in r and b"<script" not in r.lower())
    r = exchange(host, port, b"HEAD /status.json HTTP/1.1\r\nHost: x\r\n\r\n")
    seen += r
    check("HEAD -> 200 with no body", status_of(r) == 200 and r.endswith(b"\r\n\r\n"))
    time.sleep(1.1)   # the per-address limit is 5/s; keep the rest below it
    r = exchange(host, port, b"POST /status.json HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\nhi")
    seen += r
    check("POST -> 405 with Allow", status_of(r) == 405 and b"Allow: GET, HEAD" in r)
    r = exchange(host, port, b"GET /admin HTTP/1.1\r\nHost: x\r\n\r\n")
    seen += r
    check("unknown path -> 404", status_of(r) == 404)
    r = exchange(host, port, b"GET / HTTP/1.1\r\nX-Pad: " + b"a" * 5000 + b"\r\n\r\n")
    check("request over 4 KiB -> 400", status_of(r) == 400)
    time.sleep(1.1)
    r = exchange(host, port, b"GET / HTTP/1.1\r\nHost: x")   # head never ends: 400 within the 5 s limit
    t0 = time.time()
    check("head that never ends -> 400", status_of(r) == 400)
    check("... within about 5 s", time.time() - t0 < 8)
    time.sleep(1.1)

    # Rate limit: a burst well over 5 per second from one address meets 429.
    codes = [status_of(exchange(host, port, b"GET /status.json HTTP/1.1\r\nHost: x\r\n\r\n")) for _ in range(12)]
    check("burst of 12 requests: some 200, some 429 (%s)" % ",".join(map(str, codes)), 200 in codes and 429 in codes)

    for p in private:
        check("responses never contain %r" % p.decode(errors="replace")[:24], p not in seen)


main()
sys.exit(1 if fails else 0)
