#!/usr/bin/env bash
# End-to-end test of fidenne-cored with the reference client.
# Needs: root (adds test addresses to lo), ffmpeg, python3, ss (iproute2).
# Usage: tests/e2e/run_e2e.sh <build-dir> [work-dir]
set -uo pipefail
BUILD=$(cd "${1:?usage: run_e2e.sh <build-dir> [work-dir]}" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
# Parallel runs on one host share lo and the port space: give each its own FIDENNE_E2E_PORT, FIDENNE_E2E_LAN_IP
# and FIDENNE_E2E_TS_IP (the TS address is also added to lo). The default work dir follows the port.
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.2}
TS_IP=${FIDENNE_E2E_TS_IP:-100.88.0.7}
PORT=${FIDENNE_E2E_PORT:-19420}
WORK=${2:-/tmp/fidenne-e2e${FIDENNE_E2E_PORT:+-$FIDENNE_E2E_PORT}}
. "$HERE/pair_lib.sh"

rm -rf "$WORK"; mkdir -p "$WORK/config"
MUSIC="$WORK/music"
export FIDENNE_CONFIG_DIR="$WORK/config"
CORE="$BUILD/fidenne-core"
CLI1="$BUILD/fidenne-core-client --state $WORK/dev1.json"
CLI2="$BUILD/fidenne-core-client --state $WORK/dev2.json"
# Fault injection / test hooks: only builds with -DFIDENNE_TEST_HOOKS=ON read these.
export FIDENNE_TEST_PROBE_HANG_FLAG="$WORK/probe.hang" FIDENNE_TEST_STREAM_HANG_FLAG="$WORK/stream.hang"
export FIDENNE_TEST_BATTERY_SAVER_FLAG="$WORK/test-saver"
# The Tailscale test address lives on lo (PROTOCOL.md §7.4); a release build ignores this hook.
export FIDENNE_TEST_TS_IFACE=lo
HOOKS=0; grep -q FIDENNE_TEST_PROBE_HANG_FLAG "$BUILD/fidenne-cored" && HOOKS=1
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "PASS  $*"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL  $*"; }
check(){ local name=$1; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }
jq_()  { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
now_ms(){ python3 -c 'import time;print(int(time.monotonic()*1000))'; }
tree_hash(){ (cd "$MUSIC" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -c1-64); }
tree_stat(){ (cd "$MUSIC" && find . -type f -printf '%p %s %T@\n' | sort | sha256sum | cut -c1-64); }

start_core() {
  FIDENNE_MUSIC_ROOTS="$MUSIC" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT FIDENNE_ROOT_PROBE_SEC=5 \
    "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1 &
  CORE_PID=$!
  for _ in $(seq 1 50); do "$CORE" status --quiet && return 0; sleep 0.2; done
  return 1
}
wait_scan_idle() { for _ in $(seq 1 ${1:-150}); do s=$("$CORE" status --json | jq_ "d['scanner']['scanning']"); [ "$s" = "False" ] && return 0; sleep 0.2; done; return 1; }
track_id() { python3 - "$WORK/config/library.db" "$1" <<'PY'
import sqlite3,sys
c=sqlite3.connect('file:'+sys.argv[1]+'?mode=ro',uri=True)
r=c.execute('select track_id from tracks where title=?',(sys.argv[2],)).fetchone()
print(r[0] if r else '')
PY
}
pair_device() {   # $1 = state file
  "$CORE" pair > "$WORK/pair.out" 2>&1 &
  local pp=$!
  # Wait for BOTH lines to be complete (FRICTION #11: "Core ID" used to be read before it was written).
  if pair_wait "$WORK/pair.out" $pp; then
    "$BUILD/fidenne-core-client" --state "$1" pair "$LAN_IP" "$PORT" "$PAIR_CODE" --core-id "$PAIR_CID"
  else
    echo '{"error":"harness_pair_output_incomplete"}'
  fi
  kill $pp 2>/dev/null; wait $pp 2>/dev/null
}

echo "== setup"
LAN_ADDED=0
ip addr add "$LAN_IP/32" dev lo 2>/dev/null && LAN_ADDED=1
# Leave no test address on the (possibly shared) host: remove what this run added, whatever the exit path.
trap '[ "$LAN_ADDED" = 1 ] && ip addr del "$LAN_IP/32" dev lo 2>/dev/null; ip addr del "$TS_IP/32" dev lo 2>/dev/null; true' EXIT
ip addr del "$TS_IP/32" dev lo 2>/dev/null || true
"$HERE/make_fixtures.sh" "$MUSIC"
H0=$(tree_hash); S0=$(tree_stat)
echo "music tree sha256=$H0"
check "unit tests" "$BUILD/fidenne-unit-tests"
start_core || { bad "daemon start"; tail -30 "$WORK/cored.log"; exit 1; }
ok "daemon started (pid $CORE_PID)"
wait_scan_idle
"$CORE" status

echo "== listeners (FR-NET: no wildcard bind)"
ss -tlnH "sport = :$PORT" | awk '{print "   " $4}'
check "no 0.0.0.0/[::] listener" bash -c "! ss -tlnH 'sport = :$PORT' | awk '{print \$4}' | grep -qE '^(0\\.0\\.0\\.0|\\[::\\]|\\*):'"
check "LAN address bound" bash -c "ss -tlnH 'sport = :$PORT' | grep -q '$LAN_IP:$PORT'"
check "loopback not bound" bash -c "! ss -tlnH 'sport = :$PORT' | grep -q '127.0.0.1:$PORT'"

echo "== status page (C-07): unclaimed Core, same port as TLS"
check "status page (unclaimed): contract keys, headers, limits, no private strings" \
  python3 "$HERE/status_page_check.py" open "$LAN_IP" "$PORT" unclaimed "$WORK" "$MUSIC"

echo "== index"
python3 - "$WORK/config/library.db" <<'PY'
import sqlite3,sys
c=sqlite3.connect('file:'+sys.argv[1]+'?mode=ro',uri=True)
for r in c.execute("select status,codec,sample_rate_hz,channels,duration_ms,title from tracks order by codec,title"): print('   ',r)
PY
check "16 files indexed, hidden file skipped" [ "$("$CORE" status --json | jq_ "d['roots'][0]['tracks']")" = "16" ]
check "corrupt file isolated" [ "$("$CORE" status --json | jq_ "d['library']['tracks']['corrupt']")" = "1" ]

echo "== pairing (FR-PAIR)"
P1=$(pair_device "$WORK/dev1.json"); echo "   $P1"
check "device 1 paired with server_proof verified" grep -q '"paired":true' <<<"$P1"
P2=$(pair_device "$WORK/dev2.json"); echo "   $P2"
check "device 2 paired" grep -q '"paired":true' <<<"$P2"
check "state file mode 0600" [ "$(stat -c %a "$WORK/dev1.json")" = "600" ]
"$CORE" pair > "$WORK/pair3.out" 2>&1 & PP=$!
pair_wait "$WORK/pair3.out" $PP || bad "pair output for the lockout test (harness)"
CID=$PAIR_CID
for i in 1 2 3; do R=$("$BUILD/fidenne-core-client" --state "$WORK/bad.json" pair "$LAN_IP" "$PORT" "AAAA-BBBB-CCCC" --core-id "$CID"); echo "   wrong code $i: $R"; done
check "3 wrong codes lock pairing" grep -q pairing_locked <<<"$R"
wait $PP
R=$("$CORE" pair 2>&1); echo "   $R"
check "pair command refused while locked" grep -q "locked" <<<"$R"
R=$("$BUILD/fidenne-core-client" --state "$WORK/bad.json" pair "$LAN_IP" "$PORT" "AAAA-BBBB-CCCC" --core-id 0000000000000000000000000000000000000000000000000000000000000000); echo "   wrong core_id pin: $R"
check "client refuses a server whose key does not match core_id" grep -q core_id_mismatch <<<"$R"
"$CORE" devices list

echo "== status page (C-07): paired Core, then disabled"
sleep 1.2
check "status page (paired): state ready, no private strings" \
  python3 "$HERE/status_page_check.py" open "$LAN_IP" "$PORT" ready "$WORK" "$MUSIC"
kill -TERM $CORE_PID; wait $CORE_PID 2>/dev/null
FIDENNE_HOST_TYPE=app start_core && ok "daemon restarted with the status page off" || bad "daemon restart (status page off)"
check "status page off: plain HTTP gets no byte" python3 "$HERE/status_page_check.py" closed "$LAN_IP" "$PORT"
R=$("$BUILD/fidenne-core-client" --state "$WORK/dev1.json" info 2>&1 || true)
check "TLS client still works with the page off" grep -q '"result":"ok"' <<<"$R"
kill -TERM $CORE_PID; wait $CORE_PID 2>/dev/null
start_core && ok "daemon restarted with the status page on" || bad "daemon restart (status page on)"
wait_scan_idle

echo "== browse / search / meta (no paths exposed)"
ALL=""
for args in '{"section":"home"}' '{"section":"albums"}' '{"section":"artists"}' '{"section":"recent","limit":5}'; do
  R=$($CLI1 call library.browse "$args"); ALL+="$R"; echo "   browse $args -> $(jq_ "d['result'], len(d['data']['items'])" <<<"$R")"
done
R=$($CLI1 call library.search '{"q":"노래"}'); ALL+="$R"; echo "   search 노래 -> $(jq_ "[t['title'] for t in d['data']['tracks']]" <<<"$R")"
check "NFD Korean file name found by NFC query" grep -q '한국어 노래' <<<"$R"
R=$($CLI1 call library.search '{"q":"sine"}'); ALL+="$R"; echo "   search sine -> $(jq_ "[t['title'] for t in d['data']['tracks']]" <<<"$R")"
R=$($CLI1 call library.search '{"q":"x\" OR title:*"}'); echo "   search with FTS syntax -> $(jq_ "d['result']" <<<"$R")"
check "FTS syntax in query is treated as text" grep -q '"result":"ok"' <<<"$R"
T_FLAC=$(track_id "Sine One"); T_ART=$(track_id "Sine Two"); T_HIRES=$(track_id "Hi Res"); T_WAV=$(track_id "Wave")
T_AIFF=$(track_id "Aiff"); T_CBR=$(track_id "Mp3 CBR"); T_VBR=$(track_id "Mp3 VBR"); T_ALAC=$(track_id "Alac")
T_AAC=$(track_id "Aac"); T_LOW=$(track_id "Low Rate"); T_SIX=$(track_id "Six Ch"); T_FLOAT=$(track_id "Float")
T_KO=$(track_id "한국어 노래"); T_DSD=$(python3 -c "import sqlite3;print(sqlite3.connect('file:$WORK/config/library.db?mode=ro',uri=True).execute(\"select track_id from tracks where codec='dsf'\").fetchone()[0])")
R=$($CLI1 call library.track_meta "{\"track_id\":\"$T_ART\",\"client_platform\":\"windows\"}"); ALL+="$R"
echo "   meta: $(jq_ "d['data']['title'], d['data']['format'], d['data']['tiers']" <<<"$R")"
ART=$(jq_ "d['data']['artwork_hash']" <<<"$R")
R=$($CLI1 artwork "$ART" thumb_256 "$WORK/thumb.jpg"); echo "   artwork thumb: $R"
check "thumbnail is a 256 px JPEG" bash -c "file '$WORK/thumb.jpg' | grep -q '256x256'"
check "no file path or root in any reply" bash -c "! grep -qE '$WORK|rel_path|/music' <<<'$ALL'"

echo "== original streams (byte exact)"
declare -A FILES=([$T_FLAC]="Album A/01 Sine One.flac" [$T_HIRES]="Album A/03 Hi Res.flac" [$T_WAV]="Album B/wave.wav" \
  [$T_AIFF]="Album B/aiff.aiff" [$T_CBR]="Album B/cbr.mp3" [$T_ALAC]="Album B/alac.m4a" [$T_AAC]="Album B/aac.m4a")
for t in "${!FILES[@]}"; do
  f=${FILES[$t]}; want=$(sha256sum "$MUSIC/$f" | cut -c1-64)
  R=$($CLI1 fetch "$t" original "$WORK/out.bin"); got=$(jq_ "d.get('sha256')" <<<"$R")
  check "original $f sha256 matches ($(jq_ "d['end']['bytes']" <<<"$R") bytes, $(jq_ "d['elapsed_ms']" <<<"$R") ms)" [ "$got" = "$want" ]
done
KO=$(ls "$MUSIC/한글/"); R=$($CLI1 fetch "$T_KO" original "$WORK/out.bin")
check "original Korean NFD file sha256 matches" [ "$(jq_ "d.get('sha256')" <<<"$R")" = "$(sha256sum "$MUSIC/한글/$KO" | cut -c1-64)" ]

echo "== Opus transcode (in memory, CBR, 48 kHz)"
for tier in opus-256 opus-128; do for t in $T_FLAC $T_HIRES $T_WAV $T_AIFF; do
  R=$($CLI1 fetch "$t" $tier "$WORK/out.opus")
  secs=$(jq_ "d['opus']['seconds']" <<<"$R"); src=$(jq_ "d['ticket']['codec_info']['source_sample_rate_hz']" <<<"$R"); bytes=$(jq_ "d['end']['bytes']" <<<"$R")
  dur=$(python3 -c "import sqlite3;print(sqlite3.connect('file:$WORK/config/library.db?mode=ro',uri=True).execute('select duration_ms from tracks where track_id=?',('$t',)).fetchone()[0]/1000)")
  kbps=$(python3 -c "print(round($bytes*8/$dur/1000))")
  check "$tier from ${src} Hz: decodes to ${secs}s (source ${dur}s), ${kbps} kbps on the wire" python3 -c "import sys; sys.exit(0 if abs($secs-$dur)<0.05 else 1)"
done; done
check "no audio written under the config dir" bash -c "! find '$WORK/config' -type f \\( -name '*.opus' -o -name '*.ogg' -o -name '*.pcm' -o -name '*.wav' \\) | grep -q ."

echo "== seek (proposal 2.1)"
for x in "$T_FLAC:flac" "$T_WAV:wav" "$T_AIFF:aiff" "$T_CBR:mp3" "$T_VBR:mp3"; do
  t=${x%%:*}; e=${x#*:}
  R=$($CLI1 fetch "$t" original "$WORK/seek.$e" --start-ms 6000)
  st=$(jq_ "{k: d['start'][k] for k in ['header_bytes','start_byte','end_byte','actual_start_ms','seek_exact']}" <<<"$R")
  dec=$(ffmpeg -hide_banner -i "$WORK/seek.$e" -f null - 2>&1 | grep -o 'time=[0-9:.]*' | tail -1 | cut -d: -f3)
  act=$(jq_ "d['start']['actual_start_ms']" <<<"$R")
  dur=$(python3 -c "import sqlite3;print(sqlite3.connect('file:$WORK/config/library.db?mode=ro',uri=True).execute('select duration_ms from tracks where track_id=?',('$t',)).fetchone()[0])")
  af=$(jq_ "d['start'].get('actual_start_frame')" <<<"$R")
  rate=$(python3 -c "import sqlite3;print(sqlite3.connect('file:$WORK/config/library.db?mode=ro',uri=True).execute('select sample_rate_hz from tracks where track_id=?',('$t',)).fetchone()[0])")
  if [ $e = mp3 ]; then check "seek mp3: no actual_start_frame (the place is estimated)" [ "$af" = None ]
  else check "seek $e: actual_start_frame $af is the exact frame of $act ms at $rate Hz" python3 -c "import sys;f=$af;sys.exit(0 if f is not None and f*1000//$rate==$act else 1)"; fi
  check "seek $e start_ms=6000 -> $st, decodes ${dec}s (expected $(python3 -c "print(($dur-$act)/1000)")s)" python3 -c "import sys;sys.exit(0 if abs($dec-($dur-$act)/1000)<0.15 else 1)"
done
R=$($CLI1 fetch "$T_FLAC" opus-128 "$WORK/seek.opus" --start-ms 6000)
check "opus seek start_ms=6000 decodes $(jq_ "d['opus']['seconds']" <<<"$R") s" python3 -c "import sys;sys.exit(0 if abs($(jq_ "d['opus']['seconds']" <<<"$R")-6.0)<0.05 else 1)"

echo "== refusal codes"
rq(){ $CLI1 call stream.request_ticket "$1" | jq_ "d['result']+' '+d.get('code','')+' '+d.get('data',{}).get('effective_tier','')"; }
if [ "$HOOKS" = 1 ]; then
  # Switch only the fixture's reported power state between issuing and using a ticket.
  $CLI1 fetch "$T_FLAC" opus-128 "$WORK/saver.opus" --delay-ms 2000 > "$WORK/saver.json" & SAVER_CLIENT=$!
  sleep 0.7
  touch "$FIDENNE_TEST_BATTERY_SAVER_FLAG"
  wait "$SAVER_CLIENT"
  check "saver after ticket: transcode blocked before the first byte" \
    test "$(jq_ "d.get('ticket',{}).get('effective_tier') == 'opus-128' and d.get('end',{}).get('reason') == 'busy_transcode' and d['received'] == 0" < "$WORK/saver.json")" = True
  got=$(rq "{\"track_id\":\"$T_FLAC\",\"tier\":\"opus-128\",\"client_platform\":\"macos\"}")
  check "saver refuses new transcode tickets" grep -q "refused busy_transcode" <<<"$got"
  $CLI1 fetch "$T_FLAC" original "$WORK/saver.flac" >/dev/null
  check "saver still plays the unmodified original" cmp -s "$MUSIC/Album A/01 Sine One.flac" "$WORK/saver.flac"
  rm -f "$FIDENNE_TEST_BATTERY_SAVER_FLAG"
  R=$($CLI1 fetch "$T_FLAC" opus-128 "$WORK/resumed.opus")
  check "transcoding resumes once saver ends" test "$(jq_ "d.get('ok') and d['end']['reason']=='complete' and d['received']>0" <<<"$R")" = True
fi
while IFS='|' read -r name args want; do
  got=$(rq "$args"); check "$name -> $got" grep -q "$want" <<<"$got"
done <<EOF
22.05 kHz source|{"track_id":"$T_LOW","tier":"original","client_platform":"macos"}|refused sample_rate_too_low
6 channels|{"track_id":"$T_SIX","tier":"opus-128","client_platform":"macos"}|refused channels
float PCM|{"track_id":"$T_FLOAT","tier":"original","client_platform":"macos"}|refused needs_conversion
DSD|{"track_id":"$T_DSD","tier":"original","client_platform":"macos"}|refused dsd
ALAC on windows|{"track_id":"$T_ALAC","tier":"original","client_platform":"windows"}|refused unsupported
AAC on linux|{"track_id":"$T_AAC","tier":"original","client_platform":"linux"}|refused unsupported
ALAC on macos|{"track_id":"$T_ALAC","tier":"original","client_platform":"macos"}|accepted  original
opus asked for MP3|{"track_id":"$T_CBR","tier":"opus-128","client_platform":"macos"}|accepted  original
ALAC seek|{"track_id":"$T_ALAC","tier":"original","client_platform":"macos","start_ms":3000}|refused unsupported
start past end|{"track_id":"$T_FLAC","tier":"original","client_platform":"macos","start_ms":12000}|refused bad_request
unknown track|{"track_id":"00000000000000000000000000","tier":"original","client_platform":"macos"}|refused not_found
unknown tier|{"track_id":"$T_FLAC","tier":"mp3-320","client_platform":"macos"}|refused bad_request
unknown argument|{"track_id":"$T_FLAC","tier":"original","client_platform":"macos","path":"/etc/passwd"}|refused bad_request
no client_platform|{"track_id":"$T_ALAC","tier":"original"}|refused bad_request
unknown client_platform|{"track_id":"$T_FLAC","tier":"original","client_platform":"Android"}|refused bad_request
FLAC on android|{"track_id":"$T_FLAC","tier":"original","client_platform":"android"}|accepted  original
ALAC on android|{"track_id":"$T_ALAC","tier":"original","client_platform":"android"}|refused unsupported
AAC on android|{"track_id":"$T_AAC","tier":"original","client_platform":"android"}|refused unsupported
DSD on android|{"track_id":"$T_DSD","tier":"original","client_platform":"android"}|refused dsd
6 channels on android|{"track_id":"$T_SIX","tier":"opus-128","client_platform":"android"}|refused channels
ALAC on ipados|{"track_id":"$T_ALAC","tier":"original","client_platform":"ipados"}|accepted  original
AAC on ios|{"track_id":"$T_AAC","tier":"original","client_platform":"ios"}|accepted  original
EOF
R=$($CLI1 call library.track_meta "{\"track_id\":\"$T_FLAC\",\"client_platform\":\"android\"}")
check "android FLAC track_meta offers original and both Opus tiers" \
  test "$(jq_ "(d['result'], d['data']['tiers']['original'], d['data']['tiers']['opus-256'], d['data']['tiers']['opus-128'])" <<<"$R")" = "('ok', 'ok', 'ok', 'ok')"
R=$($CLI1 call library.track_meta "{\"track_id\":\"$T_ALAC\"}"); check "track_meta without client_platform -> $(jq_ "d.get('code')" <<<"$R")" grep -q bad_request <<<"$R"
R=$($CLI1 call fs.read '{}'); check "unknown command -> $(jq_ "d.get('code')" <<<"$R")" grep -q unknown_command <<<"$R"
R=$($CLI1 noauth library.browse '{"section":"home"}'); check "command before auth -> $(jq_ "d.get('code')" <<<"$R")" grep -q unauthenticated <<<"$R"
R=$($CLI1 raw '{"id":1,"cmd":"core.info","args":{},"x":1}'); check "unknown top-level key -> $(jq_ "d.get('code')" <<<"$R")" grep -q bad_request <<<"$R"
DEEP=$(python3 -c "print('{\"id\":1,\"cmd\":\"core.info\",\"args\":{\"a\":' + '['*40 + ']'*40 + '}}')")
R=$($CLI1 raw "$DEEP"); check "JSON nested 40 deep -> $(jq_ "d.get('code')" <<<"$R")" grep -q bad_request <<<"$R"
R=$($CLI1 fetch "$T_FLAC" original "$WORK/o" --reuse-ticket); check "ticket used twice -> $(jq_ "d['reuse_end']['reason']" <<<"$R")" grep -q ticket_invalid <<<"$(jq_ "d['reuse_end']" <<<"$R")"
R=$($CLI1 fetch "$T_FLAC" original "$WORK/o" --delay-ms 31000); check "ticket after 31 s -> $(jq_ "d['end']['reason']" <<<"$R")" grep -q ticket_expired <<<"$R"

ts_peer_on_lan() {   # TS_IP source to the LAN listener must be class other (CGNAT), never tailscale (§7.4)
  local R
  R=$(PYTHONPATH="$HERE" python3 - "$TS_IP" "$LAN_IP" "$PORT" <<'PY'
import json, socket, sys, transcript as t
ts, lan, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
plain = socket.create_connection
socket.create_connection = lambda a, timeout=None: plain(a, timeout, (ts, 0))
s, _, rest = t.connect(lan, port, '/control', 'fidenne-core.1')
w = t.Ws(s, rest); w.recv()
w.send(json.dumps({'id': 1, 'cmd': 'pair', 'args': {'device_pub': 'AA', 'proof': 'AA'}}))
print(json.loads(w.recv()[1]).get('code'))
s.close()
PY
)
  echo "   $R"
  check "100.64/10 peer on the LAN listener -> not_lan" grep -q not_lan <<<"$R"
  check "100.64/10 peer on the LAN listener logged as peer_class other" grep -q "pair_refused_not_lan peer_class=other" "$WORK/cored.log"
}
if [ $HOOKS = 1 ]; then
echo "== Tailscale address added late (proposal 2.2: poll every 5 s)"
T0=$(now_ms); ip addr add "$TS_IP/32" dev lo
for _ in $(seq 1 100); do ss -tlnH "sport = :$PORT" | grep -q "$TS_IP:$PORT" && break; sleep 0.1; done
T1=$(now_ms)
check "late Tailscale address bound after $((T1-T0)) ms" bash -c "ss -tlnH 'sport = :$PORT' | grep -q '$TS_IP:$PORT' && [ $((T1-T0)) -le 6000 ]"
TS_STATE="$WORK/ts.json"; python3 -c "import json;d=json.load(open('$WORK/dev1.json'));d['host']='$TS_IP';json.dump(d,open('$TS_STATE','w'))"; chmod 600 "$TS_STATE"
R=$("$BUILD/fidenne-core-client" --state "$TS_STATE" info); check "paired device works over the Tailscale address" grep -q '"result":"ok"' <<<"$R"
"$CORE" pair > /dev/null 2>&1 & PP=$!; sleep 0.5   # pairing is locked here (see above): the Core refuses at the address check
R=$("$BUILD/fidenne-core-client" --state "$WORK/bad2.json" pair "$TS_IP" "$PORT" "AAAA-BBBB-CCCC"); kill $PP 2>/dev/null; wait $PP 2>/dev/null
check "pairing from a Tailscale address -> not_lan" grep -q not_lan <<<"$R"
ts_peer_on_lan
ip addr del "$TS_IP/32" dev lo; sleep 6
check "listener closed when the address went away" bash -c "! ss -tlnH 'sport = :$PORT' | grep -q '$TS_IP:'"
else
echo "== Tailscale address added late: skipped (build without FIDENNE_TEST_HOOKS)"
ip addr add "$TS_IP/32" dev lo
ts_peer_on_lan
sleep 6
check "100.64/10 address on a plain interface is not bound in a release build" bash -c "! ss -tlnH 'sport = :$PORT' | grep -q '$TS_IP:$PORT'"
R=$("$BUILD/fidenne-core-client" --state "$WORK/dev1.json" call admin.health '{}')
check "health warns tailscale_unbound with 100.64/10 only on a plain interface" grep -q tailscale_unbound <<<"$R"
ip addr del "$TS_IP/32" dev lo
fi

echo "== scanner worker isolation"
NEW=1; WANT_CORRUPT=1
if [ $HOOKS = 1 ]; then printf 'FIDENNE-CRASH-TEST' > "$MUSIC/Edge/crash.flac"; printf 'FIDENNE-HANG-TEST' > "$MUSIC/Edge/hang.flac"; NEW=3; WANT_CORRUPT=3
else echo "   (worker crash and hang files skipped: build without FIDENNE_TEST_HOOKS)"; fi
cp "$MUSIC/Album A/01 Sine One.flac" "$MUSIC/Album A/04 Added Later.flac"
T0=$(now_ms); "$CORE" rescan; sleep 1; wait_scan_idle; T1=$(now_ms)
grep -E "worker_(crash|timeout)|scan_done" "$WORK/cored.log" | tail -3 | sed 's/^/   /'
check "crashing and hanging files marked corrupt, scan finished in $((T1-T0)) ms" [ "$("$CORE" status --json | jq_ "d['library']['tracks']['corrupt']")" = "$WANT_CORRUPT" ]
ONLINE=$("$CORE" status --json | jq_ "d['library']['tracks']['online']")
check "new file picked up by incremental rescan ($ONLINE online, was 15)" [ "$ONLINE" = "16" ]
check "incremental rescan probed only the $NEW new files" bash -c "grep scan_done '$WORK/cored.log' | tail -1 | grep -q 'probed=$NEW'"
check "daemon still alive after worker crash" kill -0 $CORE_PID
rm -f "$MUSIC/Edge/crash.flac" "$MUSIC/Edge/hang.flac" "$MUSIC/Album A/04 Added Later.flac"
"$CORE" rescan >/dev/null; sleep 1; wait_scan_idle

echo "== songs keep their id and their place in a playlist (PROTOCOL.md 2.5)"
rescan() { "$CORE" rescan >/dev/null; sleep 1; wait_scan_idle; }
in_list() { $CLI1 call playlist.list '{}' | jq_ "' '.join([p for p in d['data']['items'] if p['playlist_id']=='$KEEP'][0]['track_ids'])"; }
at_path() { python3 - "$WORK/config/library.db" "$1" <<'PY'
import sqlite3,sys
c=sqlite3.connect('file:'+sys.argv[1]+'?mode=ro',uri=True)
r=c.execute("select track_id from tracks where rel_path=? and status='online'",(sys.argv[2].encode(),)).fetchone()
print(r[0] if r else '')
PY
}
KEEP=$($CLI1 call playlist.create '{"name":"Keep"}' | jq_ "d['data']['playlist_id']")
KEEP_IDS="$T_FLAC $T_CBR $T_VBR $T_ALAC $T_AAC $T_WAV $T_AIFF $T_DSD"
for t in $KEEP_IDS; do $CLI1 call playlist.mutate "{\"playlist_id\":\"$KEEP\",\"op\":\"add\",\"track_id\":\"$t\"}" >/dev/null; done
mkdir -p "$WORK/aside" "$MUSIC/Moved"; cp -p "$MUSIC/Edge/dsd.dsf" "$WORK/dsd.keep"
retag() {   # file, new name: the original goes aside, a copy with other tags (same audio) turns up elsewhere
  ffmpeg -hide_banner -loglevel error -y -i "$MUSIC/$1" -map 0:a -c copy -metadata title="New title" -metadata comment="$(printf 'x%.0s' $(seq 300))" "$MUSIC/Moved/$2" && mv "$MUSIC/$1" "$WORK/aside/$2"
}
retag "Album A/01 Sine One.flac" a.flac; retag "Album B/cbr.mp3" b.mp3; retag "Album B/vbr.mp3" c.mp3
retag "Album B/alac.m4a" d.m4a; retag "Album B/aac.m4a" e.m4a; retag "Album B/wave.wav" f.wav; retag "Album B/aiff.aiff" g.aiff
mv "$MUSIC/Edge/dsd.dsf" "$MUSIC/Moved/h.dsf"
rescan
check "moved and retagged: every entry stays" [ "$(in_list)" = "$KEEP_IDS" ]
for x in "a.flac:$T_FLAC" "b.mp3:$T_CBR" "c.mp3:$T_VBR" "d.m4a:$T_ALAC" "e.m4a:$T_AAC" "f.wav:$T_WAV" "g.aiff:$T_AIFF" "h.dsf:$T_DSD"; do
  check "moved and retagged ${x%%:*}: the id follows the audio" [ "$(at_path "Moved/${x%%:*}")" = "${x#*:}" ]
done
R=$($CLI1 fetch "$T_FLAC" original "$WORK/moved.flac"); check "the moved song plays under its old id" cmp -s "$WORK/moved.flac" "$MUSIC/Moved/a.flac"
mv "$MUSIC/Moved/a.flac" "$WORK/aside/gone.flac"; rescan
R=$($CLI1 call library.track_meta "{\"track_id\":\"$T_FLAC\",\"client_platform\":\"windows\"}")
check "a vanished song answers with its title and says missing" [ "$(jq_ "(d['result'],d['data']['status'],d['data']['title'],d['data']['artist'],d['data']['tiers']['original'])" <<<"$R")" = "('ok', 'missing', 'New title', 'Test Artist', 'not_found')" ]
check "its ticket is refused as before (not_found)" [ "$($CLI1 call stream.request_ticket "{\"track_id\":\"$T_FLAC\",\"tier\":\"original\",\"client_platform\":\"windows\"}" | jq_ "(d['result'],d['code'])")" = "('refused', 'not_found')" ]
check "its entry stays, the library does not list it" [ "$(in_list)" = "$KEEP_IDS" -a "$($CLI1 call library.search '{"q":"New title","limit":50}' | jq_ "'$T_FLAC' in [t['track_id'] for t in d['data']['tracks']]")" = False ]
rm -r "$MUSIC/Moved"
mv "$WORK/aside/a.flac" "$MUSIC/Album A/01 Sine One.flac"; mv "$WORK/aside/b.mp3" "$MUSIC/Album B/cbr.mp3"; mv "$WORK/aside/c.mp3" "$MUSIC/Album B/vbr.mp3"
mv "$WORK/aside/d.m4a" "$MUSIC/Album B/alac.m4a"; mv "$WORK/aside/e.m4a" "$MUSIC/Album B/aac.m4a"; mv "$WORK/aside/f.wav" "$MUSIC/Album B/wave.wav"
mv "$WORK/aside/g.aiff" "$MUSIC/Album B/aiff.aiff"; cp -p "$WORK/dsd.keep" "$MUSIC/Edge/dsd.dsf"
rescan
check "back at the old places: same ids, same entries" [ "$(in_list)" = "$KEEP_IDS" -a "$(track_id "Sine One") $(track_id "Mp3 CBR") $(track_id "Alac") $(track_id "Wave")" = "$T_FLAC $T_CBR $T_ALAC $T_WAV" ]
$CLI1 call playlist.mutate "{\"playlist_id\":\"$KEEP\",\"op\":\"remove\",\"track_id\":\"$T_CBR\",\"pos\":1}" >/dev/null
check "only the person removes an entry" [ "$(in_list)" = "${KEEP_IDS/ $T_CBR/}" ]

echo "== root goes away and comes back (AC-02)"
mv "$MUSIC" "$MUSIC.away"
for _ in $(seq 1 40); do [ "$("$CORE" status --json | jq_ "d['roots'][0]['status']")" = "offline" ] && break; sleep 0.5; done
ST=$("$CORE" status --json)
check "root offline, rows kept: $(jq_ "d['library']['tracks']" <<<"$ST")" bash -c "[ '$(jq_ "d['roots'][0]['status']" <<<"$ST")' = offline ] && [ '$(jq_ "d['library']['tracks']['offline']" <<<"$ST")' -ge 14 ]"
got=$(rq "{\"track_id\":\"$T_FLAC\",\"tier\":\"original\",\"client_platform\":\"macos\"}"); check "ticket for offline track -> $got" grep -q "refused offline" <<<"$got"
mv "$MUSIC.away" "$MUSIC"
for _ in $(seq 1 40); do [ "$("$CORE" status --json | jq_ "d['roots'][0]['status']")" = "online" ] && break; sleep 0.5; done
sleep 1; wait_scan_idle
ST=$("$CORE" status --json)
check "root back online, same track ids: $(jq_ "d['library']['tracks']" <<<"$ST")" bash -c "[ '$(track_id 'Sine One')' = '$T_FLAC' ] && [ '$(jq_ "d['library']['tracks']['online']" <<<"$ST")' -ge 14 ]"

echo "== review fixes: file changed on disk without a rescan"
T_W=$(track_id "Wave"); WAVF="$MUSIC/Album B/wave.wav"
cp -p "$WAVF" "$WORK/wave.orig"
ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=440:sample_rate=44100:duration=12" -ac 1 -c:a pcm_s16le -metadata title="Wave" "$WORK/mono.wav"
cp "$WORK/mono.wav" "$WAVF"
got=$(rq "{\"track_id\":\"$T_W\",\"tier\":\"opus-128\",\"client_platform\":\"macos\"}"); check "ticket for a file replaced on disk -> $got" grep -q "refused changed" <<<"$got"
sleep 1; wait_scan_idle
R=$($CLI1 fetch "$T_W" opus-128 "$WORK/mono.opus")
check "rescan picked up the new file: opus channels=$(jq_ "d.get('opus',{}).get('channels')" <<<"$R"), end=$(jq_ "(d.get('end') or {}).get('reason')" <<<"$R")" \
  bash -c "grep -q '\"channels\":1' <<<'$R' && grep -q '\"reason\":\"complete\"' <<<'$R'"
$CLI1 fetch "$T_W" opus-128 "$WORK/o.opus" --delay-ms 1500 > "$WORK/chg.json" & FP=$!
sleep 0.5; cp -p "$WORK/wave.orig" "$WAVF"; wait $FP
check "file replaced between ticket and stream -> $(jq_ "d.get('end') or d.get('error')" < "$WORK/chg.json")" grep -q changed "$WORK/chg.json"
check "daemon alive after the swaps" kill -0 $CORE_PID
sleep 1; wait_scan_idle
got=$(rq "{\"track_id\":\"$T_W\",\"tier\":\"original\",\"client_platform\":\"macos\"}"); check "original file restored and indexed again -> $got" grep -q "accepted" <<<"$got"

echo "== review fixes: cancel is limited to the device's own tickets"
$CLI1 call stream.request_ticket "{\"track_id\":\"$T_FLAC\",\"tier\":\"original\",\"client_platform\":\"macos\"}" --hold-ms 3000 > "$WORK/hold.json" & HP=$!
for _ in $(seq 1 30); do [ -s "$WORK/hold.json" ] && break; sleep 0.1; done
TKID=$(jq_ "d['data']['ticket_id']" < "$WORK/hold.json")
R=$($CLI2 call stream.cancel "{\"ticket_id\":\"$TKID\"}"); check "device 2 cancelling device 1's live ticket -> $(jq_ "d.get('code')" <<<"$R")" grep -q not_found <<<"$R"
wait $HP

echo "== review fixes: control session limit holds under parallel logins"
PIDS=(); for i in $(seq 1 16); do $CLI1 call core.info '{}' --hold-ms 4000 > "$WORK/par.$i" 2>&1 & PIDS+=($!); sleep 0.05; done; wait "${PIDS[@]}"
NOK=$(cat "$WORK"/par.* | grep -c '"result":"ok"'); NBUSY=$(cat "$WORK"/par.* | grep -c busy_session)
check "16 parallel logins: $NOK admitted, $NBUSY refused busy_session (limit 8)" bash -c "[ $NOK -ge 1 ] && [ $NOK -le 8 ] && [ $NBUSY -ge 1 ]"

echo "== review fixes: writes stay possible during a long scan"
PL=$($CLI1 call playlist.create '{"name":"Review list"}' | jq_ "d['data']['playlist_id']")
mkdir -p "$MUSIC/Bulk"; ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=440:sample_rate=44100:duration=0.2" -ac 2 -c:a pcm_s16le "$WORK/t.wav"
for i in $(seq 1 4000); do cp "$WORK/t.wav" "$MUSIC/Bulk/t$i.wav"; done
"$CORE" rescan >/dev/null
WOK=0; WBAD=0
for _ in $(seq 1 600); do
  [ "$("$CORE" status --json | jq_ "d['scanner']['scanning']")" = True ] || { [ $((WOK+WBAD)) -gt 0 ] && break; sleep 0.05; continue; }
  R=$($CLI1 call playlist.mutate "{\"playlist_id\":\"$PL\",\"op\":\"add\",\"track_id\":\"$T_FLAC\"}")
  if grep -q '"result":"ok"' <<<"$R"; then WOK=$((WOK+1)); else WBAD=$((WBAD+1)); echo "   refused: $R"; fi
done
check "playlist.mutate during a 4000-file scan: $WOK ok, $WBAD refused" bash -c "[ $WOK -ge 1 ] && [ $WBAD = 0 ]"
wait_scan_idle 900
N=$("$CORE" status --json | jq_ "d['library']['tracks']['online']")
check "4000 added files indexed ($N online)" [ "$N" -ge 4014 ]
rm -r -- "$WORK/music/Bulk"; "$CORE" rescan >/dev/null; sleep 1; wait_scan_idle 900

if [ $HOOKS = 1 ]; then
echo "== review fixes: a stuck root probe does not pile up threads"
TH0=$(awk '/^Threads/{print $2}' /proc/$CORE_PID/status)
touch "$WORK/probe.hang"; sleep 22
ST=$("$CORE" status --json); TH1=$(awk '/^Threads/{print $2}' /proc/$CORE_PID/status)
RS=$(jq_ "d['roots'][0]['status']" <<<"$ST"); BP=$(jq_ "d['scanner']['blocked_probes']" <<<"$ST")
check "after 4 probe periods: root $RS, blocked_probes=$BP, threads $TH0 -> $TH1" bash -c "[ '$RS' = offline ] && [ '$BP' = 1 ] && [ $TH1 -le $((TH0+1)) ]"
rm -f "$WORK/probe.hang"
for _ in $(seq 1 40); do [ "$("$CORE" status --json | jq_ "d['roots'][0]['status']")" = "online" ] && break; sleep 0.5; done
sleep 1; wait_scan_idle
ST=$("$CORE" status --json); RS=$(jq_ "d['roots'][0]['status']" <<<"$ST"); BP=$(jq_ "d['scanner']['blocked_probes']" <<<"$ST")
check "probe returned: root $RS, blocked_probes=$BP" bash -c "[ '$RS' = online ] && [ '$BP' = 0 ]"
else
echo "== review fixes: stuck probe test skipped (build without FIDENNE_TEST_HOOKS)"
fi

echo "== revoke cuts live streams (FR-AUTH)"
DEV2=$(jq_ "d['device_id']" < "$WORK/dev2.json")
T_LONG=$(track_id "Long Wave")
$CLI2 fetch "$T_LONG" original "$WORK/slow.bin" --chunk-delay-ms 100 > "$WORK/slow.json" &
SP=$!; sleep 2
check "stream running before revoke" [ "$("$CORE" status --json | jq_ "d['server']['streams']")" = "1" ]
TR=$(now_ms); RV=$("$CORE" devices revoke "$DEV2"); T1=$(now_ms); echo "   $RV"
ST=$("$CORE" status --json | jq_ "d['server']['streams']"); T2=$(now_ms)
check "server stream count 0 within $((T2-TR)) ms of revoke" bash -c "[ '$ST' = 0 ] && [ $((T2-TR)) -le 1000 ]"
wait $SP
echo "   client side: $(jq_ "d.get('error'), d.get('end'), d['received']" < "$WORK/slow.json") of $(stat -c %s "$MUSIC/Edge/long.wav") bytes"
check "revoked stream did not complete" bash -c "! grep -q '\"reason\":\"complete\"' '$WORK/slow.json'"
grep stream_end "$WORK/cored.log" | tail -1 | sed 's/^/   /'
R=$($CLI2 info); check "revoked device cannot log in -> $R" grep -q revoked <<<"$R"
R=$($CLI1 info); check "other device unaffected" grep -q '"result":"ok"' <<<"$R"

echo "== diagnostic bundle (no paths, no secrets)"
D=$("$CORE" diag export --out "$WORK/diag.tar.gz"); echo "   $D"
mkdir -p "$WORK/diag" && tar -xzf "$WORK/diag.tar.gz" -C "$WORK/diag"; ls "$WORK/diag" | sed 's/^/   /'
TOKEN=$(jq_ "d['token']" < "$WORK/dev1.json")
check "bundle has no music path, IP, token or key" bash -c "! grep -rqE '$WORK|$LAN_IP|$TOKEN|PRIVATE KEY|Sine One|노래' '$WORK/diag'"
check "diag bundle mode 0600" [ "$(stat -c %a "$(awk '{print $3}' <<<"$D")")" = "600" ]
check "logs carry no file names or titles" bash -c "! grep -qE '$WORK|Sine|노래|\\.flac' '$WORK/config/logs/core.log'"

echo "== crash and restart"
if [ $HOOKS = 1 ]; then
touch "$WORK/stream.hang"
$CLI1 fetch "$T_FLAC" original "$WORK/hang.bin" > "$WORK/hang.json" 2>&1 & FP=$!
sleep 1; T0=$(now_ms); kill -TERM $CORE_PID; wait $CORE_PID; RC=$?; T1=$(now_ms)
rm -f "$WORK/stream.hang"; wait $FP
check "SIGTERM with a stream stuck in a read: exit $RC after $((T1-T0)) ms, forced stop logged" \
  bash -c "[ $RC = 0 ] && [ $((T1-T0)) -le 13000 ] && grep -q core_stopped_forced '$WORK/cored.log'"
start_core && ok "restart after forced stop" || bad "restart after forced stop"
check "library.db ok after forced stop ($("$CORE" status --json | jq_ "d['db']['library']"))" [ "$("$CORE" status --json | jq_ "d['db']['library']")" = "ok" ]
wait_scan_idle
else
echo "   (stuck-stream shutdown test skipped: build without FIDENNE_TEST_HOOKS)"
fi
kill -9 $CORE_PID; wait $CORE_PID 2>/dev/null; sleep 0.5
start_core && ok "restart after SIGKILL" || bad "restart after SIGKILL"
check "library.db opened ok after SIGKILL ($("$CORE" status --json | jq_ "d['db']['library']"))" [ "$("$CORE" status --json | jq_ "d['db']['library']")" = "ok" ]
R=$($CLI1 info); check "device 1 still paired after restart" grep -q '"result":"ok"' <<<"$R"
"$CORE" status --json > /dev/null
kill -TERM $CORE_PID; wait $CORE_PID 2>/dev/null
printf 'garbage that is not sqlite %.0s' {1..2000} > "$WORK/config/library.db"; rm -f "$WORK/config/library.db-wal" "$WORK/config/library.db-shm"
start_core; wait_scan_idle
OUT=$("$CORE" status --json | jq_ "d['db']['library']")
check "corrupt library.db replaced ($OUT), same track ids after rebuild" bash -c "[ '$(track_id 'Sine One')' = '$T_FLAC' ] && [ '$(track_id '한국어 노래')' = '$T_KO' ]"
R=$($CLI1 info); check "pairings survive library.db loss (auth.db separate)" grep -q '"result":"ok"' <<<"$R"
ls "$WORK/config" | sed 's/^/   config: /'

echo "== pairing window: slow auth.db, a code that comes too late"
check "hello never waits for auth.db, one device per window, a late code is not a guess" \
  python3 "$HERE/pairing_window.py" "$BUILD" "$LAN_IP" "$PORT" "$WORK/config" "$WORK" "$WORK/dev1.json"

echo "== admin socket: values of the wrong type"
check "every wrong type is bad_request and the daemon lives" python3 "$HERE/admin_socket_types.py" "$WORK/config/run/admin.sock"

echo "== music folder untouched"
check "music tree content hash unchanged" [ "$(tree_hash)" = "$H0" ]
check "music tree sizes and mtimes unchanged" [ "$(tree_stat)" = "$S0" ]

kill -TERM $CORE_PID; wait $CORE_PID 2>/dev/null
check "clean shutdown logged" grep -q core_stopped "$WORK/cored.log"
echo
echo "RESULT: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
