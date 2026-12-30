#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# End-to-end test of fidenne_core_bridge (the fcr_* runtime the Windows app
# calls by FFI) against a real fidenne-cored, through fcr-tool.
# Checks pairing, the pinned core_id, request pacing from several threads,
# the whole-list walk, artwork, and that fcr_play_read hands out exactly the
# declared frames: sample for sample the local decode of the file, also after
# a seek (frames before the place dropped by the runtime), Opus tiers, the
# unsupported-codec path, and a quick stop in the middle of a stream.
# Needs: root (adds a test address to lo), ffmpeg, python3.
# Usage: clientlib/tests/fcr_e2e.sh <build-dir> [work-dir]
set -uo pipefail
BUILD=$(cd "${1:?usage: fcr_e2e.sh <build-dir> [work-dir]}" && pwd)
WORK=${2:-/tmp/fcr-e2e}
HERE=$(cd "$(dirname "$0")" && pwd)
FIX="$HERE/../../tests/e2e/make_fixtures.sh"
. "$HERE/../../tests/e2e/pair_lib.sh"
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.2}
PORT=${FIDENNE_E2E_PORT:-19432}
rm -rf "$WORK"; mkdir -p "$WORK/config"
MUSIC="$WORK/music"
export FIDENNE_CONFIG_DIR="$WORK/config"
# The Tailscale test address lives on lo (PROTOCOL.md §7.4); a release build ignores this hook.
export FIDENNE_TEST_TS_IFACE=lo
CORE="$BUILD/fidenne-core"
TOOL="$BUILD/clientlib/fcr-tool"
ST="$WORK/dev.json"
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "PASS  $*"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL  $*"; }
check(){ local name=$1; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }
jq_()  { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
db()   { python3 - "$WORK/config/library.db" "$@" <<'PY'
import sqlite3,sys,os
c=sqlite3.connect('file:'+sys.argv[1]+'?mode=ro',uri=True)
r=c.execute('select t.track_id, r.canonical_path, t.rel_path, t.codec, t.sample_rate_hz, t.duration_ms from tracks t join library_roots r using(root_id) where t.title=?',(sys.argv[2],)).fetchone()
if not r: print(''); sys.exit()
rel=r[2].decode() if isinstance(r[2],bytes) else r[2]
print('|'.join([r[0], os.path.join(r[1],rel), r[3], str(r[4]), str(r[5])]))
PY
}

cleanup(){ [ -n "${CORE_PID:-}" ] && kill "$CORE_PID" 2>/dev/null; wait 2>/dev/null; ip addr del "$LAN_IP/32" dev lo 2>/dev/null; true; }
trap cleanup EXIT

echo "== setup"
ip addr add "$LAN_IP/32" dev lo 2>/dev/null || true
"$FIX" "$MUSIC" > "$WORK/fixtures.log" 2>&1
FIDENNE_MUSIC_ROOTS="$MUSIC" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1 &
CORE_PID=$!
for _ in $(seq 1 50); do "$CORE" status --quiet && break; sleep 0.2; done
for _ in $(seq 1 150); do s=$("$CORE" status --json | jq_ "d['scanner']['scanning']"); [ "$s" = "False" ] && break; sleep 0.2; done

echo "== pairing"
# The hello probe (ABI 3) before any code is used: no code needed, nothing consumed. A fresh unclaimed Core
# has its claim window open, so pairing_open is true and claimed is false.
R=$("$TOOL" --state "$WORK/x.json" hello "$LAN_IP" "$PORT"); echo "   $R"
check "hello probe, claim window open on a fresh Core: ok, 64-hex core_id, pairing_open true, claimed false" python3 -c "
import json,re;d=json.loads('''$R''')
exit(0 if d['ok'] is True and re.fullmatch('[0-9a-f]{64}',d['core_id']) and d['protocol']=='fidenne-core.1' and d['pairing_open'] is True and d['claimed'] is False else 1)"
check "hello probe: claimed is a bool or null (a v1 Core does not say), features is a list" python3 -c "
import json;d=json.loads('''$R''')
exit(0 if (d['claimed'] is None or isinstance(d['claimed'],bool)) and isinstance(d['features'],list) else 1)"
FEATURES=$(jq_ "json.dumps(d['features'])" <<<"$R")
FEATURES_ADMIN=$(jq_ "'admin.1' in d['features']" <<<"$R")
"$CORE" pair > "$WORK/pair.out" 2>&1 & PP=$!
pair_wait "$WORK/pair.out" $PP || { bad "harness: pairing code and Core ID not printed"; }
CODE=$PAIR_CODE; CID=$PAIR_CID
R=$("$TOOL" --state "$WORK/x.json" hello "$LAN_IP" "$PORT" --core-id "$CID"); echo "   $R"
check "hello probe, window open, pinned: pairing_open true and the Core's own core_id" python3 -c "
import json;d=json.loads('''$R''')
exit(0 if d['ok'] is True and d['pairing_open'] is True and d['core_id']=='$CID' else 1)"
R=$("$TOOL" --state "$WORK/x.json" hello "$LAN_IP" "$PORT" --core-id 0000000000000000000000000000000000000000000000000000000000000000); echo "   $R"
check "hello probe with a wrong pin: core_id_mismatch" grep -q '"code":"core_id_mismatch"' <<<"$R"
R=$("$TOOL" --state "$WORK/x.json" hello "$LAN_IP" 1 --timeout-ms 800); echo "   $R"
check "hello probe, nothing listening: a clean connect failure" grep -q '"code":"connect"' <<<"$R"
R=$("$TOOL" --state "$WORK/x.json" pair "$LAN_IP" "$PORT" "$CODE" --core-id 0000000000000000000000000000000000000000000000000000000000000000); echo "   $R"
check "wrong core_id pin is refused before anything is sent" grep -q core_id_mismatch <<<"$R"
check "the failure carries retry_after_sec 0" grep -q '"retry_after_sec":0' <<<"$R"
R=$("$TOOL" --state "$WORK/x.json" pair "$LAN_IP" "$PORT" "AAAA-BBBB-CC"); echo "   $R"
check "malformed code is refused locally" grep -q bad_code_format <<<"$R"
R=$("$TOOL" --state "$WORK/x.json" pair "$LAN_IP" "$PORT" "$CODE" --name "bad$(printf '\001')name" --platform windows); echo "   $R"
check "a name with a control character is refused locally (bad_args) and the code is not spent" grep -q '"code":"bad_args"' <<<"$R"
R=$("$TOOL" --state "$ST" pair "$LAN_IP" "$PORT" "$CODE" --name "Test PC" --platform windows); echo "   $R"
check "pair with a typed code, a name and a platform, no pin (server_proof checked)" grep -q '"paired":true' <<<"$R"
check "paired core_id is the Core's own" grep -q "$CID" <<<"$R"
check "name and platform go to the Core only when its hello names admin.1 (this Core: $FEATURES_ADMIN)" python3 -c "
import json;d=json.loads('''$R''')
exit(0 if d['meta_sent']==('$FEATURES_ADMIN'=='True') else 1)"
check "the success JSON has a role key" grep -q '"role":' <<<"$R"
wait $PP 2>/dev/null

echo "== control"
R=$("$TOOL" --state "$ST" call core.info '{}'); echo "   ${R:0:200}"
check "sign-in (device key) + core.info" grep -q '"result":"ok"' <<<"$R"
check "core.info names the same features as the hello: the library reads only the hello" test "$(jq_ "json.dumps(d['data']['features'])" <<<"$R")" = "$FEATURES"
R=$("$TOOL" --state "$ST" burst 60 6); echo "   $R"
check "60 requests from 6 threads: all answered, none rate limited" python3 -c "import json;d=json.loads('''$R''');exit(0 if d['ok']==60 and d['rate_limited']==0 else 1)"
R=$("$TOOL" --state "$ST" browse-all); echo "   $R"
N=$(python3 -c "import sqlite3;c=sqlite3.connect('file:$WORK/config/library.db?mode=ro',uri=True);print(c.execute(\"select count(*) from tracks where status<>'corrupt'\").fetchone()[0])" 2>/dev/null || echo -1)
echo "   listable tracks in the Core DB: $N"
check "whole list (section recent, 100 a page) has every listable track" test "$(jq_ "d['tracks']" <<<"$R")" = "$N"
IFS="|" read -r TID _ <<<"$(db 'Mp3 CBR')"
AH=$("$TOOL" --state "$ST" call library.track_meta "{\"track_id\":\"$TID\",\"client_platform\":\"windows\"}" | jq_ "d['data']['artwork_hash']")
R=$("$TOOL" --state "$ST" artwork "$AH" thumb_256); echo "   $R"
check "artwork binary frame matches declared size" python3 -c "import json;d=json.loads('''$R''');exit(0 if d['bytes']>0 and d['bytes']==d['declared'] else 1)"

echo "== fcr_play_read: exact count, same samples as the file"
exact() {  # title [start_ms]
  IFS="|" read -r tid path codec rate _ <<<"$(db "$1")"
  local start=${2:-0} s l sf n
  s=$("$TOOL" --state "$ST" play "$tid" original --start-ms "$start" --rate "$rate"); echo "   $1 @${start}ms: $s"
  sf=$(jq_ "d['start_frame']" <<<"$s"); n=$(jq_ "d['total_frames']-d['start_frame']" <<<"$s"); af=$(jq_ "d['actual_start_frame']" <<<"$s")
  # A FLAC seek begins at the next frame boundary: the frames before it are silence, the rest the file's own samples.
  l=$("$TOOL" decode-slice "$codec" "$path" "$sf" "$n" "$af"); echo "   local slice: $l"
  python3 - "$s" "$l" <<'PY'
import json,sys
s,l=json.loads(sys.argv[1]),json.loads(sys.argv[2])
ok = s['end']=='closed' and s['frames']==s['total_frames']-s['start_frame'] and s['frames']==l['frames'] and s['pcm_sha256']==l['pcm_sha256']
sys.exit(0 if ok else 1)
PY
}
for t in "Sine One" "Hi Res" "Wave" "Aiff" "한국어 노래"; do
  check "original $t: every frame, sample exact" exact "$t"
done
check "seek WAV 96k/24 to 30 s: drop to the frame, sample exact" exact "Long Wave" 30000
check "seek FLAC to 5 s: silence to the next frame boundary, then sample exact" exact "Sine One" 5000
check "seek AIFF to 1.5 s" exact "Aiff" 1500
check "seek WAV to 1.234 s (no whole frame there: the exact first frame is used, not the millisecond)" exact "Wave" 1234

count_only() {  # title [start_ms] tier
  IFS="|" read -r tid _ _ rate _ <<<"$(db "$1")"
  local s; s=$("$TOOL" --state "$ST" play "$tid" "${3:-original}" --start-ms "${2:-0}" --rate "$rate"); echo "   $1 ${3:-original} @${2:-0}ms: $s"
  python3 - "$s" <<'PY'
import json,sys
s=json.loads(sys.argv[1])
sys.exit(0 if s['end']=='closed' and s['frames']==s['total_frames']-s['start_frame'] and s['frames']>0 else 1)
PY
}
check "MP3 CBR: exactly the declared frames" count_only "Mp3 CBR"
check "MP3 VBR: exactly the declared frames" count_only "Mp3 VBR"
check "seek MP3 to 5 s: exactly the frames left" count_only "Mp3 CBR" 5000
check "opus-256 tier: exactly the declared frames at 48 kHz" count_only "Sine One" 0 opus-256
check "opus-128 tier seek to 3 s" count_only "Hi Res" 3000 opus-128

IFS="|" read -r TID _ <<<"$(db 'Alac')"
R=$("$TOOL" --state "$ST" play "$TID" original); echo "   $R"
check "ALAC (refused for windows by the Core, or not decodable here) does not play" grep -Eq 'unsupported|"error"' <<<"$R"
IFS="|" read -r TID _ _ RATE _ <<<"$(db 'Long Wave')"
R=$("$TOOL" --state "$ST" play "$TID" original --rate "$RATE" --cancel-after-frames 50000); echo "   $R"
check "stopping in the middle of a stream returns at once" python3 -c "import json;d=json.loads('''$R''');exit(0 if d['end']=='cancelled' and d['free_ms']<1500 else 1)"
R=$("$TOOL" --state "$ST" call core.info '{}')
check "the Core still answers after a stopped stream" grep -q '"result":"ok"' <<<"$R"

echo "== pairing lock (three wrong codes) and the wait the app shows"
"$CORE" pair > "$WORK/pair2.out" 2>&1 & PP=$!
pair_wait "$WORK/pair2.out" $PP || bad "harness: second pairing code not printed"
LOCKED=""
for i in 1 2 3 4; do
  R=$("$TOOL" --state "$WORK/y.json" pair "$LAN_IP" "$PORT" "AAAA-BBBB-CCCC" --name "Test PC" --platform windows); echo "   try $i: $R"
  grep -q '"code":"pairing_locked"' <<<"$R" && { LOCKED=$R; break; }
done
check "three wrong proofs end in pairing_locked" test -n "$LOCKED"
LJ=${LOCKED:-"{}"}
check "pairing_locked carries retry_after_sec: 0 from a v1 Core (no wait given), else the Core's 60 (1-900)" python3 -c "
import json;d=json.loads('''$LJ''')
exit(0 if d.get('paired') is False and isinstance(d.get('retry_after_sec'),int) and d['retry_after_sec'] in (0,60) else 1)"
R=$("$TOOL" --state "$WORK/y.json" hello "$LAN_IP" "$PORT" --core-id "$CID"); echo "   $R"
check "the hello probe still answers while pairing is locked" grep -q '"ok":true' <<<"$R"
kill $PP 2>/dev/null; wait $PP 2>/dev/null

echo
echo "fcr e2e: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
