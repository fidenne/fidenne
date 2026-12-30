# SPDX-License-Identifier: Apache-2.0
# Shared helpers for tests/perf/*.sh and tests/mem/*.sh (sourced, not run). Linux and macOS.
#
# Needs: python3, the build dir with fidenne-cored, fidenne-core, fidenne-scan-worker and
# fidenne-core-client. The daemon serves on a private address: FIDENNE_PERF_LAN_IP if set; as root
# a 10.77.0.6/32 alias on the loopback device (removed at exit); otherwise the host's first
# private IPv4 address (the daemon binds LAN-class addresses only).

PERF_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PERF_OS=$(uname -s)
PERF_ARCH=$(uname -m)
PERF_PORT=${FIDENNE_PERF_PORT:-19431}
PERF_ALIAS=""
CORED_PID=""
jq_(){ python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
log(){ echo "[$(date +%H:%M:%S)] $*"; }

perf_profile(){
  case "$PERF_OS/$PERF_ARCH" in
    Darwin/arm64) echo apple-silicon;;
    Linux/aarch64|Linux/arm64) echo arm-nas;;
    *) echo headless-x86_64;;
  esac
}

host_json(){   # one-line JSON describing the host, for result files
  python3 - "$1" <<'PY'
import json, os, platform, subprocess, sys
build = sys.argv[1]
d = {'os': platform.system(), 'arch': platform.machine(), 'kernel': platform.release(),
     'cpus': os.cpu_count(), 'python': platform.python_version()}
try:
    if d['os'] == 'Linux':
        for line in open('/proc/cpuinfo'):
            if line.startswith('model name'):
                d['cpu'] = line.split(':', 1)[1].strip(); break
        mem = [l for l in open('/proc/meminfo') if l.startswith('MemTotal')][0]
        d['mem_mib'] = int(mem.split()[1]) // 1024
        d['wsl'] = 'microsoft' in platform.release().lower()
        d['container'] = os.path.exists('/.dockerenv')
    else:
        d['cpu'] = subprocess.run(['sysctl', '-n', 'machdep.cpu.brand_string'], capture_output=True, text=True).stdout.strip()
        d['mem_mib'] = int(subprocess.run(['sysctl', '-n', 'hw.memsize'], capture_output=True, text=True).stdout) // 1048576
except Exception:
    pass
try:
    st = subprocess.run([os.path.join(build, 'fidenne-core'), 'status', '--json'], capture_output=True, text=True, timeout=5).stdout
    d['core_version'] = json.loads(st).get('version', '')[:40]
except Exception:
    pass
print(json.dumps(d))
PY
}

pick_ip(){   # sets PERF_IP (and PERF_ALIAS when it adds one); call it directly, not in $(...)
  PERF_IP=""
  if [ -n "${FIDENNE_PERF_LAN_IP:-}" ]; then PERF_IP=$FIDENNE_PERF_LAN_IP; return 0; fi
  if [ "$(id -u)" = 0 ]; then
    if [ "$PERF_OS" = Linux ]; then
      ip -4 -o addr show dev lo | grep -q ' 10\.77\.0\.6/' || { ip addr add 10.77.0.6/32 dev lo && PERF_ALIAS=10.77.0.6; }
    else
      ifconfig lo0 | grep -q 'inet 10\.77\.0\.6 ' || { ifconfig lo0 alias 10.77.0.6/32 && PERF_ALIAS=10.77.0.6; }
    fi
    PERF_IP=10.77.0.6; return 0
  fi
  local addrs a
  if [ "$PERF_OS" = Linux ]; then addrs=$(ip -4 -o addr show scope global | awk '{print $4}' | cut -d/ -f1)
  else addrs=$(ifconfig | awk '/inet /{print $2}'); fi
  for a in $addrs; do
    case $a in 10.*|192.168.*|172.1[6-9].*|172.2[0-9].*|172.3[01].*) PERF_IP=$a; return 0;; esac
  done
  echo "no private IPv4 address: set FIDENNE_PERF_LAN_IP or run as root" >&2; return 1
}

drop_alias(){
  [ -n "$PERF_ALIAS" ] || return 0
  if [ "$PERF_OS" = Linux ]; then ip addr del "$PERF_ALIAS/32" dev lo 2>/dev/null; else ifconfig lo0 -alias "$PERF_ALIAS" 2>/dev/null; fi
  PERF_ALIAS=""
}

# build_leak_shim <out.so|out.dylib>: an LD_PRELOAD / DYLD_INSERT_LIBRARIES library that makes
# fidenne-cored (only that program) leak FIDENNE_PERF_LEAK_KIB_S KiB per second, touched so the
# pages count in RSS. Used by gate self-tests to prove an injected leak fails the gate.
build_leak_shim(){
  local out=$1 src; src="${out%.*}.c"
  cat > "$src" <<'C'
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#define PROG getprogname()
#else
#include <errno.h>
#define PROG program_invocation_short_name
#endif
static void* volatile sink;
static void* leaker(void* arg) {
    size_t n = (size_t)(long)arg * 1024;
    for (;;) { void* p = malloc(n); if (p) memset(p, 0x5a, n); sink = p; sleep(1); }
    return 0;
}
__attribute__((constructor)) static void start(void) {
    const char* v = getenv("FIDENNE_PERF_LEAK_KIB_S");
    if (!v || !*v || strcmp(PROG, "fidenne-cored") != 0) return;
    long kib = atol(v);
    if (kib <= 0) return;
    pthread_t t; pthread_create(&t, 0, leaker, (void*)kib); pthread_detach(t);
}
C
  if [ "$PERF_OS" = Darwin ]; then cc -dynamiclib -o "$out" "$src"; else cc -shared -fPIC -o "$out" "$src" -lpthread; fi
}

# start_core <build> <music> <work> [extra env assignments...]: starts the daemon and waits for the
# admin socket (PERF_START_TIMEOUT s, default 30). Sets CORED_PID (the pid of the started command:
# the daemon, or the PERF_WRAP tool such as valgrind that becomes it) and exports FIDENNE_CONFIG_DIR.
start_core(){
  local build=$1 music=$2 work=$3; shift 3
  mkdir -p "$work/config"
  export FIDENNE_CONFIG_DIR="$work/config"
  env "$@" FIDENNE_MUSIC_ROOTS="$music" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT="$PERF_PORT" FIDENNE_LOG_STDERR=false \
    ${PERF_PRELOAD:+$PERF_PRELOAD} ${PERF_WRAP:-} "$build/fidenne-cored" > "$work/cored.out" 2>&1 &
  CORED_PID=$!
  local i
  for i in $(seq 1 $(( ${PERF_START_TIMEOUT:-30} * 5 ))); do "$build/fidenne-core" status --quiet 2>/dev/null && break; sleep 0.2; done
  "$build/fidenne-core" status --quiet || { log "daemon did not start"; tail -5 "$work/cored.out"; return 1; }
}

wait_scan_idle(){   # <build> [timeout-s]
  local t=${2:-600} i s
  for i in $(seq 1 $((t * 5))); do
    # idle = not scanning and every root scanned at least once (the first scan may not have begun yet)
    s=$("$1/fidenne-core" status --json 2>/dev/null | jq_ "(not d['scanner']['scanning']) and all(r.get('last_scan_at',0) > 0 for r in d['roots'])" 2>/dev/null)
    [ "$s" = True ] && return 0
    sleep 0.2
  done
  return 1
}

stop_core(){
  [ -n "$CORED_PID" ] || return 0
  kill -TERM "$CORED_PID" 2>/dev/null
  local i; for i in $(seq 1 $(( ${PERF_STOP_TIMEOUT:-10} * 10 ))); do kill -0 "$CORED_PID" 2>/dev/null || break; sleep 0.1; done
  kill -KILL "$CORED_PID" 2>/dev/null
  wait "$CORED_PID" 2>/dev/null
  CORED_PID=""
}

pair_client(){   # <build> <work> <ip> <state-file>
  local build=$1 work=$2 ip=$3 st=$4 pp i
  "$build/fidenne-core" pair > "$work/pair.out" 2>&1 & pp=$!
  for i in $(seq 1 50); do grep -q "Pairing code" "$work/pair.out" && break; sleep 0.1; done
  "$build/fidenne-core-client" --state "$st" pair "$ip" "$PERF_PORT" "$(awk '/Pairing code/{print $3}' "$work/pair.out")" \
    --core-id "$(awk '/Core ID/{print $3}' "$work/pair.out")" > "$work/pair-client.out" 2>&1
  wait $pp
  grep -q '"paired":true' "$work/pair-client.out"
}

track_id_by_title(){   # <config-dir> <title>
  python3 - "$1/library.db" "$2" <<'PY'
import sqlite3, sys
c = sqlite3.connect('file:' + sys.argv[1] + '?mode=ro', uri=True)
r = c.execute('select track_id from tracks where title=?', (sys.argv[2],)).fetchone()
print(r[0] if r else '')
PY
}

# mem_workload <build> <work> <ip> <rounds> <title>: a reduced e2e for the memory tools: pair one
# device, then per round browse, search, fetch the track as original and opus-256, and rescan.
# Prints "<ok> <failed>" counts. The library must hold a track titled <title>.
mem_workload(){
  local build=$1 work=$2 ip=$3 rounds=$4 title=$5 st="$work/state-mem.json" ok=0 bad=0 r tid R
  pair_client "$build" "$work" "$ip" "$st" || { echo "0 1"; return 1; }
  tid=$(track_id_by_title "$FIDENNE_CONFIG_DIR" "$title")
  for r in $(seq 1 "$rounds"); do
    for a in '{"section":"home"}' '{"section":"albums"}' '{"section":"artists"}'; do
      R=$("$build/fidenne-core-client" --state "$st" call library.browse "$a")
      if grep -q '"result":"ok"' <<<"$R"; then ok=$((ok+1)); else bad=$((bad+1)); fi
    done
    R=$("$build/fidenne-core-client" --state "$st" call library.search '{"q":"perf"}')
    if grep -q '"result":"ok"' <<<"$R"; then ok=$((ok+1)); else bad=$((bad+1)); fi
    for tier in original opus-256; do
      R=$("$build/fidenne-core-client" --state "$st" fetch "$tid" "$tier" "$work/mem-out.bin" 2>&1)
      if grep -q '"ok":true' <<<"$R"; then ok=$((ok+1)); else bad=$((bad+1)); fi
    done
    "$build/fidenne-core" rescan >/dev/null 2>&1 && ok=$((ok+1)) || bad=$((bad+1))
    wait_scan_idle "$build" 600 >/dev/null || bad=$((bad+1))
  done
  echo "$ok $bad"
}
