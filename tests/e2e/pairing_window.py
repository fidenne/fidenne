#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# The pairing window while auth.db is slow, and a code that arrives after its window was replaced. Runs against a live
# daemon that already has a paired device (run_e2e.sh). auth.db is made slow by a second writer holding its lock.
# Usage: pairing_window.py <build dir> <lan ip> <port> <config dir> <work dir> <state file of a paired device>
import json, socket, sqlite3, subprocess, sys, time
from transcript import Ws, connect

BUILD, LAN, PORT, CONFIG, WORK, DEVICE = sys.argv[1:7]
failed = 0


def check(ok, what):
    global failed
    failed += not ok
    print("   %s %s" % ("ok  " if ok else "BAD ", what))


def admin(cmd):
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(20)
    s.connect(CONFIG + "/run/admin.sock")
    s.sendall(json.dumps({"cmd": cmd}).encode() + b"\n")
    with s, s.makefile() as f:
        return json.loads(f.readline())


def start(state, *args):
    return subprocess.Popen([BUILD + "/fidenne-core-client", "--state", state, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def pair(name, code):
    return start("%s/%s.json" % (WORK, name), "pair", LAN, PORT, code)


def result(p):
    r = json.loads(p.communicate(timeout=60)[0].splitlines()[-1])
    return "paired" if r.get("paired") else r.get("code", r.get("error", "?"))


def hello_ms():
    t = time.monotonic()
    s, _, rest = connect(LAN, int(PORT), "/control", "fidenne-core.1")
    kind, p = Ws(s, rest).recv()
    s.close()
    ok = kind == "text" and json.loads(p)["type"] == "hello"
    return int((time.monotonic() - t) * 1000) if ok else 99999


def lock_db():
    c = sqlite3.connect(CONFIG + "/auth.db", isolation_level=None, timeout=20)
    c.execute("begin immediate")
    return c


# 1. The right code while auth.db cannot be written: everybody else still gets the hello at once, the answer is busy, and
#    the window stays open for the same code.
code = admin("pair.open")["code"]
db = lock_db()
p = pair("slow", code)
time.sleep(1)
ms = [hello_ms() for _ in range(3)]
check(max(ms) < 1000, "hello during a slow pairing write: %s ms" % ms)
r = result(p)
db.execute("rollback")
st = admin("pair.status")
check(r == "busy" and st["open"], "the slow pairing: %s, window open: %s" % (r, st["open"]))
r = result(pair("slow", code))
check(r == "paired", "the same code again: " + r)

# 2. The same while a sign-in waits for the database and a pairing attempt waits behind it.
code = admin("pair.open")["code"]
db = lock_db()
a = start(DEVICE, "info")
time.sleep(0.5)
p = pair("behind", "AAAA-BBBB-CCCC")
time.sleep(0.5)
ms = [hello_ms() for _ in range(2)]
check(max(ms) < 1000, "hello during a slow sign-in and an attempt behind it: %s ms" % ms)
db.execute("rollback")
a.communicate(timeout=60)
r = result(p)
check(r == "unauthenticated", "the wrong code behind it: " + r)

# 3. Two devices with the right code during a short stall: still one device per window.
code = admin("pair.open")["code"]
db = lock_db()
two = [pair("race%d" % i, code) for i in range(2)]
time.sleep(1.5)
db.execute("rollback")
rs = sorted(result(p) for p in two)
check(rs == ["paired", "pairing_closed"], "two devices, one window: %s" % rs)

# 4. The code of the window before this one is late, not a guess: pairing_closed, not counted, the new window stays usable.
old = admin("pair.open")["code"]
new = admin("pair.open")["code"]
rs = [result(pair("late", old)) for _ in range(3)]
st = admin("pair.status")
check(rs == ["pairing_closed"] * 3 and st["open"] and st["fail_count"] == 0, "the old code three times: %s, %s" % (rs, st))
r = result(pair("late", "AAAA-BBBB-CCCC"))
st = admin("pair.status")
check(r == "unauthenticated" and st["fail_count"] == 1, "a wrong code still counts: %s, %s" % (r, st))
r = result(pair("late", new))
check(r == "paired", "the new code: " + r)
sys.exit(1 if failed else 0)
