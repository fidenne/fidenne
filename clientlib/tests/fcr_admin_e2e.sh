#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# End to end: managing a real fidenne-cored through the real client library (fcr-tool), the way both apps do it.
# The library sends admin words and the device name / platform only to a Core whose HELLO names admin.1
# (PROTOCOL.md §8.4); the reference client has no such gate, so run_e2e.sh and folders_e2e.sh cannot see a Core that
# forgets the names. Checks: what the hello says to a device that has not signed in, name and platform on pairing, an
# owner and a listener made admin, one admin word that reads and one that changes something, three wrong codes, one
# device per window, the address class of a pairing, a full Core (busy_stream), and a v1 client that knows nothing of it.
# Needs: root (adds two test addresses to lo), python3. No ffmpeg.
# Usage: clientlib/tests/fcr_admin_e2e.sh <build-dir> [work-dir]
#   FIDENNE_E2E_TOOL=<fcr-tool>    a tool built from another version of the library
#   FIDENNE_E2E_TOOL_ABI=2         ... that has no hello probe and no name / platform (default 3)
set -uo pipefail
BUILD=$(cd "${1:?usage: fcr_admin_e2e.sh <build-dir> [work-dir]}" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
E2E="$HERE/../../tests/e2e"; CONTRACT="$HERE/../../tests/contract"
. "$E2E/pair_lib.sh"
LAN_IP=${FIDENNE_E2E_LAN_IP:-10.77.0.2}
TS_IP=${FIDENNE_E2E_TS_IP:-100.88.0.7}
PORT=${FIDENNE_E2E_PORT:-19434}
WORK=${2:-/tmp/fcr-admin-e2e${FIDENNE_E2E_PORT:+-$FIDENNE_E2E_PORT}}
CORE="$BUILD/fidenne-core"; OLD="$BUILD/fidenne-core-client"
TOOL=${FIDENNE_E2E_TOOL:-$BUILD/clientlib/fcr-tool}
ABI=${FIDENNE_E2E_TOOL_ABI:-3}
rm -rf "$WORK"; mkdir -p "$WORK/config" "$WORK/music"
export FIDENNE_CONFIG_DIR="$WORK/config"
# The Tailscale test address lives on lo (PROTOCOL.md §7.4); a release build ignores this hook.
export FIDENNE_TEST_TS_IFACE=lo
export PYTHONPATH="$E2E" PYTHONDONTWRITEBYTECODE=1
PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); echo "PASS  $*"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL  $*"; }
check(){ local name=$1; shift; if "$@"; then ok "$name"; else bad "$name"; fi; }
# is <name> <reply json> <python expression over d>: one check, with the reply when it fails.
is()   { if python3 -c "import json,sys; d=json.loads(sys.argv[1]); sys.exit(0 if ($3) else 1)" "$2" 2>/dev/null; then ok "$1"; else bad "$1"; echo "   reply: ${2:0:400}"; fi; }
jq_()  { python3 -c "import json,sys; d=json.load(sys.stdin); print($1)" 2>/dev/null; }
call() { local a=${3:-}; [ -n "$a" ] || a='{}'; "$TOOL" --state "$WORK/$1.json" call "$2" "$a"; }   # device, word, args
pair() { "$TOOL" --state "$WORK/$1.json" pair "$LAN_IP" "$PORT" "$2" "${@:3}"; }                      # device, code, options
raw_hello() { python3 -c "
import sys, transcript as t
s, _, rest = t.connect(sys.argv[1], int(sys.argv[2]), '/control', 'fidenne-core.1')
print(t.Ws(s, rest).recv()[1].decode())" "$LAN_IP" "$PORT"; }

CORE_PID=; HOLD_PID=; AW_PID=
cleanup() {
  [ -n "$AW_PID" ] && kill "$AW_PID" 2>/dev/null
  [ -n "$HOLD_PID" ] && kill "$HOLD_PID" 2>/dev/null
  [ -n "$CORE_PID" ] && kill "$CORE_PID" 2>/dev/null
  wait 2>/dev/null
  ip addr del "$LAN_IP/32" dev lo 2>/dev/null; ip addr del "$TS_IP/32" dev lo 2>/dev/null; true
}
trap cleanup EXIT

echo "== setup (library tool: $TOOL, ABI $ABI)"
ip addr add "$LAN_IP/32" dev lo 2>/dev/null || true
ip addr add "$TS_IP/32" dev lo 2>/dev/null || true
python3 - "$WORK/music" <<'PY'
import struct, sys
def wav(name, rate, bits, sec):   # a quiet ramp, stereo; the long one is about 34 MB, more than any socket buffer
    w = bits // 8
    d = b''.join(struct.pack('<i', (i % 199) << 4)[:w] * 2 for i in range(rate)) * sec
    open(sys.argv[1] + '/' + name, 'wb').write(b'RIFF' + struct.pack('<I', 36 + len(d)) + b'WAVEfmt ' +
        struct.pack('<IHHIIHH', 16, 1, 2, rate, rate * 2 * w, 2 * w, bits) + b'data' + struct.pack('<I', len(d)) + d)
wav('short.wav', 44100, 16, 2)
wav('long.wav', 96000, 24, 60)
PY
FIDENNE_MUSIC_ROOTS="$WORK/music" FIDENNE_SERVE_ENABLED=true FIDENNE_PORT=$PORT "$BUILD/fidenne-cored" >> "$WORK/cored.log" 2>&1 &
CORE_PID=$!
for _ in $(seq 1 50); do "$CORE" status --quiet && break; sleep 0.2; done
for _ in $(seq 1 150); do [ "$("$CORE" status --json | jq_ "d['scanner']['scanning']")" = False ] && break; sleep 0.2; done

echo "== hello: what a device that has not signed in can read"
H=$(raw_hello); echo "   $H"
is "hello has the v1.1 keys, claim state and expiry, and nothing else (no name, version, address)" "$H" \
   "set(d) == {'type','protocol','core_id','nonce','pairing_open','features','claimed','claim_expires_in_sec'} and d['pairing_open'] is True and d['claimed'] is False and isinstance(d['claim_expires_in_sec'], int) and 1 <= d['claim_expires_in_sec'] <= 1800"
is "hello.features: contract names only, each once, admin.1, claim.1 and pair.approve.1 among them" "$H" \
   "{'admin.1','claim.1','pair.approve.1'} <= set(d['features']) and len(set(d['features'])) == len(d['features']) and set(d['features']) <= set(json.load(open('$CONTRACT/words.json'))['features']) - {'core.1'}"
FEATURES=$(jq_ "json.dumps(d.get('features', []))" <<<"$H")
if [ "$ABI" -ge 3 ]; then
  R=$("$TOOL" --state "$WORK/none.json" hello "$LAN_IP" "$PORT"); echo "   $R"
  is "the library's hello probe reads the same list and claimed false" "$R" "d['ok'] is True and d['features'] == json.loads('''$FEATURES''') and d['claimed'] is False and d['pairing_open'] is True"
fi

echo "== the first device pairs with the code from the Core's own console and is the owner"
"$CORE" pair > "$WORK/pair1.out" 2>&1 & PP=$!
pair_wait "$WORK/pair1.out" $PP || bad "harness: pairing code not printed"
CID=$PAIR_CID
R=$(pair a "$PAIR_CODE" --core-id "$CID" --name "Test PC" --platform windows); wait $PP 2>/dev/null
is "paired" "$R" "d['paired'] is True and d['core_id'] == '$CID'"
[ "$ABI" -ge 3 ] && is "name and platform were sent, role owner" "$R" "d['meta_sent'] is True and d['role'] == 'owner'"
R=$(call a core.info)
is "core.info names the same features as the hello" "$R" "d['data']['features'] == json.loads('''$FEATURES''') and d['data']['role'] == 'owner'"
R=$(call a admin.status)
is "admin word that reads: admin.status" "$R" "d.get('result') == 'ok' and d['data']['core_id'] == '$CID'"
R=$(call a admin.devices.list)
if [ "$ABI" -ge 3 ]; then WANT="'Test PC', 'windows'"; else WANT="None, None"; fi
is "the device list shows ($WANT, owner)" "$R" "[(x['name'], x['platform'], x['role']) for x in d['data']['devices']] == [($WANT, 'owner')]"

echo "== every word of a named feature is known to this Core, every word of another feature is not"
FEAT_WORDS=$(python3 - "$CONTRACT/words.json" "$FEATURES" <<'PY'
import json, sys
have = set(json.loads(sys.argv[2])) | {'core.1'}
print(' '.join(('+' if w['feature'] in have else '-') + w['name'] for w in json.load(open(sys.argv[1]))['words'] if w['plane'] == 'session'))
PY
)
WRONG=""; N=0
"$CORE" pair > "$WORK/pair-old.out" 2>&1 & PP=$!
pair_wait "$WORK/pair-old.out" $PP || bad "harness: pairing code not printed"
R=$("$OLD" --state "$WORK/old.json" pair "$LAN_IP" "$PORT" "$PAIR_CODE" --core-id "$CID"); wait $PP 2>/dev/null
is "a v1 client (reads no features, sends no name) pairs with this Core" "$R" "d['paired'] is True"
is "... signs in and asks for core.info" "$("$OLD" --state "$WORK/old.json" call core.info '{}')" "d['result'] == 'ok'"
for w in $FEAT_WORDS; do   # an argument nobody knows: refused before anything happens, but only by a Core that knows the word
  c=$("$OLD" --state "$WORK/old.json" call "${w:1}" '{"no_such_argument":1}' | jq_ "d.get('code','')"); N=$((N+1))
  case "$w:$c" in +*:bad_request|-*:unknown_command) ;; *) WRONG="$WRONG $w=$c" ;; esac
done
check "hello.features is true for $N session words${WRONG:+ (wrong:$WRONG)}" test -z "$WRONG" -a "$N" -ge 30

echo "== the owner lets a second device in and makes it an admin"
R=$(call a admin.pairing.open '{"role":"listener","ttl_sec":120}'); CODE2=$(jq_ "d['data']['code']" <<<"$R")
is "admin word that changes something: admin.pairing.open gives a code" "$R" "d.get('result') == 'ok' and len(d['data']['code']) == 14"
is "hello.pairing_open is true for everybody now, features unchanged" "$(raw_hello)" "d['pairing_open'] is True and d.get('features') == json.loads('''$FEATURES''')"
R=$(pair b "${CODE2:-AAAA-BBBB-CCCC}" --name "거실 노트북" --platform linux)
is "the second device pairs with that code" "$R" "d['paired'] is True"
IDB=$(jq_ "d.get('device_id','')" <<<"$R")
is "a listener is refused by the Core (forbidden), not by its own library (unsupported)" "$(call b admin.status)" "d.get('result') == 'refused' and d['code'] == 'forbidden'"
is "the owner makes it an admin" "$(call a admin.devices.set_role "{\"device_id\":\"$IDB\",\"role\":\"admin\"}")" "d.get('result') == 'ok' and d['data']['role'] == 'admin'"
is "the new admin reads admin.status" "$(call b admin.status)" "d.get('result') == 'ok'"
is "the new admin changes the Core's name" "$(call b admin.settings.set '{"values":{"name":"Living room Core"}}')" "d.get('result') == 'ok' and d['data']['applied'] == ['name']"
is "... and the owner sees the new name" "$(call a core.info)" "d['data']['name'] == 'Living room Core'"
is "the hello does not tell the name" "$(raw_hello)" "'Living room' not in json.dumps(d)"
is "an admin cannot make itself the owner" "$(call b admin.devices.set_role "{\"device_id\":\"$IDB\",\"role\":\"owner\"}")" "d.get('code') == 'forbidden'"

echo "== a full Core"
ITEMS=$(call b library.browse '{"section":"recent","limit":10}')
LONG=$(jq_ "[t['track_id'] for t in d['data']['items'] if t['duration_ms'] > 30000][0]" <<<"$ITEMS")
SHORT=$(jq_ "[t['track_id'] for t in d['data']['items'] if t['duration_ms'] < 30000][0]" <<<"$ITEMS")
is "the new admin sets max_streams 1" "$(call b admin.settings.set '{"values":{"max_streams":1}}')" "d.get('result') == 'ok' and d['data']['applied'] == ['max_streams']"
"$OLD" --state "$WORK/old.json" fetch "$LONG" original "$WORK/long.out" --chunk-delay-ms 200 > "$WORK/hold.log" 2>&1 & HOLD_PID=$!
for _ in $(seq 1 50); do [ "$(call a core.health | jq_ "d['data']['active_streams']")" = 1 ] && break; sleep 0.1; done
R=$("$TOOL" --state "$WORK/b.json" play "$SHORT" original); echo "   $R"
is "another device plays: busy_stream, the contract's word" "$R" "d.get('error') == 'ticket' and d['reply']['result'] == 'refused' and d['reply']['code'] == 'busy_stream'"
is "... and the connection is not harmed by it" "$(call b core.health)" "d['result'] == 'ok' and d['data']['active_streams'] == 1 and d['data']['max_streams'] == 1"
kill "$HOLD_PID" 2>/dev/null; wait "$HOLD_PID" 2>/dev/null; HOLD_PID=
for _ in $(seq 1 50); do [ "$(call a core.health | jq_ "d['data']['active_streams']")" = 0 ] && break; sleep 0.1; done
is "the place is free again: the song plays to its end" "$("$TOOL" --state "$WORK/b.json" play "$SHORT" original --rate 44100)" "d['end'] == 'closed' and d['frames'] == 88200"

echo "== one device per window (three at once with the right code)"
"$CORE" pair > "$WORK/pair3.out" 2>&1 & PP=$!
pair_wait "$WORK/pair3.out" $PP || bad "harness: pairing code not printed"
J=(); for i in 1 2 3; do pair "race$i" "$PAIR_CODE" > "$WORK/race$i.out" 2>&1 & J+=($!); done
wait "${J[@]}"; wait $PP 2>/dev/null
R=$(cat "$WORK"/race?.out | python3 -c "import json,sys; print(json.dumps([json.loads(l) for l in sys.stdin]))"); echo "   $(jq_ "[x.get('code', 'paired') for x in d]" <<<"$R")"
is "exactly one is paired, the others hear pairing_closed" "$R" "sorted(x.get('code', 'paired') for x in d) == ['paired', 'pairing_closed', 'pairing_closed']"

echo "== events"
listen() { "$TOOL" --state "$WORK/$1.json" events "$2" "$3" > "$WORK/$4" 2>&1 & LP=$!; for _ in $(seq 1 100); do [ -s "$WORK/$4" ] && break; sleep 0.1; done; }
lines()  { python3 -c "import json,sys; print(json.dumps([json.loads(l) for l in open(sys.argv[1]) if l.startswith('{')]))" "$WORK/$1"; }
if [ "$ABI" -ge 3 ]; then
is "core.info lists events.1" "$(call a core.info)" "'events.1' in d['data']['features']"
listen a devices,pairing,health 15000 ev-owner.out
R=$(call a admin.pairing.open '{"role":"listener","ttl_sec":120}'); C=$(jq_ "d['data']['code']" <<<"$R")
R=$(pair e "$C" --name "Events PC" --platform linux); IDE=$(jq_ "d.get('device_id','')" <<<"$R")
call e core.info >/dev/null
sleep 2
call a admin.devices.rename "{\"device_id\":\"$IDE\",\"name\":\"Renamed PC\"}" >/dev/null
call a admin.devices.revoke "{\"device_id\":\"$IDE\"}" >/dev/null
wait $LP
is "the owner hears a device come and go, in order" "$(lines ev-owner.out)" \
  "[x['data']['change'] for x in d if x.get('topic') in ('devices','pairing') and x['data'].get('device_id','$IDE') == '$IDE'] == ['window_opened','paired','window_closed','online','offline','renamed','revoked']"
is "health is told too, seq has no gap, nothing lost" "$(lines ev-owner.out)" \
  "any(x.get('topic') == 'health' for x in d) and [x['seq'] for x in d[1:]] == list(range(1, len(d))) and all(x['lost'] == 0 for x in d[1:])"
check "no name is in any event" bash -c "! grep -E 'Events PC|Renamed PC' '$WORK/ev-owner.out'"

R=$(call a admin.pairing.open '{"role":"listener","ttl_sec":120}'); C=$(jq_ "d['data']['code']" <<<"$R")
R=$(pair f "$C" --name "Listener PC" --platform linux); IDF=$(jq_ "d.get('device_id','')" <<<"$R")
is "a listener may not subscribe to devices" "$(call f events.subscribe '{"topics":["scan","devices"]}')" "d.get('code') == 'forbidden'"
listen f scan 6000 ev-scan.out
call a admin.rescan >/dev/null
wait $LP
is "a listener subscribed to scan hears a rescan end" "$(lines ev-scan.out)" "d[0]['result'] == 'ok' and any(x.get('topic') == 'scan' and x['data']['phase'] == 'done' for x in d[1:])"

listen b devices 8000 ev-demoted.out
call a admin.devices.rename "{\"device_id\":\"$IDF\",\"name\":\"First name\"}" >/dev/null
sleep 1.5
call a admin.devices.set_role "{\"device_id\":\"$IDB\",\"role\":\"listener\"}" >/dev/null
call a admin.devices.rename "{\"device_id\":\"$IDF\",\"name\":\"Second name\"}" >/dev/null
wait $LP
is "an admin made listener hears nothing more of devices" "$(lines ev-demoted.out)" "[x['data']['change'] for x in d if x.get('topic') == 'devices' and x['data']['device_id'] == '$IDF'] == ['renamed'] and not any(x.get('topic') == 'devices' and x['data']['change'] == 'role_changed' for x in d)"
call a admin.devices.set_role "{\"device_id\":\"$IDB\",\"role\":\"admin\"}" >/dev/null

rss() { awk '/VmRSS/{print $2}' "/proc/$CORE_PID/status"; }
listen f scan 30000 ev-stopped.out; SP=$LP
kill -STOP $SP
RSS0=$(rss)
listen a scan 8000 ev-owner-scan.out
call a admin.rescan >/dev/null
wait $LP
is "a stopped subscriber does not hold the scan or the owner" "$(lines ev-owner-scan.out)" "any(x.get('topic') == 'scan' and x['data']['phase'] == 'done' for x in d[1:])"
sleep 12
RSS1=$(rss)
check "the Core grew by less than 2 MiB meanwhile ($RSS0 -> $RSS1 KiB)" test $((RSS1 - RSS0)) -lt 2048
kill -CONT $SP; wait $SP; RC=$?
check "the stopped client goes on (exit $RC)" test $RC = 0

"$TOOL" --state "$WORK/a.json" events pairing 40000 2>/dev/null | while IFS= read -r l; do echo "$(date +%s.%N) $l"; done > "$WORK/ev-window.out" & LP=$!
for _ in $(seq 1 100); do [ -s "$WORK/ev-window.out" ] && break; sleep 0.1; done
T0=$(date +%s.%N)
call a admin.pairing.open '{"role":"listener","ttl_sec":30}' >/dev/null
wait $LP
T1=$(awk '/window_closed/{print $1; exit}' "$WORK/ev-window.out")
check "an unused add window is announced closed after 30 s (open $T0, closed ${T1:-never})" awk -v a="$T0" -v b="${T1:-0}" 'BEGIN { exit !(b - a >= 29.5 && b - a <= 33.5) }'
# Two overlapping sessions are one device. The short call ends first;
# its peer stays online through the rename. Then revoke two sessions together.
listen a devices 9500 ev-presence.out; WATCH=$LP
listen f health 2700 ev-peer.out; PEER=$LP
is "a second session can sign in alongside the subscriber" "$(call f core.info)" "d.get('result') == 'ok'"
call a admin.devices.rename "{\"device_id\":\"$IDF\",\"name\":\"Third name\"}" >/dev/null
wait "$PEER"
for _ in $(seq 1 25); do grep -q '"offline"' "$WORK/ev-presence.out" && break; sleep 0.1; done
listen f health 6000 ev-peer1.out; FIRST=$LP
listen f scan 6000 ev-peer2.out; SECOND=$LP
is "the revoke closes both sessions" "$(call a admin.devices.revoke "{\"device_id\":\"$IDF\"}")" "d.get('data',{}).get('sockets_closed') == 2"
wait "$FIRST" "$SECOND" "$WATCH"
is "one online and one final offline per presence, even on bulk close" "$(lines ev-presence.out)" \
  "[x['data']['change'] for x in d if x.get('topic') == 'devices' and x['data']['device_id'] == '$IDF' and x['data']['change'] != 'revoked'] == ['online','renamed','offline','online','offline'] and sum(x.get('topic') == 'devices' and x['data']['device_id'] == '$IDF' and x['data']['change'] == 'revoked' for x in d) == 1"
fi

if [ "$ABI" -ge 3 ]; then
echo "== probe and approve-wait (ABI 3)"
R=$("$TOOL" probe "$LAN_IP" "$PORT"); echo "   $R"
is "probe without --state matches the hello features and claimed state" "$R" "d['ok'] is True and d['features'] == json.loads('''$FEATURES''') and d['claimed'] is True"
R=$("$TOOL" --state "$WORK/probe.json" probe "$LAN_IP" "$PORT" --core-id "$CID"); echo "   $R"
is "probe with --state and a pinned core_id succeeds" "$R" "d['ok'] is True and d['core_id'] == '$CID'"
R=$("$TOOL" probe "$LAN_IP" "$PORT" --core-id "$(printf 'a%.0s' $(seq 1 64))"); echo "   $R"
is "probe with a wrong pinned core_id is refused" "$R" "d['ok'] is False and d['code'] == 'core_id_mismatch'"

# approve-wait: the SAS is printed first, the owner approves it, and the saved state signs in.
rm -f "$WORK/approve-wait.out"
"$TOOL" --state "$WORK/approved.json" approve-wait "$LAN_IP" "$PORT" "Approved PC" windows > "$WORK/approve-wait.out" 2>&1 & AW_PID=$!
SAS=""
for _ in $(seq 1 100); do
  SAS=$(python3 -c "import json,sys; print(next((json.loads(l).get('sas','') for l in open(sys.argv[1]) if l.startswith('{') and 'sas' in l), ''))" "$WORK/approve-wait.out" 2>/dev/null || true)
  [ -n "$SAS" ] && break
  sleep 0.1
done
check "approve-wait prints a {sas:...} line promptly" test -n "$SAS"
REQ_ID=""
for _ in $(seq 1 50); do
  R=$(call a admin.pairing.requests)
  REQ_ID=$(python3 -c "import json,sys; print(next((x['request_id'] for x in json.load(sys.stdin).get('data',{}).get('requests',[]) if x.get('sas')==sys.argv[1]), ''))" "$SAS" <<<"$R" 2>/dev/null || true)
  [ -n "$REQ_ID" ] && break
  sleep 0.2
done
is "the owner sees the approve-wait request with the matching 6-digit SAS" "$R" "len([x for x in d.get('data',{}).get('requests',[]) if x.get('sas')=='$SAS' and len(x.get('sas',''))==6]) == 1"
R=$(call a admin.pairing.approve "{\"request_id\":\"$REQ_ID\",\"role\":\"listener\"}")
IDA=$(jq_ "d['data'].get('device_id','')" <<<"$R")
is "the owner approves it as a listener" "$R" "d.get('result') == 'ok' and d['data'].get('device_id') == '$IDA'"
wait "$AW_PID"; RC=$?; AW_PID=
check "approve-wait exits 0 after approval" test "$RC" = 0
check "approve-wait prints no token" bash -c "! grep -q '\"token\"' '$WORK/approve-wait.out'"
is "the saved approve-wait state signs in as a listener" "$(call approved core.info)" "d.get('result') == 'ok' and d['data'].get('role') == 'listener'"
is "a listener's admin word is forbidden" "$(call approved admin.status)" "d.get('result') == 'refused' and d.get('code') == 'forbidden'"

# events, distinctly: subscribe to devices, rename the approved device, hear it.
listen a devices 8000 ev-approve-rename.out
call a admin.devices.rename "{\"device_id\":\"$IDA\",\"name\":\"Approved Renamed\"}" >/dev/null
wait $LP
is "events (devices) reports the rename of the approved device" "$(lines ev-approve-rename.out)" "[x['data']['change'] for x in d if x.get('topic') == 'devices' and x['data'].get('device_id') == '$IDA'] == ['renamed']"
fi

echo "== a pairing must come from the LAN, through a LAN listener (PROTOCOL.md §7.4)"
"$CORE" pair > "$WORK/pair4.out" 2>&1 & PP=$!
pair_wait "$WORK/pair4.out" $PP || bad "harness: pairing code not printed"
R=$(python3 - "$TS_IP" "$LAN_IP" "$PORT" <<'PY'
import base64, json, socket, sys, transcript as t
ts, lan, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
b64 = lambda b: base64.urlsafe_b64encode(b).decode().rstrip('=')
args = {'device_pub': b64(bytes.fromhex('3059301306072a8648ce3d020106082a8648ce3d03010703420004') + b'\1' * 64), 'proof': b64(b'\1' * 32)}
plain, out = socket.create_connection, {}
for name, host, src in (('lan peer on tailscale listener', ts, lan), ('tailscale peer on lan listener', lan, ts), ('tailscale both', ts, ts), ('lan both', lan, lan)):
    socket.create_connection = lambda a, timeout=None, src=src: plain(a, timeout, (src, 0))
    s, _, rest = t.connect(host, port, '/control', 'fidenne-core.1')
    w = t.Ws(s, rest); w.recv(); w.send(json.dumps({'id': 1, 'cmd': 'pair', 'args': args}))
    out[name] = json.loads(w.recv()[1]).get('code')
print(json.dumps(out))
PY
); echo "   $R"
is "not_lan unless listener and peer are both LAN (this key is refused there for its form)" "$R" "list(d.values()) == ['not_lan', 'not_lan', 'not_lan', 'bad_request']"

echo "== three wrong codes"
kill $PP 2>/dev/null; wait $PP 2>/dev/null
R=$(call b admin.pairing.open '{"role":"listener"}'); GOOD=$(jq_ "d['data']['code']" <<<"$R")
CODES=""
for i in 1 2 3 4; do
  [ $i = 4 ] && c=${GOOD:-none} || c=AAAA-BBBB-CCCC
  R=$(pair wrong "$c"); echo "   try $i: $R"
  CODES="$CODES $(jq_ "d.get('code','paired')" <<<"$R")"
done
check "wrong code: unauthenticated twice, then pairing_locked, also for the right code (got:$CODES)" test "$CODES" = " unauthenticated unauthenticated pairing_locked pairing_locked"
check "the contract lists both words for pair" python3 -c "
import json; w=[x for x in json.load(open('$CONTRACT/words.json'))['words'] if x['name']=='pair'][0]
raise SystemExit(0 if {'unauthenticated','pairing_locked'} <= set(w['refusals']) and 'bad_proof' not in [c['code'] for c in json.load(open('$CONTRACT/refusal_codes.json'))['codes']] else 1)"
is "the window is closed" "$(raw_hello)" "d['pairing_open'] is False"
is "an admin cannot open one while the Core is locked" "$(call b admin.pairing.open)" "d.get('code') == 'pairing_locked'"
EXPECT_DEVS=4; [ "$ABI" -ge 3 ] && EXPECT_DEVS=5
is "the paired devices are not touched by it" "$(call a admin.devices.list)" "d['result'] == 'ok' and len(d['data']['devices']) == $EXPECT_DEVS"
check "the Core is still the same process" kill -0 "$CORE_PID"

if [ "$ABI" -ge 3 ]; then
echo "== the Core is stopped while devices listen to events, one of them reads nothing, and a scan runs"
for i in $(seq 1 400); do cp "$WORK/music/short.wav" "$WORK/music/s$i.wav"; done
listen a scan,devices,pairing,health 60000 ev-stop1.out; L1=$LP
listen b scan,health 60000 ev-stop2.out; L2=$LP
kill -STOP $L2
call a admin.rescan >/dev/null
sleep 0.3
T0=$(date +%s%N); kill -TERM "$CORE_PID"
( sleep 20; kill -KILL "$CORE_PID" 2>/dev/null ) & GUARD=$!
wait "$CORE_PID"; RC=$?; MS=$(( ($(date +%s%N) - T0) / 1000000 ))
kill $GUARD 2>/dev/null; kill -CONT $L2 2>/dev/null
check "it ends by itself (exit $RC, $MS ms, limit 10 s as docker stop)" test $RC = 0 -a $MS -lt 10000
check "and in the ordinary way, no thread left behind" bash -c "tail -3 '$WORK/config/logs/core.log' | grep -q ' core_stopped ' || tail -3 '$WORK/config/logs/core.log' | grep -q ' core_stopped$'"
grep -a 'core_stopp' "$WORK/config/logs/core.log" | tail -2
wait $L1 $L2; CORE_PID=
fi

echo
echo "fcr admin e2e: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
