#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# macOS leak check of the native daemon (coreplan PLAN 6.2 / 6.4: `leaks` 0). Runs the daemon with
# MallocStackLogging so reports carry stacks, drives the reduced workload, then runs
# `leaks <pid>` while it is still up (twice: after the workload and after a quiet minute), and
# finally stops it. macOS only; no root needed for a process you own (the binary must not have the
# hardened runtime, which a local build does not).
#
# Usage: tests/mem/macos_leaks.sh <build-dir> [--rounds N] [--work DIR] [--out FILE]
# Writes <work>/mem-leaks.json (mem.macos_leaks) and <work>/leaks-*.txt.
set -uo pipefail
BUILD=$(cd "${1:?usage: macos_leaks.sh <build-dir> [options]}" && pwd); shift
ROUNDS=5 WORK=/tmp/fidenne-mem-leaks OUT=""
while [ $# -gt 0 ]; do
  case $1 in
    --rounds) ROUNDS=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
[ "$(uname -s)" = Darwin ] || { echo "NOT_RUN: macOS only"; exit 77; }
command -v leaks >/dev/null || { echo "NOT_RUN: leaks missing (Xcode command line tools)"; exit 77; }
. "$(dirname "$0")/../perf/common.sh"
rm -rf "$WORK/config"; mkdir -p "$WORK/music"
OUT=${OUT:-$WORK/mem-leaks.json}
trap 'stop_core; drop_alias' EXIT
python3 "$PERF_DIR/gen_library.py" tree "$WORK/music/lib" --tracks 1000 > "$WORK/gen.log" || exit 2
[ -f "$WORK/music/tone.flac" ] || python3 "$PERF_DIR/gen_library.py" audio "$WORK/music/tone.flac" --seconds 30 --title "Perf Tone" || exit 2
pick_ip || exit 2; IP=$PERF_IP
start_core "$BUILD" "$WORK/music" "$WORK" MallocStackLogging=1 || exit 2
wait_scan_idle "$BUILD" 600 || exit 2
read -r OK BAD < <(mem_workload "$BUILD" "$WORK" "$IP" "$ROUNDS" "Perf Tone")
leaks "$CORED_PID" > "$WORK/leaks-after-load.txt" 2>&1
sleep 60
leaks "$CORED_PID" > "$WORK/leaks-quiet.txt" 2>&1
stop_core
python3 - "$WORK" "$OUT" "${OK:-0}" "${BAD:-1}" <<'PY'
import json, os, platform, re, sys
work, out, ok, bad = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
res, worst = {}, None
for name in ('leaks-after-load.txt', 'leaks-quiet.txt'):
    t = open(os.path.join(work, name), errors='replace').read()
    m = re.search(r'(\d+) leaks? for (\d+) total leaked bytes', t)
    res[name] = {'leaks': int(m.group(1)), 'bytes': int(m.group(2))} if m else None
    if m:
        worst = max(worst or 0, int(m.group(1)))
metrics = {'mem.macos_leaks': worst}
nm = {} if worst is not None else {'mem.macos_leaks': 'leaks printed no summary line'}
json.dump({'kind': 'mem_macos_leaks', 'host': {'os': platform.system(), 'arch': platform.machine()},
           'workload': {'ok': ok, 'failed': bad}, 'runs': res, 'metrics': metrics, 'not_measured': nm},
          open(out, 'w'), indent=1)
print(json.dumps(metrics))
PY
python3 "$PERF_DIR/gate.py" --profile apple-silicon --only mem.macos "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
