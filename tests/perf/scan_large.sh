#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Large-scan budget run (coreplan PLAN 6.4, NFR-02). Linux and macOS.
# Scans a synthetic library (default 100k tracks from gen_library.py) from an empty config and
# records: daemon peak RSS, scan-worker peak RSS, Core RSS at the end of the settle window after
# the scan (default 10 min), and throughput (tracks/s; the floor is set from the baselines).
#
# Usage: tests/perf/scan_large.sh <build-dir> [--tracks N] [--library DIR] [--post-sec N]
#            [--work DIR] [--out FILE]
# Needs: python3 and about 1 GiB free disk for 100k tracks (4 KiB blocks). Writes <work>/scan.json.
set -uo pipefail
BUILD=$(cd "${1:?usage: scan_large.sh <build-dir> [options]}" && pwd); shift
TRACKS=100000 LIB="" POST=600 WORK=/tmp/fidenne-perf-scan OUT=""
while [ $# -gt 0 ]; do
  case $1 in
    --tracks) TRACKS=$2; shift 2;;
    --library) LIB=$2; shift 2;;
    --post-sec) POST=$2; shift 2;;
    --work) WORK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
. "$(dirname "$0")/common.sh"
rm -rf "$WORK/config" "$WORK/samples.csv" "$WORK/stop"; mkdir -p "$WORK"
OUT=${OUT:-$WORK/scan.json}
trap 'touch "$WORK/stop"; stop_core; drop_alias' EXIT
if [ -z "$LIB" ]; then
  LIB="$WORK/library"
  log "generating $TRACKS tracks"
  python3 "$PERF_DIR/gen_library.py" tree "$LIB" --tracks "$TRACKS" > "$WORK/gen.log" || exit 2
fi
pick_ip || exit 2; IP=$PERF_IP
T0=$(python3 -c 'import time;print(time.time())')
start_core "$BUILD" "$LIB" "$WORK" || exit 2
python3 "$PERF_DIR/sample.py" run --pid "$CORED_PID" --out "$WORK/samples.csv" --interval 1 --stop-file "$WORK/stop" &
SAMPLER=$!
wait_scan_idle "$BUILD" 7200 || { log "scan did not finish in 2 h"; exit 2; }
T1=$(python3 -c 'import time;print(time.time())')
SCAN_S=$(python3 -c "print(round($T1 - $T0, 1))")
TRACKS_DB=$("$BUILD/fidenne-core" status --json | jq_ "sum(r.get('tracks',0) for r in d['roots'])")
log "scan done in ${SCAN_S}s ($TRACKS_DB tracks); settling ${POST}s"
sleep "$POST"
touch "$WORK/stop"; wait "$SAMPLER"
HOST=$(host_json "$BUILD")
DBKB=$(du -k "$WORK/config/library.db" | cut -f1)
stop_core
python3 - "$WORK/samples.csv" "$OUT" "$SCAN_S" "$TRACKS_DB" "$POST" "$HOST" "$PERF_DIR" "$DBKB" <<'PY'
import json, subprocess, sys
samples, out, scan_s, tracks, post, host, perf, dbkb = sys.argv[1:]
scan_s, tracks, post = float(scan_s), int(tracks or 0), float(post)
def summ(a, b):
    r = subprocess.run([sys.executable, perf + '/sample.py', 'summary', samples, '--from', str(a), '--to', str(b)],
                       capture_output=True, text=True)
    return json.loads(r.stdout)
during = summ(0, scan_s + 2)
after = summ(scan_s, scan_s + post + 5)
m = {'scan.daemon_peak_rss_mib': during['daemon_rss_peak_mib'],
     'scan.worker_peak_rss_mib': during['worker_rss_peak_mib'],
     'scan.post_rss_mib': after['core_rss_last_mib'],
     'scan.tracks_per_s': round(tracks / scan_s, 1) if scan_s else None}
json.dump({'kind': 'scan_large', 'host': json.loads(host), 'duration_s': int(scan_s + post), 'library_tracks': tracks,
           'scan_s': scan_s, 'post_s': post, 'library_db_kib': int(dbkb), 'during': during, 'after': after,
           'metrics': m, 'not_measured': {}}, open(out, 'w'), indent=1)
print(json.dumps(m))
PY
log "result $OUT"
python3 "$PERF_DIR/gate.py" --profile "${FIDENNE_PERF_PROFILE:-$(perf_profile)}" --only scan. "$OUT" | tee "$WORK/gate.md"
exit "${PIPESTATUS[0]}"
