#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Pure-Python mDNS probe for the C-06 responder (no avahi / zeroconf needed).

  probe.py browse  --ip <local LAN ip> [--timeout 3]   query, print JSON, exit 0 when a
                                                        well-formed advertisement is seen
  probe.py goodbye --ip <local LAN ip> [--timeout 10]  wait for TTL-0 records (withdraw)

browse sends a legacy unicast query (ephemeral source port, RFC 6762 §6.7) and a
multicast query from port 5353, and checks: TXT is exactly v, id, st, ht in that
order, v=1, id is 16 lowercase hex, st/ht are known words, SRV has a port and a
fidenne-<id>.local target, and the A records are the probed interface's.
"""
import argparse
import json
import re
import socket
import struct
import sys
import time

GROUP = "224.0.0.251"
SERVICE = "_fidenne-core._tcp.local"


def enc_name(name):
    out = b""
    for label in name.split("."):
        if label:
            b = label.encode()
            out += bytes([len(b)]) + b
    return out + b"\0"


def query(name, qtype, qid=0, qu=False):
    return struct.pack(">HHHHHH", qid, 0, 1, 0, 0, 0) + enc_name(name) + struct.pack(">HH", qtype, 0x8001 if qu else 1)


def read_name(data, pos):
    labels, jumped, end, hops = [], False, pos, 0
    while True:
        n = data[pos]
        if n & 0xC0 == 0xC0:
            ptr = ((n & 0x3F) << 8) | data[pos + 1]
            if not jumped:
                end = pos + 2
            jumped = True
            hops += 1
            if hops > 64 or ptr >= pos:
                raise ValueError("bad pointer")
            pos = ptr
            continue
        if n == 0:
            if not jumped:
                end = pos + 1
            return ".".join(labels), end
        labels.append(data[pos + 1:pos + 1 + n].decode("utf-8", "replace"))
        pos += 1 + n


def parse(data):
    qid, flags, qd, an, ns, ar = struct.unpack(">HHHHHH", data[:12])
    pos = 12
    for _ in range(qd):
        _, pos = read_name(data, pos)
        pos += 4
    records = []
    for _ in range(an + ns + ar):
        name, pos = read_name(data, pos)
        rtype, rclass, ttl, rdlen = struct.unpack(">HHIH", data[pos:pos + 10])
        pos += 10
        rd = data[pos:pos + rdlen]
        rec = {"name": name, "type": rtype, "ttl": ttl, "flush": bool(rclass & 0x8000)}
        if rtype == 12:
            rec["target"] = read_name(data, pos)[0]
        elif rtype == 33:
            rec["port"] = struct.unpack(">H", rd[4:6])[0]
            rec["target"] = read_name(data, pos + 6)[0]
        elif rtype == 16:
            txt, i = [], 0
            while i < len(rd):
                txt.append(rd[i + 1:i + 1 + rd[i]].decode("utf-8", "replace"))
                i += 1 + rd[i]
            rec["txt"] = txt
        elif rtype == 1:
            rec["addr"] = socket.inet_ntop(socket.AF_INET, rd)
        elif rtype == 28:
            rec["addr"] = socket.inet_ntop(socket.AF_INET6, rd)
        records.append(rec)
        pos += rdlen
    return {"id": qid, "flags": flags, "records": records}


def group_socket(ip):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, "SO_REUSEPORT"):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind(("", 5353))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(GROUP) + socket.inet_aton(ip))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(ip))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
    return s


def collect(socks, until):
    out = []
    while time.time() < until:
        for s in socks:
            s.settimeout(0.05)
            try:
                data, src = s.recvfrom(9000)
            except (socket.timeout, BlockingIOError):
                continue
            try:
                msg = parse(data)
            except Exception:
                continue
            if msg["flags"] & 0x8000:
                msg["src"] = src
                msg["via"] = "unicast" if s.getsockname()[1] != 5353 else "multicast"
                out.append(msg)
    return out


def check(records, ip):
    problems = []
    inst = [r for r in records if r["type"] == 12 and r["name"].lower() == SERVICE and r["ttl"] > 0]
    if not inst:
        return None, ["no PTR for " + SERVICE]
    name = inst[0]["target"]
    txt = [r for r in records if r["type"] == 16 and r["name"] == name]
    srv = [r for r in records if r["type"] == 33 and r["name"] == name]
    if not txt:
        problems.append("no TXT")
    else:
        t = txt[0]["txt"]
        keys = [kv.split("=", 1)[0] for kv in t]
        if keys != ["v", "id", "st", "ht"]:
            problems.append("TXT keys %r" % keys)
        kv = dict(x.split("=", 1) for x in t if "=" in x)
        if kv.get("v") != "1":
            problems.append("v")
        if not re.fullmatch(r"[0-9a-f]{16}", kv.get("id", "")):
            problems.append("id")
        if kv.get("st") not in ("unclaimed", "ready"):
            problems.append("st")
        if kv.get("ht") not in ("headless", "app"):
            problems.append("ht")
    host = None
    if not srv:
        problems.append("no SRV")
    else:
        host = srv[0]["target"]
        if not re.fullmatch(r"fidenne-[0-9a-f]{16}\.local", host):
            problems.append("SRV target " + host)
    addrs = sorted({r["addr"] for r in records if r["type"] in (1, 28) and host and r["name"].lower() == host.lower()})
    if ip and ip not in addrs:
        problems.append("A record for %s missing (got %r)" % (ip, addrs))
    info = {"instance": name, "txt": txt[0]["txt"] if txt else None, "port": srv[0]["port"] if srv else None,
            "host": host, "addrs": addrs}
    return info, problems


def browse(args):
    g = group_socket(args.ip)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind((args.ip, 0))
    u.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(args.ip))
    u.sendto(query(SERVICE, 12, qid=0x4242), (GROUP, 5353))   # legacy unicast
    g.sendto(query(SERVICE, 12), (GROUP, 5353))               # multicast QM
    msgs = collect([g, u], time.time() + args.timeout)
    result = {"legacy": None, "multicast": None}
    for via in ("unicast", "multicast"):
        recs = [r for m in msgs if m["via"] == via for r in m["records"]]
        info, problems = check(recs, args.ip)
        key = "legacy" if via == "unicast" else "multicast"
        result[key] = {"info": info, "problems": problems}
        if via == "unicast" and info:
            m0 = next(m for m in msgs if m["via"] == "unicast")
            result[key]["id_echoed"] = m0["id"] == 0x4242
            result[key]["max_ttl"] = max(r["ttl"] for r in recs)
    print(json.dumps(result, indent=2, ensure_ascii=False))
    ok = all(result[k] and result[k]["info"] and not result[k]["problems"] for k in result)
    ok = ok and result["legacy"].get("id_echoed") and result["legacy"].get("max_ttl", 99) <= 10
    return 0 if ok else 1


def goodbye(args):
    g = group_socket(args.ip)
    msgs = collect([g], time.time() + args.timeout)
    byes = [r for m in msgs for r in m["records"] if r["ttl"] == 0 and r["name"].lower() == SERVICE]
    print(json.dumps({"goodbye_ptr": len(byes)}))
    return 0 if byes else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=["browse", "goodbye"])
    ap.add_argument("--ip", required=True)
    ap.add_argument("--timeout", type=float, default=3.0)
    a = ap.parse_args()
    return browse(a) if a.mode == "browse" else goodbye(a)


if __name__ == "__main__":
    sys.exit(main())
