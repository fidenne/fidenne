#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# macOS energy budgets of the native daemon (coreplan PLAN 6.4 "macOS energy"):
#   idle       powermetrics tasks sampler: energy impact and idle wakeups/s of fidenne-cored
#   streaming  the same while one client fetches the original tier back to back
#   assertions `pmset -g assertions` lines owned by fidenne-cored while idle (must be 0)
# Sleep -> listener closed and wake -> re-bind <= 10 s need a real sleep of the Mac; this script
# does not put the Mac to sleep, so mac.wake_rebind_s stays null unless --wake-log is given a
# daemon log covering a sleep/wake the owner did by hand (it reads the iface events from it).
#
# Usage: sudo -v; tests/perf/macos_power.sh <build-dir> [--idle-sec N] [--stream-sec N]
#            [--work DIR] [--out FILE] [--wake-log FILE]
# Needs: macOS, sudo for powermetrics (asked once by sudo -v), python3.
set -uo pipefail
BUILD=$(cd "${1:?usage: macos_power.sh <build-dir> [options]}" && pwd); shift
IDLE=300 STREAM=300 WORK=/tmp/fidenne-perf-power OUT="" WAKELOG=""
while [ $# -gt 0 ]; do
  case $1 in
    --idle-sec) IDLE=$2; shift 2;;
    --stream-sec) STREAM=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --wake-log) WAKELOG=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
[ "$(uname -s)" = Darwin ] || { echo "NOT_RUN: macOS only"; exit 77; }
sudo -n true 2>/dev/null || { echo "run 'sudo -v' first (powermetrics needs root)"; exit 77; }
. "$(dirname "$0")/common.sh"
rm -rf "$WORK/config" "$WORK/state"; mkdir -p "$WORK/music" "$WORK/state"
OUT=${OUT:-$WORK/power.json}
trap 'stop_core; drop_alias' EXIT
python3 "$PERF_DIR/gen_library.py" tree "$WORK/music/lib" --tracks 10000 > "$WORK/gen.log" || exit 2
[ -f "$WORK/music/tone.flac" ] || python3 "$PERF_DIR/gen_library.py" audio "$WORK/music/tone.flac" --seconds 60 --title "Perf Tone" || exit 2
pick_ip || exit 2; IP=$PERF_IP
start_core "$BUILD" "$WORK/music" "$WORK" || exit 2
wait_scan_idle "$BUILD" 1800 || exit 2
pair_client "$BUILD" "$WORK" "$IP" "$WORK/state/a.json" || exit 2
TID=$(track_id_by_title "$WORK/config" "Perf Tone")
sleep 60
pm(){   # <seconds> <out.plist>
  sudo -n powermetrics --samplers tasks --show-process-energy -i 1000 -n "$1" -f plist > "$2" 2>/dev/null
}
log "idle ${IDLE}s"
pmset -g assertions > "$WORK/assertions-idle.txt" 2>&1
pm "$IDLE" "$WORK/pm-idle.plist"
log "streaming ${STREAM}s"
( end=$(( $(date +%s) + STREAM )); while [ "$(date +%s)" -lt "$end" ]; do
    "$BUILD/fidenne-core-client" --state "$WORK/state/a.json" fetch "$TID" original "$WORK/o.bin" >/dev/null 2>&1; done ) &
LOOP=$!
pm "$STREAM" "$WORK/pm-stream.plist"
wait $LOOP
HOST=$(host_json "$BUILD")
python3 - "$WORK" "$OUT" "$CORED_PID" "$HOST" "$WAKELOG" <<'PY'
import json, os, plistlib, re, statistics, sys
work, out, pid, host, wakelog = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4], sys.argv[5]
def read(path):
    data = open(path, 'rb').read()
    ei, wk = [], []
    for chunk in data.split(b'\0'):
        chunk = chunk.strip()
        if not chunk:
            continue
        try:
            p = plistlib.loads(chunk)
        except Exception:
            continue
        for t in p.get('tasks', []):
            if t.get('pid') == pid:
                e = next((v for k, v in t.items() if 'energy_impact' in k and isinstance(v, (int, float))), None)
                w = t.get('idle_wakeups_per_s', t.get('intr_wakeups_per_s'))
                if e is not None: ei.append(e)
                if w is not None: wk.append(w)
    return (statistics.mean(ei) if ei else None), (statistics.mean(wk) if wk else None), len(ei)
ie, iw, ni = read(os.path.join(work, 'pm-idle.plist'))
se, sw, ns = read(os.path.join(work, 'pm-stream.plist'))
asrt = [l for l in open(os.path.join(work, 'assertions-idle.txt'), errors='replace') if 'fidenne-cored' in l]
m = {'mac.energy_impact_idle': ie, 'mac.energy_impact_streaming': se, 'idle.wakeups_per_s': iw,
     'mac.idle_sleep_assertions': len(asrt), 'mac.wake_rebind_s': None}
nm = {'mac.wake_rebind_s': 'needs a hand sleep/wake of the Mac; pass --wake-log'}
for k in ('mac.energy_impact_idle', 'mac.energy_impact_streaming', 'idle.wakeups_per_s'):
    if m[k] is None:
        nm[k] = 'powermetrics gave no sample for the daemon pid'
if wakelog and os.path.exists(wakelog):
    # iface_changed / bind events are logged as JSON lines with a "ts" in ms (best effort)
    ts = []
    for line in open(wakelog, errors='replace'):
        if 'wake' in line or 'bind' in line:
            mt = re.search(r'"ts":\s*(\d+)', line)
            if mt: ts.append((int(mt.group(1)), line))
    wake = [t for t, l in ts if 'wake' in l]
    bind = [t for t, l in ts if 'bind' in l]
    if wake and bind:
        after = [b for b in bind if b >= wake[-1]]
        if after:
            m['mac.wake_rebind_s'] = (after[0] - wake[-1]) / 1000.0
            nm.pop('mac.wake_rebind_s')
json.dump({'kind': 'macos_power', 'host': json.loads(host), 'samples': {'idle': ni, 'stream': ns},
           'assertion_lines': asrt[:5], 'metrics': m, 'not_measured': nm}, open(out, 'w'), indent=1)
print(json.dumps(m))
PY
stop_core
python3 "$PERF_DIR/gate.py" --profile apple-silicon --only mac.,idle.wakeups "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
