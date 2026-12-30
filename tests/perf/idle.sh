#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Idle budget run (coreplan PLAN 6.4): CPU, wakeups and RSS of the daemon plus the scan worker with
# serving on, no clients, after the first scan of a 10k-track synthetic library. Linux and macOS.
#
# Usage: tests/perf/idle.sh <build-dir> [--duration-sec N] [--settle-sec N] [--interval-sec N]
#            [--tracks N] [--library DIR] [--work DIR] [--out FILE] [--inject-leak-kib-s K]
# Writes <work>/samples.csv, <work>/idle.json (gate.py result: idle.* and leak.* metrics) and
# prints the gate table for idle.* and leak.*. Exit code = gate.py's (0 pass, 1 breach, 2 error).
# --inject-leak-kib-s preloads a shim that leaks K KiB/s inside fidenne-cored (gate self-test).
# macOS: wakeups come from tests/perf/macos_power.sh (powermetrics needs root); here they are null.
set -uo pipefail
BUILD=$(cd "${1:?usage: idle.sh <build-dir> [options]}" && pwd); shift
DURATION=1800 SETTLE=60 INTERVAL=5 TRACKS=10000 LIB="" WORK=/tmp/fidenne-perf-idle OUT="" LEAK=0
while [ $# -gt 0 ]; do
  case $1 in
    --duration-sec) DURATION=$2; shift 2;;
    --settle-sec) SETTLE=$2; shift 2;;
    --interval-sec) INTERVAL=$2; shift 2;;
    --tracks) TRACKS=$2; shift 2;;
    --library) LIB=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --inject-leak-kib-s) LEAK=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
. "$(dirname "$0")/common.sh"
rm -rf "$WORK/config" "$WORK/leak.json" "$WORK/samples.csv"; mkdir -p "$WORK"
OUT=${OUT:-$WORK/idle.json}
trap 'stop_core; drop_alias' EXIT

[ -n "$LIB" ] || { LIB="$WORK/library"; python3 "$PERF_DIR/gen_library.py" tree "$LIB" --tracks "$TRACKS" > "$WORK/gen.log" || exit 2; }
PERF_PRELOAD=""
if [ "$LEAK" != 0 ]; then
  if [ "$PERF_OS" = Darwin ]; then build_leak_shim "$WORK/leak.dylib" && PERF_PRELOAD="DYLD_INSERT_LIBRARIES=$WORK/leak.dylib"
  else build_leak_shim "$WORK/leak.so" && PERF_PRELOAD="LD_PRELOAD=$WORK/leak.so"; fi
  [ -n "$PERF_PRELOAD" ] || { echo "cannot build the leak shim (needs cc)"; exit 2; }
  log "injecting a leak of $LEAK KiB/s into fidenne-cored"
fi
pick_ip || exit 2; IP=$PERF_IP
log "library $LIB, address $IP:$PERF_PORT"
T_START=$(date +%s)
start_core "$BUILD" "$LIB" "$WORK" FIDENNE_PERF_LEAK_KIB_S="$LEAK" || exit 2
wait_scan_idle "$BUILD" 1800 || { log "first scan did not finish"; exit 2; }
SCAN_S=$(( $(date +%s) - T_START ))
TRACKS_DB=$("$BUILD/fidenne-core" status --json | jq_ "sum(r.get('tracks',0) for r in d['roots'])")
log "scan done in ${SCAN_S}s ($TRACKS_DB tracks); settling ${SETTLE}s"
sleep "$SETTLE"
log "sampling ${DURATION}s every ${INTERVAL}s"
python3 "$PERF_DIR/sample.py" run --pid "$CORED_PID" --out "$WORK/samples.csv" --interval "$INTERVAL" --duration "$DURATION"
HOST=$(host_json "$BUILD")
ALIVE=1; kill -0 "$CORED_PID" 2>/dev/null || ALIVE=0
stop_core
SUM=$(python3 "$PERF_DIR/sample.py" summary "$WORK/samples.csv")
python3 "$PERF_DIR/../soak/analyze.py" "$WORK" --json "$WORK/leak.json" > "$WORK/leak.md" 2>&1
python3 - "$OUT" "$SUM" "$WORK/leak.json" "$HOST" "$DURATION" "$TRACKS_DB" "$SCAN_S" "$LEAK" "$PERF_OS" "$ALIVE" <<'PY'
import json, os, sys
out, s, leakp, host, dur, tracks, scan_s, leak, osname, alive = sys.argv[1:]
s = json.loads(s)
m = {'idle.cpu_pct': s['cpu_pct'], 'idle.wakeups_per_s': s['wakeups_per_s'], 'idle.rss_mib': s['core_rss_median_mib']}
nm = {}
if s['wakeups_per_s'] is None:
    nm['idle.wakeups_per_s'] = 'macOS: run tests/perf/macos_power.sh (powermetrics)'
if os.path.exists(leakp):
    m.update(json.load(open(leakp))['metrics'])
if alive != '1':
    m['leak.restarts'] = max(1, m.get('leak.restarts', 0))
json.dump({'kind': 'idle', 'host': json.loads(host), 'duration_s': int(float(s['window_s'])),
           'library_tracks': int(tracks or 0), 'first_scan_s': int(scan_s), 'injected_leak_kib_s': int(leak),
           'summary': s, 'metrics': m, 'not_measured': nm}, open(out, 'w'), indent=1)
PY
log "result $OUT"
python3 "$PERF_DIR/gate.py" --profile "${FIDENNE_PERF_PROFILE:-$(perf_profile)}" --only idle.,leak. "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
