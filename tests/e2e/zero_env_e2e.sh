#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Zero-environment release journey E2E (C-15, PROTOCOL.md §7-8).
#
# Usage: tests/e2e/zero_env_e2e.sh <build-dir> [--image <tag>]
#
# Runs fidenne-cored with only FIDENNE_HOST_TYPE=docker and an empty config folder
# (no FIDENNE_MUSIC_ROOTS / FIDENNE_SERVE_ENABLED / port overrides) and exercises
# the whole owner journey: claim, discovery, folders, scan, playback, approval+SAS,
# deny/rate-limit, revoke, restart persistence, recovery, diagnostics, shutdown and
# four hostile cases. Without --image it builds an isolated network of veth pairs and
# network namespaces (Core 10.78.0.2, device A 10.78.0.3, device B 10.78.0.4) and a
# private mount namespace for /nas/music. With --image it runs the C-10 container
# image on an internal Docker network with the same addresses.
set -uo pipefail

usage() {
    echo "usage: tests/e2e/zero_env_e2e.sh <build-dir> [--image <tag>]" >&2
}

if [ $# -lt 1 ]; then usage; exit 64; fi
ORIG_ARGS=("$@")
BUILD=$(cd "$1" 2>/dev/null && pwd) || { echo "zero_env_e2e: build dir not found: $1" >&2; exit 2; }
shift
IMAGE=""
while [ $# -gt 0 ]; do
    case "$1" in
        --image)
            [ $# -ge 2 ] || { usage; exit 64; }
            IMAGE=$2
            shift 2
            ;;
        *) echo "zero_env_e2e: unknown option: $1" >&2; usage; exit 64 ;;
    esac
done

HERE=$(cd "$(dirname "$0")" && pwd)

# Without an image, keep the /nas mount private to this test with a private mount
# namespace (and restore any /nas directory we had to create for the mount point).
if [ -z "$IMAGE" ] && [ "${ZERO_ENV_MNTNS:-0}" != 1 ]; then
    command -v unshare >/dev/null 2>&1 || {
        echo "zero_env_e2e: missing privilege: unshare (util-linux) is required for the private /nas mount namespace" >&2
        exit 2
    }
    if ! unshare -m --propagation private true 2>/dev/null; then
        echo "zero_env_e2e: missing privilege: root (or CAP_NET_ADMIN for 'ip netns' and CAP_SYS_ADMIN for the private mount namespace) is required for unshare -m / /nas/music" >&2
        exit 2
    fi
    export ZERO_ENV_MNTNS=1
    exec unshare -m --propagation private bash "$0" "${ORIG_ARGS[@]}"
fi

# Start from a clean environment: the journey must not inherit any FIDENNE_* override.
while IFS='=' read -r k _; do
    case "$k" in FIDENNE_*) unset "$k" ;; esac
done < <(env)
export PYTHONDONTWRITEBYTECODE=1
export PYTHONPATH="$HERE${PYTHONPATH:+:$PYTHONPATH}"

for b in fidenne-cored fidenne-core fidenne-core-client fidenne-scan-worker; do
    [ -x "$BUILD/$b" ] || { echo "zero_env_e2e: missing executable: $BUILD/$b" >&2; exit 2; }
done
for c in ip python3 openssl tar sha256sum ffmpeg; do
    command -v "$c" >/dev/null 2>&1 || { echo "zero_env_e2e: missing required tool: $c" >&2; exit 2; }
done
if [ -n "$IMAGE" ]; then
    command -v docker >/dev/null 2>&1 || { echo "zero_env_e2e: missing required tool: docker" >&2; exit 2; }
else
    for c in unshare mount umount; do
        command -v "$c" >/dev/null 2>&1 || { echo "zero_env_e2e: missing required tool: $c" >&2; exit 2; }
    done
fi
HAS_OPUSDEC=0
command -v opusdec >/dev/null 2>&1 && HAS_OPUSDEC=1

CLIENT="$BUILD/fidenne-core-client"
WORK=$(mktemp -d /tmp/fidenne-zero-e2e.XXXXXX) || { echo "zero_env_e2e: mktemp failed" >&2; exit 2; }
CFG="$WORK/config"
MUSIC_DIR="$WORK/music"
mkdir -p "$CFG" "$MUSIC_DIR" "$WORK/fetch"
CORE_HOST=10.78.0.2
PORT=19420
SUF=$$
NS_CORE="fzc$SUF"
NS_A="fza$SUF"
NS_B="fzb$SUF"
CNAME="fidenne-zero-$SUF"
NET="fidenne-zero-net-$SUF"
VC_A="zc$SUF"; VD_A="zd$SUF"
VC_B="zc${SUF}b"; VD_B="zd${SUF}b"
VH_A="zh$SUF"; VH_B="zh${SUF}b"

PASS=0
FAIL=0
FAILED=0
LAST_FAIL=""
CORE_PID=""
NET_CREATED=0
CORE_CONTAINER=0
CREATED_NAS=0
NAS_MOUNTED=0
MUSIC_BOUND=0
ADMIN_STATE="$WORK/devA.json"
BG_PIDS=()

ok()    { PASS=$((PASS+1)); echo "PASS  $*"; }
bad()   { FAIL=$((FAIL+1)); FAILED=1; LAST_FAIL="$*"; echo "FAIL  $*"; }
check() { local name=$1; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }
fail_now() { bad "$*"; exit 1; }
now_ms() { python3 -c 'import time; print(int(time.monotonic()*1000))'; }
pretty_code() { printf '%s-%s-%s' "${1:0:4}" "${1:4:4}" "${1:8:4}"; }
missing_privilege() {
    echo "zero_env_e2e: missing privilege ($1): root or CAP_NET_ADMIN is required for 'ip netns' network namespaces (and CAP_SYS_ADMIN for the private /nas mount namespace)" >&2
    exit 2
}

refresh_log() {
    if [ -n "$IMAGE" ] && [ "$CORE_CONTAINER" = 1 ]; then
        docker logs "$CNAME" > "$WORK/cored.log" 2>&1 || true
    fi
}

core_cmd() {
    if [ -n "$IMAGE" ]; then
        docker exec "$CNAME" fidenne-core "$@"
    else
        ip netns exec "$NS_CORE" env FIDENNE_CONFIG_DIR="$CFG" "$BUILD/fidenne-core" "$@"
    fi
}

call_admin() {
    local cmd=$1
    shift
    local args='{}'
    if [ $# -gt 0 ]; then args=$1; shift; fi
    ip netns exec "$NS_A" "$CLIENT" --state "$ADMIN_STATE" call "$cmd" "$args" "$@"
}

call_b() {
    local cmd=$1
    shift
    local args='{}'
    if [ $# -gt 0 ]; then args=$1; shift; fi
    ip netns exec "$NS_B" "$CLIENT" --state "$WORK/devB.json" call "$cmd" "$args" "$@"
}

cleanup() {
    local rc=$?
    if [ "${#BG_PIDS[@]}" -gt 0 ]; then
        for p in "${BG_PIDS[@]}"; do
            [ -n "${p:-}" ] && kill "$p" 2>/dev/null || true
        done
    fi
    if [ -n "${CORE_PID:-}" ]; then
        kill "$CORE_PID" 2>/dev/null || true
        sleep 0.2
        kill -9 "$CORE_PID" 2>/dev/null || true
        wait "$CORE_PID" 2>/dev/null || true
    fi
    if [ -n "$IMAGE" ] && [ "$CORE_CONTAINER" = 1 ]; then
        docker rm -f "$CNAME" >/dev/null 2>&1 || true
    fi
    [ -n "${VH_A:-}" ] && { ip link del "$VH_A" 2>/dev/null || true; }
    [ -n "${VH_B:-}" ] && { ip link del "$VH_B" 2>/dev/null || true; }
    for ns in "$NS_A" "$NS_B" "$NS_CORE"; do
        ip netns del "$ns" 2>/dev/null || true
    done
    if [ "$NET_CREATED" = 1 ]; then
        docker network rm "$NET" >/dev/null 2>&1 || true
    fi
    if [ -z "$IMAGE" ]; then
        if [ "$MUSIC_BOUND" = 1 ]; then
            umount /nas/music 2>/dev/null || umount -l /nas/music 2>/dev/null || true
        fi
        if [ "$NAS_MOUNTED" = 1 ]; then
            umount /nas 2>/dev/null || umount -l /nas 2>/dev/null || true
        fi
        if [ "$CREATED_NAS" = 1 ]; then rmdir /nas 2>/dev/null || true; fi
    fi
    if [ "$FAIL" -gt 0 ]; then
        echo >&2
        echo "FAILED STEP: ${LAST_FAIL:-unknown}" >&2
        echo "work dir kept: $WORK" >&2
        refresh_log >/dev/null 2>&1 || true
        if [ -f "$WORK/cored.log" ]; then
            echo "---- last 40 lines of daemon log ----" >&2
            tail -40 "$WORK/cored.log" >&2
        fi
    elif [ "${KEEP_WORK:-0}" != 1 ]; then
        rm -rf "$WORK"
    fi
    return $rc
}
trap cleanup EXIT

# ---------------- fixtures and /nas/music ----------------
FF="ffmpeg -hide_banner -loglevel error -y"
SINE="-f lavfi -i sine=frequency=440:sample_rate=44100:duration=4"
$FF $SINE -ac 2 -c:a flac -metadata title="Zero FLAC" -metadata artist="Zero Artist" -metadata album="Zero Album" \
    "$MUSIC_DIR/01_flac.flac" || fail_now "setup: generate FLAC fixture failed"
$FF $SINE -ac 2 -c:a pcm_s16le -metadata title="Zero WAV" -metadata artist="Zero Artist" -metadata album="Zero Album" \
    "$MUSIC_DIR/02_wav.wav" || fail_now "setup: generate WAV fixture failed"
$FF $SINE -ac 2 -c:a libmp3lame -b:a 128k -metadata title="Zero MP3" -metadata artist="Zero Artist" -metadata album="Zero Album" \
    "$MUSIC_DIR/03_mp3.mp3" || fail_now "setup: generate MP3 fixture failed"
$FF -f lavfi -i "sine=frequency=330:sample_rate=44100:duration=60" -ac 2 -c:a pcm_s16le \
    -metadata title="Zero Long" -metadata artist="Zero Artist" -metadata album="Zero Album" \
    "$MUSIC_DIR/04_long.wav" || fail_now "setup: generate long WAV fixture failed"
$FF -f lavfi -i "sine=frequency=1000:sample_rate=44100:duration=0.1" -ac 1 -c:a flac "$WORK/tiny.flac" \
    || fail_now "setup: generate tiny fixture failed"

if [ -z "$IMAGE" ]; then
    if [ -d /nas ]; then :; else
        mkdir /nas || fail_now "setup: cannot create /nas mount point"
        CREATED_NAS=1
    fi
    mount -t tmpfs -o mode=0755 tmpfs /nas || fail_now "setup: cannot mount tmpfs on /nas"
    NAS_MOUNTED=1
    mkdir -p /nas/music || fail_now "setup: cannot create /nas/music"
    mount --bind "$MUSIC_DIR" /nas/music || fail_now "setup: cannot bind /nas/music"
    MUSIC_BOUND=1
fi

# ---------------- helper scripts (independent Python TLS/mDNS clients) ----------------
cat > "$WORK/net_helpers.py" <<'PY'
#!/usr/bin/env python3
import base64, ctypes, ctypes.util, hashlib, hmac, json, os, socket, struct, subprocess, sys, tempfile
from transcript import Ws


def _load_libssl():
    for cand in ("libssl.so.3", ctypes.util.find_library("ssl") or "libssl.so"):
        try:
            return ctypes.CDLL(cand)
        except OSError:
            pass
    raise RuntimeError("libssl not found")


_LIBSSL = _load_libssl()
_LIBSSL.TLS_client_method.restype = ctypes.c_void_p
_LIBSSL.SSL_CTX_new.argtypes = [ctypes.c_void_p]
_LIBSSL.SSL_CTX_new.restype = ctypes.c_void_p
_LIBSSL.SSL_CTX_free.argtypes = [ctypes.c_void_p]
_LIBSSL.SSL_new.argtypes = [ctypes.c_void_p]
_LIBSSL.SSL_new.restype = ctypes.c_void_p
_LIBSSL.SSL_free.argtypes = [ctypes.c_void_p]
_LIBSSL.SSL_set_fd.argtypes = [ctypes.c_void_p, ctypes.c_int]
_LIBSSL.SSL_set_fd.restype = ctypes.c_int
_LIBSSL.SSL_connect.argtypes = [ctypes.c_void_p]
_LIBSSL.SSL_connect.restype = ctypes.c_int
_LIBSSL.SSL_read.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
_LIBSSL.SSL_read.restype = ctypes.c_int
_LIBSSL.SSL_write.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
_LIBSSL.SSL_write.restype = ctypes.c_int
_LIBSSL.SSL_shutdown.argtypes = [ctypes.c_void_p]
_LIBSSL.SSL_shutdown.restype = ctypes.c_int
_LIBSSL.SSL_export_keying_material.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
    ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int,
]
_LIBSSL.SSL_export_keying_material.restype = ctypes.c_int
_LIBSSL.SSL_get_error.argtypes = [ctypes.c_void_p, ctypes.c_int]
_LIBSSL.SSL_get_error.restype = ctypes.c_int


class TlsSocket:
    def __init__(self, raw, timeout=10):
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
            self.close()
            raise RuntimeError("SSL_connect failed")

    def settimeout(self, t):
        self._raw.settimeout(None)
        if t and t > 0:
            sec = int(t)
            usec = int((t - sec) * 1000000)
            tv = struct.pack("ll", sec, usec)
            self._raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, tv)
            self._raw.setsockopt(socket.SOL_SOCKET, socket.SO_SNDTIMEO, tv)

    def export_keying_material(self, label, context, length):
        buf = ctypes.create_string_buffer(length)
        use_ctx = 1 if context else 0
        ctx_ptr = context if context else None
        rc = _LIBSSL.SSL_export_keying_material(self._ssl, buf, length, label, len(label),
                                                ctx_ptr, len(context), use_ctx)
        if rc != 1:
            raise RuntimeError("SSL_export_keying_material failed")
        return buf.raw

    def recv(self, n):
        buf = ctypes.create_string_buffer(n)
        got = _LIBSSL.SSL_read(self._ssl, buf, n)
        if got <= 0:
            return b""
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


def open_ws(host, port, path, proto, expect_hello=True):
    raw = socket.create_connection((host, port), timeout=10)
    ts = TlsSocket(raw, timeout=10)
    key = b64u(os.urandom(16))
    req = ("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: %s\r\n\r\n"
           % (path, host, key, proto)).encode("ascii")
    ts.sendall(req)
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = ts.recv(4096)
        if not d:
            raise RuntimeError("websocket handshake closed")
        buf += d
    head, _, rest = buf.partition(b"\r\n\r\n")
    if b" 101 " not in head.split(b"\r\n")[0]:
        raise RuntimeError("websocket handshake refused")
    ws = Ws(ts, rest)
    if not expect_hello:
        return ts, ws, None
    kind, p = ws.recv()
    if kind != "text":
        raise RuntimeError("no hello")
    return ts, ws, json.loads(p)


def replay_pair(host, port, code):
    code = norm_code(code)
    if not code:
        raise RuntimeError("bad code")
    with tempfile.TemporaryDirectory(prefix="fid-zero-replay-") as d:
        pem = os.path.join(d, "key.pem")
        subprocess.run(["openssl", "ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", pem],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        spki = subprocess.run(["openssl", "ec", "-in", pem, "-pubout", "-outform", "DER"],
                              check=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
        # Connection 1: record a correctly computed v1 pair message without sending it.
        raw1 = socket.create_connection((host, port), timeout=10)
        ts1 = TlsSocket(raw1, timeout=10)
        exp1 = ts1.export_keying_material(b"EXPORTER-fidenne-core-1", b"", 32)
        ts1.close()
        proof = hmac.new(code.encode("ascii"), b"fidenne-pair-c1" + exp1 + spki, hashlib.sha256).digest()
        recorded = json.dumps({"id": 7, "cmd": "pair",
                               "args": {"device_pub": b64u(spki), "proof": b64u(proof)}},
                              separators=(",", ":"))
    # Connection 2: replay the recorded message byte for byte on a fresh TLS session.
    ts2, ws, _hello = open_ws(host, port, "/control", "fidenne-core.1")
    ws.send(recorded)
    kind, p = ws.recv()
    ts2.close()
    if kind != "text":
        raise RuntimeError("no reply")
    print(p.decode("utf-8", "replace"))


def use_ticket(host, port, ticket):
    ts, ws, _hello = open_ws(host, port, "/stream", "fidenne-stream.1", expect_hello=False)
    ws.send(json.dumps({"ticket": ticket}, separators=(",", ":")))
    kind, p = ws.recv()
    ts.close()
    if kind != "text":
        raise RuntimeError("no stream reply")
    print(p.decode("utf-8", "replace"))


def main():
    mode = sys.argv[1]
    if mode == "replay-pair":
        replay_pair(sys.argv[2], int(sys.argv[3]), sys.argv[4])
    elif mode == "use-ticket":
        use_ticket(sys.argv[2], int(sys.argv[3]), sys.argv[4])
    else:
        raise SystemExit("unknown mode")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print(json.dumps({"error": "helper_exception", "detail": str(e)}))
        sys.exit(2)
PY

# ---------------- network namespaces / veth / docker network ----------------
if [ -n "$IMAGE" ]; then
    NET_ID=$(docker network create --internal --subnet=10.78.0.0/24 --gateway=10.78.0.1 "$NET" 2>/dev/null) \
        || fail_now "setup: docker network create failed"
    NET_CREATED=1
    BRIDGE="br-${NET_ID:0:12}"
    ip link set "$BRIDGE" up 2>/dev/null || true
    ip link set "$BRIDGE" type bridge mcast_snooping 0 2>/dev/null || true
    for ns in "$NS_A" "$NS_B"; do
        ip netns add "$ns" 2>/dev/null || missing_privilege "ip netns add $ns"
        ip -n "$ns" link set lo up 2>/dev/null || true
    done
    # Device A: 10.78.0.3/24
    ip link add "$VC_A" type veth peer name "$VD_A" || fail_now "setup: veth A failed"
    ip link set "$VD_A" netns "$NS_A" || fail_now "setup: move veth A failed"
    ip -n "$NS_A" link set "$VD_A" name lan0
    ip -n "$NS_A" addr add 10.78.0.3/24 dev lan0
    ip -n "$NS_A" link set lan0 up
    ip -n "$NS_A" route add 224.0.0.0/4 dev lan0 2>/dev/null || true
    ip link set "$VC_A" master "$BRIDGE" || fail_now "setup: attach veth A to docker bridge failed"
    ip link set "$VC_A" up
    VH_A="$VC_A"
    # Device B: 10.78.0.4/24
    ip link add "$VC_B" type veth peer name "$VD_B" || fail_now "setup: veth B failed"
    ip link set "$VD_B" netns "$NS_B" || fail_now "setup: move veth B failed"
    ip -n "$NS_B" link set "$VD_B" name lan0
    ip -n "$NS_B" addr add 10.78.0.4/24 dev lan0
    ip -n "$NS_B" link set lan0 up
    ip -n "$NS_B" route add 224.0.0.0/4 dev lan0 2>/dev/null || true
    ip link set "$VC_B" master "$BRIDGE" || fail_now "setup: attach veth B to docker bridge failed"
    ip link set "$VC_B" up
    VH_B="$VC_B"
else
    ip netns add "$NS_CORE" 2>/dev/null || missing_privilege "ip netns add $NS_CORE"
    ip netns add "$NS_A" 2>/dev/null || missing_privilege "ip netns add $NS_A"
    ip netns add "$NS_B" 2>/dev/null || missing_privilege "ip netns add $NS_B"
    ip -n "$NS_CORE" link set lo up 2>/dev/null || true
    ip -n "$NS_A" link set lo up 2>/dev/null || true
    ip -n "$NS_B" link set lo up 2>/dev/null || true
    ip -n "$NS_CORE" link add lanbr0 type bridge || fail_now "setup: core bridge failed"
    ip -n "$NS_CORE" link set lanbr0 type bridge mcast_snooping 0 2>/dev/null || true
    ip -n "$NS_CORE" link set lanbr0 up
    # Core <-> A
    ip link add "$VC_A" type veth peer name "$VD_A" || fail_now "setup: veth A failed"
    ip link set "$VC_A" netns "$NS_CORE" || fail_now "setup: move core side A failed"
    ip link set "$VD_A" netns "$NS_A" || fail_now "setup: move veth A failed"
    ip -n "$NS_CORE" link set "$VC_A" name pA
    ip -n "$NS_A" link set "$VD_A" name lan0
    ip -n "$NS_CORE" link set pA master lanbr0
    ip -n "$NS_CORE" link set pA up
    ip -n "$NS_A" addr add 10.78.0.3/24 dev lan0
    ip -n "$NS_A" link set lan0 up
    ip -n "$NS_A" route add 224.0.0.0/4 dev lan0 2>/dev/null || true
    # Core <-> B
    ip link add "$VC_B" type veth peer name "$VD_B" || fail_now "setup: veth B failed"
    ip link set "$VC_B" netns "$NS_CORE" || fail_now "setup: move core side B failed"
    ip link set "$VD_B" netns "$NS_B" || fail_now "setup: move veth B failed"
    ip -n "$NS_CORE" link set "$VC_B" name pB
    ip -n "$NS_B" link set "$VD_B" name lan0
    ip -n "$NS_CORE" link set pB master lanbr0
    ip -n "$NS_CORE" link set pB up
    ip -n "$NS_B" addr add 10.78.0.4/24 dev lan0
    ip -n "$NS_B" link set lan0 up
    ip -n "$NS_B" route add 224.0.0.0/4 dev lan0 2>/dev/null || true
    ip -n "$NS_CORE" addr add 10.78.0.2/24 dev lanbr0
    ip -n "$NS_CORE" link set lanbr0 up
    ip -n "$NS_CORE" route add 224.0.0.0/4 dev lanbr0 2>/dev/null || true
fi

# ---------------- daemon helpers ----------------
wait_daemon_ready() {
    local i js
    for i in $(seq 1 150); do
        if core_cmd status --quiet >/dev/null 2>&1; then
            js=$(core_cmd status --json 2>/dev/null || true)
            if printf '%s' "$js" | python3 -c '
import json, sys
try:
    d = json.load(sys.stdin)
except Exception:
    sys.exit(1)
sys.exit(0 if d.get("server", {}).get("bindings") else 1)
' 2>/dev/null; then
                return 0
            fi
        fi
        sleep 0.2
    done
    return 1
}

start_core() {
    if [ -n "$IMAGE" ]; then
        if [ "$CORE_CONTAINER" = 0 ]; then
            docker run -d --name "$CNAME" --network "$NET" --ip 10.78.0.2 \
                -v "$CFG:/config" -v "$MUSIC_DIR:/nas/music:ro" "$IMAGE" >/dev/null || return 1
            CORE_CONTAINER=1
        else
            docker start "$CNAME" >/dev/null || return 1
        fi
    else
        ip netns exec "$NS_CORE" env FIDENNE_HOST_TYPE=docker FIDENNE_CONFIG_DIR="$CFG" \
            "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1 &
        CORE_PID=$!
    fi
    if ! wait_daemon_ready; then return 1; fi
    if [ -n "$IMAGE" ]; then
        local ip
        ip=$(docker inspect -f '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' "$CNAME" 2>/dev/null || true)
        [ -n "$ip" ] && CORE_HOST=$ip
    fi
    return 0
}

stop_core_graceful() {
    if [ -n "$IMAGE" ]; then
        docker stop -t 10 "$CNAME" >/dev/null 2>&1
        return $?
    else
        [ -n "${CORE_PID:-}" ] || return 0
        local p=$CORE_PID rc=0
        kill -TERM "$p" 2>/dev/null || true
        wait "$p" 2>/dev/null || rc=$?
        CORE_PID=""
        return $rc
    fi
}

restart_core() {
    stop_core_graceful || return 1
    start_core || return 1
    return 0
}

http_status_state() {
    ip netns exec "$NS_A" python3 - <<'PY'
import json, socket, sys
try:
    s = socket.create_connection(("10.78.0.2", 19420), timeout=3)
    s.sendall(b"GET /status.json HTTP/1.1\r\nHost: 10.78.0.2\r\nConnection: close\r\n\r\n")
    b = b""
    while True:
        d = s.recv(65536)
        if not d:
            break
        b += d
    s.close()
    print(json.loads(b.partition(b"\r\n\r\n")[2]).get("state", ""))
except Exception:
    print("")
PY
}

last_claim_code() {
    python3 - "$1" "${2:-}" <<'PY'
import re, sys
try:
    data = open(sys.argv[1], "rb").read().decode("utf-8", "replace")
except Exception:
    data = ""
prev = sys.argv[2] if len(sys.argv) > 2 else ""
codes = re.findall(r"Claim code: ([A-Z0-9]{4})-([A-Z0-9]{4})-([A-Z0-9]{4})", data)
for a, b, c in reversed(codes):
    raw = a + b + c
    if raw != prev:
        print(raw)
        break
PY
}

wait_claim_code() {   # previous raw code, timeout seconds
    local prev=${1:-} tmo=${2:-20} i c
    for i in $(seq 1 $((tmo * 5))); do
        refresh_log
        c=$(last_claim_code "$WORK/cored.log" "$prev")
        if [ "${#c}" -eq 12 ]; then
            CLAIM_RAW=$c
            CLAIM_PRETTY=$(pretty_code "$c")
            return 0
        fi
        sleep 0.2
    done
    return 1
}

discover_match() {   # wanted st
    local want=$1 i out line
    for i in $(seq 1 8); do
        out=$(ip netns exec "$NS_A" "$CLIENT" discover --seconds 2 2>/dev/null || true)
        line=$(printf '%s\n' "$out" | python3 -c '
import json, sys
want, cid16 = sys.argv[1], sys.argv[2]
for line in sys.stdin:
    line = line.strip()
    if not line.startswith("{"):
        continue
    try:
        d = json.loads(line)
    except Exception:
        continue
    if (d.get("id") == cid16 and d.get("st") == want and d.get("port") == 19420 and
            d.get("v") == "1" and d.get("ht") in ("headless", "app") and d.get("host")):
        print(line)
        break
' "$want" "${CORE_ID:0:16}")
        if [ -n "$line" ]; then
            printf '%s\n' "$line"
            return 0
        fi
        sleep 0.3
    done
    return 1
}

core_id() {
    core_cmd status --json 2>/dev/null | python3 -c 'import json,sys
try: print(json.load(sys.stdin).get("core_id",""))
except Exception: print("")'
}

wait_pending_line() {   # file, tries (0.1s each)
    local f=$1 tries=${2:-100} i line
    for i in $(seq 1 "$tries"); do
        if [ -s "$f" ]; then
            line=$(head -n 1 "$f" | sed 's/\r$//')
            if printf '%s' "$line" | python3 -c '
import json, sys
try:
    d = json.load(sys.stdin)
except Exception:
    sys.exit(1)
s = d.get("sas", "")
sys.exit(0 if d.get("pending") is True and isinstance(s, str) and len(s) == 6 and s.isdigit() else 1)
' 2>/dev/null; then
                return 0
            fi
        fi
        sleep 0.1
    done
    return 1
}

wait_pid_timeout() {   # pid, tries (0.1s each)
    local pid=$1 tries=${2:-100} i
    for i in $(seq 1 "$tries"); do
        kill -0 "$pid" 2>/dev/null || { wait "$pid" 2>/dev/null; return $?; }
        sleep 0.1
    done
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    return 124
}

find_request() {   # expected sas, name, platform
    local sas=$1 name=$2 plat=$3 i js out
    for i in $(seq 1 100); do
        js=$(call_admin admin.pairing.requests '{}')
        out=$(printf '%s' "$js" | python3 -c '
import json, sys
sas, name, plat = sys.argv[1], sys.argv[2], sys.argv[3]
try:
    d = json.load(sys.stdin)
except Exception:
    sys.exit(0)
if d.get("result") != "ok" or not isinstance(d.get("data"), dict):
    sys.exit(0)
for r in d["data"].get("requests", []):
    if r.get("sas") == sas and r.get("name") == name and r.get("platform") == plat:
        print(r.get("request_id", ""))
        break
' "$sas" "$name" "$plat")
        if [ -n "$out" ]; then
            printf '%s\n' "$out"
            return 0
        fi
        sleep 0.1
    done
    return 1
}

scanning_now() {
    core_cmd status --json 2>/dev/null | python3 -c 'import json,sys
try:
    d=json.load(sys.stdin)
    print("1" if d.get("scanner",{}).get("scanning") else "0")
except Exception:
    print("0")'
}

# ---------------- step 1 ----------------
check "1. empty config folder, /nas/music has FLAC, WAV and MP3 fixtures" \
    python3 - "$CFG" "$MUSIC_DIR" "$MUSIC_BOUND" <<'PY'
import os, sys
cfg, music, bound = sys.argv[1], sys.argv[2], sys.argv[3]
ok = os.path.isdir(cfg) and len(os.listdir(cfg)) == 0
files = ["01_flac.flac", "02_wav.wav", "03_mp3.mp3", "04_long.wav"]
ok = ok and all(os.path.getsize(os.path.join(music, f)) > 0 for f in files)
ok = ok and open(os.path.join(music, "01_flac.flac"), "rb").read(4) == b"fLaC"
ok = ok and open(os.path.join(music, "02_wav.wav"), "rb").read(4) == b"RIFF"
mp3 = open(os.path.join(music, "03_mp3.mp3"), "rb").read(3)
ok = ok and (mp3 == b"ID3" or mp3[:1] == b"\xff")
if bound == "1":
    ok = ok and os.path.exists("/nas/music/01_flac.flac")
sys.exit(0 if ok else 1)
PY

# Start the daemon with only FIDENNE_HOST_TYPE=docker and the empty config dir.
start_core || fail_now "setup: daemon start"
CORE_ID=$(core_id)
[ -n "$CORE_ID" ] || fail_now "setup: could not read core_id"

# ---------------- step 2 ----------------
ok2=0
for _ in $(seq 1 50); do
    state=$(http_status_state)
    [ "$state" = "unclaimed" ] && { ok2=1; break; }
    sleep 0.1
done
check "2. status page reports unclaimed" test "$ok2" = 1

# ---------------- step 3 ----------------
DISCOVER_UNCLAIMED=$(discover_match unclaimed || true)
echo "   discover (unclaimed): $DISCOVER_UNCLAIMED"
check "3. discover finds Core with st=unclaimed" test -n "$DISCOVER_UNCLAIMED"

# ---------------- step 4 ----------------
if ! wait_claim_code "" 20; then fail_now "4. claim code in daemon stdout/stderr"; fi
CODE1_RAW=$CLAIM_RAW
CODE1_PRETTY=$CLAIM_PRETTY
ip netns exec "$NS_A" "$CLIENT" --state "$WORK/devA.json" pair "$CORE_HOST" "$PORT" "$CODE1_PRETTY" \
    --core-id "$CORE_ID" > "$WORK/pair1.json" 2>&1
PAIR1_RC=$?
ROLE1=$(ip netns exec "$NS_A" "$CLIENT" --state "$WORK/devA.json" call core.info '{}' 2>/dev/null \
    | python3 -c 'import json,sys
try:
    d=json.load(sys.stdin)
    print(d.get("data",{}).get("role","") if d.get("result")=="ok" else "")
except Exception: print("")')
DEVA_ID=$(python3 -c 'import json,sys
try: print(json.load(open(sys.argv[1])).get("device_id",""))
except Exception: print("")' "$WORK/devA.json")
check "4. claim code from daemon log pairs device A and becomes owner" \
    test "$PAIR1_RC" = 0 -a -n "$DEVA_ID" -a "$ROLE1" = owner

# ---------------- step 5 ----------------
DISCOVER_READY=$(discover_match ready || true)
echo "   discover (ready): $DISCOVER_READY"
check "5. discover reports st=ready after claim" test -n "$DISCOVER_READY"

# ---------------- step 6 ----------------
ensure_music_folder() {
    local i js cand
    for i in $(seq 1 50); do
        js=$(call_admin admin.folders.list '{}')
        if printf '%s' "$js" | python3 -c '
import json, sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
fs = d.get("data", {}).get("folders", []) if d.get("result") == "ok" else []
sys.exit(0 if any(f.get("label") == "music" for f in fs) else 1)
' 2>/dev/null; then
            break
        fi
        if [ "$i" = 15 ]; then
            call_admin admin.folders.candidates '{"refresh":true}' >/dev/null 2>&1 || true
        fi
        if [ "$i" -ge 15 ]; then
            cand=$(call_admin admin.folders.candidates '{}' 2>/dev/null | python3 -c '
import json, sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(0)
for c in d.get("data", {}).get("candidates", []) if d.get("result")=="ok" else []:
    if c.get("label") == "music":
        print(c.get("cand_id", "")); break
')
            if [ -n "$cand" ]; then
                call_admin admin.folders.add "{\"cand_id\":\"$cand\"}" >/dev/null 2>&1 || true
            fi
        fi
        sleep 0.2
    done
    js=$(call_admin admin.folders.list '{}')
    printf '%s' "$js" | python3 -c '
import json, sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
fs = d.get("data", {}).get("folders", []) if d.get("result") == "ok" else []
sys.exit(0 if any(f.get("label") == "music" for f in fs) else 1)
' || return 1
    core_cmd folders list 2>/dev/null | grep -qF ' /nas/music' || return 1
    return 0
}
ensure_music_folder
check "6. admin.folders.list shows /nas/music (auto-added or added)" test $? = 0

# ---------------- step 7 ----------------
rm -f "$WORK/scan_ev.out" "$WORK/scan_ev.rc"
(
    ip netns exec "$NS_A" "$CLIENT" --state "$ADMIN_STATE" wait-event scan phase done --timeout 30 \
        > "$WORK/scan_ev.out" 2>&1
    echo $? > "$WORK/scan_ev.rc"
) &
WEV_PID=$!
sleep 0.5
call_admin admin.rescan '{}' >/dev/null 2>&1 || true
wait "$WEV_PID" 2>/dev/null || true
WEV_RC=$(cat "$WORK/scan_ev.rc" 2>/dev/null || echo 1)
SCAN_EV_OK=0
if [ "$WEV_RC" = 0 ] && python3 - "$WORK/scan_ev.out" <<'PY'
import json, sys
lines = [l for l in open(sys.argv[1], errors="replace").read().splitlines() if l.strip()]
try:
    d = json.loads(lines[-1])
except Exception:
    sys.exit(1)
ok = (d.get("type") == "event" and d.get("topic") == "scan" and
      isinstance(d.get("data"), dict) and d["data"].get("phase") == "done")
sys.exit(0 if ok else 1)
PY
then SCAN_EV_OK=1; fi
[ "$SCAN_EV_OK" = 1 ] || echo "   scan event output: $(cat "$WORK/scan_ev.out" 2>/dev/null)"
check "7. wait-event receives scan phase=done" test "$SCAN_EV_OK" = 1

# ---------------- step 8 ----------------
BROWSE_FILE="$WORK/browse.json"
call_admin library.browse '{"section":"recent","limit":100}' > "$BROWSE_FILE" 2>&1
python3 - "$BROWSE_FILE" > "$WORK/tracks.env" <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1], errors="replace"))
except Exception:
    d = {}
items = d.get("data", {}).get("items", []) if d.get("result") == "ok" else []
tracks = [x for x in items if x.get("kind") == "track"]
print("TRACK_COUNT=%d" % len(tracks))
by_title = {x.get("title"): x.get("track_id", "") for x in tracks}
for key, title in (("T_FLAC", "Zero FLAC"), ("T_WAV", "Zero WAV"), ("T_MP3", "Zero MP3"), ("T_LONG", "Zero Long")):
    print("%s=%s" % (key, by_title.get(title, "")))
PY
. "$WORK/tracks.env"
check "8. library.browse reports the 4 generated fixtures" test "${TRACK_COUNT:-0}" = 4 -a -n "${T_FLAC:-}" -a -n "${T_WAV:-}" -a -n "${T_MP3:-}" -a -n "${T_LONG:-}"

# ---------------- step 9 ----------------
ok9=1
for spec in "FLAC:$T_FLAC:01_flac.flac" "WAV:$T_WAV:02_wav.wav" "MP3:$T_MP3:03_mp3.mp3" "LONG:$T_LONG:04_long.wav"; do
    name=${spec%%:*}; rest=${spec#*:}; tid=${rest%%:*}; file=${rest#*:}
    out="$WORK/fetch/orig_$name.bin"; js="$WORK/fetch/orig_$name.json"
    ip netns exec "$NS_A" "$CLIENT" --state "$ADMIN_STATE" fetch "$tid" original "$out" > "$js" 2>&1
    rc=$?
    want=$(sha256sum "$MUSIC_DIR/$file" | awk '{print $1}')
    got=""
    [ -f "$out" ] && got=$(sha256sum "$out" | awk '{print $1}')
    if ! python3 - "$js" "$want" "$got" "$rc" <<'PY'
import json, sys
p, want, got, rc = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
try:
    d = json.loads(open(p, errors="replace").read().strip().splitlines()[-1])
except Exception:
    sys.exit(1)
fb = d.get("first_byte_ms")
ok = (rc == 0 and d.get("ok") is True and d.get("sha256") == want and got == want and
      isinstance(fb, (int, float)) and fb >= 0)
sys.exit(0 if ok else 1)
PY
    then
        ok9=0
        echo "   original $name failed (rc=$rc): $(cat "$js" 2>/dev/null)"
    fi
done
check "9. fetch original of FLAC/WAV/MP3 matches SHA-256 (and emits first_byte_ms)" test "$ok9" = 1

# ---------------- step 10 ----------------
ok10=1
if [ "$HAS_OPUSDEC" != 1 ] && ! command -v ffmpeg >/dev/null 2>&1; then
    ok10=0
    echo "   neither opusdec nor ffmpeg is available (required to verify opus-256)"
fi
if [ "$ok10" = 1 ]; then
    for spec in "FLAC:$T_FLAC:Zero FLAC" "WAV:$T_WAV:Zero WAV"; do
        name=${spec%%:*}; rest=${spec#*:}; tid=${rest%%:*}; title=${rest#*:}
        out="$WORK/fetch/opus_$name.opus"; js="$WORK/fetch/opus_$name.json"; dec="$WORK/fetch/opus_$name.wav"
        ip netns exec "$NS_A" "$CLIENT" --state "$ADMIN_STATE" fetch "$tid" opus-256 "$out" > "$js" 2>&1
        rc=$?
        orig_ms=$(python3 - "$BROWSE_FILE" "$title" <<'PY'
import json, sys
d = json.load(open(sys.argv[1], errors="replace"))
for x in d.get("data", {}).get("items", []):
    if x.get("kind") == "track" and x.get("title") == sys.argv[2]:
        print(int(x.get("duration_ms", 0))); break
else:
    print(0)
PY
)
        if [ "$HAS_OPUSDEC" = 1 ]; then
            opusdec --quiet "$out" "$dec" >/dev/null 2>&1
        else
            ffmpeg -y -v error -i "$out" -f wav "$dec" >/dev/null 2>&1
        fi
        if [ $? -ne 0 ]; then
            ok10=0
            echo "   opus decode failed for $name: $(cat "$js" 2>/dev/null)"
            continue
        fi
        if ! python3 - "$js" "$dec" "$orig_ms" "$rc" <<'PY'
import json, sys, wave
p, dec, orig_ms, rc = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
try:
    d = json.loads(open(p, errors="replace").read().strip().splitlines()[-1])
except Exception:
    sys.exit(1)
orig_s = orig_ms / 1000.0
op = d.get("opus") if isinstance(d.get("opus"), dict) else {}
try:
    w = wave.open(dec, "rb")
    dec_s = w.getnframes() / float(w.getframerate())
    w.close()
except Exception:
    sys.exit(1)
ok = (rc == 0 and d.get("ok") is True and
      d.get("ticket", {}).get("effective_tier") == "opus-256" and
      op.get("valid") is True and abs(float(op.get("seconds", -1)) - orig_s) <= 0.020 and
      abs(dec_s - orig_s) <= 0.020)
sys.exit(0 if ok else 1)
PY
        then
            ok10=0
            echo "   opus-256 $name failed: $(cat "$js" 2>/dev/null)"
        fi
    done
fi
check "10. fetch opus-256 decodes with opusdec and duration is within 20 ms" test "$ok10" = 1

# ---------------- step 11: approval + SAS, second device, forbidden admin words ----------------
ok11=1
ip netns exec "$NS_B" "$CLIENT" --state "$WORK/devB.json" request "$CORE_HOST" "$PORT" \
    "Second device" android --core-id "$CORE_ID" > "$WORK/reqB.out" 2>&1 &
REQB_PID=$!
BG_PIDS+=("$REQB_PID")
if ! wait_pending_line "$WORK/reqB.out" 150; then
    kill "$REQB_PID" 2>/dev/null || true
    fail_now "11. second device request did not print pending+SAS"
fi
SAS_B=$(python3 -c 'import json,sys; print(json.loads(open(sys.argv[1]).readline()).get("sas",""))' "$WORK/reqB.out")
RID_B=$(find_request "$SAS_B" "Second device" "android" || true)
if [ -z "$RID_B" ]; then
    kill "$REQB_PID" 2>/dev/null || true
    fail_now "11. owner did not see the same SAS in admin.pairing.requests"
fi
APPROVE_B=$(call_admin admin.pairing.approve "{\"request_id\":\"$RID_B\",\"role\":\"listener\"}")
wait_pid_timeout "$REQB_PID" 150
PRC_B=$?
REQ_B_LAST=$(python3 - "$WORK/reqB.out" <<'PY'
import sys
lines = [l for l in open(sys.argv[1], errors="replace").read().splitlines() if l.strip()]
print(lines[-1] if lines else "{}")
PY
)
DEVB_ID=$(python3 -c 'import json,sys
try:
    d=json.loads(sys.argv[1]); print(d.get("device_id","") if d.get("paired") is True else "")
except Exception: print("")' "$REQ_B_LAST")
python3 - "$APPROVE_B" "$REQ_B_LAST" "$PRC_B" "$SAS_B" "$CORE_ID" "$DEVB_ID" "$BROWSE_FILE" <<'PY' || ok11=0
import json, sys
approve, paired, rc, sas, core_id, dev_id, _bf = sys.argv[1:8]
a = json.loads(approve) if approve.strip().startswith("{") else {}
p = json.loads(paired) if paired.strip().startswith("{") else {}
ok = (a.get("result") == "ok" and int(rc) == 0 and p.get("paired") is True and
      p.get("role") == "listener" and p.get("device_id") == dev_id and p.get("core_id") == core_id and
      a.get("data", {}).get("device_id") == dev_id)
sys.exit(0 if ok else 1)
PY
[ "$ok11" = 1 ] || echo "   approve=$APPROVE_B paired=$REQ_B_LAST rc=$PRC_B"
# second device lists and plays a track
call_b library.browse '{"section":"recent","limit":10}' > "$WORK/browses.json" 2>&1
python3 - "$WORK/browses.json" <<'PY'
import json, sys
try: d=json.load(open(sys.argv[1]))
except Exception: sys.exit(1)
items = d.get("data", {}).get("items", []) if d.get("result") == "ok" else []
sys.exit(0 if any(x.get("kind") == "track" for x in items) else 1)
PY
LSB_OK=$?
PLAYB_JSON="$WORK/fetch/playB.json"
ip netns exec "$NS_B" "$CLIENT" --state "$WORK/devB.json" fetch "$T_FLAC" original "$WORK/fetch/playB.flac" > "$PLAYB_JSON" 2>&1
PLAYB_RC=$?
WANT_T_FLAC=$(sha256sum "$MUSIC_DIR/01_flac.flac" | awk '{print $1}')
python3 - "$PLAYB_JSON" "$WANT_T_FLAC" "$PLAYB_RC" <<'PY'
import json, sys
try: d=json.loads(open(sys.argv[1], errors="replace").read().strip().splitlines()[-1])
except Exception: sys.exit(1)
sys.exit(0 if int(sys.argv[3]) == 0 and d.get("ok") is True and d.get("sha256") == sys.argv[2] else 1)
PY
PLAYB_OK=$?
FORBIDDEN_OK=$(ip netns exec "$NS_B" python3 - "$CLIENT" "$WORK/devB.json" <<'PY'
import json, subprocess, sys
client, state = sys.argv[1], sys.argv[2]
z = "00000000000000000000000000"
words = [
    ("admin.status", {}), ("admin.health", {}), ("admin.folders.list", {}),
    ("admin.folders.candidates", {}), ("admin.folders.browse", {}),
    ("admin.folders.add", {"cand_id": z}), ("admin.folders.remove", {"root_id": z}),
    ("admin.rescan", {}), ("admin.devices.list", {}),
    ("admin.devices.rename", {"device_id": z, "name": "x"}),
    ("admin.devices.set_role", {"device_id": z, "role": "listener"}),
    ("admin.devices.revoke", {"device_id": z}), ("admin.pairing.open", {}),
    ("admin.pairing.close", {}), ("admin.pairing.requests", {}),
    ("admin.pairing.approve", {"request_id": z}), ("admin.pairing.deny", {"request_id": z}),
    ("admin.settings.get", {}), ("admin.settings.set", {"values": {"name": "X"}}),
    ("admin.diag.export", {}), ("admin.backup.status", {}),
]
bad = []
for cmd, args in words:
    r = subprocess.run([client, "--state", state, "call", cmd, json.dumps(args)],
                       capture_output=True, text=True, timeout=15)
    try:
        d = json.loads(r.stdout.strip().splitlines()[-1])
    except Exception:
        bad.append([cmd, "nojson", r.stdout[-120:], r.stderr[-120:]])
        continue
    if not (d.get("result") == "refused" and d.get("code") == "forbidden"):
        bad.append([cmd, d])
if bad:
    print(json.dumps({"ok": False, "bad": bad}))
    sys.exit(1)
print(json.dumps({"ok": True, "checked": len(words)}))
PY
)
FORBIDDEN_RC=$?
[ "$LSB_OK" = 0 ] || ok11=0
[ "$PLAYB_OK" = 0 ] || ok11=0
[ "$FORBIDDEN_RC" = 0 ] || { ok11=0; echo "   admin.* forbidden check: $FORBIDDEN_OK"; }
check "11. second device approval/SAS, list+play, and admin.* -> forbidden" test "$ok11" = 1

# ---------------- step 12: deny + rate limit ----------------
ok12=1
ip netns exec "$NS_B" "$CLIENT" --state "$WORK/devC.json" request "$CORE_HOST" "$PORT" \
    "Third device" ios --core-id "$CORE_ID" > "$WORK/reqC.out" 2>&1 &
REQC_PID=$!
BG_PIDS+=("$REQC_PID")
if ! wait_pending_line "$WORK/reqC.out" 150; then
    kill "$REQC_PID" 2>/dev/null || true
    fail_now "12. third device request did not print pending+SAS"
fi
SAS_C=$(python3 -c 'import json,sys; print(json.loads(open(sys.argv[1]).readline()).get("sas",""))' "$WORK/reqC.out")
RID_C=$(find_request "$SAS_C" "Third device" "ios" || true)
if [ -z "$RID_C" ]; then
    kill "$REQC_PID" 2>/dev/null || true
    fail_now "12. third device request not visible to owner"
fi
DENY_C=$(call_admin admin.pairing.deny "{\"request_id\":\"$RID_C\"}")
wait_pid_timeout "$REQC_PID" 150
PRC_C=$?
REQ_C_OUT=$(cat "$WORK/reqC.out" 2>/dev/null)
ip netns exec "$NS_B" "$CLIENT" --state "$WORK/devC2.json" request "$CORE_HOST" "$PORT" \
    "Third device retry" ios --core-id "$CORE_ID" > "$WORK/reqC2.out" 2>&1
RC_C2=$?
python3 - "$DENY_C" "$PRC_C" "$REQ_C_OUT" "$RC_C2" "$WORK/reqC2.out" <<'PY' || ok12=0
import json, sys
deny, prc, out1, rc2, p2 = sys.argv[1], int(sys.argv[2]), sys.argv[3], int(sys.argv[4]), sys.argv[5]
d = json.loads(deny) if deny.strip().startswith("{") else {}
last = "{}"
for line in reversed(out1.splitlines()):
    if line.strip().startswith("{"):
        last = line.strip(); break
try: r1 = json.loads(last)
except Exception: r1 = {}
out2 = open(p2, errors="replace").read().strip()
line2 = next((l.strip() for l in reversed(out2.splitlines()) if l.strip().startswith("{")), "{}")
try: r2 = json.loads(line2)
except Exception: r2 = {}
ok = (d.get("result") == "ok" and prc != 0 and r1.get("refused") == "denied" and
      rc2 != 0 and r2.get("refused") == "rate_limited")
sys.exit(0 if ok else 1)
PY
[ "$ok12" = 1 ] || echo "   deny=$DENY_C out1=$REQ_C_OUT out2=$(cat "$WORK/reqC2.out" 2>/dev/null)"
check "12. owner denies third device; its next request is rate_limited" test "$ok12" = 1

# ---------------- step 13: revoke cuts the open stream under 1 s; next auth revoked ----------------
ok13=1
ip netns exec "$NS_B" "$CLIENT" --state "$WORK/devB.json" fetch "$T_LONG" original "$WORK/fetch/revoke.bin" \
    --chunk-delay-ms 10 > "$WORK/fetch/revoke.json" 2>&1 &
STREAM_PID=$!
BG_PIDS+=("$STREAM_PID")
stream_open=0
for _ in $(seq 1 80); do
    HB=$(call_admin admin.health '{}' 2>/dev/null)
    if printf '%s' "$HB" | python3 -c 'import json,sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
sys.exit(0 if d.get("data",{}).get("active_streams",0) >= 1 else 1)' 2>/dev/null; then
        stream_open=1; break
    fi
    sleep 0.05
done
[ "$stream_open" = 1 ] || { ok13=0; echo "   step13: stream never opened (active_streams < 1)"; }
T0=$(now_ms)
REVOKE_B=$(call_admin admin.devices.revoke "{\"device_id\":\"$DEVB_ID\"}")
stream_cut=0
for _ in $(seq 1 50); do
    HB=$(call_admin admin.health '{}' 2>/dev/null)
    if printf '%s' "$HB" | python3 -c 'import json,sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
sys.exit(0 if d.get("data",{}).get("active_streams",1) == 0 else 1)' 2>/dev/null; then
        stream_cut=1; break
    fi
    sleep 0.02
done
END_MS=$(($(now_ms) - T0))
wait_pid_timeout "$STREAM_PID" 50
WRC=$?
if [ "$WRC" = 124 ]; then
    ok13=0
    echo "   step13: stream client pid still alive after 5 s"
fi
python3 - "$REVOKE_B" "$WORK/fetch/revoke.json" "$END_MS" "$stream_cut" <<'PY' || { ok13=0; echo "   step13: end_ms=$END_MS stream_cut=$stream_cut revoke=$REVOKE_B fetch=$(cat "$WORK/fetch/revoke.json" 2>/dev/null)"; }
import json, sys
rev = json.loads(sys.argv[1]) if sys.argv[1].strip().startswith("{") else {}
raw = open(sys.argv[2], errors="replace").read()
complete = '"reason":"complete"' in raw or '"reason": "complete"' in raw
ok = rev.get("result") == "ok" and int(sys.argv[4]) == 1 and int(sys.argv[3]) < 1000 and not complete
sys.exit(0 if ok else 1)
PY
ip netns exec "$NS_B" "$CLIENT" --state "$WORK/devB.json" info > "$WORK/revoked_auth.out" 2>&1
AUTH_RC=$?
if ! python3 - "$WORK/revoked_auth.out" "$AUTH_RC" <<'PY'
import json, sys
raw = open(sys.argv[1], errors="replace").read()
ok = int(sys.argv[2]) != 0 and "revoked" in raw
sys.exit(0 if ok else 1)
PY
then ok13=0; fi
check "13. revoke ends the open stream in under 1 s and next auth is revoked" test "$ok13" = 1

# ---------------- step 14: playlist + restart keeps playlist, devices and IDs ----------------
ok14=1
PL=$(call_admin playlist.create '{"name":"Zero Playlist"}')
PL_ID=$(python3 -c 'import json,sys
try:
    d=json.loads(sys.argv[1]); print(d.get("data",{}).get("playlist_id","") if d.get("result")=="ok" else "")
except Exception: print("")' "$PL")
[ -n "$PL_ID" ] || ok14=0
MUT=$(call_admin playlist.mutate "{\"playlist_id\":\"$PL_ID\",\"op\":\"add\",\"track_id\":\"$T_FLAC\"}")
PL_BEFORE=$(call_admin playlist.list '{}')
DEV_BEFORE=$(call_admin admin.devices.list '{}')
BROWSE_BEFORE=$(call_admin library.browse '{"section":"recent","limit":100}')
if ! restart_core; then fail_now "14. Core restart failed"; fi
CORE_ID_AFTER=$(core_id)
INFO_AFTER=$(ip netns exec "$NS_A" "$CLIENT" --state "$ADMIN_STATE" call core.info '{}' 2>/dev/null)
PL_AFTER=$(call_admin playlist.list '{}')
DEV_AFTER=$(call_admin admin.devices.list '{}')
BROWSE_AFTER=$(call_admin library.browse '{"section":"recent","limit":100}')
python3 - "$CORE_ID" "$CORE_ID_AFTER" "$INFO_AFTER" "$PL_BEFORE" "$PL_AFTER" "$DEV_BEFORE" "$DEV_AFTER" "$BROWSE_BEFORE" "$BROWSE_AFTER" "$PL_ID" "$T_FLAC" "$DEVA_ID" <<'PY' || ok14=0
import json, sys
(cid, cid2, info, plb, pla, devb, deva, bb, ba, plid, tflac, deva_id) = sys.argv[1:13]
def J(x):
    try: return json.loads(x) if isinstance(x, str) else x
    except Exception: return {}
def tracks(d):
    d = J(d)
    items = d.get("data", {}).get("items", []) if d.get("result") == "ok" else []
    return {x.get("title"): x.get("track_id") for x in items if x.get("kind") == "track"}
def pls(d):
    d = J(d)
    return d.get("data", {}).get("items", []) if d.get("result") == "ok" else []
def devs(d):
    d = J(d)
    return d.get("data", {}).get("devices", []) if d.get("result") == "ok" else []
info = J(info)
pb, pa = pls(plb), pls(pla)
db, da = devs(devb), devs(deva)
tb, ta = tracks(bb), tracks(ba)
p_ok = any(p.get("playlist_id") == plid and p.get("track_ids") == [tflac] for p in pa)
ids_same = (sorted(p.get("playlist_id") for p in pb) == sorted(p.get("playlist_id") for p in pa) and
            sorted(x.get("device_id") for x in db) == sorted(x.get("device_id") for x in da) and
            [x.get("device_id") for x in da] == [deva_id] and
            all(tb.get(k) == ta.get(k) for k in ("Zero FLAC", "Zero WAV", "Zero MP3", "Zero Long")))
ok = (cid and cid == cid2 and info.get("result") == "ok" and info.get("data", {}).get("role") == "owner" and
      p_ok and ids_same)
sys.exit(0 if ok else 1)
PY
check "14. playlist, devices and IDs survive a Core restart" test "$ok14" = 1

# ---------------- step 15: recovery with an empty claim file ----------------
ok15=1
stop_core_graceful || ok15=0
: > "$CFG/claim"
if ! start_core; then fail_now "15. daemon restart with claim file failed"; fi
CLAIM_RAW=""; CLAIM_PRETTY=""
if ! wait_claim_code "$CODE1_RAW" 20; then
    ok15=0
    echo "   recovery claim code not printed"
fi
CODE2_RAW=${CLAIM_RAW:-}
CODE2_PRETTY=${CLAIM_PRETTY:-}
if [ -n "$CODE2_RAW" ]; then
    ip netns exec "$NS_A" "$CLIENT" --state "$WORK/devRecovery.json" pair "$CORE_HOST" "$PORT" \
        "$CODE2_PRETTY" --core-id "$CORE_ID" > "$WORK/pair_recovery.json" 2>&1
    REC_RC=$?
    NEW_ROLE=$(ip netns exec "$NS_A" "$CLIENT" --state "$WORK/devRecovery.json" call core.info '{}' 2>/dev/null \
        | python3 -c 'import json,sys
try:
    d=json.load(sys.stdin); print(d.get("data",{}).get("role","") if d.get("result")=="ok" else "")
except Exception: print("")')
    OLD_ROLE=$(ip netns exec "$NS_A" "$CLIENT" --state "$WORK/devA.json" call core.info '{}' 2>/dev/null \
        | python3 -c 'import json,sys
try:
    d=json.load(sys.stdin); print(d.get("data",{}).get("role","") if d.get("result")=="ok" else "")
except Exception: print("")')
    [ "$REC_RC" = 0 ] && [ "$NEW_ROLE" = owner ] && [ "$OLD_ROLE" = admin ] && [ ! -e "$CFG/claim" ] || ok15=0
    [ "$ok15" = 1 ] || echo "   recovery pair=$(cat "$WORK/pair_recovery.json" 2>/dev/null) new_role=$NEW_ROLE old_role=$OLD_ROLE"
else
    ok15=0
fi
[ "$ok15" = 1 ] && ADMIN_STATE="$WORK/devRecovery.json"
check "15. empty claim file opens recovery, re-claim becomes owner, file is removed" test "$ok15" = 1

# ---------------- step 16: diagnostic bundle has no private text ----------------
ok16=1
RENAME=$(call_admin admin.devices.rename "{\"device_id\":\"$DEVA_ID\",\"name\":\"Hidden Device Name\"}")
printf '%s' "$RENAME" | python3 -c 'import json,sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
sys.exit(0 if d.get("result")=="ok" else 1)' 2>/dev/null || ok16=0
BUNDLE="$WORK/diag.tar.gz"
if [ -n "$IMAGE" ]; then
    DIAG_OUT=$(core_cmd diag export --out /config/diag-export.tar.gz 2>&1) || ok16=0
    [ -f "$CFG/diag-export.tar.gz" ] && cp "$CFG/diag-export.tar.gz" "$BUNDLE" || ok16=0
else
    DIAG_OUT=$(core_cmd diag export --out "$BUNDLE" 2>&1) || ok16=0
fi
rm -rf "$WORK/diag_unpacked"; mkdir -p "$WORK/diag_unpacked"
if [ ! -f "$BUNDLE" ] || ! tar -xzf "$BUNDLE" -C "$WORK/diag_unpacked"; then
    ok16=0
else
    needles=("/nas/music" "Hidden Device Name" "$CODE1_RAW" "$(pretty_code "$CODE1_RAW")")
    if [ -n "${CODE2_RAW:-}" ]; then
        needles+=("$CODE2_RAW" "$(pretty_code "$CODE2_RAW")")
    fi
    for needle in "${needles[@]}"; do
        [ -n "$needle" ] || continue
        if grep -rqaF -- "$needle" "$WORK/diag_unpacked"; then
            ok16=0
            echo "   diagnostic bundle leaked: $needle"
        fi
    done
fi
[ "$ok16" = 1 ] || echo "   diag export: ${DIAG_OUT:-no output}"
check "16. diagnostic bundle contains no music path, device name or claim code" test "$ok16" = 1

# ---------------- step 17: graceful stop, exit 0 in under 10 s ----------------
if [ -n "$IMAGE" ]; then
    T0=$(now_ms)
    docker stop -t 10 "$CNAME" >/dev/null 2>&1
    STOP_RC=$?
    T1=$(now_ms)
    STOP_EXIT=$(docker inspect -f '{{.State.ExitCode}}' "$CNAME" 2>/dev/null || echo bad)
    STOP_MS=$((T1 - T0))
    # Container SIGTERM maps to docker stop returning 0 only if stopped; inspect the process exit separately.
    [ "$STOP_EXIT" = "0" ] && [ "$STOP_MS" -lt 10000 ] || STOP_RC=1
    check "17. stopping Core exits 0 in under 10 s (${STOP_MS} ms)" test "$STOP_RC" = 0
    if ! start_core; then fail_now "17. restart after stop failed"; fi
else
    T0=$(now_ms)
    kill -TERM "$CORE_PID" 2>/dev/null || true
    wait "$CORE_PID" 2>/dev/null
    STOP_RC=$?
    T1=$(now_ms)
    STOP_MS=$((T1 - T0))
    CORE_PID=""
    check "17. stopping Core exits 0 in under 10 s (${STOP_MS} ms)" test "$STOP_RC" = 0 -a "$STOP_MS" -lt 10000
    if ! start_core; then fail_now "17. restart after stop failed"; fi
fi

# ---------------- step 18: replay a recorded pair message on a new connection ----------------
ok18=0
PAIR_OPEN=$(call_admin admin.pairing.open '{}')
OPEN_CODE=$(python3 -c 'import json,sys
try:
    d=json.loads(sys.argv[1]); print(d.get("data",{}).get("code","") if d.get("result")=="ok" else "")
except Exception: print("")' "$PAIR_OPEN")
if [ -n "$OPEN_CODE" ]; then
    REPLAY_OUT=$(ip netns exec "$NS_A" python3 "$WORK/net_helpers.py" replay-pair "$CORE_HOST" "$PORT" "$OPEN_CODE" 2>&1 || true)
    call_admin admin.pairing.close '{}' >/dev/null 2>&1 || true
    if printf '%s' "$REPLAY_OUT" | python3 -c '
import json, sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
sys.exit(0 if d.get("result")=="refused" and d.get("code")=="unauthenticated" else 1)
' 2>/dev/null; then
        ok18=1
    fi
fi
[ "$ok18" = 1 ] || echo "   replay reply: ${REPLAY_OUT:-no reply} (open=$PAIR_OPEN)"
check "18. replaying a recorded pair message on a new connection fails" test "$ok18" = 1

# ---------------- step 19: reuse an already-used stream ticket ----------------
REUSE_JSON="$WORK/fetch/reuse.json"
ip netns exec "$NS_A" "$CLIENT" --state "$ADMIN_STATE" fetch "$T_FLAC" original "$WORK/fetch/reuse.bin" \
    --reuse-ticket > "$REUSE_JSON" 2>&1
REUSE_RC=$?
ok19=$(python3 - "$REUSE_JSON" "$REUSE_RC" <<'PY'
import json, sys
try:
    d=json.loads(open(sys.argv[1], errors="replace").read().strip().splitlines()[-1])
except Exception:
    sys.exit(1)
ok = (int(sys.argv[2]) == 0 and d.get("ok") is True and
      isinstance(d.get("reuse_end"), dict) and d["reuse_end"].get("reason") == "ticket_invalid")
sys.exit(0 if ok else 1)
PY
)
ok19=$?
check "19. reusing an already-used stream ticket fails (ticket_invalid)" test "$ok19" = 0

# ---------------- step 20: device A's ticket after its session ends, used from device B ----------------
TICKET_JSON="$WORK/fetch/ticketA.json"
call_admin stream.request_ticket "{\"track_id\":\"$T_FLAC\",\"tier\":\"original\",\"client_platform\":\"macos\"}" \
    --hold-ms 300 > "$TICKET_JSON" 2>&1
TICKET_A=$(python3 -c 'import json,sys
try:
    d=json.loads(open(sys.argv[1], errors="replace").read().strip().splitlines()[-1])
    print(d.get("data",{}).get("stream_ticket","") if d.get("result")=="accepted" else "")
except Exception: print("")' "$TICKET_JSON")
sleep 0.8
TICKET_B_REPLY=""
[ -n "$TICKET_A" ] && TICKET_B_REPLY=$(ip netns exec "$NS_B" python3 "$WORK/net_helpers.py" use-ticket "$CORE_HOST" "$PORT" "$TICKET_A" 2>&1 || true)
ok20=0
if [ -n "$TICKET_B_REPLY" ] && printf '%s' "$TICKET_B_REPLY" | python3 -c '
import json, sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
sys.exit(0 if d.get("type")=="stream.end" and d.get("reason")=="ticket_invalid" else 1)
' 2>/dev/null; then
    ok20=1
fi
[ "$ok20" = 1 ] || echo "   mismatched ticket reply: ${TICKET_B_REPLY:-no reply}"
check "20. device A's ticket from device B / mismatched session fails" test "$ok20" = 1

# ---------------- step 21: unmount /nas/music during a scan keeps rows offline ----------------
mkdir -p "$MUSIC_DIR/Bulk"
for i in $(seq 1 5000); do
    cp "$WORK/tiny.flac" "$MUSIC_DIR/Bulk/t$i.flac"
done
call_admin admin.rescan '{}' >/dev/null 2>&1 || true
SEEN_SCANNING=0
for _ in $(seq 1 100); do
    [ "$(scanning_now)" = 1 ] && { SEEN_SCANNING=1; break; }
    sleep 0.02
done
if [ "$SEEN_SCANNING" = 1 ]; then
    if [ -n "$IMAGE" ]; then
        CPID=$(docker inspect -f '{{.State.Pid}}' "$CNAME" 2>/dev/null || true)
        if [ -n "$CPID" ] && [ "$CPID" != 0 ] && command -v nsenter >/dev/null 2>&1; then
            nsenter -t "$CPID" -m -r -- sh -c '
for i in $(seq 1 10); do umount /nas/music 2>/dev/null && break; sleep 0.02; done
umount -l /nas/music 2>/dev/null || true
rmdir /nas/music 2>/dev/null || true
' 2>/dev/null || true
        fi
        docker exec -u 0 "$CNAME" sh -c 'umount /nas/music 2>/dev/null || true; rmdir /nas/music 2>/dev/null || true' >/dev/null 2>&1 || true
    else
        for _ in $(seq 1 10); do
            umount /nas/music 2>/dev/null && break
            sleep 0.02
        done
        umount -l /nas/music 2>/dev/null || true
        MUSIC_BOUND=0
        rmdir /nas/music 2>/dev/null || true
    fi
fi
for _ in $(seq 1 300); do
    [ "$(scanning_now)" = 0 ] && break
    sleep 0.1
done
FOLD_AFTER=""
for _ in $(seq 1 180); do
    FOLD_AFTER=$(call_admin admin.folders.list '{}')
    if printf '%s' "$FOLD_AFTER" | python3 -c '
import json, sys
try: d=json.load(sys.stdin)
except Exception: sys.exit(1)
fs = d.get("data", {}).get("folders", []) if d.get("result") == "ok" else []
sys.exit(0 if any(f.get("label") == "music" and f.get("state") == "offline" for f in fs) else 1)
' 2>/dev/null; then
        break
    fi
    sleep 0.2
done
BROWSE_AFTER_UNMOUNT="$WORK/fetch/browse_unmount.json"
call_admin library.browse '{"section":"recent","limit":100}' > "$BROWSE_AFTER_UNMOUNT" 2>&1
ok21=0
if [ "$SEEN_SCANNING" = 1 ] && python3 - "$FOLD_AFTER" "$BROWSE_AFTER_UNMOUNT" <<'PY'
import json, sys
try:
    folders = json.loads(sys.argv[1])
    b = json.loads(open(sys.argv[2], errors="replace").read())
except Exception:
    sys.exit(1)
fs = folders.get("data", {}).get("folders", []) if folders.get("result") == "ok" else []
state = next((f.get("state") for f in fs if f.get("label") == "music"), None)
if state != "offline":
    sys.exit(1)
items = b.get("data", {}).get("items", []) if b.get("result") == "ok" else []
by_title = {x.get("title"): x for x in items if x.get("kind") == "track"}
want = ["Zero FLAC", "Zero WAV", "Zero MP3", "Zero Long"]
ok = all(t in by_title and by_title[t].get("status") == "offline" for t in want)
sys.exit(0 if ok else 1)
PY
then
    ok21=1
fi
[ "$ok21" = 1 ] || echo "   folders=$FOLD_AFTER browse=$(cat "$BROWSE_AFTER_UNMOUNT" 2>/dev/null | head -c 400)"
check "21. unmount /nas/music during scan keeps indexed songs offline (not missing)" test "$ok21" = 1

echo
echo "RESULT: $PASS passed, $FAIL failed"
if [ "$FAIL" -gt 0 ]; then
    exit 1
fi
exit 0
