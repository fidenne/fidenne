#!/usr/bin/env bash
# End-to-end test of the shared client library (fcc-tool = fidenne_core_client
# + the OpenSSL transport) against a real fidenne-cored.
# Checks that what the app will hear is exactly the file on the Core: the
# streamed original decoded by the client library equals the same file
# decoded locally, sample for sample, also after a seek.
# Needs: root (adds a test address to lo), ffmpeg, python3.
# Usage: clientlib/tests/fcc_e2e.sh <build-dir> [work-dir]
set -uo pipefail
BUILD=$(cd "${1:?usage: fcc_e2e.sh <build-dir> [work-dir]}" && pwd)
WORK=${2:-/tmp/fcc-e2e}
HERE=$(cd "$(dirname "$0")" && pwd)
FIX="$HERE/../../tests/e2e/make_fixtures.sh"
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.2}
PORT=${FIDENNE_E2E_PORT:-19431}
rm -rf "$WORK"; mkdir -p "$WORK/config"
MUSIC="$WORK/music"
export FIDENNE_CONFIG_DIR="$WORK/config"
# The Tailscale test address lives on lo (PROTOCOL.md §7.4); a release build ignores this hook.
export FIDENNE_TEST_TS_IFACE=lo
CORE="$BUILD/fidenne-core"
TOOL="$BUILD/clientlib/fcc-tool"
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

cleanup(){ [ -n "${CORE_PID:-}" ] && kill "$CORE_PID" 2>/dev/null; wait 2>/dev/null; }
trap cleanup EXIT

echo "== setup"
ip addr add "$LAN_IP/32" dev lo 2>/dev/null || true
"$FIX" "$MUSIC"
FIDENNE_MUSIC_ROOTS="$MUSIC" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1 &
CORE_PID=$!
for _ in $(seq 1 50); do "$CORE" status --quiet && break; sleep 0.2; done
for _ in $(seq 1 150); do s=$("$CORE" status --json | jq_ "d['scanner']['scanning']"); [ "$s" = "False" ] && break; sleep 0.2; done

echo "== pairing"
"$CORE" pair > "$WORK/pair.out" 2>&1 & PP=$!
for _ in $(seq 1 30); do grep -q "Pairing code" "$WORK/pair.out" && break; sleep 0.2; done
CODE=$(awk '/Pairing code/{print $3}' "$WORK/pair.out"); CID=$(awk '/Core ID/{print $3}' "$WORK/pair.out")
R=$("$TOOL" --state "$WORK/x.json" pair "$LAN_IP" "$PORT" "$CODE" --core-id 0000000000000000000000000000000000000000000000000000000000000000); echo "   $R"
check "wrong core_id pin is refused before anything is sent" grep -q core_id_mismatch <<<"$R"
R=$("$TOOL" --state "$WORK/x.json" pair "$LAN_IP" "$PORT" "AAAA-BBBB-CCC" --core-id "$CID"); echo "   $R"
check "malformed code is refused locally" grep -q bad_code_format <<<"$R"
R=$("$TOOL" --state "$ST" pair "$LAN_IP" "$PORT" "$CODE" --core-id "$CID"); echo "   $R"
check "pair with code + pinned core_id (server_proof checked)" grep -q '"paired":true' <<<"$R"
wait $PP 2>/dev/null

echo "== control"
R=$("$TOOL" --state "$ST" call core.info '{}'); echo "   $R"
check "auth (device key signature) + core.info" grep -q '"result":"ok"' <<<"$R"
R=$("$TOOL" --state "$ST" call library.search '{"q":"sine"}'); echo "   ${R:0:300}"
check "library.search finds tracks" test "$(jq_ "len(d['data']['tracks'])" <<<"$R" 2>/dev/null || echo 0)" -ge 1
R=$("$TOOL" --state "$ST" sync); echo "   $R"
N=$(python3 -c "import sqlite3;c=sqlite3.connect('file:$WORK/config/library.db?mode=ro',uri=True);print(c.execute(\"select count(*) from tracks where album_id is not null and album_id<>''\").fetchone()[0])" 2>/dev/null || echo -1)
echo "   tracks with an album in the Core DB: $N"
check "sync walk (albums -> album_tracks) returns every album track" test "$(jq_ "d['tracks']" <<<"$R")" = "$N"
IFS="|" read -r TID _ <<<"$(db 'Mp3 CBR')"
AH=$("$TOOL" --state "$ST" call library.track_meta "{\"track_id\":\"$TID\",\"client_platform\":\"linux\"}" | jq_ "d['data']['artwork_hash']")
R=$("$TOOL" --state "$ST" artwork "$AH" thumb_256 "$WORK/art.jpg"); echo "   $R"
check "artwork binary frame matches declared size" python3 -c "import json;d=json.loads('''$R''');exit(0 if d['bytes']>0 and d['bytes']==d['declared'] else 1)"

echo "== streamed original == local file (sample exact)"
same_pcm() {  # title
  IFS="|" read -r tid path codec _ <<<"$(db "$1")"
  local s l
  s=$("$TOOL" --state "$ST" play "$tid" original)
  l=$("$TOOL" decode-file "$codec" "$path")
  echo "   $1 stream: $s"
  echo "   $1 local : $l"
  python3 - "$s" "$l" <<'PY'
import json,sys
s,l=json.loads(sys.argv[1]),json.loads(sys.argv[2])
ok = s.get('frames',0)>0 and s['pcm_sha256']==l['pcm_sha256'] and s['frames']==l['frames'] and s['rate_hz']==l['rate_hz'] and not s['decode_error']
sys.exit(0 if ok else 1)
PY
}
for t in "Sine One" "Hi Res" "Wave" "Aiff" "Mp3 CBR" "Mp3 VBR" "한국어 노래"; do
  check "original $t" same_pcm "$t"
done

IFS="|" read -r TID _ <<<"$(db 'Float')"
R=$("$TOOL" --state "$ST" play "$TID" original); echo "   $R"
check "float WAV original is refused by Core (needs_conversion), app asks for Opus" grep -q needs_conversion <<<"$R"
R=$("$TOOL" --state "$ST" play "$TID" opus-256); echo "   $R"
check "float WAV is refused for Opus too (Core limit, shown as unplayable)" grep -q needs_conversion <<<"$R"

echo "== seek (start_ms) on the original stream"
seek_pcm() {  # title start_ms
  IFS="|" read -r tid path codec rate _ <<<"$(db "$1")"
  local s l hb sb
  s=$("$TOOL" --state "$ST" play "$tid" original --start-ms "$2"); echo "   $1 @$2ms: $s"
  hb=$(jq_ "d['header_bytes']" <<<"$s"); sb=$(jq_ "d['start_byte']" <<<"$s"); eb=$(jq_ "d['end_byte']" <<<"$s")
  l=$("$TOOL" decode-file "$codec" "$path" --skip-to-byte "$sb" --header-bytes "$hb" --end-byte "$eb"); echo "   local same bytes: $l"
  python3 - "$s" "$l" "$rate" "$2" "$3" <<'PY'
import json,sys
s,l=json.loads(sys.argv[1]),json.loads(sys.argv[2]); rate=int(sys.argv[3]); start=int(sys.argv[4]); total=int(sys.argv[5])
exp = total*rate//1000 - s['actual_start_ms']*rate//1000
ok = s['pcm_sha256']==l['pcm_sha256'] and abs(s['actual_start_ms']-start) <= 100 and abs(s['frames']-exp) <= rate//10
print('   expected about', exp, 'frames, got', s['frames'])
sys.exit(0 if ok else 1)
PY
}
check "seek WAV 96k/24 to 30 s" seek_pcm "Long Wave" 30000 60000
check "seek FLAC to 5 s" seek_pcm "Sine One" 5000 12000
check "seek MP3 to 5 s" seek_pcm "Mp3 CBR" 5000 12000

echo "== Opus tiers and limits"
opus_ok() {  # title tier
  IFS="|" read -r tid _ _ _ dur <<<"$(db "$1")"
  local s; s=$("$TOOL" --state "$ST" play "$tid" "$2"); echo "   $1 $2: $s"
  python3 - "$s" "$dur" <<'PY'
import json,sys
s=json.loads(sys.argv[1]); dur=int(sys.argv[2])
ok = s.get('codec')=='opus' and s['rate_hz']==48000 and abs(s['frames']-dur*48) <= 48*120 and not s['decode_error']
sys.exit(0 if ok else 1)
PY
}
check "opus-256 decodes at 48 kHz with the right length" opus_ok "Sine One" opus-256
check "opus-128 decodes (hi-res source)" opus_ok "Hi Res" opus-128
IFS="|" read -r TID _ <<<"$(db 'Alac')"
R=$("$TOOL" --state "$ST" play "$TID" original --platform macos); echo "   $R"
check "ALAC original is reported unsupported in v1 (app falls back to opus-256)" grep -q unsupported_codec <<<"$R"
R=$("$TOOL" --state "$ST" play "$TID" opus-256 --platform macos); echo "   $R"
check "ALAC asked as Opus comes back untouched (FR-SRV-05), so v1 marks it unplayable" grep -q '"codec":"alac","error":"unsupported_codec"' <<<"$R"

echo
echo "fcc e2e: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
