#!/usr/bin/env bash
# Long-running stability test for fidenne-cored (AC-08, FR-REL-08, NFR-02).
#
# Keeps a realistic load on one daemon and samples it from /proc:
#   - 2 clients streaming in turn: original (byte-checked), opus-256, opus-128, seeks
#   - browse / search / track_meta / artwork calls
#   - a playlist edited and put back (add then remove)
#   - incremental rescans while files are added, changed and removed
#   - credential turnover: pair a new device, revoke the oldest one
# Then tests/soak/analyze.py judges: RSS growth < 5 % after warm-up, open file
# descriptors and threads converge, no daemon restart, no failed byte check.
#
# The 7-day run (AC-08) belongs on the real NAS. In the cloud this runs for
# hours with the same workload.
#
# Needs: root (test address on lo), ffmpeg, python3, iproute2.
# Usage: tests/soak/soak.sh <build-dir> [--duration-sec N] [--sample-sec N]
#                                       [--rescan-sec N] [--turnover-sec N] [--work DIR]
set -uo pipefail
BUILD=$(cd "${1:?usage: soak.sh <build-dir> [options]}" && pwd); shift
DURATION=3600 SAMPLE=10 RESCAN=120 TURNOVER=600 WORK=/tmp/fidenne-soak
while [ $# -gt 0 ]; do
  case $1 in
    --duration-sec) DURATION=$2; shift 2;;
    --sample-sec)   SAMPLE=$2; shift 2;;
    --rescan-sec)   RESCAN=$2; shift 2;;
    --turnover-sec) TURNOVER=$2; shift 2;;
    --work)         WORK=$2; shift 2;;
    *) echo "unknown option $1"; exit 64;;
  esac
done
HERE=$(cd "$(dirname "$0")" && pwd)
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.4}
PORT=${FIDENNE_E2E_PORT:-19422}
[ "$(id -u)" = 0 ] || { echo "run as root (test address on lo)"; exit 77; }

rm -rf "$WORK"; mkdir -p "$WORK/config" "$WORK/state"
MUSIC="$WORK/music"; CFG="$WORK/config"
export FIDENNE_CONFIG_DIR="$CFG"
CORE="$BUILD/fidenne-core"
CLIENT="$BUILD/fidenne-core-client"
EVENTS="$WORK/events.log"; SAMPLES="$WORK/samples.csv"
ev(){ echo "$(date +%s) $*" >> "$EVENTS"; }
jq_(){ python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }

PIDS=()
cleanup(){
  touch "$WORK/stop"
  for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done
  [ -n "${CORED:-}" ] && kill -TERM "$CORED" 2>/dev/null && wait "$CORED" 2>/dev/null
  ip addr del "$LAN_IP/32" dev lo 2>/dev/null
}
trap cleanup EXIT

echo "== setup ($DURATION s, sample every $SAMPLE s)"
ip addr add "$LAN_IP/32" dev lo 2>/dev/null || true
"$HERE/../e2e/make_fixtures.sh" "$MUSIC" >/dev/null
mkdir -p "$MUSIC/Churn"
FIDENNE_MUSIC_ROOTS="$MUSIC" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT FIDENNE_ROOT_PROBE_SEC=30 \
  FIDENNE_LOG_STDERR=false "$BUILD/fidenne-cored" > "$WORK/cored.out" 2>&1 &
CORED=$!
for _ in $(seq 1 100); do "$CORE" status --quiet && break; sleep 0.1; done
"$CORE" status --quiet || { echo "daemon did not start"; exit 1; }
for _ in $(seq 1 300); do [ "$("$CORE" status --json | jq_ "d['scanner']['scanning']")" = False ] && break; sleep 0.2; done

pair(){   # $1 = state file; prints device_id
  "$CORE" pair > "$WORK/pair.out" 2>&1 & local pp=$!
  for _ in $(seq 1 50); do grep -q "Pairing code" "$WORK/pair.out" && break; sleep 0.1; done
  "$CLIENT" --state "$1" pair "$LAN_IP" "$PORT" "$(awk '/Pairing code/{print $3}' "$WORK/pair.out")" \
     --core-id "$(awk '/Core ID/{print $3}' "$WORK/pair.out")" | jq_ "d.get('device_id','')"
  wait $pp
}
q(){ python3 -c "import sqlite3,sys;c=sqlite3.connect('file:$CFG/library.db?mode=ro',uri=True);r=c.execute(sys.argv[1]).fetchall();print('\n'.join(str(x[0]) for x in r))" "$1"; }

D1=$(pair "$WORK/state/a.json"); D2=$(pair "$WORK/state/b.json")
echo "$D1 $WORK/state/a.json" > "$WORK/devices"; echo "$D2 $WORK/state/b.json" >> "$WORK/devices"
T_FLAC=$(q "select track_id from tracks where title='Sine One'")
T_HIRES=$(q "select track_id from tracks where title='Hi Res'")
T_WAV=$(q "select track_id from tracks where title='Wave'")
T_MP3=$(q "select track_id from tracks where title='Mp3 CBR'")
T_AIFF=$(q "select track_id from tracks where title='Aiff'")
ART=$(q "select artwork_hash from tracks where artwork_hash is not null and artwork_hash<>'' limit 1")
declare -A SHA=([$T_FLAC]=$(sha256sum "$MUSIC/Album A/01 Sine One.flac" | cut -c1-64)
                [$T_WAV]=$(sha256sum "$MUSIC/Album B/wave.wav" | cut -c1-64)
                [$T_MP3]=$(sha256sum "$MUSIC/Album B/cbr.mp3" | cut -c1-64)
                [$T_AIFF]=$(sha256sum "$MUSIC/Album B/aiff.aiff" | cut -c1-64))
END=$(( $(date +%s) + DURATION ))
running(){ [ ! -f "$WORK/stop" ] && [ "$(date +%s)" -lt "$END" ]; }
state_of(){ sed -n "${1}p" "$WORK/devices" | awk '{print $2}'; }   # line 1/2 = the two live devices

# --- workers -------------------------------------------------------------
streamer(){   # $1 = device line (1|2)
  local n=0 t st R
  while running; do
    st=$(state_of "$1"); n=$((n+1))
    for t in "$T_FLAC" "$T_WAV" "$T_MP3" "$T_AIFF"; do
      R=$("$CLIENT" --state "$st" fetch "$t" original "$WORK/o$1.bin" 2>&1)
      if grep -q "${SHA[$t]}" <<<"$R"; then ev "stream_ok original"; else ev "stream_fail original $(head -c 200 <<<"$R")"; fi
    done
    for tier in opus-256 opus-128; do
      R=$("$CLIENT" --state "$st" fetch "$T_HIRES" "$tier" "$WORK/o$1.opus" 2>&1)
      if grep -q '"valid":true' <<<"$R"; then ev "stream_ok $tier"; else ev "stream_fail $tier $(head -c 200 <<<"$R")"; fi
    done
    R=$("$CLIENT" --state "$st" fetch "$T_FLAC" original "$WORK/s$1.bin" --start-ms 4000 2>&1)
    if grep -q '"reason":"complete"' <<<"$R"; then ev "stream_ok seek"; else ev "stream_fail seek $(head -c 200 <<<"$R")"; fi
    sleep 1
  done
}
browser(){
  local st R PL
  st=$(state_of 1)
  PL=$("$CLIENT" --state "$st" call playlist.create '{"name":"Soak"}' | jq_ "d['data']['playlist_id']")
  while running; do
    st=$(state_of 1)
    for a in '{"section":"home"}' '{"section":"albums"}' '{"section":"artists"}' '{"section":"recent","limit":20}'; do
      R=$("$CLIENT" --state "$st" call library.browse "$a"); grep -q '"result":"ok"' <<<"$R" && ev "call_ok browse" || ev "call_fail browse $(head -c 160 <<<"$R")"
    done
    for s in sine 노래 artist zzz; do
      R=$("$CLIENT" --state "$st" call library.search "{\"q\":\"$s\"}"); grep -q '"result":"ok"' <<<"$R" && ev "call_ok search" || ev "call_fail search $(head -c 160 <<<"$R")"
    done
    R=$("$CLIENT" --state "$st" call library.track_meta "{\"track_id\":\"$T_HIRES\",\"client_platform\":\"linux\"}")
    grep -q '"result":"ok"' <<<"$R" && ev "call_ok meta" || ev "call_fail meta $(head -c 160 <<<"$R")"
    if [ -n "$ART" ]; then
      R=$("$CLIENT" --state "$st" artwork "$ART" thumb_256 "$WORK/art.jpg"); grep -q '"result":"ok"' <<<"$R" && ev "call_ok artwork" || ev "call_fail artwork $(head -c 160 <<<"$R")"
    fi
    R=$("$CLIENT" --state "$st" call playlist.mutate "{\"playlist_id\":\"$PL\",\"op\":\"add\",\"track_id\":\"$T_WAV\"}")
    R2=$("$CLIENT" --state "$st" call playlist.mutate "{\"playlist_id\":\"$PL\",\"op\":\"remove\",\"pos\":0}")
    grep -q '"result":"ok"' <<<"$R" && grep -q '"result":"ok"' <<<"$R2" && ev "call_ok playlist" || ev "call_fail playlist $(head -c 160 <<<"$R") $(head -c 160 <<<"$R2")"
    R=$("$CLIENT" --state "$st" health); grep -q '"result":"ok"' <<<"$R" && ev "call_ok health" || ev "call_fail health $(head -c 160 <<<"$R")"
    sleep 2
  done
}
churner(){   # library changes + incremental rescans
  local i=0
  while running; do
    i=$((i+1))
    ffmpeg -hide_banner -loglevel error -y -f lavfi -i "sine=frequency=$((200 + i % 400)):sample_rate=44100:duration=3" \
      -c:a flac -metadata title="Churn $i" -metadata artist="Churn Artist" "$MUSIC/Churn/c$i.flac"
    [ $i -gt 5 ] && rm -f "$MUSIC/Churn/c$((i-5)).flac"            # keep about 5 churn files
    [ $((i % 3)) = 0 ] && touch "$MUSIC/Album A/03 Hi Res.flac"      # mtime change, same content
    "$CORE" rescan >/dev/null && ev "rescan"
    local w=0; while running && [ $w -lt "$RESCAN" ]; do sleep 1; w=$((w+1)); done
  done
}
turnover(){   # pair a new device, then revoke the oldest of the two live ones
  local k=0 newid old_line
  while running; do
    local w=0; while running && [ $w -lt "$TURNOVER" ]; do sleep 1; w=$((w+1)); done
    running || break
    k=$((k+1))
    newid=$(pair "$WORK/state/t$k.json")
    if [ -z "$newid" ]; then ev "turnover_fail pair"; continue; fi
    old_line=$(sed -n "$(( (k % 2) + 1 ))p" "$WORK/devices")
    # Replace that line first so workers pick up the new state on their next round.
    python3 - "$WORK/devices" "$(( (k % 2) ))" "$newid $WORK/state/t$k.json" <<'PY'
import sys
p,i,line=sys.argv[1],int(sys.argv[2]),sys.argv[3]
l=open(p).read().splitlines(); l[i]=line; open(p+'.tmp','w').write('\n'.join(l)+'\n')
import os; os.replace(p+'.tmp',p)
PY
    sleep 20   # let in-flight requests of the old device finish
    "$CORE" devices revoke "$(awk '{print $1}' <<<"$old_line")" >/dev/null && ev "turnover_ok" || ev "turnover_fail revoke"
  done
}
sampler(){
  echo "t_sec,pid,rss_kb,fds,threads,worker_restarts,sessions,streams,library_db_kb,auth_db_kb,wal_kb" > "$SAMPLES"
  local t0; t0=$(date +%s)
  while running; do
    local p=$CORED
    if [ -d "/proc/$p" ]; then
      local rss fds thr st
      rss=$(awk '/^VmRSS:/{print $2}' "/proc/$p/status")
      thr=$(awk '/^Threads:/{print $2}' "/proc/$p/status")
      fds=$(ls "/proc/$p/fd" 2>/dev/null | wc -l)
      st=$("$CORE" status --json 2>/dev/null | python3 -c "import json,sys; d=json.load(sys.stdin); print(d['scanner']['worker_restarts'], d['server']['sessions'], d['server']['streams'], sep=',')" 2>/dev/null)
      echo "$(( $(date +%s) - t0 )),$p,$rss,$fds,$thr,${st:-,,},$(du -k "$CFG/library.db" | cut -f1),$(du -k "$CFG/auth.db" | cut -f1),$(du -k "$CFG/library.db-wal" 2>/dev/null | cut -f1)" >> "$SAMPLES"
    else
      ev "daemon_gone"
      echo "$(( $(date +%s) - t0 )),$p,,,,,,,,," >> "$SAMPLES"
    fi
    sleep "$SAMPLE"
  done
}

streamer 1 & PIDS+=($!)
streamer 2 & PIDS+=($!)
browser    & PIDS+=($!)
churner    & PIDS+=($!)
turnover   & PIDS+=($!)
sampler    & PIDS+=($!)
ev "start"
while running; do
  kill -0 "$CORED" 2>/dev/null || { ev "daemon_gone"; break; }
  sleep 5
done
ev "end"
touch "$WORK/stop"
for p in "${PIDS[@]}"; do wait "$p" 2>/dev/null; done
python3 "$HERE/analyze.py" "$WORK" | tee "$WORK/report.md"
exit "${PIPESTATUS[0]}"
