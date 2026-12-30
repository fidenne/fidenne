#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# valgrind memcheck over a reduced e2e (coreplan PLAN 6.4: "definitely lost" 0). Linux.
# The daemon and the scan worker it starts both run under memcheck (--trace-children), each with
# its own log. Expect it to be ~20x slower than a normal run.
#
# Usage: tests/mem/valgrind.sh <build-dir> [--rounds N] [--tracks N] [--work DIR] [--out FILE]
# Needs: valgrind, python3 (a Release or RelWithDebInfo build without sanitizers).
# Writes <work>/mem-valgrind.json (mem.valgrind_definitely_lost_bytes). Exit code = gate.py's.
set -uo pipefail
BUILD=$(cd "${1:?usage: valgrind.sh <build-dir> [options]}" && pwd); shift
ROUNDS=3 TRACKS=200 WORK=/tmp/fidenne-mem-valgrind OUT=""
while [ $# -gt 0 ]; do
  case $1 in
    --rounds) ROUNDS=$2; shift 2;;
    --tracks) TRACKS=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
command -v valgrind >/dev/null || { echo "NOT_RUN: valgrind missing (apt-get install valgrind)"; exit 77; }
. "$(dirname "$0")/../perf/common.sh"
rm -rf "$WORK/config" "$WORK"/vg.*; mkdir -p "$WORK/music"
OUT=${OUT:-$WORK/mem-valgrind.json}
trap 'stop_core; drop_alias' EXIT
python3 "$PERF_DIR/gen_library.py" tree "$WORK/music/lib" --tracks "$TRACKS" > "$WORK/gen.log" || exit 2
[ -f "$WORK/music/tone.flac" ] || python3 "$PERF_DIR/gen_library.py" audio "$WORK/music/tone.flac" --seconds 20 --title "Perf Tone" || exit 2
pick_ip || exit 2; IP=$PERF_IP
export PERF_WRAP="valgrind --tool=memcheck --leak-check=full --show-leak-kinds=definite,indirect --errors-for-leak-kinds=definite --trace-children=yes --log-file=$WORK/vg.%p"
PERF_START_TIMEOUT=300 start_core "$BUILD" "$WORK/music" "$WORK" || exit 2
wait_scan_idle "$BUILD" 1800 || { log "scan did not finish"; exit 2; }
read -r OK BAD < <(mem_workload "$BUILD" "$WORK" "$IP" "$ROUNDS" "Perf Tone")
log "workload: $OK ok, $BAD failed"
PERF_STOP_TIMEOUT=120 stop_core
unset PERF_WRAP
python3 - "$WORK" "$OUT" "${OK:-0}" "${BAD:-1}" <<'PY'
import glob, json, os, platform, re, sys
work, out, ok, bad = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
lost = 0; errors = 0; per = []
for p in sorted(glob.glob(os.path.join(work, 'vg.*'))):
    t = open(p, errors='replace').read()
    cmd = re.search(r'Command: (\S+)', t)
    d = re.search(r'definitely lost: ([\d,]+) bytes', t)
    e = re.search(r'ERROR SUMMARY: (\d+) errors', t)
    b = int(d.group(1).replace(',', '')) if d else 0
    lost += b; errors += int(e.group(1)) if e else 0
    per.append({'file': os.path.basename(p), 'command': os.path.basename(cmd.group(1)) if cmd else '?',
                'definitely_lost': b, 'errors': int(e.group(1)) if e else None, 'complete': 'ERROR SUMMARY' in t})
m = {'mem.valgrind_definitely_lost_bytes': lost}
nm = {}
if not per or bad:
    m['mem.valgrind_definitely_lost_bytes'] = None
    nm['mem.valgrind_definitely_lost_bytes'] = f'workload incomplete ({ok} ok, {bad} failed) or no valgrind log'
json.dump({'kind': 'mem_valgrind', 'host': {'os': platform.system(), 'arch': platform.machine()},
           'workload': {'ok': ok, 'failed': bad}, 'processes': per, 'memcheck_errors': errors,
           'metrics': m, 'not_measured': nm}, open(out, 'w'), indent=1)
print(json.dumps(m))
PY
python3 "$PERF_DIR/gate.py" --only mem.valgrind "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
