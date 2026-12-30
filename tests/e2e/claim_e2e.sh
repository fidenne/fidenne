#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# End-to-end C-05: the claim window (claim.1), per-source lockout, owner recovery with a claim file,
# `fidenne-core claim`, and pairing by admin approval + SAS (pair.approve.1).
# Needs: root (adds test addresses to lo), python3, openssl, tar, ip.
# Usage: tests/e2e/claim_e2e.sh <build-dir> [work-dir]
set -uo pipefail
BUILD=$(cd "${1:?usage: claim_e2e.sh <build-dir> [work-dir]}" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.24}
LAN_IP2=${FIDENNE_E2E_LAN_IP2:-10.77.0.25}
TS_IP=${FIDENNE_E2E_TS_IP:-100.88.0.7}
PORT=${FIDENNE_E2E_PORT:-19444}
WORK=${2:-/tmp/fidenne-claim-e2e${FIDENNE_E2E_PORT:+-$FIDENNE_E2E_PORT}}
. "$HERE/pair_lib.sh"
for c in ip python3 openssl tar; do
  command -v "$c" >/dev/null 2>&1 || { echo "claim_e2e: needs $c" >&2; exit 2; }
done
rm -rf "$WORK"; mkdir -p "$WORK/config" "$WORK/music"
CFG="$WORK/config"
MAIN_OUT="$WORK/cored.out"
export FIDENNE_CONFIG_DIR="$CFG"
export FIDENNE_TEST_TS_IFACE=lo
export PYTHONPATH="$HERE${PYTHONPATH:+:$PYTHONPATH}" PYTHONDONTWRITEBYTECODE=1
CORE="$BUILD/fidenne-core"
CLIENT="$BUILD/fidenne-core-client"
TOOL="$BUILD/clientlib/fcr-tool"
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "PASS  $*"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL  $*"; }
check(){ local name=$1; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }
jq_()  { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
pretty_code(){ printf '%s-%s-%s\n' "${1:0:4}" "${1:4:4}" "${1:8:4}"; }
parse_code(){
  local pretty
  pretty=$(grep -aoE 'Claim code: [A-Z0-9]{4}-[A-Z0-9]{4}-[A-Z0-9]{4}' "$1" 2>/dev/null | tail -1 | awk '{print $3}')
  [ -n "$pretty" ] && printf '%s\n' "${pretty//-/}"
}
wait_claim_code(){   # file [previous code]
  local f=$1 prev=${2:-} i c
  for i in $(seq 1 100); do
    c=$(parse_code "$f" 2>/dev/null || true)
    if [ "${#c}" -eq 12 ] && [ "$c" != "$prev" ] && grep -aq 'Open Fidenne, choose "Add Core"' "$f" 2>/dev/null && grep -aq '█' "$f" 2>/dev/null; then
      CLAIM_CODE=$c; CLAIM_PRETTY=$(pretty_code "$c"); return 0
    fi
    sleep 0.1
  done
  return 1
}
wait_slice_code(){   # stdout file, byte offset, [previous code]; leaves the new slice in $WORK/slice.out
  local f=$1 off=$2 prev=${3:-} i c
  rm -f "$WORK/slice.out"
  for i in $(seq 1 100); do
    tail -c +"$((off + 1))" "$f" > "$WORK/slice.out" 2>/dev/null
    c=$(parse_code "$WORK/slice.out" 2>/dev/null || true)
    if [ "${#c}" -eq 12 ] && [ "$c" != "$prev" ] && grep -aq 'Open Fidenne, choose "Add Core"' "$WORK/slice.out" 2>/dev/null && grep -aq '█' "$WORK/slice.out" 2>/dev/null; then
      CLAIM_CODE=$c; CLAIM_PRETTY=$(pretty_code "$c"); return 0
    fi
    sleep 0.1
  done
  return 1
}
raw_hello(){ python3 - "$1" "$2" <<'PY'
import json, sys, transcript as t
s, _, rest = t.connect(sys.argv[1], int(sys.argv[2]), '/control', 'fidenne-core.1')
ws = t.Ws(s, rest)
kind, p = ws.recv()
s.close()
print(p.decode() if kind == 'text' else '{}')
PY
}
admin_call(){ python3 - "$CFG/run/admin.sock" "$1" <<'PY'
import json, socket, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(20)
s.connect(sys.argv[1])
s.sendall(json.dumps({"cmd": sys.argv[2]}).encode() + b"\n")
with s, s.makefile() as f:
    r = json.loads(f.readline())
print(json.dumps(r))
PY
}
http_status_state(){ python3 - "$1" "$2" <<'PY'
import json, socket, sys
try:
    s = socket.create_connection((sys.argv[1], int(sys.argv[2])), timeout=5)
    s.sendall(b"GET /status.json HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    b = b""
    while True:
        d = s.recv(65536)
        if not d: break
        b += d
    s.close()
    print(json.loads(b.partition(b"\r\n\r\n")[2]).get("state", ""))
except Exception:
    print("")
PY
}
wait_status_ready(){
  local i
  for i in $(seq 1 80); do
    [ "$(http_status_state "$LAN_IP" "$PORT")" = ready ] && return 0
    sleep 0.2
  done
  return 1
}

CORE_PID=; EVPID=; PEND_PID=; FIXED_CLAIM=0; RO_DIR=0; UNREMOVABLE_TRIED=0
restore_unremovable(){
  if [ "$FIXED_CLAIM" = 1 ] && [ -e "$CFG/claim" ]; then chattr -i "$CFG/claim" 2>/dev/null || true; fi
  if [ "$RO_DIR" = 1 ]; then chmod 0755 "$CFG" 2>/dev/null || true; fi
  FIXED_CLAIM=0; RO_DIR=0
}
cleanup(){
  [ -n "${PEND_PID:-}" ] && kill "$PEND_PID" 2>/dev/null
  [ -n "${EVPID:-}" ] && kill "$EVPID" 2>/dev/null
  [ -n "${CORE_PID:-}" ] && kill "$CORE_PID" 2>/dev/null
  wait 2>/dev/null
  restore_unremovable 2>/dev/null || true
  [ "${LAN_ADDED:-0}" = 1 ] && ip addr del "$LAN_IP/32" dev lo 2>/dev/null
  [ "${LAN2_ADDED:-0}" = 1 ] && ip addr del "$LAN_IP2/32" dev lo 2>/dev/null
  [ "${TS_ADDED:-0}" = 1 ] && ip addr del "$TS_IP/32" dev lo 2>/dev/null
  true
}
trap cleanup EXIT

start_core(){   # config dir, stdout file
  local cfg=$1 out=$2
  env FIDENNE_CONFIG_DIR="$cfg" FIDENNE_MUSIC_ROOTS="$WORK/music" FIDENNE_HOST_TYPE=headless \
      FIDENNE_SERVE_ENABLED=true FIDENNE_MDNS_ENABLED=false FIDENNE_STATUS_PAGE_ENABLED=true \
      FIDENNE_PORT="$PORT" FIDENNE_LOG_STDERR=false \
      "$BUILD/fidenne-cored" > "$out" 2>> "$WORK/cored.err" &
  CORE_PID=$!
  for _ in $(seq 1 60); do FIDENNE_CONFIG_DIR="$cfg" "$CORE" status --quiet 2>/dev/null && return 0; sleep 0.2; done
  return 1
}
stop_core(){
  [ -n "${CORE_PID:-}" ] || return 0
  kill -TERM "$CORE_PID" 2>/dev/null
  wait "$CORE_PID" 2>/dev/null
  CORE_PID=
}
start_events(){   # duration ms
  rm -f "$WORK/events.out"
  "$TOOL" --state "$ADMIN_STATE" events pairing "$1" > "$WORK/events.out" 2>&1 &
  EVPID=$!
  for _ in $(seq 1 100); do grep -q '"result":"ok"' "$WORK/events.out" 2>/dev/null && return 0; sleep 0.05; done
  return 1
}
admin_tool_call(){   # admin word, [args json]
  local cmd=$1 args=${2:-}
  [ -n "$args" ] || args='{}'
  "$TOOL" --state "$ADMIN_STATE" call "$cmd" "$args"
}
start_pending(){   # host src name platform timeout
  rm -f "$WORK/pending.out" "$WORK/pending.err"
  python3 "$WORK/approval.py" request-pending --host "$1" --port "$PORT" --src "$2" --name "$3" --platform "$4" --timeout "$5" \
    > "$WORK/pending.out" 2> "$WORK/pending.err" &
  PEND_PID=$!
  local i
  for i in $(seq 1 200); do
    if [ -s "$WORK/pending.out" ] && python3 -c 'import json,sys; json.loads(open(sys.argv[1]).readline())' "$WORK/pending.out" 2>/dev/null; then break; fi
    kill -0 "$PEND_PID" 2>/dev/null || break
    sleep 0.05
  done
  python3 -c 'import json,sys; json.loads(open(sys.argv[1]).readline())' "$WORK/pending.out" 2>/dev/null || {
    echo "   pending helper failed: $(cat "$WORK/pending.err" 2>/dev/null)" >&2
    return 1
  }
  PENDING_FIRST=$(head -1 "$WORK/pending.out")
  return 0
}
begin_pending(){   # host src name platform timeout; sets RID and SAS
  start_pending "$@" || return 1
  [ "$(jq_ "d.get('status')" <<<"$PENDING_FIRST")" = pending ] || { echo "   $PENDING_FIRST"; return 1; }
  RID=$(jq_ "d.get('request_id','')" <<<"$PENDING_FIRST")
  SAS=$(jq_ "d.get('sas','')" <<<"$PENDING_FIRST")
  [ "${#RID}" -eq 26 ] && [ "${#SAS}" -eq 6 ] || return 1
  return 0
}

echo "== setup"
LAN_ADDED=0; LAN2_ADDED=0; TS_ADDED=0
ip addr add "$LAN_IP/32" dev lo 2>/dev/null && LAN_ADDED=1
ip addr add "$LAN_IP2/32" dev lo 2>/dev/null && LAN2_ADDED=1
ip addr add "$TS_IP/32" dev lo 2>/dev/null && TS_ADDED=1

cat > "$WORK/approval.py" <<'PY'
#!/usr/bin/env python3
import argparse, base64, ctypes, ctypes.util, hashlib, hmac, json, os, socket, struct, subprocess, sys, tempfile
from transcript import Ws


def _load_libssl():
    for cand in ("libssl.so.3", ctypes.util.find_library("ssl") or "libssl.so"):
        try:
            lib = ctypes.CDLL(cand)
            break
        except OSError:
            lib = None
    if lib is None:
        raise RuntimeError("libssl not found")
    lib.TLS_client_method.restype = ctypes.c_void_p
    lib.SSL_CTX_new.argtypes = [ctypes.c_void_p]
    lib.SSL_CTX_new.restype = ctypes.c_void_p
    lib.SSL_CTX_free.argtypes = [ctypes.c_void_p]
    lib.SSL_new.argtypes = [ctypes.c_void_p]
    lib.SSL_new.restype = ctypes.c_void_p
    lib.SSL_free.argtypes = [ctypes.c_void_p]
    lib.SSL_set_fd.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.SSL_set_fd.restype = ctypes.c_int
    lib.SSL_connect.argtypes = [ctypes.c_void_p]
    lib.SSL_connect.restype = ctypes.c_int
    lib.SSL_read.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
    lib.SSL_read.restype = ctypes.c_int
    lib.SSL_write.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
    lib.SSL_write.restype = ctypes.c_int
    lib.SSL_shutdown.argtypes = [ctypes.c_void_p]
    lib.SSL_shutdown.restype = ctypes.c_int
    lib.SSL_export_keying_material.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int,
    ]
    lib.SSL_export_keying_material.restype = ctypes.c_int
    lib.SSL_get_error.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.SSL_get_error.restype = ctypes.c_int
    return lib


_LIBSSL = _load_libssl()


class TlsSocket:
    def __init__(self, raw, timeout=15):
        self._raw = raw
        self.settimeout(timeout)
        self._ctx = _LIBSSL.SSL_CTX_new(_LIBSSL.TLS_client_method())
        if not self._ctx:
            raise RuntimeError("SSL_CTX_new failed")
        self._ssl = _LIBSSL.SSL_new(self._ctx)
        if not self._ssl:
            _LIBSSL.SSL_CTX_free(self._ctx)
            self._ctx = None
            raise RuntimeError("SSL_new failed")
        if _LIBSSL.SSL_set_fd(self._ssl, raw.fileno()) != 1:
            self.close()
            raise RuntimeError("SSL_set_fd failed")
        rc = _LIBSSL.SSL_connect(self._ssl)
        if rc != 1:
            err = _LIBSSL.SSL_get_error(self._ssl, rc)
            self.close()
            raise RuntimeError("SSL_connect failed (%d)" % err)

    def settimeout(self, t):
        self._raw.settimeout(None)
        if t and t > 0:
            sec = int(t)
            usec = int((t - sec) * 1_000_000)
            tv = struct.pack("ll", sec, usec)
            self._raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv)
            self._raw.setsockopt(socket.SOL_SOCKET, socket.SO_SNDTIMEO, tv)

    def export_keying_material(self, label, context, length):
        buf = ctypes.create_string_buffer(length)
        use_ctx = 1 if context else 0
        ctx_ptr = context if context else None
        rc = _LIBSSL.SSL_export_keying_material(
            self._ssl, buf, length, label, len(label), ctx_ptr, len(context), use_ctx
        )
        if rc != 1:
            raise RuntimeError("SSL_export_keying_material failed")
        return buf.raw

    def recv(self, n):
        buf = ctypes.create_string_buffer(n)
        got = _LIBSSL.SSL_read(self._ssl, buf, n)
        if got <= 0:
            err = _LIBSSL.SSL_get_error(self._ssl, got)
            if err in (6, 0):  # SSL_ERROR_ZERO_RETURN / clean EOF
                return b""
            raise ConnectionError("SSL_read error %d" % err)
        return buf.raw[:got]

    def sendall(self, data):
        mv = memoryview(data)
        off = 0
        while off < len(mv):
            chunk = bytes(mv[off:])
            put = _LIBSSL.SSL_write(self._ssl, chunk, len(chunk))
            if put <= 0:
                raise ConnectionError("SSL_write failed")
            off += put

    def close(self):
        if getattr(self, "_ssl", None):
            try:
                _LIBSSL.SSL_shutdown(self._ssl)
            except Exception:
                pass
            _LIBSSL.SSL_free(self._ssl)
            self._ssl = None
        if getattr(self, "_ctx", None):
            _LIBSSL.SSL_CTX_free(self._ctx)
            self._ctx = None
        try:
            self._raw.close()
        except Exception:
            pass


def b64u(b):
    return base64.urlsafe_b64encode(b).decode("ascii").rstrip("=")


def b64ud(s):
    if not isinstance(s, str):
        raise ValueError("not a string")
    return base64.urlsafe_b64decode(s + "=" * ((4 - len(s) % 4) % 4))


def norm_code(inp):
    out = ""
    for c in inp:
        if c in "- ":
            continue
        if "a" <= c <= "z":
            c = c.upper()
        if c in ("I", "L"):
            c = "1"
        if c == "O":
            c = "0"
        if not (("0" <= c <= "9") or ("A" <= c <= "Z")) or c == "U":
            return ""
        out += c
    return out if len(out) == 12 else ""


class Key:
    def __init__(self, d):
        self.dir = d
        self.pem = os.path.join(d, "key.pem")
        subprocess.run(["openssl", "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", self.pem],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.spki = subprocess.run(["openssl", "ec", "-in", self.pem, "-pubout", "-outform", "DER"],
                                   check=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
        if len(self.spki) != 91:
            raise RuntimeError("unexpected spki length %d" % len(self.spki))
        with open(self.pem, "r", encoding="ascii") as f:
            self.pem_text = f.read()

    def sign(self, msg):
        p = os.path.join(self.dir, "msg.bin")
        with open(p, "wb") as f:
            f.write(msg)
        r = subprocess.run(["openssl", "dgst", "-sha256", "-sign", self.pem, p],
                           check=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if not r.stdout:
            raise RuntimeError("empty signature")
        return r.stdout


class ControlConn:
    def __init__(self, host, port, src=None, expected=None, timeout=15):
        kw = {"timeout": timeout}
        if src:
            kw["source_address"] = (src, 0)
        raw = socket.create_connection((host, port), **kw)
        self.sock = TlsSocket(raw, timeout=timeout)
        self.sock.settimeout(timeout)
        self.exporter = self.sock.export_keying_material(b"EXPORTER-fidenne-core-1", b"", 32)
        ws_key = b64u(os.urandom(16))
        self.sock.sendall(("GET /control HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: fidenne-core.1\r\n\r\n"
                           % (host, ws_key)).encode("ascii"))
        buf = b""
        while b"\r\n\r\n" not in buf:
            d = self.sock.recv(4096)
            if not d:
                raise RuntimeError("websocket handshake closed")
            buf += d
        head, _, rest = buf.partition(b"\r\n\r\n")
        if b" 101 " not in head.split(b"\r\n")[0]:
            raise RuntimeError("websocket handshake refused")
        self.ws = Ws(self.sock, rest)
        kind, p = self.ws.recv()
        if kind != "text":
            raise RuntimeError("no hello")
        self.hello = json.loads(p)
        if self.hello.get("type") != "hello":
            raise RuntimeError("bad hello")
        self.core_id = self.hello.get("core_id", "")
        if expected and self.core_id != expected:
            raise RuntimeError("core_id_mismatch")
        self.next_id = 1

    def send(self, cmd, args):
        i = self.next_id
        self.next_id += 1
        self.ws.send(json.dumps({"id": i, "cmd": cmd, "args": args}))
        return i

    def recv(self):
        kind, p = self.ws.recv()
        if kind != "text":
            raise RuntimeError("transport_%s" % kind)
        return json.loads(p)

    def call(self, cmd, args):
        i = self.send(cmd, args)
        while True:
            r = self.recv()
            if r.get("id") == i:
                return r

    def close(self):
        try:
            self.ws.send("", op=8)
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass


def open_conn(a, timeout=15):
    return ControlConn(a.host, a.port, a.src or None, a.core_id or None, timeout=timeout)


def request(conn, key, name, platform):
    nonce = os.urandom(32)
    commit = hashlib.sha256(b"fidenne-sas-c1" + nonce).digest()
    r = conn.call("pair.request", {"device_pub": b64u(key.spki), "commit": b64u(commit),
                                  "name": name, "platform": platform})
    return r, nonce


def cmd_pair_request(a):
    with tempfile.TemporaryDirectory(prefix="fid-approval-") as d:
        key = Key(d)
        conn = open_conn(a)
        r, _ = request(conn, key, a.name, a.platform)
        print(json.dumps(r), flush=True)
        conn.close()
    return 0


def cmd_v1_pair(a):
    code = norm_code(a.code)
    if not code:
        print(json.dumps({"paired": False, "code": "bad_code_format"}), flush=True)
        return 1
    with tempfile.TemporaryDirectory(prefix="fid-approval-") as d:
        key = Key(d)
        conn = open_conn(a)
        proof = hmac.new(code.encode("ascii"), b"fidenne-pair-c1" + conn.exporter + key.spki, hashlib.sha256).digest()
        args = {"device_pub": b64u(key.spki), "proof": b64u(proof)}
        if a.name:
            args["name"] = a.name
        if a.platform:
            args["platform"] = a.platform
        r = conn.call("pair", args)
        if r.get("result") == "ok":
            data = r.get("data", {})
            did = data.get("device_id", "") if isinstance(data, dict) else ""
            exp = hmac.new(code.encode("ascii"), b"fidenne-pair-s1" + conn.exporter +
                           conn.core_id.encode("ascii") + did.encode("ascii"), hashlib.sha256).digest()
            try:
                got = b64ud(data.get("server_proof", ""))
            except Exception:
                got = b""
            if not hmac.compare_digest(exp, got) or data.get("core_id") != conn.core_id:
                print(json.dumps({"paired": False, "code": "server_proof_invalid"}), flush=True)
                conn.close()
                return 1
            if a.state:
                st = {"host": a.host, "port": a.port, "core_id": conn.core_id, "device_id": did,
                      "token": data.get("token", ""), "device_key_pem": key.pem_text}
                fd = os.open(a.state, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
                with os.fdopen(fd, "w") as f:
                    json.dump(st, f)
        print(json.dumps(r), flush=True)
        conn.close()
    return 0


def cmd_bad_reveal(a):
    with tempfile.TemporaryDirectory(prefix="fid-approval-") as d:
        key = Key(d)
        conn = open_conn(a)
        r, nonce = request(conn, key, a.name, a.platform)
        if r.get("result") != "accepted":
            print(json.dumps({"error": "pair_request_refused", "reply": r}), flush=True)
            conn.close()
            return 1
        rid = (r.get("data") or {}).get("request_id", "")
        bad = bytearray(nonce)
        bad[0] ^= 1
        bad = bytes(bad)
        sig = key.sign(b"fidenne-pair-r1" + conn.exporter + conn.core_id.encode("ascii") + bad)
        rv = conn.call("pair.reveal", {"request_id": rid, "device_nonce": b64u(bad), "sig": b64u(sig)})
        print(json.dumps({"request_id": rid, "reply": rv, "result": rv.get("result", ""), "code": rv.get("code", "")}), flush=True)
        conn.close()
    return 0


def cmd_pending(a):
    with tempfile.TemporaryDirectory(prefix="fid-approval-") as d:
        key = Key(d)
        conn = open_conn(a, timeout=20)
        r, nonce = request(conn, key, a.name, a.platform)
        if r.get("result") != "accepted":
            print(json.dumps({"error": "pair_request_refused", "reply": r}), flush=True)
            conn.close()
            return 1
        data = r.get("data") or {}
        rid = data.get("request_id", "")
        try:
            cn = b64ud(data.get("core_nonce", ""))
        except Exception:
            cn = b""
        if len(cn) != 32:
            print(json.dumps({"error": "bad_core_nonce"}), flush=True)
            conn.close()
            return 1
        sk = hmac.new(conn.exporter, b"fidenne-sas-v1" + conn.core_id.encode("ascii") + key.spki + nonce + cn,
                      hashlib.sha256).digest()
        sas = "%06d" % (int.from_bytes(sk[:8], "big") % 1000000)
        sig = key.sign(b"fidenne-pair-r1" + conn.exporter + conn.core_id.encode("ascii") + nonce)
        rv = conn.call("pair.reveal", {"request_id": rid, "device_nonce": b64u(nonce), "sig": b64u(sig)})
        if rv.get("result") != "accepted" or (rv.get("data") or {}).get("state") != "pending":
            print(json.dumps({"error": "reveal_not_pending", "reply": rv}), flush=True)
            conn.close()
            return 1
        print(json.dumps({"status": "pending", "request_id": rid, "sas": sas,
                          "expires_in_sec": data.get("expires_in_sec")}), flush=True)
        reveal_id = rv.get("id")
        conn.sock.settimeout(a.timeout + 5)
        final = None
        while final is None:
            m = conn.recv()
            if m.get("id") == reveal_id and m.get("result") in ("ok", "refused"):
                final = m
        if final.get("result") != "ok":
            print(json.dumps({"final": "refused", "code": final.get("code", "")}), flush=True)
            conn.close()
            return 0
        fd = final.get("data") or {}
        did = fd.get("device_id", "")
        exp = hmac.new(sk, b"fidenne-pair-s2" + conn.exporter + conn.core_id.encode("ascii") +
                       did.encode("ascii"), hashlib.sha256).digest()
        try:
            got = b64ud(fd.get("server_proof", ""))
        except Exception:
            got = b""
        proof_ok = hmac.compare_digest(exp, got) and fd.get("core_id") == conn.core_id
        auth_ok = False
        auth_role = ""
        info_ok = False
        info_role = ""
        if proof_ok:
            try:
                nonce_h = b64ud(conn.hello.get("nonce", ""))
            except Exception:
                nonce_h = b""
            sig_a = key.sign(b"fidenne-auth-v1" + nonce_h + conn.exporter)
            ar = conn.call("auth", {"device_id": did, "token": fd.get("token", ""), "sig": b64u(sig_a)})
            auth_ok = ar.get("result") == "ok"
            if auth_ok:
                ad = ar.get("data") or {}
                auth_role = ad.get("role", "")
                ir = conn.call("core.info", {})
                info_ok = ir.get("result") == "ok"
                if isinstance(ir.get("data"), dict):
                    info_role = ir["data"].get("role", "")
        print(json.dumps({"final": "ok", "device_id": did, "role": fd.get("role", ""), "proof_ok": proof_ok,
                          "core_id_ok": fd.get("core_id") == conn.core_id, "auth_ok": auth_ok,
                          "auth_role": auth_role, "info_ok": info_ok, "info_role": info_role}), flush=True)
        conn.close()
    return 0


def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest="mode", required=True)

    def common(sp):
        sp.add_argument("--host", required=True)
        sp.add_argument("--port", type=int, required=True)
        sp.add_argument("--src", default="")
        sp.add_argument("--core-id", default="")

    sp = sub.add_parser("pair-request")
    common(sp)
    sp.add_argument("--name", required=True)
    sp.add_argument("--platform", required=True)
    sp.set_defaults(func=cmd_pair_request)

    sp = sub.add_parser("v1-pair")
    common(sp)
    sp.add_argument("--code", required=True)
    sp.add_argument("--state", default="")
    sp.add_argument("--name", default="")
    sp.add_argument("--platform", default="")
    sp.set_defaults(func=cmd_v1_pair)

    sp = sub.add_parser("bad-reveal")
    common(sp)
    sp.add_argument("--name", required=True)
    sp.add_argument("--platform", required=True)
    sp.set_defaults(func=cmd_bad_reveal)

    sp = sub.add_parser("request-pending")
    common(sp)
    sp.add_argument("--name", required=True)
    sp.add_argument("--platform", required=True)
    sp.add_argument("--timeout", type=float, default=30)
    sp.set_defaults(func=cmd_pending)

    a = p.parse_args()
    try:
        rc = a.func(a)
    except Exception as e:
        print(json.dumps({"error": "exception", "detail": str(e)}), flush=True)
        rc = 1
    return rc


sys.exit(main())
PY

echo "== 1. fresh Core: claim code on stdout, not in logs/diag/status; hello"
start_core "$CFG" "$MAIN_OUT" || { bad "daemon start"; tail -30 "$WORK/cored.err"; exit 1; }
ok "daemon started (pid $CORE_PID)"
if wait_claim_code "$MAIN_OUT"; then ok "claim code and QR printed on stdout"; else bad "claim code and QR printed on stdout"; exit 1; fi
CODE1=$CLAIM_CODE; PRETTY1=$CLAIM_PRETTY
echo "   claim code: $PRETTY1"
check "stdout carries the QR prompt and block matrix" bash -c "grep -aq 'Open Fidenne, choose \"Add Core\"' '$MAIN_OUT' && grep -aq '█' '$MAIN_OUT'"
check "stdout carries the claim code line" grep -aqF "Claim code: $PRETTY1" "$MAIN_OUT"
check "claim code is not in logs/core.log" bash -c "! grep -qaF '$CODE1' '$CFG/logs/core.log' && ! grep -qaF '$PRETTY1' '$CFG/logs/core.log'"
D=$("$CORE" diag export --out "$WORK/diag.tar.gz" 2>&1)
rm -rf "$WORK/diag"; mkdir -p "$WORK/diag"; tar -xzf "$WORK/diag.tar.gz" -C "$WORK/diag"
check "claim code is not in a diagnostic bundle" bash -c "! grep -rqaF '$CODE1' '$WORK/diag' && ! grep -rqaF '$PRETTY1' '$WORK/diag'"
check "status page (unclaimed): contract keys, no claim code" \
  python3 "$HERE/status_page_check.py" open "$LAN_IP" "$PORT" unclaimed "$WORK" "$CODE1" "$PRETTY1"
H=$(raw_hello "$LAN_IP" "$PORT"); echo "   $H"
CID=$(python3 -c "import json,sys; print(json.loads(sys.argv[1]).get('core_id',''))" "$H")
check "hello: claimed false, pairing_open true, claim_expires_in_sec 1..1800, claim features" python3 - "$H" "$CODE1" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
f = d.get('features', [])
ok = (d.get('claimed') is False and d.get('pairing_open') is True and
      isinstance(d.get('claim_expires_in_sec'), int) and 1 <= d['claim_expires_in_sec'] <= 1800 and
      {'claim.1', 'pair.approve.1', 'admin.1'} <= set(f) and sys.argv[2] not in json.dumps(d))
sys.exit(0 if ok else 1)
PY
R=$(python3 "$WORK/approval.py" pair-request --host "$LAN_IP" --port "$PORT" --src "$LAN_IP" \
      --core-id "$CID" --name "Unclaimed phone" --platform android)
echo "   pair.request on unclaimed Core: $R"
check "pair.request on an unclaimed Core -> not_claimed" \
  [ "$(jq_ "d.get('result') == 'refused' and d.get('code') == 'not_claimed'" <<<"$R")" = True ]

echo "== 2. claim with the code"
R=$("$TOOL" --state "$WORK/claim1.json" pair "$LAN_IP" "$PORT" "$CODE1" --core-id "$CID" --name "Claimer" --platform linux)
echo "   $R"
check "first device claims with the code and becomes owner" \
  [ "$(jq_ "d.get('paired') is True and d.get('role') == 'owner'" <<<"$R")" = True ]
ADMIN_STATE="$WORK/claim1.json"
R=$("$TOOL" --state "$WORK/claim2.json" pair "$LAN_IP" "$PORT" "$CODE1" 2>/dev/null || true)
echo "   second claim: $R"
check "second claim with the same code -> pairing_closed" \
  [ "$(jq_ "d.get('paired') is False and d.get('code') == 'pairing_closed'" <<<"$R")" = True ]
H=$(raw_hello "$LAN_IP" "$PORT")
check "hello after claim: claimed true, pairing_open false, no claim_expires_in_sec" python3 - "$H" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
sys.exit(0 if d.get('claimed') is True and d.get('pairing_open') is False and 'claim_expires_in_sec' not in d else 1)
PY
if wait_status_ready; then ok "status page state becomes ready"; else bad "status page state becomes ready"; fi
check "status page (claimed): ready, no claim code" python3 - "$LAN_IP" "$PORT" "$CODE1" "$PRETTY1" <<'PY'
import json, socket, sys
host, port, c1, c2 = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
s = socket.create_connection((host, port), timeout=5)
s.sendall(b"GET /status.json HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
b = b""
while True:
    d = s.recv(65536)
    if not d: break
    b += d
s.close()
body = b.partition(b"\r\n\r\n")[2].decode("utf-8", "replace")
d = json.loads(body)
sys.exit(0 if d.get("state") == "ready" and c1 not in body and c2 not in body else 1)
PY

echo "== 3. claim lockout is per source; another source can still claim"
stop_core
rm -rf "$CFG"; mkdir -p "$CFG"; export FIDENNE_CONFIG_DIR="$CFG"
start_core "$CFG" "$MAIN_OUT" || { bad "daemon start (lockout)"; tail -30 "$WORK/cored.err"; exit 1; }
if wait_claim_code "$MAIN_OUT"; then ok "fresh Core claim code printed"; else bad "fresh Core claim code printed"; exit 1; fi
CODE3=$CLAIM_CODE
H=$(raw_hello "$LAN_IP" "$PORT"); CID=$(python3 -c "import json,sys; print(json.loads(sys.argv[1]).get('core_id',''))" "$H")
for i in 1 2 3; do
  R=$(python3 "$WORK/approval.py" v1-pair --host "$LAN_IP" --port "$PORT" --src "$LAN_IP" --code "AAAA-BBBB-CCCC")
  echo "   wrong code $i from $LAN_IP: $R"
  if [ "$i" = 1 ]; then check "1st wrong code from $LAN_IP -> unauthenticated" \
      [ "$(jq_ "d.get('result') == 'refused' and d.get('code') == 'unauthenticated'" <<<"$R")" = True ]; fi
  if [ "$i" = 2 ]; then check "2nd wrong code from $LAN_IP -> unauthenticated" \
      [ "$(jq_ "d.get('result') == 'refused' and d.get('code') == 'unauthenticated'" <<<"$R")" = True ]; fi
  if [ "$i" = 3 ]; then check "3rd wrong code from $LAN_IP -> pairing_locked retry_after_sec 60" python3 - "$R" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
data = d.get('data') if isinstance(d.get('data'), dict) else {}
sys.exit(0 if d.get('result') == 'refused' and d.get('code') == 'pairing_locked' and data.get('retry_after_sec') == 60 else 1)
PY
  fi
done
R=$(python3 "$WORK/approval.py" v1-pair --host "$LAN_IP" --port "$PORT" --src "$LAN_IP2" --code "$CODE3" \
      --core-id "$CID" --state "$WORK/owner3.json")
echo "   claim from $LAN_IP2 while $LAN_IP is locked: $R"
check "other LAN source claims successfully while first source is locked (owner)" \
  [ "$(jq_ "d.get('result') == 'ok' and d.get('data',{}).get('role') == 'owner'" <<<"$R")" = True ]
ADMIN_STATE="$WORK/owner3.json"

echo "== 4. two clients with the right code: one owner, one pairing_closed (20 rounds)"
stop_core
RACE_BAD=0
for round in $(seq 1 20); do
  rc="$WORK/race-$round"; rcfg="$rc/config"; rout="$rc/cored.out"
  rm -rf "$rc"; mkdir -p "$rcfg"
  if ! start_core "$rcfg" "$rout" || ! wait_claim_code "$rout"; then
    echo "   round $round: daemon/claim code failed"; RACE_BAD=$((RACE_BAD+1)); stop_core; continue
  fi
  rcode=$CLAIM_CODE
  "$TOOL" --state "$rc/a.json" pair "$LAN_IP" "$PORT" "$rcode" > "$rc/1.out" 2>&1 &
  p1=$!
  "$TOOL" --state "$rc/b.json" pair "$LAN_IP" "$PORT" "$rcode" > "$rc/2.out" 2>&1 &
  p2=$!
  wait "$p1" 2>/dev/null || true; wait "$p2" 2>/dev/null || true
  stop_core
  res=$(python3 - "$rc/1.out" "$rc/2.out" <<'PY'
import json, sys
outs = []
for p in sys.argv[1:3]:
    try:
        lines = [x for x in open(p, errors='replace').read().splitlines() if x.strip()]
        outs.append(json.loads(lines[-1]))
    except Exception:
        outs.append({})
paired = [o for o in outs if o.get('paired') is True]
closed = [o for o in outs if o.get('paired') is False and o.get('code') == 'pairing_closed']
print("1" if len(paired) == 1 and paired[0].get('role') == 'owner' and len(closed) == 1 else "0")
PY
)
  if [ "$res" = 1 ]; then
    echo "   round $round: one owner, one pairing_closed"
  else
    RACE_BAD=$((RACE_BAD+1))
    echo "   round $round: BAD: $(cat "$rc/1.out") | $(cat "$rc/2.out")"
  fi
done
check "20 fresh-Core rounds: always one owner and one pairing_closed" [ "$RACE_BAD" = 0 ]
start_core "$CFG" "$MAIN_OUT" || { bad "restart main Core after race rounds"; tail -30 "$WORK/cored.err"; exit 1; }
ok "main Core restarted"

echo "== 5. recovery: claim file, old owner becomes admin; unremovable claim file"
OLD_STATE="$WORK/owner3.json"
CID=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['core_id'])" "$OLD_STATE")
touch "$CFG/claim"
stop_core
start_core "$CFG" "$MAIN_OUT" || { bad "restart with claim file"; tail -30 "$WORK/cored.err"; exit 1; }
if wait_claim_code "$MAIN_OUT"; then ok "claim file opens the claim window on start (banner + QR)"; else bad "claim file opens the claim window on start"; exit 1; fi
CODE5=$CLAIM_CODE
check "recovery banner says the present owner becomes an admin" grep -aq 'the owner until now becomes an admin' "$MAIN_OUT"
R=$("$TOOL" --state "$WORK/owner5.json" pair "$LAN_IP" "$PORT" "$CODE5" --core-id "$CID" --name "Recovery phone" --platform android)
echo "   $R"
check "new device claims recovery window and becomes owner" \
  [ "$(jq_ "d.get('paired') is True and d.get('role') == 'owner'" <<<"$R")" = True ]
check "claim file is removed after a successful claim" [ ! -e "$CFG/claim" ]
R=$("$TOOL" --state "$OLD_STATE" call core.info '{}')
check "old owner is admin and still signs in" \
  [ "$(jq_ "d.get('result') == 'ok' and d.get('data',{}).get('role') == 'admin'" <<<"$R")" = True ]
ADMIN_STATE="$WORK/owner5.json"

UNREMOVABLE=0
touch "$CFG/claim"
if [ "$(id -u)" = 0 ]; then
  if command -v chattr >/dev/null 2>&1 && chattr +i "$CFG/claim" 2>/dev/null; then
    FIXED_CLAIM=1; UNREMOVABLE=1
  else
    FIXED_CLAIM=0
  fi
else
  if chmod 0555 "$CFG" 2>/dev/null; then RO_DIR=1; UNREMOVABLE=1; fi
fi
if [ "$UNREMOVABLE" = 0 ]; then
  echo "SKIP  unremovable claim file (root bypasses DAC and chattr +i is unavailable here)"
  rm -f "$CFG/claim"
  restore_unremovable
else
  stop_core
  if start_core "$CFG" "$MAIN_OUT" && wait_claim_code "$MAIN_OUT"; then
    CODE6=$CLAIM_CODE
    LINES_BEFORE=$(grep -c claim_file_left "$CFG/logs/core.log" 2>/dev/null || true)
    R=$("$TOOL" --state "$WORK/owner6.json" pair "$LAN_IP" "$PORT" "$CODE6" --core-id "$CID" --name "Locked file phone" --platform ios)
    check "claim with an unremovable claim file still succeeds" \
      [ "$(jq_ "d.get('paired') is True and d.get('role') == 'owner'" <<<"$R")" = True ]
    for _ in $(seq 1 50); do
      grep -q claim_file_left "$CFG/logs/core.log" 2>/dev/null && break
      sleep 0.1
    done
    LINES_AFTER=$(grep -c claim_file_left "$CFG/logs/core.log" 2>/dev/null || true)
    check "unlink failure is logged as claim_file_left" [ "${LINES_AFTER:-0}" -gt "${LINES_BEFORE:-0}" ]
    check "unremovable claim file is left in place" [ -e "$CFG/claim" ]
    stop_core
    if start_core "$CFG" "$MAIN_OUT" && wait_claim_code "$MAIN_OUT"; then
      ok "left claim file opens the window again on the next start"
    else
      bad "left claim file opens the window again on the next start"
    fi
    H=$(raw_hello "$LAN_IP" "$PORT")
    check "left claim file: hello claimed true, pairing_open true, claim_expires_in_sec present" python3 - "$H" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
sys.exit(0 if d.get('claimed') is True and d.get('pairing_open') is True and
         isinstance(d.get('claim_expires_in_sec'), int) and 1 <= d['claim_expires_in_sec'] <= 1800 else 1)
PY
    stop_core
  else
    bad "unremovable claim file: window opened"
    stop_core
  fi
  restore_unremovable
  rm -f "$CFG/claim"
fi

echo "== 6. fidenne-core claim without a restart"
rm -f "$CFG/claim"
stop_core
start_core "$CFG" "$MAIN_OUT" || { bad "daemon start for claim.open"; tail -30 "$WORK/cored.err"; exit 1; }
SZ=$(stat -c %s "$MAIN_OUT")
R=$(admin_call claim.open)
echo "   admin claim.open: $R"
check "admin claim.open returns ok with expires_in_sec and no code field" python3 - "$R" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
sys.exit(0 if d.get('ok') is True and isinstance(d.get('expires_in_sec'), int) and
         1 <= d['expires_in_sec'] <= 1800 and 'code' not in d else 1)
PY
if wait_slice_code "$MAIN_OUT" "$SZ"; then ok "claim.open prints recovery banner and code to daemon stdout"; else bad "claim.open prints recovery banner and code to daemon stdout"; fi
CODEA=$CLAIM_CODE; PRETTYA=$CLAIM_PRETTY
cp "$WORK/slice.out" "$WORK/claim-open.slice"
check "admin socket response never contains the claim code" python3 - "$R" "$CODEA" "$PRETTYA" <<'PY'
import sys
sys.exit(0 if sys.argv[2] not in sys.argv[1] and sys.argv[3] not in sys.argv[1] else 1)
PY
check "claim.open recovery banner on stdout" grep -aq 'the owner until now becomes an admin' "$WORK/claim-open.slice"
R=$("$TOOL" --state "$WORK/owner7.json" pair "$LAN_IP" "$PORT" "$CODEA" --core-id "$CID" --name "Prompt claim" --platform windows)
check "claim with the claim.open code succeeds (owner)" \
  [ "$(jq_ "d.get('paired') is True and d.get('role') == 'owner'" <<<"$R")" = True ]
ADMIN_STATE="$WORK/owner7.json"

SZ=$(stat -c %s "$MAIN_OUT")
COUT=$("$CORE" claim 2>&1)
echo "   fidenne-core claim: $COUT"
check "fidenne-core claim says the claim window is open" grep -q 'Claim window open for 30 minutes' <<<"$COUT"
if wait_slice_code "$MAIN_OUT" "$SZ"; then ok "fidenne-core claim prints recovery banner and code to daemon stdout"; else bad "fidenne-core claim prints recovery banner and code to daemon stdout"; fi
CODEB=$CLAIM_CODE; PRETTYB=$CLAIM_PRETTY
cp "$WORK/slice.out" "$WORK/cli-claim.slice"
check "fidenne-core claim output never contains the code" python3 - "$COUT" "$CODEB" "$PRETTYB" <<'PY'
import sys
sys.exit(0 if sys.argv[2] not in sys.argv[1] and sys.argv[3] not in sys.argv[1] else 1)
PY
check "fidenne-core claim banner has recovery wording" grep -aq 'the owner until now becomes an admin' "$WORK/cli-claim.slice"
R=$("$TOOL" --state "$WORK/owner8.json" pair "$LAN_IP" "$PORT" "$CODEB" --core-id "$CID" --name "CLI claim" --platform linux)
check "claim with the CLI-opened window succeeds (owner)" \
  [ "$(jq_ "d.get('paired') is True and d.get('role') == 'owner'" <<<"$R")" = True ]
ADMIN_STATE="$WORK/owner8.json"

echo "== 7. approval + SAS (pair.request / pair.reveal)"
if start_events 3500; then ok "pairing event subscription ready"; else bad "pairing event subscription ready"; fi
if begin_pending "$LAN_IP" "$LAN_IP2" "New phone" android 25; then
  echo "   pending $RID sas=$SAS"
  R=$(admin_tool_call admin.pairing.requests)
  check "admin.pairing.requests lists the pending request with its SAS and name/platform" python3 - "$R" "$RID" "$SAS" <<'PY'
import json, sys
d = json.loads(sys.argv[1]); rid, sas = sys.argv[2], sys.argv[3]
reqs = (d.get('data') or {}).get('requests', []) if d.get('result') == 'ok' and isinstance(d.get('data'), dict) else []
m = [x for x in reqs if x.get('request_id') == rid]
ok = (len(m) == 1 and m[0].get('sas') == sas and m[0].get('name') == 'New phone' and
      m[0].get('platform') == 'android' and m[0].get('peer_class') == 'lan' and
      isinstance(m[0].get('expires_in_sec'), int) and 1 <= m[0]['expires_in_sec'] <= 120)
sys.exit(0 if ok else 1)
PY
  R=$(admin_tool_call admin.pairing.approve "{\"request_id\":\"$RID\",\"role\":\"admin\"}")
  check "admin.pairing.approve returns ok with a device_id" python3 - "$R" <<'PY'
import json, re, sys
d = json.loads(sys.argv[1])
did = (d.get('data') or {}).get('device_id', '') if isinstance(d.get('data'), dict) else ''
sys.exit(0 if d.get('result') == 'ok' and isinstance(did, str) and re.fullmatch('[0-9a-hjkmnp-tv-z]{26}', did) else 1)
PY
  wait "$PEND_PID" 2>/dev/null || true
  SECOND=$(sed -n '2p' "$WORK/pending.out")
  echo "   final: $SECOND"
  check "client got final ok with verified server_proof and signed in as admin" python3 - "$SECOND" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
ok = (d.get('final') == 'ok' and d.get('proof_ok') is True and d.get('core_id_ok') is True and
      d.get('auth_ok') is True and d.get('role') == 'admin' and d.get('auth_role') == 'admin' and
      d.get('info_ok') is True and d.get('info_role') == 'admin')
sys.exit(0 if ok else 1)
PY
  wait "$EVPID" 2>/dev/null || true
  check "admin heard pairing/requested with the client's SAS, then approved" python3 - "$WORK/events.out" "$RID" "$SAS" <<'PY'
import json, sys
evs = []
for line in open(sys.argv[1], errors='replace'):
    line = line.strip()
    if not line.startswith('{'):
        continue
    try:
        j = json.loads(line)
    except Exception:
        continue
    if j.get('topic') == 'pairing' and isinstance(j.get('data'), dict):
        evs.append(j['data'])
rid, sas = sys.argv[2], sys.argv[3]
req = [x for x in evs if x.get('change') == 'requested' and x.get('request_id') == rid]
ok = (len(req) == 1 and isinstance(req[0].get('sas'), str) and len(req[0]['sas']) == 6 and
      req[0]['sas'].isdigit() and req[0]['sas'] == sas and req[0].get('peer_class') == 'lan' and
      req[0].get('name') == 'New phone' and req[0].get('platform') == 'android' and
      any(x.get('change') == 'approved' and x.get('request_id') == rid for x in evs))
sys.exit(0 if ok else 1)
PY
else
  bad "pair.request/reveal on a claimed LAN Core"
fi

echo "== 7b. approval over the Tailscale address"
if begin_pending "$TS_IP" "$TS_IP" "Tailscale phone" linux 25; then
  echo "   pending $RID sas=$SAS"
  R=$(admin_tool_call admin.pairing.requests)
  check "pending request shows peer_class tailscale" python3 - "$R" "$RID" "$SAS" <<'PY'
import json, sys
d = json.loads(sys.argv[1]); rid, sas = sys.argv[2], sys.argv[3]
reqs = (d.get('data') or {}).get('requests', []) if d.get('result') == 'ok' and isinstance(d.get('data'), dict) else []
m = [x for x in reqs if x.get('request_id') == rid]
sys.exit(0 if len(m) == 1 and m[0].get('sas') == sas and m[0].get('peer_class') == 'tailscale' else 1)
PY
  R=$(admin_tool_call admin.pairing.approve "{\"request_id\":\"$RID\"}")
  check "Tailscale approval returns ok" [ "$(jq_ "d.get('result') == 'ok'" <<<"$R")" = True ]
  wait "$PEND_PID" 2>/dev/null || true
  SECOND=$(sed -n '2p' "$WORK/pending.out")
  echo "   final: $SECOND"
  check "Tailscale approval: client verifies server_proof and signs in (listener)" python3 - "$SECOND" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
ok = (d.get('final') == 'ok' and d.get('proof_ok') is True and d.get('core_id_ok') is True and
      d.get('auth_ok') is True and d.get('role') == 'listener' and d.get('auth_role') == 'listener')
sys.exit(0 if ok else 1)
PY
else
  bad "pair.request/reveal over the Tailscale address"
fi

echo "== 7c. deny flow and rate limit"
if start_events 3000; then ok "pairing event subscription ready (deny)"; else bad "pairing event subscription ready (deny)"; fi
if begin_pending "$LAN_IP" "$LAN_IP2" "Denied phone" ios 25; then
  R=$(admin_tool_call admin.pairing.deny "{\"request_id\":\"$RID\"}")
  check "admin.pairing.deny returns ok" [ "$(jq_ "d.get('result') == 'ok'" <<<"$R")" = True ]
  wait "$PEND_PID" 2>/dev/null || true
  SECOND=$(sed -n '2p' "$WORK/pending.out")
  echo "   final: $SECOND"
  check "denied client gets refused denied" [ "$(jq_ "d.get('final') == 'refused' and d.get('code') == 'denied'" <<<"$SECOND")" = True ]
  R=$(python3 "$WORK/approval.py" pair-request --host "$LAN_IP" --port "$PORT" --src "$LAN_IP2" \
        --name "Retry phone" --platform ios)
  echo "   immediate retry: $R"
  check "immediate retry from the denied source -> rate_limited" \
    [ "$(jq_ "d.get('result') == 'refused' and d.get('code') == 'rate_limited'" <<<"$R")" = True ]
  wait "$EVPID" 2>/dev/null || true
  check "admin heard pairing/denied" python3 - "$WORK/events.out" "$RID" <<'PY'
import json, sys
rid = sys.argv[2]
for line in open(sys.argv[1], errors='replace'):
    line = line.strip()
    if not line.startswith('{'):
        continue
    try:
        j = json.loads(line)
    except Exception:
        continue
    data = j.get('data') if isinstance(j.get('data'), dict) else {}
    if j.get('topic') == 'pairing' and data.get('change') == 'denied' and data.get('request_id') == rid:
        sys.exit(0)
sys.exit(1)
PY
else
  bad "approval request for deny flow"
  wait "$EVPID" 2>/dev/null || true
fi

echo "== 7d. approval expiry after 120 s"
if begin_pending "$LAN_IP" "$LAN_IP" "Expiring phone" android 140; then
  echo "   waiting 120 s for request $RID to expire (started $(date +%T))..."
  wait "$PEND_PID" 2>/dev/null || true
  SECOND=$(sed -n '2p' "$WORK/pending.out")
  echo "   final: $SECOND"
  check "client gets refused expired after 120 s" \
    [ "$(jq_ "d.get('final') == 'refused' and d.get('code') == 'expired'" <<<"$SECOND")" = True ]
  R=$(admin_tool_call admin.pairing.requests)
  check "expired request is gone from admin.pairing.requests" python3 - "$R" "$RID" <<'PY'
import json, sys
d = json.loads(sys.argv[1]); rid = sys.argv[2]
reqs = (d.get('data') or {}).get('requests', []) if d.get('result') == 'ok' and isinstance(d.get('data'), dict) else []
sys.exit(0 if all(x.get('request_id') != rid for x in reqs) else 1)
PY
else
  bad "approval request for expiry flow"
fi

echo "== 7e. requester killed after reveal -> withdrawn, approve not_found, no device row"
if start_events 3000; then ok "pairing event subscription ready (withdrawn)"; else bad "pairing event subscription ready (withdrawn)"; fi
if begin_pending "$LAN_IP" "$LAN_IP" "Gone phone" android 30; then
  DEVS_BEFORE=$(admin_tool_call admin.devices.list | jq_ "len(d.get('data',{}).get('devices',[]))")
  kill -KILL "$PEND_PID" 2>/dev/null; wait "$PEND_PID" 2>/dev/null || true
  for _ in $(seq 1 80); do
    grep -q "$RID" "$WORK/events.out" 2>/dev/null && grep -q '"withdrawn"' "$WORK/events.out" 2>/dev/null && break
    sleep 0.1
  done
  R=$(admin_tool_call admin.pairing.approve "{\"request_id\":\"$RID\"}")
  check "approve after requester is gone -> not_found" \
    [ "$(jq_ "d.get('result') == 'refused' and d.get('code') == 'not_found'" <<<"$R")" = True ]
  R=$(admin_tool_call admin.devices.list)
  check "withdrawn request creates no new device row" python3 - "$R" "$DEVS_BEFORE" <<'PY'
import json, sys
d = json.loads(sys.argv[1]); n = int(sys.argv[2])
devs = (d.get('data') or {}).get('devices', []) if d.get('result') == 'ok' and isinstance(d.get('data'), dict) else []
sys.exit(0 if len(devs) == n else 1)
PY
  wait "$EVPID" 2>/dev/null || true
  check "admin heard pairing/withdrawn" python3 - "$WORK/events.out" "$RID" <<'PY'
import json, sys
rid = sys.argv[2]
for line in open(sys.argv[1], errors='replace'):
    line = line.strip()
    if not line.startswith('{'):
        continue
    try:
        j = json.loads(line)
    except Exception:
        continue
    data = j.get('data') if isinstance(j.get('data'), dict) else {}
    if j.get('topic') == 'pairing' and data.get('change') == 'withdrawn' and data.get('request_id') == rid:
        sys.exit(0)
sys.exit(1)
PY
else
  bad "approval request for withdrawal flow"
  wait "$EVPID" 2>/dev/null || true
fi

echo "== 7f. reveal with a wrong nonce bit -> unauthenticated, dropped bad_reveal"
if start_events 3000; then ok "pairing event subscription ready (bad_reveal)"; else bad "pairing event subscription ready (bad_reveal)"; fi
R=$(python3 "$WORK/approval.py" bad-reveal --host "$LAN_IP" --port "$PORT" --src "$LAN_IP" \
      --name "Bad reveal" --platform linux)
echo "   $R"
check "reveal with a wrong nonce bit -> unauthenticated" \
  [ "$(jq_ "d.get('result') == 'refused' and d.get('code') == 'unauthenticated'" <<<"$R")" = True ]
RID=$(jq_ "d.get('request_id','')" <<<"$R")
wait "$EVPID" 2>/dev/null || true
check "admin heard pairing/dropped with reason bad_reveal" python3 - "$WORK/events.out" "$RID" <<'PY'
import json, sys
rid = sys.argv[2]
for line in open(sys.argv[1], errors='replace'):
    line = line.strip()
    if not line.startswith('{'):
        continue
    try:
        j = json.loads(line)
    except Exception:
        continue
    data = j.get('data') if isinstance(j.get('data'), dict) else {}
    if (j.get('topic') == 'pairing' and data.get('change') == 'dropped' and
            data.get('request_id') == rid and data.get('reason') == 'bad_reveal'):
        sys.exit(0)
sys.exit(1)
PY

echo "== 8. clock"
if command -v faketime >/dev/null 2>&1 || ldconfig -p 2>/dev/null | grep -q libfaketime; then
  echo "NOTE  libfaketime is available; monotonic window expiry/backoff behaviour is owned by fidenne-pairing-tests"
else
  echo "NOTE  libfaketime not available: monotonic clock tests are owned by fidenne-pairing-tests"
fi

echo "== 9. v1 client claims a fresh Core with the claim code"
stop_core
VCFG="$WORK/v1-config"; VOUT="$WORK/v1-cored.out"
rm -rf "$VCFG"; mkdir -p "$VCFG"
if start_core "$VCFG" "$VOUT" && wait_claim_code "$VOUT"; then
  VCODE=$CLAIM_CODE
  R=$("$CLIENT" --state "$WORK/v1.json" pair "$LAN_IP" "$PORT" "$VCODE")
  echo "   $R"
  check "v1 client (fidenne-core-client pair) claims the fresh Core" grep -q '"paired":true' <<<"$R"
  R=$("$CLIENT" --state "$WORK/v1.json" info)
  check "v1 claimed device signs in as owner" \
    [ "$(jq_ "d.get('result') == 'ok' and d.get('data',{}).get('role') == 'owner'" <<<"$R")" = True ]
else
  bad "fresh Core for v1 client claim"
fi
stop_core

echo
echo "RESULT: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
