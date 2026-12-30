#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Streaming budget run (coreplan PLAN 6.4). Linux and macOS. Phases on one daemon:
#   idle      baseline CPU and RSS with two paired devices and no stream
#   original  one client fetching a 44.1/16 stereo FLAC (original tier) back to back
#   opus256   one client fetching the same track as opus-256 back to back
#   full      4 concurrent loops: 2 original + 2 opus-256 (the default transcode limit is 2)
# Per-stream CPU is normalised to real time: CPU seconds of daemon + worker per second of audio
# delivered, in % of one core, minus the idle baseline. RSS delta = peak in the phase - idle median.
# An underrun in the full phase is a fetch that failed, was refused, or delivered audio slower
# than real time. The full-phase first-byte p99 is computed from the reference client's
# first_byte_ms output field (measured after the stream ticket was accepted).
#
# Usage: tests/perf/stream_load.sh <build-dir> [--phase-sec N] [--full-sec N] [--idle-sec N]
#            [--track-sec N] [--work DIR] [--out FILE]
# Needs: python3. Writes <work>/stream.json (gate.py result) and prints the gate table.
set -uo pipefail
BUILD=$(cd "${1:?usage: stream_load.sh <build-dir> [options]}" && pwd); shift
PHASE=120 FULL=1800 IDLE=60 TRACK=60 WORK=/tmp/fidenne-perf-stream OUT=""
while [ $# -gt 0 ]; do
  case $1 in
    --phase-sec) PHASE=$2; shift 2;;
    --full-sec) FULL=$2; shift 2;;
    --idle-sec) IDLE=$2; shift 2;;
    --track-sec) TRACK=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
. "$(dirname "$0")/common.sh"
rm -rf "$WORK/config" "$WORK/state" "$WORK"/fetch-*.jsonl "$WORK/samples.csv"; mkdir -p "$WORK/music/perf" "$WORK/state"
OUT=${OUT:-$WORK/stream.json}
trap 'stop_core; drop_alias' EXIT

TONE="$WORK/music/perf/tone-${TRACK}s.flac"
[ -f "$TONE" ] || { log "writing ${TRACK}s test FLAC"; python3 "$PERF_DIR/gen_library.py" audio "$TONE" --seconds "$TRACK" --title "Perf Tone" || exit 2; }
pick_ip || exit 2; IP=$PERF_IP
log "address $IP:$PERF_PORT"
start_core "$BUILD" "$WORK/music" "$WORK" || exit 2
wait_scan_idle "$BUILD" 120 || { log "scan did not finish"; exit 2; }
pair_client "$BUILD" "$WORK" "$IP" "$WORK/state/a.json" || { log "pairing a failed"; cat "$WORK/pair-client.out"; exit 2; }
pair_client "$BUILD" "$WORK" "$IP" "$WORK/state/b.json" || { log "pairing b failed"; exit 2; }
TID=$(track_id_by_title "$WORK/config" "Perf Tone")
[ -n "$TID" ] || { log "test track not indexed"; exit 2; }
HOST=$(host_json "$BUILD")

python3 - "$BUILD" "$WORK" "$TID" "$TRACK" "$IDLE" "$PHASE" "$FULL" "$CORED_PID" "$OUT" "$HOST" "$PERF_DIR" <<'PY'
import json, os, subprocess, sys, threading, time
build, work, tid, track_s, idle_s, phase_s, full_s, pid, out, host, perf = sys.argv[1:]
track_s, idle_s, phase_s, full_s = float(track_s), float(idle_s), float(phase_s), float(full_s)
client = os.path.join(build, 'fidenne-core-client')
sampler = subprocess.Popen([sys.executable, os.path.join(perf, 'sample.py'), 'run', '--pid', pid,
                            '--out', os.path.join(work, 'samples.csv'), '--interval', '1',
                            '--stop-file', os.path.join(work, 'stop')])
T0 = time.monotonic()
rel = lambda: time.monotonic() - T0
phases = {}

def loop(phase, tier, state, seconds, idx):
    path = os.path.join(work, f'fetch-{phase}-{idx}.jsonl')
    end = rel() + seconds
    with open(path, 'w') as f:
        while rel() < end:
            a = rel()
            r = subprocess.run([client, '--state', os.path.join(work, 'state', state), 'fetch', tid, tier,
                                os.path.join(work, f'out-{phase}-{idx}.bin')], capture_output=True, text=True)
            b = rel()
            try:
                j = json.loads(r.stdout.strip().splitlines()[-1])
            except Exception:
                j = {'error': 'no_json', 'stderr': r.stderr[-200:]}
            j.update({'t0': round(a, 3), 't1': round(b, 3), 'exit': r.returncode})
            f.write(json.dumps(j) + '\n')
            f.flush()

def run_phase(name, specs, seconds):
    a = rel()
    ts = [threading.Thread(target=loop, args=(name, tier, st, seconds, i)) for i, (tier, st) in enumerate(specs)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    phases[name] = (a, rel())
    print(f"  phase {name}: {phases[name][1] - a:.0f}s", flush=True)
    time.sleep(5)   # let RSS and CPU settle between phases

a = rel(); time.sleep(idle_s); phases['idle'] = (a, rel())
run_phase('original', [('original', 'a.json')], phase_s)
run_phase('opus256', [('opus-256', 'a.json')], phase_s)
run_phase('full', [('original', 'a.json'), ('original', 'b.json'), ('opus-256', 'a.json'), ('opus-256', 'b.json')], full_s)
open(os.path.join(work, 'stop'), 'w').close()
sampler.wait()
os.remove(os.path.join(work, 'stop'))

def summ(a, b):
    r = subprocess.run([sys.executable, os.path.join(perf, 'sample.py'), 'summary', os.path.join(work, 'samples.csv'),
                        '--from', str(a), '--to', str(b)], capture_output=True, text=True)
    return json.loads(r.stdout)

def fetches(name):
    rows = []
    for fn in sorted(os.listdir(work)):
        if fn.startswith(f'fetch-{name}-') and fn.endswith('.jsonl'):
            rows += [json.loads(l) for l in open(os.path.join(work, fn))]
    return rows

def audio_s(j):
    if j.get('opus'):
        return float(j['opus'].get('seconds') or 0)
    return track_s if j.get('ok') else 0.0

idle = summ(*phases['idle'])
res = {'idle': idle}
m, nm = {}, {}
for name, key in (('original', 'original'), ('opus256', 'opus256')):
    s = summ(*phases[name])
    fs = fetches(name)
    ok = [j for j in fs if j.get('ok')]
    aud = sum(audio_s(j) for j in ok)
    win = phases[name][1] - phases[name][0]
    cpu_extra_s = max(0.0, s['cpu_ms'] / 1000.0 - idle['cpu_pct'] / 100.0 * win)
    per = cpu_extra_s / aud * 100.0 if aud else None
    m[f'stream.{key}_cpu_pct'] = None if per is None else round(per, 4)
    m[f'stream.{key}_rss_delta_mib'] = round(max(0.0, s['core_rss_peak_mib'] - idle['core_rss_median_mib']), 2)
    res[name] = {'summary': s, 'fetches': len(fs), 'ok': len(ok), 'audio_s': round(aud, 1),
                 'realtime_factor_median': sorted(audio_s(j) / max(1e-3, j['elapsed_ms'] / 1000.0) for j in ok)[len(ok) // 2] if ok else None}
    if per is None:
        nm[f'stream.{key}_cpu_pct'] = 'no successful fetch'
s = summ(*phases['full'])
fs = fetches('full')
bad = []
first_bytes = []
for j in fs:
    aud = audio_s(j) if j.get('ok') else 0.0
    el = (j.get('elapsed_ms') or 0) / 1000.0
    if not j.get('ok') or aud <= 0 or (el > 0 and aud / el < 1.0):
        bad.append({k: j.get(k) for k in ('ok', 'error', 'ticket', 'elapsed_ms', 'exit', 't0')})
    fb = j.get('first_byte_ms')
    if isinstance(fb, (int, float)) and fb >= 0:
        first_bytes.append(float(fb))
m['stream.full_underruns'] = len(bad)
if first_bytes:
    first_bytes.sort()
    import math
    idx = max(0, min(len(first_bytes) - 1, math.ceil(0.99 * len(first_bytes)) - 1))
    m['stream.full_first_byte_p99_ms'] = round(first_bytes[idx], 2)
else:
    m['stream.full_first_byte_p99_ms'] = None
    nm['stream.full_first_byte_p99_ms'] = 'no full-phase fetch carried first_byte_ms'
res['full'] = {'summary': s, 'fetches': len(fs), 'underrun_samples': bad[:10],
               'concurrency': 4, 'max_core_rss_mib': s['core_rss_peak_mib']}
json.dump({'kind': 'stream_load', 'host': json.loads(host), 'duration_s': int(rel()), 'track_s': track_s,
           'phases': {k: [round(v[0], 1), round(v[1], 1)] for k, v in phases.items()},
           'detail': res, 'metrics': m, 'not_measured': nm}, open(out, 'w'), indent=1)
print(json.dumps(m))
PY
PYRC=$?
ALIVE=1; kill -0 "$CORED_PID" 2>/dev/null || ALIVE=0
stop_core
[ $PYRC = 0 ] || { log "driver failed ($PYRC)"; exit 2; }
[ $ALIVE = 1 ] || log "WARNING: the daemon exited during the run"
log "result $OUT"
python3 "$PERF_DIR/gate.py" --profile "${FIDENNE_PERF_PROFILE:-$(perf_profile)}" --only stream. "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
