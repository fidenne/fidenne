#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# heaptrack over a long load (coreplan PLAN 6.4: no allocation site growing > 1 MiB over 2 h). Linux.
# Runs the daemon under heaptrack for the whole duration with the reduced workload in a loop, then
# reads the leak list (memory still allocated at exit, grouped by site). A site whose leaked bytes
# exceed the budget at the end of a 2 h run is a growing site; the largest one is the metric.
# This is an end-of-run view, not a per-site slope: a site that grows and is freed at shutdown is
# not caught here (the soak RSS slope covers that).
#
# Usage: tests/mem/heaptrack.sh <build-dir> [--duration-sec N] [--work DIR] [--out FILE]
# Needs: heaptrack (heaptrack_print), python3. Writes <work>/mem-heaptrack.json.
set -uo pipefail
BUILD=$(cd "${1:?usage: heaptrack.sh <build-dir> [options]}" && pwd); shift
DURATION=7200 WORK=/tmp/fidenne-mem-heaptrack OUT=""
while [ $# -gt 0 ]; do
  case $1 in
    --duration-sec) DURATION=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
command -v heaptrack >/dev/null && command -v heaptrack_print >/dev/null \
  || { echo "NOT_RUN: heaptrack missing (apt-get install heaptrack)"; exit 77; }
. "$(dirname "$0")/../perf/common.sh"
rm -rf "$WORK/config" "$WORK"/heaptrack.*; mkdir -p "$WORK/music"
OUT=${OUT:-$WORK/mem-heaptrack.json}
trap 'stop_core; drop_alias' EXIT
python3 "$PERF_DIR/gen_library.py" tree "$WORK/music/lib" --tracks 1000 > "$WORK/gen.log" || exit 2
[ -f "$WORK/music/tone.flac" ] || python3 "$PERF_DIR/gen_library.py" audio "$WORK/music/tone.flac" --seconds 30 --title "Perf Tone" || exit 2
pick_ip || exit 2; IP=$PERF_IP
export PERF_WRAP="heaptrack -o $WORK/heaptrack.cored"
PERF_START_TIMEOUT=120 start_core "$BUILD" "$WORK/music" "$WORK" || exit 2
wait_scan_idle "$BUILD" 600 || exit 2
END=$(( $(date +%s) + DURATION )); OK=0; BAD=0; ROUNDS=0
while [ "$(date +%s)" -lt "$END" ]; do
  read -r o b < <(mem_workload "$BUILD" "$WORK" "$IP" 1 "Perf Tone")
  OK=$((OK + ${o:-0})); BAD=$((BAD + ${b:-1})); ROUNDS=$((ROUNDS+1))
  sleep 20
done
log "workload: $ROUNDS rounds, $OK ok, $BAD failed"
PERF_STOP_TIMEOUT=60 stop_core
unset PERF_WRAP
F=$(ls -t "$WORK"/heaptrack.cored* 2>/dev/null | head -1)
[ -n "$F" ] || { echo "no heaptrack output"; exit 2; }
heaptrack_print -f "$F" --print-leaks 1 --print-peaks 0 --print-allocators 0 --print-temporary 0 > "$WORK/heaptrack-leaks.txt" 2>&1
python3 - "$WORK/heaptrack-leaks.txt" "$OUT" "$DURATION" "$OK" "$BAD" <<'PY'
import json, platform, re, sys
txt, out, dur, ok, bad = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
unit = {'B': 1, 'K': 1024, 'KB': 1024, 'M': 1 << 20, 'MB': 1 << 20, 'G': 1 << 30, 'GB': 1 << 30}
sites = []
sec = re.split(r'^MOST MEMORY LEAKED', open(txt, errors='replace').read(), flags=re.M)
body = sec[1] if len(sec) > 1 else ''
for m in re.finditer(r'^([\d.]+)([KMG]?B?) leaked over (\d+) calls from\s*\n\s*(.+)$', body, re.M):
    sites.append({'bytes': int(float(m.group(1)) * unit.get(m.group(2) or 'B', 1)), 'calls': int(m.group(3)),
                  'site': m.group(4).strip()[:160]})
total = re.search(r'total memory leaked: ([\d.]+)([KMG]?B?)', open(txt, errors='replace').read())
worst = max((s['bytes'] for s in sites), default=0)
m = {'mem.heaptrack_max_site_growth_mib': round(worst / 1048576, 3)}
json.dump({'kind': 'mem_heaptrack', 'duration_s': dur, 'host': {'os': platform.system(), 'arch': platform.machine()},
           'workload': {'ok': ok, 'failed': bad}, 'top_sites': sorted(sites, key=lambda s: -s['bytes'])[:10],
           'total_leaked': total.group(0) if total else None, 'metrics': m, 'not_measured': {}},
          open(out, 'w'), indent=1)
print(json.dumps(m))
PY
python3 "$PERF_DIR/gate.py" --only mem.heaptrack "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
